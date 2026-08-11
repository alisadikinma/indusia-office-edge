# BLE Yard Station — Scan Periodik, Roster, & Jam Operasional

Status: **Design disetujui, belum diimplementasi**
Tanggal: 2026-08-11
Repo: `indusia-office-edge` · Komponen: `ble-station/`
Terkait: IND-44 (Wave 4b), IND-62 (payload signing), IND-68 (varian Arduino)

---

## Design

### 1. Masalah

Firmware sekarang menyalakan radio BLE dan WiFi terus-menerus. `firmware-esp32.ino`
menjalankan siklus scan 3 detik + `delay(1000)` tanpa henti; `src/main.cpp` bahkan
memanggil `scan->start(0, nullptr, false)` — scan kontinu abadi. Throttle
`YARD_READ_INTERVAL_MS = 60000` hanya menahan **publish**, bukan scan, jadi radio
menyala 60× lebih lama dari yang datanya dipakai.

Di station bertenaga baterai + solar, itu menarik ~150 mA rata-rata: satu 18650
habis dalam **~20 jam**. Praktis tidak bisa dipasang.

Dua kekurangan lain yang menyertainya:

- **Tidak ada roster sensor.** Firmware murni oportunistik — siapa yang kebetulan
  advertise, itu yang naik. Tidak ada yang bisa membedakan "truk keluar yard" dari
  "sensor kelewat discan" atau "sensor rusak".
- **Jam operasional tidak dikenal.** `.ino` punya window tidur 22:30–06:00 hardcode;
  `main.cpp` tidak punya sleep sama sekali. Keduanya sudah divergen.

### 2. Keputusan yang diambil

| # | Keputusan | Alasan |
|---|---|---|
| D1 | Duty-cycle: bangun → scan → publish → deep sleep, default `SCAN_INTERVAL_S = 900` | Menurunkan konsumsi kerja dari ~150 mA kontinu ke ~44 mAh/hari |
| D2 | Tidur panjang dipotong ≤1 jam, NTP resync tiap potongan | RTC internal ESP32 (RC 150 kHz) drift 1–5%; tidur 30 jam lurus bisa meleset 1,5 jam |
| D3 | Heartbeat membawa `next_wake_at`; backend alert berdasarkan janji itu, bukan `STATION_SILENCE_S` | Satu aturan menutup siklus 15 menit, tidur 6 jam, dan Minggu penuh — tanpa backend perlu tahu jadwal yard |
| D4 | MQTT LWT `{"state":"lost"}` | Tidur = disconnect bersih (will dibuang). Mati mendadak = will terbit → alert instan, lebih cepat dari sekarang |
| D5 | Roster di-push backend via retained `irn/station/<id>/roster`, cache di NVS | Data master tetap satu tempat (`fuel_sensor`), tanpa flash ulang saat armada berubah, dan memungkinkan early-exit scan |
| D6 | `firmware-esp32.ino` jadi satu-satunya firmware; `src/main.cpp` dihapus | Flashing lapangan lewat Arduino IDE. Konsekuensi wajib: port ke NimBLE + tarik decode/HMAC dari salinan inline ke file yang diuji |
| D7 | Mode hemat otomatis saat baterai lemah (`vbat_mv` + interval melar) | Asuransi murah untuk hujan beruntun; solar 3 W tidak menjamin surplus setiap hari |
| D8 | **Tanpa DS3231** | NTP lewat WiFi yang memang wajib ada tiap bangun sudah akurat milidetik dan gratis. D2 sudah menyelesaikan drift |
| D9 | Baterai **1S paralel**, bukan seri; satu sel sudah cukup | Panel keluar 5 V USB = memang untuk 1S. ESP32 puncak ~300 mA, tidak ada alasan menaikkan tegangan |

### 3. Arsitektur firmware — state machine

Deep sleep pada ESP32 adalah **reboot penuh**: `setup()` dijalankan ulang, seluruh RAM
hilang. Desain ini merangkul itu alih-alih melawannya — tidak ada state yang perlu
bertahan di RAM antar siklus.

```
BOOT  (tiap bangun)
  │  esp_reset_reason() → catat boot_count di RTC_DATA_ATTR
  ├─ WiFi connect (timeout 20 dtk)
  ├─ NTP resync  (timeout 10 dtk)
  ├─ MQTT connect + LWT + subscribe roster
  ├─ baca vbat_mv
  └─ cek jam lokal (WIB)
       ├─ dalam jam operasional  → SCAN_CYCLE
       └─ di luar jam operasional → IDLE_KEEPALIVE

SCAN_CYCLE                              (~20 dtk)
  │  scan BLE beriris 2 dtk, ulang sampai roster lengkap atau SCAN_MAX_S (30)
  │  tiap irisan: mqtt.loop()           ← cegah broker putus karena keepalive 15 dtk
  │  publish tiap pembacaan ke irn/fuel/<mac>
  │  publish heartbeat (seen/missing/scan_duration_s/vbat_mv/next_wake_at)
  └─ disconnect bersih → deep sleep effective_interval()

IDLE_KEEPALIVE                          (~8 dtk)
  │  tanpa scan BLE sama sekali
  │  publish heartbeat {state:"sleeping", next_wake_at}
  └─ disconnect bersih → deep sleep min(3600, sampai jam operasional berikutnya)
```

**Kegagalan tidak boleh membuat station terjaga selamanya.** `reconnect()` yang ada
sekarang memakai `while (!client.connected())` tanpa batas — kalau WiFi mati, cek jam
tidur tidak pernah tercapai dan station menyala rugi semalaman. Semua koneksi diberi
timeout; kalau WiFi atau MQTT gagal, station tetap tidur satu interval dan mencoba lagi
di siklus berikutnya. Backend melihatnya lewat LWT / `next_wake_at` yang lewat.

Kalau NTP gagal padahal WiFi tersambung, station **tidak boleh** `ESP.restart()` seperti
sekarang (itu loop restart tanpa batas). Ia tidur satu interval pendek (`SCAN_INTERVAL_S`)
dan mencoba lagi — tanpa jam yang benar, `recorded_at` akan ditolak backend, jadi tidak
ada gunanya scan.

### 4. Jadwal

Jam operasional: **06:00–23:59 WIB, Senin–Sabtu.**

- Dalam jam operasional: siklus scan tiap `SCAN_INTERVAL_S` (default 900 dtk)
- Di luar: `IDLE_KEEPALIVE` tiap ≤3600 dtk sampai jam operasional berikutnya
- Minggu: `IDLE_KEEPALIVE` sepanjang hari (24 kali bangun 8 detik ≈ 6,4 mAh)

Off-hours per minggu: 6 jam × 6 hari + Minggu penuh = **60 jam**.

Semua nilai jadwal adalah build flag, dengan `#ifndef` guard di `config.h` (bukan di
`secrets.h` — jadwal bukan rahasia dan harus ikut ter-version).

### 5. Roster & strategi scan

**Koreksi asumsi:** GLTV7B adalah beacon broadcast — ia siaran ~1×/detik tanpa diminta.
ESP32 hanya mendengar, dan semua sensor masuk **paralel** dalam satu window scan.
"Scan satu per satu" (koneksi GATT) justru jauh lebih lambat dan lebih boros. Jadi
"pastikan semua terscan" bukan soal urutan, melainkan **window cukup panjang + tahu
siapa yang seharusnya ada**.

Alur roster:

1. Backend publish retained ke `irn/station/<id>/roster`
2. ESP32 subscribe saat bangun; kalau ada pesan retained, simpan ke NVS (`Preferences`)
   bersama `rev`
3. Kalau broker tidak punya retained roster → pakai cache NVS
4. Kalau NVS juga kosong → **degradasi anggun**: scan window penuh `SCAN_MAX_S` dan
   laporkan semua yang terlihat

Poin 4 wajib: firmware harus bisa dipasang lebih dulu tanpa menunggu perubahan repo
backend selesai.

Scan berjalan dalam irisan 2 detik. Setelah tiap irisan, cek apakah semua MAC roster
sudah terlihat — kalau ya, berhenti dan tidur (ini penghematan nyata, bukan kerapian).
Kalau belum, `mqtt.loop()` lalu iris lagi sampai `SCAN_MAX_S`.

Sensor yang tidak muncul dilaporkan apa adanya di `missing[]`. **Tidak ada retry** —
memperpanjang window sekali lagi identik dengan sekadar menaikkan `SCAN_MAX_S`, dan
backend yang punya data pergerakan truk, jadi backend yang memutuskan itu truk keluar
yard atau sensor rusak.

Konfigurasi scan: passive (`setActiveScan(false)`) karena GLTV7B siaran tanpa diminta —
active scan mengirim SCAN_REQ dan membuang daya TX percuma. Duplicate filter **aktif**
(satu advertisement per sensor per siklus sudah cukup).

### 6. Kontrak MQTT

| Topic | Arah | Retained | Alasan sifat retain |
|---|---|---|---|
| `irn/fuel/<mac>` | ESP32 → backend | Tidak | Tidak berubah dari sekarang. Bentuk payload & string HMAC **tidak boleh disentuh** |
| `irn/station/<id>/status` | ESP32 → backend | **Tidak** | Kalau di-retain, backend yang baru restart langsung menerima heartbeat lama dan mengira station hidup padahal sudah mati kemarin. Liveness tidak boleh diawetkan |
| `irn/station/<id>/schedule` | ESP32 → backend | **Ya** | Jam operasional + interval. Statis, aman diawetkan. Backend restart langsung tahu jadwalnya tanpa menunggu station bangun |
| `irn/station/<id>/roster` | backend → ESP32 | **Ya** | Diterbitkan dari tabel `fuel_sensor`. Harus tersedia kapan pun ESP32 bangun |

Heartbeat (`status`) — **superset** dari yang sekarang, jadi backend lama tetap jalan
tanpa perubahan (ia hanya membaca waktu kedatangan, mengabaikan isi):

```json
{
  "station_id": "yard-1",
  "ts": "2026-08-11T09:15:03Z",
  "state": "awake",
  "next_wake_at": "2026-08-11T09:30:00Z",
  "uptime_s": 19,
  "boot_count": 412,
  "reset_reason": "DEEPSLEEP",
  "expected": 8,
  "seen": 7,
  "missing": ["AABBCCDDEEFF"],
  "scan_duration_s": 14,
  "readings_relayed": 7,
  "vbat_mv": 3980,
  "power_mode": "normal"
}
```

`state` bernilai `"awake"` (siklus scan) atau `"sleeping"` (keepalive off-hours).

LWT didaftarkan di `mqtt.connect()`: topic `irn/station/<id>/status`, payload
`{"station_id":"yard-1","state":"lost"}`, retain **false**. Karena station selalu
`mqtt.disconnect()` sebelum tidur, will dibuang broker saat tidur terencana — dan hanya
terbit kalau ESP32 benar-benar mati mendadak.

### 7. Perubahan yang dibutuhkan di repo `indusia-ai-logistics`

Ini **lintas repo** — firmware tidak bisa memaksakannya, dan harus tetap jalan tanpanya.

| # | File | Perubahan | Blocking? |
|---|---|---|---|
| B1 | `apps/api/src/fuel/station-heartbeat.service.ts` | Parse payload. Kalau ada `next_wake_at`, alert saat `now > next_wake_at + grace` (default 300 dtk) alih-alih `STATION_SILENCE_S`. Fallback ke perilaku lama kalau field tidak ada | Tidak — tanpa ini firmware jalan, tapi alert palsu tiap siklus |
| B2 | (baru) publisher roster | Publish retained `irn/station/<id>/roster` dari `fuel_sensor`, terbitkan ulang saat master data berubah | Tidak — firmware degradasi ke window penuh |
| B3 | `station-heartbeat.service.ts` | Konsumsi `state:"lost"` (LWT) → alert kritis instan | Tidak |
| B4 | `station-heartbeat.service.ts` | Konsumsi `missing[]` → sinyal per-sensor "tidak terdeteksi" | Tidak |

Payload roster yang diusulkan (perlu disepakati sisi backend):

```json
{"rev": 7, "sensors": ["AABBCCDDEEFF", "112233445566"]}
```

### 8. Mode hemat baterai otomatis

Tegangan sel dibaca lewat pembagi 470k/470k ke pin ADC (`VBAT_ADC_PIN`, build flag —
kalau tidak didefinisikan, field `vbat_mv` dan seluruh mekanisme ini dilewati).

| Ambang | `power_mode` | Interval efektif |
|---|---|---|
| ≥ 3,70 V | `normal` | `SCAN_INTERVAL_S` (900) |
| < 3,60 V | `saver` | `SCAN_INTERVAL_S × 4` (3600) |
| < 3,45 V | `critical` | keepalive saja, tanpa scan BLE |

Histeresis 100 mV antar ambang supaya tidak berkedip-kedip di batas. Pembacaan diambil
saat WiFi **belum** menyala (setelah TX, tegangan sel tertekan sesaat dan bacaan jadi
menyesatkan).

### 9. Konsolidasi dua varian firmware

`src/main.cpp` dihapus. `firmware-esp32/firmware-esp32.ino` jadi satu-satunya, dengan
tiga pekerjaan wajib yang menyertainya:

1. **Port ke NimBLE.** `NimBLE-Arduino` ada di Arduino Library Manager. RAM dan daya jauh
   lebih rendah dari Bluedroid — tepat untuk perangkat baterai.
2. **Hapus salinan inline decode + HMAC.** Sekarang `.ino` menyalin ulang logika
   `gltv7b_decode` dan `station_auth` inline, dan salinan itu **tidak tercakup**
   `test/test_decode` maupun `test/test_station_auth` — artinya kode kripto yang dikirim
   ke lapangan tidak pernah diuji. File di `lib/` disimlink ke folder sketch (Arduino IDE
   ikut mengompilasi `.cpp` sefolder sketch):

   ```
   firmware-esp32/gltv7b_decode.{h,cpp} -> ../lib/gltv7b/…
   firmware-esp32/station_auth.{h,cpp}  -> ../lib/station_auth/…
   ```

   Simlink berisiko di Windows. Kalau jadi masalah: salin file + tambahkan cek `diff` di
   `test/` yang gagal saat kedua salinan berbeda.
3. **`platformio.ini` diarahkan ke folder sketch** supaya `pio run` tetap jadi cek compile
   otomatis dan `pio test -e native` tetap menguji file yang sama persis:

   ```ini
   [platformio]
   src_dir = firmware-esp32

   [env:esp32dev]
   lib_ignore = gltv7b station_auth   ; hindari duplicate symbol dgn salinan sketch
   ```

Konfigurasi non-rahasia (jadwal, interval, pin ADC, `MAX_SENSORS`) pindah ke `config.h`
yang **ikut ter-commit**, dengan `#ifndef` guard supaya build flag tetap bisa menimpa.
`secrets.h` tetap hanya untuk kredensial.

### 10. Hardware

Perangkat: **ESP32 DevKitC V4 dengan modul WROOM-32U** (antena eksternal 2.4G),
panel surya 3 W USB-C 5 V IP65, satu 18650 3000 mAh.

Antena eksternal menguntungkan langsung: sensitivitas RX lebih baik = beacon lebih jarang
terlewat = window scan berhenti lebih cepat = lebih hemat. **Modul varian "U" wajib
dipasangi antena sebelum dinyalakan** — menyalakan tanpa antena merusak tingkat akhir RF.

#### 10.1 Anggaran daya

| Pos | mAh/hari |
|---|---|
| Siklus scan (72×/hari kerja, 20 dtk @ ~120 mA) | 48 |
| Keepalive off-hours | 2–6 |
| **Subtotal kerja firmware** | **~44 (rata-rata mingguan)** |
| Bocor papan DevKitC apa adanya (~10 mA) | 240 |
| **Total apa adanya** | **~284** |
| **Total setelah dua mitigasi §10.2** | **~60** |

Panen panel 3 W (panel tetap, tanpa MPPT, tropis): cerah ~1550, mendung ~250–300, hujan
seharian ~80–120 mAh/hari. Kapasitas terpakai satu 18650 realistis ~2000 mAh (sel tanpa
merek sering 1500–2000 mAh asli, dan LDO putus di ~3,5 V).

- **Apa adanya (284/hari):** cerah surplus, mendung impas, hujan defisit ~170 → autonomi
  hujan beruntun ~12 hari
- **Setelah mitigasi (60/hari):** di bawah panen hari hujan sekalipun → solar berkelanjutan

**85% konsumsi ada di papan, bukan di kode.** Optimasi firmware lebih lanjut tidak akan
menolong; yang menolong ada di §10.2.

#### 10.2 Dua mitigasi (tanpa menyentuh chip QFN)

1. **Suplai 3,3 V langsung ke pin `3V3`, bukan `VIN`/`5V`.** Regulator bawaan papan tidak
   pernah menyala → hilang 5–10 mA. Syarat: USB tidak boleh dicolok bersamaan (backfeed).
2. **Cabut LED power** (atau resistor serinya) → hilang 2–3 mA.

Sisa CP2102N ~0,3–1 mA. Kalau perlu lebih jauh, opsi berikutnya berurutan biaya-usaha:
tambah sel kedua paralel → panel lebih besar (6–10 W) → operasi CP2102N → arsitektur
power-cut keras (TPL5110 + DS3231).

#### 10.3 Skematik

```
  Panel 3W USB-C 5V
        │
     [SS34]                     ← Schottky, cegah arus balik ke panel saat malam
        │
        ▼
  ┌──────────────────────┐
  │  BQ24074             │      NTC 10k ditempel ke badan sel
  │  power-path + NTC    │◄──────────────────────┐
  │  IN    BAT    OUT    │                       │
  └───┬─────┬──────┬─────┘                       │
      5V    │      │              18650 1S ──────┘
            │      │                 (+)
            │      │                  │
            │      ├──[470k]──┬──[470k]──┐
            │      │          │          │
            │      │          ▼         GND
            │      │      GPIO35 + 100nF        ← baca tegangan sel, ~3,5 µA
            │      │
            │      ▼
            │   HT7833  (3.3 V / 500 mA, Iq ~4 µA)
            │   10µF in · 10µF out · 470µF bulk  ← lonjakan WiFi TX ~350–500 mA
            │      │
            │      ▼
            │   pin 3V3 DevKitC          ⚠ JANGAN ke VIN/5V (§10.2 poin 1)
            │
           GND ─── common ground
```

Catatan pemilihan komponen:

- **BQ24074, bukan TP4056 polos.** BQ24074 punya *power-path*: beban ditenagai dari panel
  saat ada matahari, bukan dari sel lewat siklus isi-buang terus-menerus. Saat awan lewat
  dan panel goyang, ESP32 tidak ikut brownout di tengah TX. Ia juga punya masukan NTC
  untuk cutoff suhu — kotak yard Indonesia bisa 55 °C, dan mengisi Li-ion di atas 45 °C
  merusak sel serta tidak aman. TP4056 polos tidak punya keduanya.
- **HT7833, bukan HT7333/MCP1700.** Yang 250 mA terlalu kecil untuk lonjakan TX WiFi
  ESP32 (350–500 mA). HT7833 500 mA dengan arus diam tetap ~4 µA.
- **Drop-out sebagai proteksi gratis.** HT7833 putus di ~3,5 V, jadi sel otomatis
  terlindung dari over-discharge tanpa BMS terpisah.
- DevKitC V4 sudah punya tombol EN/BOOT dan auto-reset — tidak perlu pull-up, tombol,
  atau USB-TTL eksternal.

Firmware juga wajib bersih sebelum tidur: matikan WiFi, `NimBLEDevice::deinit()`, lalu
`rtc_gpio_isolate()` untuk pin ber-pull-up. **Jangan** memasang pull-up di GPIO12 — pada
WROOM, GPIO12 tinggi saat boot menyetel tegangan flash ke 1,8 V dan modul gagal boot.

### 11. Data Integration Map

| Komponen | Sumber data | Sudah ada? | Catatan |
|---|---|---|---|
| Pembacaan BBM | Advertisement BLE GLTV7B | ✅ | `lib/gltv7b` — tidak berubah, tetap diuji `pio test -e native` |
| Tanda tangan payload | `lib/station_auth` + `STATION_HMAC_KEY` | ✅ | String yang ditandatangani **tidak boleh berubah satu byte pun** — backend memverifikasi dengan kode yang sama |
| Waktu (`recorded_at`) | NTP `pool.ntp.org` tiap bangun | ✅ | Sudah dipakai; sekarang resync tiap potongan tidur |
| Roster sensor | Retained `irn/station/<id>/roster` | ❌ **B2** | Backend belum menerbitkannya. Firmware degradasi ke window penuh |
| Cache roster | NVS via `Preferences` | ❌ baru | Library bawaan Arduino ESP32, tanpa dependensi baru |
| Tegangan baterai | ADC + pembagi 470k/470k | ❌ hardware | Perlu dipasang; opsional lewat build flag |
| `boot_count` | `RTC_DATA_ATTR` | ❌ baru | 8 KB RTC slow memory bertahan melewati deep sleep |
| Alert liveness | `station-heartbeat.service.ts` | ⚠️ **B1** | Perlu diubah agar menghormati `next_wake_at` |
| Broker & bridge | mosquitto office-PC → VPS QoS1 | ✅ | Tidak berubah. Device tetap QoS0 ke broker office |

### 12. Bug yang ikut terselesaikan

Ditemukan saat review, semuanya hilang sebagai konsekuensi desain ini:

| Lokasi | Bug | Bagaimana hilangnya |
|---|---|---|
| `.ino:262-291` | `reconnect()` blocking tanpa batas — WiFi mati = station menyala rugi semalaman | Semua koneksi diberi timeout; gagal = tetap tidur satu interval |
| `.ino:253-255` | `portENTER_CRITICAL` membungkus `push_back` + copy `String` — alokasi heap di dalam spinlock dari callback BLE, rawan watchdog | Antrean dihapus total; callback menulis ke array fixed, `loop()` yang publish |
| `.ino:412-419` | Kalau MQTT putus, `tempQueue` sudah di-clear → pembacaan dibuang diam-diam | MQTT tersambung **sebelum** scan dimulai; kalau gagal, tidak ada scan sama sekali |
| `.ino:176`, `main.cpp:75` | `lastPublishedAt` tumbuh tanpa batas — tiap MAC yang pernah lewat nempel di heap selamanya | Map dihapus; deep sleep menegakkan interval secara fisik |
| `.ino:326` | `setActiveScan(true)` mengirim SCAN_REQ padahal beacon broadcast-only | Passive scan |
| `.ino:403` | `BLEScanResults *foundDevices` tak dipakai; tipe return beda antara ESP32 core 2.x dan 3.x → risiko gagal compile | Hilang saat port ke NimBLE |
| `.ino:314` | NTP gagal → `ESP.restart()` → loop restart tanpa batas | Tidur satu interval, coba lagi |
| `.ino:389-397` | Heartbeat `.ino` `{status, uptime_s}` beda bentuk dari `main.cpp` `{station_id, ts, …}` untuk topic yang sama | Satu firmware, satu bentuk payload |
| `.ino:80-85` | Jadwal tidur meleset karena drift RTC (baru kelihatan pada tidur panjang) | D2 — potongan ≤1 jam + NTP resync |

### 13. Yang sengaja TIDAK dikerjakan

| Ditolak | Alasan |
|---|---|
| **DS3231** | NTP lewat WiFi yang memang wajib ada sudah akurat milidetik dan gratis; D2 menyelesaikan drift. DS3231 menambah I2C, baterai koin, dan satu titik gagal. Modul ZS-042 murah juga terkenal mengisi baterai koin non-rechargeable lewat resistor 200Ω |
| **Baterai seri (2S)** | Panel 5 V USB memang untuk 1S. 2S butuh charger 2S + balancing + boost. ESP32 puncak ~300 mA — tidak ada alasan menaikkan tegangan |
| **Sel kedua paralel** | 44 mAh/hari terhadap ~2000 mAh terpakai = 45 hari autonomi. Sel kedua tidak menyelesaikan masalah apa pun; masalahnya kebocoran papan, dan obatnya §10.2 |
| **Retry scan saat roster tidak lengkap** | Identik dengan sekadar menaikkan `SCAN_MAX_S`, dengan kode lebih banyak |
| **Buffer pembacaan lintas deep sleep** (RTC memory) | Tergantung O1 di bawah — backend menolak `recorded_at` basi, dan ambang batasnya belum diketahui. Kalau ambangnya pendek, buffering sia-sia. Sudah terdaftar sebagai open item #2 di `ble-station/README.md` |
| **Roster belajar sendiri dari yang pernah terlihat** | Tidak bisa membedakan "truk keluar yard" dari "sensor rusak" — justru kasus yang mau dideteksi |
| **Scan sensor satu per satu (koneksi GATT)** | GLTV7B beacon broadcast; mendengar pasif menangkap semua paralel dan jauh lebih hemat |

### 14. Item terbuka

| # | Pertanyaan | Dampak | Cara menutup |
|---|---|---|---|
| O1 | Berapa toleransi `recorded_at` basi di `fuel-mqtt.service.ts`? | Menentukan apakah buffering lintas sleep ada gunanya | Baca kode di repo `indusia-ai-logistics` |
| O2 | Berapa jumlah sensor/truk di yard? | Ukuran array fixed (`MAX_SENSORS`, sementara 32) dan `SCAN_MAX_S` yang wajar | Tanya ops / hitung `fuel_sensor` |
| O3 | Berapa arus deep sleep papan yang sebenarnya? | Seluruh anggaran daya §10.1 masih perkiraan sampai diukur | Multimeter seri di kabel baterai, 30 detik |
| O4 | Apakah satu titik ESP32 menjangkau seluruh yard? | Kalau tidak, `missing[]` akan penuh alarm palsu dan butuh station kedua | Uji jangkauan lapangan (hardware-gated) |
| O5 | Modul charger BQ24074 tersedia di pasar lokal? | Kalau tidak, jatuh ke TP4056 + NTC dan brownout jadi risiko nyata | Cek sourcing |
| O6 | Apakah `SCAN_INTERVAL_S` 900 terlalu longgar untuk deteksi pencurian? | Anggaran daya sangat lapang — 300 dtk pun cuma 144 mAh/hari. Murni keputusan bisnis | Tanya ops soal kecepatan deteksi yang diinginkan |
| O7 | Arduino IDE di mesin teknisi mengikuti simlink? | Kalau tidak, jatuh ke salin + cek `diff` di test | Uji di mesin yang dipakai |

### 15. Kriteria verifikasi

Yang bisa diuji tanpa hardware:

- `pio test -e native` tetap hijau — `lib/gltv7b` dan `lib/station_auth` tidak berubah
- `pio run -e esp32dev` berhasil compile dari folder sketch
- String yang ditandatangani HMAC **byte-identical** dengan sebelumnya (uji regresi
  membandingkan signature untuk input tetap)
- Bentuk payload `irn/fuel/<mac>` tidak berubah
- Logika jadwal diuji sebagai fungsi murni: `is_operational(wday, hour, min)` dan
  `next_wake_at(now)` — termasuk kasus batas Sabtu 23:59 → Senin 06:00
- Roster hilang → jatuh ke window penuh, bukan crash

Yang butuh hardware (gated):

- Arus deep sleep terukur ≤ 100 µA setelah dua mitigasi §10.2
- Satu siklus penuh bangun→scan→publish→tidur ≤ 25 detik
- Setelah 24 jam, waktu bangun meleset ≤ 3 menit
- LWT terbit saat daya dicabut mendadak; **tidak** terbit saat tidur terencana
- Heartbeat baru diterima backend lama tanpa regresi (field tambahan diabaikan)

---

## Implementation Plan

_(akan diisi oleh `gaspol-plan`)_
