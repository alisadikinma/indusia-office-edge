// ============================================================================
// IRN Cargo — BLE Yard Station (ESP32 DevKitC V4 / modul WROOM-32U)
// ============================================================================
//
// APA YANG DIKERJAKAN ALAT INI
// Mendengarkan beacon BBM GLTV7B dari truk yang parkir di yard, lalu merelai
// pembacaannya ke broker MQTT kantor. Truk tetap melapor level BBM walau HP
// sopirnya mati.
//
// PRINSIP UTAMA — BANGUN SEBENTAR, TIDUR LAMA
// Station ini bertenaga baterai + panel surya. Firmware lama menyalakan radio
// BLE dan WiFi terus-menerus (~150 mA) sehingga satu 18650 habis dalam ~20 jam.
// Sekarang alat bangun ~20 detik tiap SCAN_INTERVAL_S, mengerjakan semuanya,
// lalu deep sleep.
//
// DEEP SLEEP DI ESP32 ADALAH REBOOT PENUH. setup() dijalankan ulang dan seluruh
// RAM hilang. Desain ini merangkul itu: SEMUA pekerjaan ada di setup(), loop()
// tidak pernah dipakai. Satu-satunya yang bertahan adalah variabel RTC_DATA_ATTR
// (memori RTC 8 KB) dan apa yang disimpan ke NVS.
//
// CARA MEMBACA FILE INI
// Urutan fungsinya sengaja mengikuti urutan eksekusi: waktu → baterai → roster
// → jaringan → scan → publish → tidur. setup() di paling bawah adalah alur
// utamanya; baca itu dulu kalau ingin gambaran besar.
//
// FILE PENDAMPING DI FOLDER INI
//   secrets.h          — kredensial, DI-GITIGNORE. Salin dari secrets.example.h
//   gltv7b_decode.*    — symlink ke ../lib/gltv7b/    (decode advertisement)
//   station_auth.*     — symlink ke ../lib/station_auth/ (tanda tangan HMAC)
// Dua yang terakhir adalah symlink SENGAJA: kode itu diuji oleh `pio test -e
// native`. Kalau disalin, salinan di sini tidak akan ikut teruji dan bisa
// melenceng diam-diam dari yang diverifikasi backend.
//
// LIBRARY YANG HARUS DIPASANG LEWAT ARDUINO LIBRARY MANAGER
//   NimBLE-Arduino  (h2zero)   >= 1.4.2
//   PubSubClient    (knolleary) >= 2.8
// ArduinoJson TIDAK dipakai — payload dibentuk dengan snprintf supaya tidak ada
// jebakan beda perilaku antara ArduinoJson v6 dan v7.
//
// KOMPATIBILITAS KABEL — JANGAN DIUBAH TANPA MENGUBAH BACKEND
// Topic dan bentuk payload `irn/fuel/<mac>` serta string yang ditandatangani
// HMAC harus sama persis dengan yang diverifikasi
// apps/api/src/fuel/station-auth.util.ts di repo indusia-ai-logistics. Satu byte
// meleset = semua pembacaan station ini ditolak "invalid signature".
// ============================================================================

#include "secrets.h"

#include <WiFi.h>
#include <PubSubClient.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <time.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <driver/rtc_io.h>

#include "gltv7b_decode.h"
#include "station_auth.h"

// ============================================================================
// KONFIGURASI
// ----------------------------------------------------------------------------
// Semua nilai non-rahasia ada di sini supaya ikut ter-commit — kalau ada yang
// mengubah station jadi scan tiap 5 menit, perubahan itu harus terlihat di git.
// Kredensial TIDAK boleh masuk ke sini; tempatnya secrets.h yang di-gitignore.
//
// Pembungkus #ifndef membuat PlatformIO tetap bisa menimpa lewat build flag
// (`pio run -e esp32dev -a "-DSCAN_INTERVAL_S=300"`). Arduino IDE tidak punya
// build flag, jadi di sana nilai-nilai di bawah inilah yang dipakai.
// ============================================================================

// --- Identitas station -------------------------------------------------------
// Dipakai DUA tempat: di dalam payload fuel (ikut ditandatangani HMAC) dan
// sebagai segmen topic heartbeat/roster/schedule. Kalau keduanya berbeda,
// backend akan melacak satu station yang tidak pernah kirim BBM dan satu
// station yang tidak pernah kirim heartbeat.
#ifndef STATION_ID
#define STATION_ID "yard-1"
#endif

// --- Jadwal operasional (waktu LOKAL/WIB) ------------------------------------
// Default: Senin–Sabtu, 06:00–23:59.
// OPS_DAYS_MASK memakai konvensi tm_wday: bit 0 = Minggu … bit 6 = Sabtu.
//   0x7E = 0b1111110 = Senin–Sabtu   |   0x7F = tiap hari   |   0x3E = Senin–Jumat
// OPS_END_HOUR bersifat EKSKLUSIF; 24 berarti "sampai tengah malam".
#ifndef OPS_START_HOUR
#define OPS_START_HOUR 6
#endif
#ifndef OPS_END_HOUR
#define OPS_END_HOUR 24
#endif
#ifndef OPS_DAYS_MASK
#define OPS_DAYS_MASK 0x7E
#endif

// Zona waktu untuk jadwal di atas saja. TIDAK memengaruhi recorded_at — itu
// selalu UTC ("Z"), karena backend menyimpan instant, bukan waktu dinding.
#ifndef TZ_OFFSET_S
#define TZ_OFFSET_S (7 * 3600) // WIB = UTC+7
#endif
#ifndef NTP_SERVER
#define NTP_SERVER "pool.ntp.org"
#endif

// --- Interval & durasi -------------------------------------------------------
// Jeda antar siklus scan DI DALAM jam operasional. Ini menggantikan throttle
// per-sensor yang lama: deep sleep menegakkan interval secara fisik, jadi tidak
// ada lagi map yang tumbuh tanpa batas di heap.
#ifndef SCAN_INTERVAL_S
#define SCAN_INTERVAL_S 900
#endif

// Potongan tidur maksimum DI LUAR jam operasional.
// KENAPA DIPOTONG, BUKAN SEKALI PANJANG: RTC ESP32 saat deep sleep memakai
// osilator RC internal 150 kHz dengan drift 1–5%. Tidur Sabtu tengah malam
// sampai Senin 06:00 (30 jam) bisa meleset lebih dari sejam. Bangun tiap jam
// untuk resync NTP mengembalikan jamnya sebelum kesalahan menumpuk, sekaligus
// membuat backend tidak pernah melihat station diam lebih dari sejam.
#ifndef IDLE_SLEEP_MAX_S
#define IDLE_SLEEP_MAX_S 3600
#endif

// Tidur setelah kegagalan (WiFi / NTP / MQTT tidak tersedia).
// TIDAK BOLEH diganti busy-retry: firmware lama memakai `while
// (!client.connected())` tanpa batas, sehingga WiFi mati berarti station
// menyala rugi semalaman dan cek jam tidur tidak pernah tercapai.
#ifndef RETRY_SLEEP_S
#define RETRY_SLEEP_S 300
#endif

// Batas atas satu siklus scan. Scan berhenti LEBIH AWAL begitu semua sensor
// dalam roster terlihat — di situlah hemat dayanya.
#ifndef SCAN_MAX_S
#define SCAN_MAX_S 30
#endif

// Panjang satu irisan scan.
// KENAPA DIIRIS: NimBLE scan bersifat blocking. Kalau discan 30 detik sekaligus,
// mqtt.loop() tidak terpanggil selama itu dan broker memutus koneksi karena
// keepalive PubSubClient default 15 detik.
#ifndef SCAN_SLICE_S
#define SCAN_SLICE_S 2
#endif

#ifndef ROSTER_WAIT_MS
#define ROSTER_WAIT_MS 2000
#endif
#ifndef WIFI_TIMEOUT_MS
#define WIFI_TIMEOUT_MS 20000
#endif
#ifndef NTP_TIMEOUT_MS
#define NTP_TIMEOUT_MS 10000
#endif

// --- Kapasitas ---------------------------------------------------------------
// Array berukuran tetap dipakai supaya callback BLE tidak pernah mengalokasikan
// heap — alokasi di dalam critical section adalah bug yang dibawa firmware lama.
// Biaya memori ~20 byte per slot; naikkan bebas kalau armada bertambah.
#ifndef MAX_SENSORS
#define MAX_SENSORS 32
#endif

// Berapa banyak MAC hilang yang ikut dicantumkan di heartbeat. Sisanya terwakili
// oleh selisih expected/seen, supaya payload tidak pernah melebihi buffer MQTT.
#ifndef HB_MISSING_MAX
#define HB_MISSING_MAX 8
#endif

// --- Pembacaan tegangan baterai ----------------------------------------------
// Pin ADC1 (GPIO 32–39) yang tersambung ke titik tengah pembagi 470k/470k.
// Set -1 kalau papan belum dipasangi pembagi — seluruh mekanisme hemat daya
// otomatis dilewati dan field vbat_mv tidak ikut dikirim.
// WAJIB ADC1: ADC2 tidak bisa dipakai bersamaan dengan WiFi.
#ifndef VBAT_ADC_PIN
#define VBAT_ADC_PIN 35
#endif
#ifndef VBAT_DIVIDER_X
#define VBAT_DIVIDER_X 2
#endif

// Ambang mode daya (milivolt sel).
// HISTERESIS DISENGAJA: ambang masuk dan ambang keluar berbeda ~100 mV. Tanpa
// itu, sel yang menggantung tepat di ambang akan berkedip antar mode tiap siklus.
#ifndef VBAT_SAVER_ENTER_MV
#define VBAT_SAVER_ENTER_MV 3600
#endif
#ifndef VBAT_SAVER_EXIT_MV
#define VBAT_SAVER_EXIT_MV 3700
#endif
#ifndef VBAT_CRITICAL_ENTER_MV
#define VBAT_CRITICAL_ENTER_MV 3450
#endif
#ifndef VBAT_CRITICAL_EXIT_MV
#define VBAT_CRITICAL_EXIT_MV 3550
#endif
#ifndef SAVER_INTERVAL_X
#define SAVER_INTERVAL_X 4
#endif

// Grace yang dipakai backend di atas next_wake_at sebelum menyalakan alert.
// Diumumkan lewat topic schedule supaya backend tidak perlu menebak; firmware
// sendiri tidak memakainya.
#ifndef ALERT_GRACE_S
#define ALERT_GRACE_S 300
#endif

// ============================================================================
// STATE
// ============================================================================

// --- Bertahan melewati deep sleep (memori RTC, bukan RAM biasa) --------------
// Hanya tipe POD sederhana yang boleh di sini. Isinya hilang kalau daya benar-
// benar putus (baterai dicabut), dan itu memang perilaku yang diinginkan.
RTC_DATA_ATTR static uint32_t rtcBootCount = 0;
RTC_DATA_ATTR static uint8_t  rtcPowerMode = 0; // 0=normal 1=saver 2=critical

// --- Hilang tiap bangun ------------------------------------------------------
static WiFiClient   wifiClient;
static PubSubClient mqtt(wifiClient);
static Preferences  prefs;

// Satu pembacaan sensor yang tertangkap dalam siklus ini.
struct Reading {
    char     mac[13];  // 12 hex huruf besar + NUL, bentuk kanonik backend
    uint16_t raw;      // nilai mentah 16-bit; backend yang mengalikan kalibrasi
    time_t   seenAt;   // detik UTC saat advertisement diterima
};

static Reading readings[MAX_SENSORS];
static uint8_t readingCount   = 0; // berapa yang tertangkap
static uint8_t publishedCount = 0; // berapa yang sudah dikirim

// Callback BLE berjalan di task NimBLE, sementara loop scan berjalan di task
// utama. Spinlock ini melindungi readings[]/rosterSeen[] di antara keduanya.
// Di dalamnya HANYA ada memcpy dan pembandingan — tidak ada alokasi heap, tidak
// ada Serial, tidak ada apa pun yang bisa memblokir.
static portMUX_TYPE readingMux = portMUX_INITIALIZER_UNLOCKED;

static char     roster[MAX_SENSORS][13];
static bool     rosterSeen[MAX_SENSORS];
static uint8_t  rosterCount = 0;
static uint32_t rosterRev   = 0;
static bool     rosterFromBroker = false; // false = dari cache NVS / tidak ada

static bool     bleInited = false;
static uint16_t vbatMv    = 0;

#define LOGF(...) do { Serial.printf(__VA_ARGS__); } while (0)

// ============================================================================
// WAKTU
// ============================================================================

// Menyinkronkan jam sistem dari NTP dan menunggu sampai benar-benar tersinkron.
//
// KENAPA MENUNGGU: configTime() bersifat asinkron — ia hanya menjadwalkan
// permintaan. Kalau langsung dipakai, time() masih mengembalikan tahun 1970 dan
// recorded_at yang dikirim akan ditolak backend sebagai "stale/future".
// Deteksi "sudah sinkron" memakai ambang epoch 2023; tahun 1970 pasti di bawah.
//
// GAGAL BILA: tidak ada jalur ke internet, atau NTP diblokir firewall yard.
// Pemanggil WAJIB menganggap ini fatal untuk siklus ini — tanpa jam yang benar,
// scan tidak ada gunanya karena semua pembacaan akan ditolak.
//
// CARA UJI: cabut kabel WAN di router yard (WiFi tetap hidup) lalu reset ESP32.
// Serial harus menampilkan "NTP gagal" setelah NTP_TIMEOUT_MS, lalu tidur
// RETRY_SLEEP_S — bukan restart berulang seperti firmware lama.
static bool syncNtp() {
    configTime(TZ_OFFSET_S, 0, NTP_SERVER);
    const uint32_t start = millis();
    while (millis() - start < NTP_TIMEOUT_MS) {
        if (time(nullptr) > 1700000000) { // > 2023-11-14, artinya sudah sinkron
            LOGF("[time] NTP sinkron setelah %lu ms\n", (unsigned long)(millis() - start));
            return true;
        }
        delay(200);
    }
    LOGF("[time] NTP GAGAL setelah %d ms\n", NTP_TIMEOUT_MS);
    return false;
}

// Memformat epoch UTC jadi "2026-08-11T09:15:03Z".
//
// SELALU UTC, TIDAK PERNAH WIB. TZ_OFFSET_S hanya menggeser localtime yang
// dipakai untuk jadwal; gmtime_r di sini mengabaikannya, jadi akhiran "Z" benar.
// Mengirim waktu lokal berlabel "Z" akan menggeser semua pembacaan 7 jam.
//
// buf minimal 21 byte.
static void isoUtc(time_t t, char* buf, size_t len) {
    struct tm tmUtc;
    gmtime_r(&t, &tmUtc);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tmUtc);
}

// Mengisi tm dengan waktu LOKAL sekarang (dipakai hanya untuk keputusan jadwal).
static void nowLocal(struct tm* out) {
    const time_t now = time(nullptr);
    localtime_r(&now, out);
}

// Apakah saat ini di dalam jam operasional yard?
//
// Fungsi murni — tidak menyentuh hardware, tidak ada efek samping. Sengaja
// dibuat begitu supaya bisa diuji di host tanpa ESP32.
//
// CARA UJI CEPAT DI LAPANGAN: ubah sementara OPS_START_HOUR/OPS_END_HOUR ke
// rentang satu jam di sekitar waktu sekarang, flash, dan perhatikan Serial —
// station harus berpindah antara SCAN dan KEEPALIVE tepat di batas jam itu.
static bool isOperational(const struct tm& t) {
    if (((OPS_DAYS_MASK >> t.tm_wday) & 1) == 0) return false;
    return t.tm_hour >= OPS_START_HOUR && t.tm_hour < OPS_END_HOUR;
}

// Berapa detik lagi sampai jam operasional berikutnya dimulai.
//
// Melangkah maju hari demi hari (maksimal 8 hari, cukup untuk pola mingguan apa
// pun) dan mengembalikan selisih positif pertama yang ditemukan.
//
// CONTOH YANG HARUS BENAR — pakai ini sebagai kasus uji:
//   Minggu 03:00  → 97200 dtk (27 jam, ke Senin 06:00)
//   Minggu 23:00  → 25200 dtk (7 jam,  ke Senin 06:00)
//   Senin  03:00  → 10800 dtk (3 jam,  ke Senin 06:00 hari itu juga)
// Sabtu 23:59 tidak pernah sampai ke sini karena masih jam operasional.
//
// Nilai balik 3600 di akhir hanyalah jaring pengaman kalau OPS_DAYS_MASK
// bernilai 0 (tidak ada hari operasional sama sekali) — station tetap bangun
// tiap jam alih-alih tidur selamanya.
static uint32_t secondsUntilOps(const struct tm& t) {
    const int32_t secOfDay = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    const int32_t startSec = OPS_START_HOUR * 3600;
    for (int d = 0; d < 8; d++) {
        const int wday = (t.tm_wday + d) % 7;
        if (((OPS_DAYS_MASK >> wday) & 1) == 0) continue;
        const int32_t delta = (int32_t)d * 86400 + startSec - secOfDay;
        if (delta > 0) return (uint32_t)delta;
    }
    return 3600;
}

// Nama penyebab boot terakhir, ikut dikirim di heartbeat.
//
// KENAPA BERGUNA SAAT DEBUG: "DEEPSLEEP" berarti siklus normal. "PANIC" atau
// "WDT" berarti firmware crash dan station diam-diam kehilangan satu siklus.
// "BROWNOUT" berarti masalah daya — biasanya lonjakan TX WiFi menjatuhkan rel
// 3V3, tanda kapasitor bulk kurang atau regulator terlalu kecil.
static const char* resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_EXT:       return "EXT";
        default:                return "UNKNOWN";
    }
}

// ============================================================================
// BATERAI & MODE DAYA
// ============================================================================

// Membaca tegangan sel lewat pembagi 470k/470k, dalam milivolt.
//
// HARUS DIPANGGIL SEBELUM WIFI MENYALA. Setelah radio aktif, lonjakan arus TX
// menekan tegangan sel sesaat dan bacaannya bisa 200–300 mV terlalu rendah —
// cukup untuk menjatuhkan station ke mode saver padahal baterainya sehat.
//
// analogReadMilliVolts() memakai kalibrasi eFuse pabrik, jauh lebih akurat dari
// analogRead() mentah. Delapan sampel dirata-rata untuk meredam derau ADC.
//
// Mengembalikan 0 kalau VBAT_ADC_PIN < 0 (papan tanpa pembagi) — pemanggil
// memperlakukan 0 sebagai "tidak diketahui" dan melewati seluruh logika mode.
//
// CARA UJI: bandingkan dengan multimeter di kutub sel. Selisih >100 mV berarti
// nilai resistor pembagi tidak sesuai VBAT_DIVIDER_X, atau pin-nya bukan ADC1.
static uint16_t readVbatMv() {
#if VBAT_ADC_PIN >= 0
    uint32_t sum = 0;
    for (int i = 0; i < 8; i++) {
        sum += analogReadMilliVolts(VBAT_ADC_PIN);
        delay(2);
    }
    return (uint16_t)((sum / 8) * VBAT_DIVIDER_X);
#else
    return 0;
#endif
}

// Memutakhirkan mode daya dari tegangan sel, dengan histeresis.
//
// Mode disimpan di RTC memory supaya bertahan melewati deep sleep — tanpa itu
// histeresisnya tidak ada artinya, karena tiap bangun mode selalu mulai dari
// normal lagi.
//
// TRANSISI (naik butuh margin lebih besar daripada turun):
//   normal   → saver     bila < VBAT_SAVER_ENTER_MV     (3600)
//   saver    → critical  bila < VBAT_CRITICAL_ENTER_MV  (3450)
//   critical → saver     bila > VBAT_CRITICAL_EXIT_MV   (3550)
//   saver    → normal    bila > VBAT_SAVER_EXIT_MV      (3700)
//
// CARA UJI TANPA MENGURAS BATERAI: beri catu daya lab pada masukan regulator dan
// turunkan tegangannya pelan-pelan; Serial harus mencetak perpindahan mode tepat
// di ambang, dan TIDAK berkedip bolak-balik di sekitar ambang itu.
static void updatePowerMode(uint16_t mv) {
    if (mv == 0) { rtcPowerMode = 0; return; } // tidak ada pembagi → selalu normal

    const uint8_t before = rtcPowerMode;
    switch (rtcPowerMode) {
        case 0: if (mv < VBAT_SAVER_ENTER_MV)    rtcPowerMode = 1; break;
        case 1:
            if      (mv < VBAT_CRITICAL_ENTER_MV) rtcPowerMode = 2;
            else if (mv > VBAT_SAVER_EXIT_MV)     rtcPowerMode = 0;
            break;
        case 2: if (mv > VBAT_CRITICAL_EXIT_MV)  rtcPowerMode = 1; break;
        default: rtcPowerMode = 0; break;
    }
    if (before != rtcPowerMode) {
        LOGF("[power] mode %u -> %u pada %u mV\n", before, rtcPowerMode, mv);
    }
}

static const char* powerModeName() {
    switch (rtcPowerMode) {
        case 1:  return "saver";
        case 2:  return "critical";
        default: return "normal";
    }
}

// Interval scan efektif setelah mode daya diperhitungkan.
// Mode critical tidak pernah sampai ke sini — di mode itu scan dilewati sama
// sekali dan station memakai jadwal keepalive.
static uint32_t effectiveScanIntervalS() {
    return (rtcPowerMode == 1) ? (uint32_t)SCAN_INTERVAL_S * SAVER_INTERVAL_X
                               : (uint32_t)SCAN_INTERVAL_S;
}

// ============================================================================
// ROSTER — daftar sensor yang SEHARUSNYA ada
// ============================================================================
//
// Tanpa roster, firmware tidak bisa membedakan "truk keluar yard" dari "sensor
// kelewat discan" atau "sensor rusak". Dengan roster, station juga bisa berhenti
// scan lebih awal begitu semua ketemu — dan itulah penghematan dayanya.
//
// Sumbernya backend, lewat pesan retained di irn/station/<id>/roster, di-cache
// ke NVS supaya tetap ada setelah deep sleep dan saat broker sedang mati.

// Mengambil MAC dan rev dari payload roster.
//
// Bentuk yang diharapkan: {"rev":7,"sensors":["AABBCCDDEEFF","112233445566"]}
//
// SENGAJA TIDAK MEMAKAI PUSTAKA JSON. Payload ini kita sendiri yang menentukan
// bentuknya, jadi pemindai token sederhana sudah cukup dan menghemat satu
// dependensi beserta jebakan beda versinya. Yang penting semua batas dijaga:
// hanya token sepanjang TEPAT 12 karakter yang diterima, dan tidak pernah lebih
// dari maxOut entri — payload aneh menghasilkan roster pendek, bukan overflow.
//
// json HARUS null-terminated (payload PubSubClient tidak, jadi pemanggil wajib
// menyalinnya dulu ke buffer bertepi).
//
// CARA UJI TANPA BACKEND:
//   mosquitto_pub -h 192.168.1.10 -u station -P <pass> -r \
//     -t irn/station/yard-1/roster \
//     -m '{"rev":1,"sensors":["AABBCCDDEEFF"]}'
// Serial harus mencetak "[roster] dari broker rev=1 n=1".
static uint8_t parseRoster(const char* json, char out[][13], uint8_t maxOut, uint32_t* outRev) {
    *outRev = 0;

    const char* revKey = strstr(json, "\"rev\"");
    if (revKey) {
        const char* colon = strchr(revKey, ':');
        if (colon) *outRev = (uint32_t)strtoul(colon + 1, nullptr, 10);
    }

    const char* sensorsKey = strstr(json, "\"sensors\"");
    if (!sensorsKey) return 0;
    const char* open = strchr(sensorsKey, '[');
    if (!open) return 0;
    const char* close = strchr(open, ']');
    if (!close) return 0;

    uint8_t n = 0;
    const char* p = open + 1;
    while (p < close && n < maxOut) {
        const char* q1 = strchr(p, '"');
        if (!q1 || q1 >= close) break;
        const char* q2 = strchr(q1 + 1, '"');
        if (!q2 || q2 > close) break;

        if ((size_t)(q2 - q1 - 1) == 12) { // hanya MAC tanpa pemisah yang diterima
            for (int i = 0; i < 12; i++) out[n][i] = (char)toupper((unsigned char)q1[1 + i]);
            out[n][12] = '\0';
            n++;
        }
        p = q2 + 1;
    }
    return n;
}

// Menyimpan roster ke NVS supaya bertahan melewati deep sleep dan broker mati.
// Formatnya CSV sederhana — satu string, satu operasi tulis.
static void saveRosterToNvs() {
    String csv;
    csv.reserve((size_t)rosterCount * 13 + 1);
    for (uint8_t i = 0; i < rosterCount; i++) {
        if (i) csv += ',';
        csv += roster[i];
    }
    prefs.begin("blestation", false);
    prefs.putString("roster", csv);
    prefs.putUInt("rrev", rosterRev);
    prefs.end();
    LOGF("[roster] disimpan ke NVS (%u sensor, rev=%lu)\n", rosterCount, (unsigned long)rosterRev);
}

// Memuat roster dari NVS. Dipakai kalau broker tidak punya pesan retained —
// misalnya backend belum diubah, atau broker baru saja di-restart.
static void loadRosterFromNvs() {
    prefs.begin("blestation", true); // read-only
    const String csv = prefs.getString("roster", "");
    rosterRev = prefs.getUInt("rrev", 0);
    prefs.end();

    rosterCount = 0;
    if (csv.length() == 0) return;

    int from = 0;
    while (from < (int)csv.length() && rosterCount < MAX_SENSORS) {
        int comma = csv.indexOf(',', from);
        if (comma < 0) comma = csv.length();
        if (comma - from == 12) {
            csv.substring(from, comma).toCharArray(roster[rosterCount], 13);
            rosterCount++;
        }
        from = comma + 1;
    }
    LOGF("[roster] dari cache NVS: %u sensor (rev=%lu)\n", rosterCount, (unsigned long)rosterRev);
}

// Callback pesan MQTT masuk. Satu-satunya yang kita langgani adalah roster.
//
// PubSubClient memanggil ini dari dalam mqtt.loop(), jadi ini berjalan di task
// utama — tidak perlu penguncian.
//
// Payload PubSubClient TIDAK null-terminated dan buffernya dipakai ulang, jadi
// isinya harus disalin dulu ke buffer lokal bertepi sebelum diurai.
static void onMqttMessage(char* topic, uint8_t* payload, unsigned int len) {
    (void)topic; // hanya satu topic yang dilanggan

    char buf[MAX_SENSORS * 15 + 64];
    const unsigned int n = (len < sizeof(buf) - 1) ? len : sizeof(buf) - 1;
    memcpy(buf, payload, n);
    buf[n] = '\0';
    if (n < len) LOGF("[roster] PERINGATAN payload terpotong (%u > %u byte)\n", len, (unsigned)sizeof(buf) - 1);

    uint32_t rev = 0;
    const uint8_t count = parseRoster(buf, roster, MAX_SENSORS, &rev);
    if (count == 0) {
        LOGF("[roster] payload tidak berisi sensor yang sah, diabaikan\n");
        return;
    }

    rosterCount      = count;
    rosterRev        = rev;
    rosterFromBroker = true;
    LOGF("[roster] dari broker rev=%lu n=%u\n", (unsigned long)rev, count);
    saveRosterToNvs();
}

// Sudahkah semua sensor dalam roster terlihat pada siklus ini?
// Selalu false kalau roster kosong — tanpa roster tidak ada yang bisa dinyatakan
// lengkap, jadi scan berjalan sampai SCAN_MAX_S (degradasi yang disengaja).
static bool rosterComplete() {
    if (rosterCount == 0) return false;
    for (uint8_t i = 0; i < rosterCount; i++) {
        if (!rosterSeen[i]) return false;
    }
    return true;
}

// ============================================================================
// JARINGAN
// ============================================================================

// Menyambung WiFi dengan batas waktu.
//
// PERBEDAAN PENTING DARI FIRMWARE LAMA: yang lama memakai `while
// (WiFi.status() != WL_CONNECTED) delay(500)` tanpa batas. Kalau WiFi yard mati,
// station tidak pernah sampai ke pengecekan jam tidur dan menyala rugi
// semalaman. Di sini kegagalan selalu berakhir dengan tidur.
//
// CARA UJI: matikan AP yard, reset ESP32. Serial harus menampilkan "WiFi GAGAL"
// setelah WIFI_TIMEOUT_MS lalu langsung tidur — total bangun < 25 detik.
static bool connectWifi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(SECRET_WIFI_SSID, SECRET_WIFI_PASSWORD);
    const uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start > WIFI_TIMEOUT_MS) {
            LOGF("[wifi] GAGAL setelah %d ms\n", WIFI_TIMEOUT_MS);
            return false;
        }
        delay(250);
    }
    LOGF("[wifi] tersambung %s, RSSI %d dBm, %lu ms\n",
         WiFi.localIP().toString().c_str(), WiFi.RSSI(),
         (unsigned long)(millis() - start));
    return true;
}

// Menyambung MQTT dengan Last Will, lalu melanggan topic roster.
//
// LAST WILL ADALAH INTI DESAIN LIVENESS-NYA. Broker menyimpan pesan will dan
// menerbitkannya HANYA kalau koneksi putus tanpa disconnect yang bersih. Karena
// station selalu memanggil mqtt.disconnect() sebelum tidur, will dibuang saat
// tidur terencana dan hanya terbit kalau ESP32 benar-benar mati mendadak —
// listrik putus, crash, atau baterai habis. Hasilnya kematian mendadak justru
// ketahuan LEBIH CEPAT daripada firmware lama yang menunggu batas diam.
//
// will TIDAK retained. Kalau retained, backend yang restart akan langsung
// menerima "lost" lama dan menyalakan alert palsu.
//
// CARA UJI: sambungkan, lalu cabut daya ESP32 mendadak (jangan reset — cabut).
// Dalam waktu ~1,5× keepalive, subscriber di `irn/station/+/status` harus
// menerima {"state":"lost"}. Ulangi dengan siklus tidur normal: pesan itu TIDAK
// boleh muncul.
static bool connectMqtt() {
    char willTopic[64];
    snprintf(willTopic, sizeof(willTopic), "irn/station/%s/status", STATION_ID);

    char willMsg[96];
    snprintf(willMsg, sizeof(willMsg),
             "{\"station_id\":\"%s\",\"state\":\"lost\"}", STATION_ID);

    mqtt.setServer(SECRET_MQTT_HOST, SECRET_MQTT_PORT);
    mqtt.setBufferSize(1024); // roster masuk bisa ~600 byte pada 32 sensor
    mqtt.setCallback(onMqttMessage);

    if (!mqtt.connect(STATION_ID, SECRET_MQTT_USER, SECRET_MQTT_PASSWORD,
                      willTopic, 0, false, willMsg)) {
        LOGF("[mqtt] GAGAL, rc=%d\n", mqtt.state());
        return false;
    }
    LOGF("[mqtt] tersambung sebagai %s\n", STATION_ID);

    char rosterTopic[64];
    snprintf(rosterTopic, sizeof(rosterTopic), "irn/station/%s/roster", STATION_ID);
    mqtt.subscribe(rosterTopic);

    // Pesan retained datang segera setelah SUBACK. Beri jendela singkat untuk
    // menerimanya; kalau tidak ada, pemanggil jatuh ke cache NVS.
    const uint32_t start = millis();
    while (millis() - start < ROSTER_WAIT_MS && !rosterFromBroker) {
        mqtt.loop();
        delay(20);
    }
    return true;
}

// Menerbitkan jadwal station sebagai pesan RETAINED.
//
// KENAPA RETAINED DI SINI TAPI TIDAK DI HEARTBEAT: jadwal itu statis dan aman
// diawetkan — backend yang baru restart bisa langsung tahu kapan station
// seharusnya bangun tanpa menunggu station bangun sendiri. Heartbeat sebaliknya
// adalah bukti hidup; kalau diawetkan, backend yang restart akan menerima
// heartbeat lama dan mengira station hidup padahal sudah mati sejak kemarin.
static void publishSchedule() {
    char topic[64];
    snprintf(topic, sizeof(topic), "irn/station/%s/schedule", STATION_ID);

    char payload[224];
    snprintf(payload, sizeof(payload),
             "{\"station_id\":\"%s\",\"tz_offset_s\":%d,\"ops_start_hour\":%d,"
             "\"ops_end_hour\":%d,\"ops_days_mask\":%d,\"scan_interval_s\":%lu,"
             "\"alert_grace_s\":%d}",
             STATION_ID, (int)TZ_OFFSET_S, OPS_START_HOUR, OPS_END_HOUR,
             OPS_DAYS_MASK, (unsigned long)effectiveScanIntervalS(), ALERT_GRACE_S);

    mqtt.publish(topic, payload, true); // retained
}

// ============================================================================
// PUBLISH
// ============================================================================

// Mengirim satu pembacaan BBM.
//
// BENTUK PAYLOAD DAN STRING YANG DITANDATANGANI TIDAK BOLEH DIUBAH. Backend
// memverifikasi tanda tangan dengan kode yang sama persis
// (apps/api/src/fuel/station-auth.util.ts). Menambah field ke JSON aman;
// mengubah urutan atau isi argumen station_auth_sign TIDAK.
//
// raw_level dikirim sebagai ANGKA, bukan string — backend menolak
// `typeof body.raw_level !== 'number'`.
//
// QoS0 disengaja: hop perangkat→broker kantor itu LAN saja (locoM2), dan bridge
// yang menaikkannya ke QoS1 untuk hop kantor→VPS yang lebih rawan putus.
//
// CARA UJI TANPA TRUK: pantau `mosquitto_sub -t 'irn/fuel/#' -v` dan bandingkan
// sig yang keluar dengan hasil computeStationSig backend untuk input yang sama.
// Kalau berbeda, tersangka pertama adalah STATION_HMAC_KEY yang tidak identik.
static void publishReading(const Reading& r) {
    char ts[24];
    isoUtc(r.seenAt, ts, sizeof(ts));

    char sigHex[17];
    station_auth_sign(SECRET_STATION_HMAC_KEY, r.mac, r.raw, ts, STATION_ID, sigHex);

    char topic[64];
    snprintf(topic, sizeof(topic), "irn/fuel/%s", r.mac);

    char payload[256];
    snprintf(payload, sizeof(payload),
             "{\"sensor_id\":\"%s\",\"raw_level\":%u,\"recorded_at\":\"%s\","
             "\"source\":\"yard_station\",\"station_id\":\"%s\",\"sig\":\"%s\"}",
             r.mac, (unsigned)r.raw, ts, STATION_ID, sigHex);

    if (mqtt.publish(topic, payload)) {
        LOGF("[fuel] %s raw=%u -> terkirim\n", r.mac, (unsigned)r.raw);
    } else {
        LOGF("[fuel] %s raw=%u -> GAGAL kirim\n", r.mac, (unsigned)r.raw);
    }
}

// Mengirim semua pembacaan yang belum terkirim.
//
// Dipanggil di sela irisan scan supaya data mengalir lebih awal dan tidak
// menumpuk sampai akhir siklus. publishedCount memisahkan "sudah dikirim" dari
// "sudah terlihat", sehingga readings[] tetap utuh untuk manifest heartbeat.
static void drainReadings() {
    while (true) {
        Reading r;
        portENTER_CRITICAL(&readingMux);
        const bool has = publishedCount < readingCount;
        if (has) r = readings[publishedCount++];
        portEXIT_CRITICAL(&readingMux);
        if (!has) break;
        publishReading(r);
    }
}

// Mengirim heartbeat.
//
// INI KONTRAK LIVENESS UTAMA. Field next_wake_at adalah janji: "saya akan
// terdengar lagi sebelum waktu ini". Backend menyalakan alert kalau janji itu
// terlewat lebih dari ALERT_GRACE_S. Satu aturan ini menutup siklus 15 menit,
// tidur 6 jam, dan Minggu penuh sekaligus — backend tidak perlu tahu jadwal yard.
//
// Payload ini SUPERSET dari yang lama, jadi backend yang belum diubah tetap
// jalan: ia hanya membaca waktu kedatangan pesan dan mengabaikan isinya.
//
// TIDAK RETAINED — lihat penjelasan di publishSchedule().
//
// state: "awake" (siklus scan) atau "sleeping" (keepalive di luar jam kerja).
//
// CARA BACA SAAT DEBUG: `seen` < `expected` berarti ada sensor roster yang tidak
// terdengar. Kalau `missing` selalu berisi MAC yang sama, tersangkanya jangkauan
// antena atau sensor itu sendiri — bukan firmware.
static void publishHeartbeat(const char* state, uint32_t sleepSeconds, uint32_t scanDurationS) {
    const time_t now = time(nullptr);
    char nowIso[24], wakeIso[24];
    isoUtc(now, nowIso, sizeof(nowIso));
    isoUtc(now + (time_t)sleepSeconds, wakeIso, sizeof(wakeIso));

    // Daftar MAC yang tidak terdengar, dibatasi HB_MISSING_MAX agar payload
    // tidak pernah melebihi buffer. Selisih expected-seen tetap memberi tahu
    // jumlah sebenarnya walau daftarnya terpotong.
    char missing[HB_MISSING_MAX * 16 + 4];
    size_t mo = 0;
    missing[mo++] = '[';
    uint8_t listed = 0, seenCount = 0;
    for (uint8_t i = 0; i < rosterCount; i++) {
        if (rosterSeen[i]) { seenCount++; continue; }
        if (listed < HB_MISSING_MAX) {
            mo += snprintf(missing + mo, sizeof(missing) - mo, "%s\"%s\"", listed ? "," : "", roster[i]);
            listed++;
        }
    }
    missing[mo++] = ']';
    missing[mo]   = '\0';

    // Kalau roster kosong, "seen" adalah jumlah sensor yang tertangkap apa adanya.
    if (rosterCount == 0) seenCount = readingCount;

    char vbatField[32] = "";
    if (vbatMv > 0) snprintf(vbatField, sizeof(vbatField), ",\"vbat_mv\":%u", vbatMv);

    char topic[64];
    snprintf(topic, sizeof(topic), "irn/station/%s/status", STATION_ID);

    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"station_id\":\"%s\",\"ts\":\"%s\",\"state\":\"%s\","
             "\"next_wake_at\":\"%s\",\"uptime_s\":%lu,\"boot_count\":%lu,"
             "\"reset_reason\":\"%s\",\"expected\":%u,\"seen\":%u,\"missing\":%s,"
             "\"scan_duration_s\":%lu,\"readings_relayed\":%u,"
             "\"roster_rev\":%lu,\"roster_src\":\"%s\",\"power_mode\":\"%s\"%s}",
             STATION_ID, nowIso, state, wakeIso,
             (unsigned long)(millis() / 1000), (unsigned long)rtcBootCount,
             resetReasonName(), rosterCount, seenCount, missing,
             (unsigned long)scanDurationS, publishedCount,
             (unsigned long)rosterRev, rosterFromBroker ? "broker" : "nvs",
             powerModeName(), vbatField);

    mqtt.publish(topic, payload);
    LOGF("[hb] %s\n", payload);
}

// ============================================================================
// BLE
// ============================================================================

// Mencatat satu pembacaan yang sah ke dalam array siklus ini.
//
// Berjalan DI DALAM critical section, jadi isinya sengaja dibuat sesederhana
// mungkin: hanya perbandingan dan memcpy. Tidak ada alokasi heap, tidak ada
// Serial, tidak ada apa pun yang bisa memblokir. Firmware lama melakukan
// push_back pada std::vector beserta penyalinan String di dalam spinlock —
// alokasi heap dengan interrupt mati, sumber watchdog reset yang sulit dilacak.
//
// Duplikat dalam satu siklus diabaikan: beacon menyiar ~1×/detik dan satu siklus
// bisa berisi beberapa irisan scan, jadi MAC yang sama pasti terdengar berkali-
// kali. Yang pertama yang dipakai.
static void recordReading(const char* mac, uint16_t raw, time_t seenAt) {
    portENTER_CRITICAL(&readingMux);

    bool duplicate = false;
    for (uint8_t i = 0; i < readingCount; i++) {
        if (memcmp(readings[i].mac, mac, 12) == 0) { duplicate = true; break; }
    }

    if (!duplicate && readingCount < MAX_SENSORS) {
        memcpy(readings[readingCount].mac, mac, 13);
        readings[readingCount].raw    = raw;
        readings[readingCount].seenAt = seenAt;
        readingCount++;
    }

    for (uint8_t i = 0; i < rosterCount; i++) {
        if (memcmp(roster[i], mac, 12) == 0) { rosterSeen[i] = true; break; }
    }

    portEXIT_CRITICAL(&readingMux);
}

// Callback advertisement NimBLE. Berjalan di task NimBLE, bukan task utama.
//
// PENYARINGAN MEMAKAI COMPANY ID, BUKAN NAMA PERANGKAT. Nama BLE ("YB_...")
// bukan bukti yang cukup — nama bisa diubah lewat aplikasi vendor, dan perangkat
// lain boleh saja memakai awalan yang sama, sementara tata letak byte di
// gltv7b_decode khusus GLTV7B.
//
// serviceData sengaja tidak dipakai: tata letak byte-nya berbeda, jadi men-decode
// offset yang sama di sana menghasilkan angka yang salah tapi tampak masuk akal —
// jenis bug paling mahal karena tidak terlihat sebagai bug.
class AdvCallbacks : public NimBLEAdvertisedDeviceCallbacks {
    void onResult(NimBLEAdvertisedDevice* dev) override {
        if (!dev->haveManufacturerData()) return;

        const std::string md = dev->getManufacturerData();
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(md.data());
        if (!gltv7b_is_gltv7b(bytes, md.size())) return;

        Gltv7bReading reading;
        // +2 melewati company id — gltv7b_decode menerima VALUE-nya saja.
        if (!gltv7b_decode(bytes + 2, md.size() - 2, &reading)) return;

        // 0xFFFF = probe kering. Nilainya terbaca, tapi itu BUKAN level. Kalau
        // lolos, konversi kalibrasi menghasilkan k*65535+b liter palsu yang
        // membuat pembacaan berikutnya tampak seperti pencurian BBM besar.
        if (!reading.valid) return;

        // mac_address disimpan backend dalam SATU bentuk kanonik: tanpa pemisah,
        // HURUF BESAR (apps/api/src/fuel/mac-address.util.ts).
        const std::string raw = dev->getAddress().toString(); // "aa:bb:cc:dd:ee:ff"
        char mac[13];
        uint8_t n = 0;
        for (size_t i = 0; i < raw.size() && n < 12; i++) {
            if (raw[i] == ':') continue;
            mac[n++] = (char)toupper((unsigned char)raw[i]);
        }
        if (n != 12) return; // alamat berbentuk aneh — jangan dikirim
        mac[12] = '\0';

        recordReading(mac, reading.raw_level, time(nullptr));
    }
};

// Menjalankan satu siklus scan, mengembalikan durasinya dalam detik.
//
// SCAN DIIRIS, TIDAK SEKALI PANJANG. Dua alasan, keduanya penting:
//   1. mqtt.loop() harus tetap terpanggil. NimBLE scan bersifat blocking; kalau
//      discan 30 detik sekaligus, broker memutus koneksi karena keepalive
//      PubSubClient default 15 detik — dan kegagalan itu baru terlihat saat
//      publish, jauh setelah penyebabnya.
//   2. Kelengkapan roster bisa dicek tiap irisan, sehingga scan berhenti begitu
//      semua sensor ketemu. Inilah penghematan daya yang membenarkan adanya
//      roster sama sekali.
//
// Scan bersifat PASIF: GLTV7B menyiar tanpa diminta, jadi active scan hanya
// mengirim SCAN_REQ dan membuang daya TX percuma.
//
// CARA UJI: nyalakan satu beacon dan isi roster dengan MAC-nya saja. Serial
// harus menunjukkan "roster lengkap" dan berhenti jauh sebelum SCAN_MAX_S.
// Kosongkan roster, dan scan harus berjalan penuh sampai SCAN_MAX_S.
static uint32_t runScanCycle() {
    NimBLEDevice::init("");
    bleInited = true;

    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(new AdvCallbacks(), /*wantDuplicates=*/false);
    scan->setActiveScan(false);
    scan->setInterval(100);
    scan->setWindow(99);

    const uint32_t start = millis();
    while ((millis() - start) / 1000 < (uint32_t)SCAN_MAX_S) {
        scan->start(SCAN_SLICE_S, nullptr, false); // blocking selama satu irisan
        scan->clearResults();

        drainReadings();
        mqtt.loop();

        if (rosterComplete()) {
            LOGF("[ble] roster lengkap (%u sensor) setelah %lu dtk\n",
                 rosterCount, (unsigned long)((millis() - start) / 1000));
            break;
        }
    }

    const uint32_t elapsed = (millis() - start) / 1000;
    drainReadings();
    LOGF("[ble] scan selesai %lu dtk, %u pembacaan\n",
         (unsigned long)elapsed, readingCount);
    return elapsed;
}

// ============================================================================
// TIDUR
// ============================================================================

// Mematikan semua radio dan masuk deep sleep. TIDAK PERNAH KEMBALI.
//
// URUTANNYA PENTING:
//   1. mqtt.disconnect() — disconnect yang BERSIH, supaya broker membuang pesan
//      Last Will. Tanpa ini, tiap siklus tidur akan terlihat seperti kematian
//      mendadak dan memicu alert palsu.
//   2. WiFi dimatikan penuh (disconnect(true) juga mematikan radionya).
//   3. NimBLE di-deinit.
//   4. rtc_gpio_isolate(GPIO12) — memutus pull-up/pull-down yang tersisa di pin
//      itu agar tidak ada arus bocor selama tidur.
//      JANGAN PERNAH memasang pull-up eksternal di GPIO12: pada modul WROOM,
//      GPIO12 tinggi saat boot menyetel tegangan flash ke 1,8 V dan modul gagal
//      boot sama sekali.
//
// CARA UJI: multimeter seri di kabel baterai. Setelah baris ini, arus harus
// datar di bawah 100 µA pada papan yang sudah dimodifikasi (lihat §10.2 spec).
// Kalau tetap ~10 mA, penyebabnya bukan firmware melainkan regulator bawaan
// papan dan LED power — 3,3 V harus masuk lewat pin 3V3, bukan VIN.
static void goToSleep(uint32_t seconds) {
    if (seconds < 1) seconds = 1;
    LOGF("[sleep] tidur %lu dtk (bangun total %lu dtk)\n",
         (unsigned long)seconds, (unsigned long)(millis() / 1000));

    if (mqtt.connected()) mqtt.disconnect();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    if (bleInited) NimBLEDevice::deinit(true);

    rtc_gpio_isolate(GPIO_NUM_12);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    Serial.flush();
    esp_deep_sleep_start();
}

// ============================================================================
// ALUR UTAMA
// ============================================================================
//
// SEMUA PEKERJAAN ADA DI SINI. loop() tidak pernah dipakai karena setup() selalu
// berakhir di goToSleep(), yang tidak pernah kembali. Baca fungsi ini dari atas
// ke bawah untuk memahami satu siklus penuh.
void setup() {
    Serial.begin(115200);
    delay(50); // beri UART waktu agar baris pertama tidak terpotong
    rtcBootCount++;

    LOGF("\n=== IRN BLE station %s | boot #%lu | sebab: %s ===\n",
         STATION_ID, (unsigned long)rtcBootCount, resetReasonName());

    // 1. Baca baterai SEBELUM radio menyala — setelah TX aktif, tegangan sel
    //    tertekan sesaat dan bacaannya menyesatkan.
    vbatMv = readVbatMv();
    updatePowerMode(vbatMv);
    if (vbatMv > 0) LOGF("[power] %u mV, mode %s\n", vbatMv, powerModeName());

    // 2. Jaringan. Gagal di titik mana pun = tidur dan coba lagi nanti; JANGAN
    //    berputar menunggu, itu yang menghabiskan baterai firmware lama.
    if (!connectWifi())               goToSleep(RETRY_SLEEP_S);
    if (!syncNtp())                   goToSleep(RETRY_SLEEP_S);
    if (!connectMqtt())               goToSleep(RETRY_SLEEP_S);

    // 3. Roster. Pesan retained dari broker menang; kalau tidak ada, pakai cache
    //    NVS; kalau itu pun kosong, jalan tanpa roster — station HARUS tetap
    //    berfungsi sebelum sisi backend diubah.
    if (!rosterFromBroker) loadRosterFromNvs();
    memset(rosterSeen, 0, sizeof(rosterSeen));
    if (rosterCount == 0) {
        LOGF("[roster] tidak ada — scan window penuh, lapor apa adanya\n");
    }

    publishSchedule();

    // 4. Putuskan siklus ini: scan atau sekadar keepalive.
    struct tm local;
    nowLocal(&local);
    const bool ops      = isOperational(local);
    const bool doScan   = ops && rtcPowerMode != 2; // mode critical melewati scan
    LOGF("[jadwal] %04d-%02d-%02d %02d:%02d:%02d wday=%d -> %s\n",
         local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
         local.tm_hour, local.tm_min, local.tm_sec, local.tm_wday,
         doScan ? "SCAN" : (ops ? "KEEPALIVE (baterai kritis)" : "KEEPALIVE (luar jam kerja)"));

    uint32_t scanDurationS = 0;
    if (doScan) scanDurationS = runScanCycle();

    // 5. Hitung tidur berikutnya, lalu umumkan lewat next_wake_at.
    //    Di luar jam kerja tidurnya dipotong IDLE_SLEEP_MAX_S — bukan karena
    //    butuh bangun, tapi agar jam bisa diresync sebelum drift menumpuk.
    uint32_t sleepS;
    if (doScan) {
        sleepS = effectiveScanIntervalS();
    } else {
        const uint32_t untilOps = ops ? (uint32_t)IDLE_SLEEP_MAX_S : secondsUntilOps(local);
        sleepS = untilOps < (uint32_t)IDLE_SLEEP_MAX_S ? untilOps : (uint32_t)IDLE_SLEEP_MAX_S;
    }

    publishHeartbeat(doScan ? "awake" : "sleeping", sleepS, scanDurationS);
    mqtt.loop(); // pastikan paket terakhir benar-benar keluar sebelum radio mati

    goToSleep(sleepS);
}

// Tidak pernah dijalankan — setup() selalu berakhir di deep sleep. Kalau baris
// ini sampai tereksekusi, ada jalur keluar dari setup() yang terlewat; tidur
// singkat lebih baik daripada berputar tanpa henti menghabiskan baterai.
void loop() {
    goToSleep(RETRY_SLEEP_S);
}
