# BLE Yard Station (ESP32) — IND-44 Wave 4b

Passive GLTV7B fuel-beacon relay (FSD §9.5): parked trucks keep reporting fuel
even when the driver's phone is off. Decode logic is a byte-identical port of
`spikes/gltv7b/gltv7b_decode.py` (spike VERDICT: PASS on real hardware) — that
spike lives in the `indusia-ai-logistics` repo, along with the backend that
consumes these readings (`apps/api/src/fuel/fuel-mqtt.service.ts`).

**Design doc:** `docs/plans/2026-08-11-ble-station-periodic-scan.md` (this repo)
— decisions, MQTT contract, power budget, schematic, and open items.

## Power model — read this first

The station runs on a 3 W solar panel and a single 18650. It does **not** stay
awake. Every cycle is: wake → WiFi → NTP → MQTT → scan → publish → deep sleep.
Awake time is ~20 s out of every `SCAN_INTERVAL_S` (default 900 s).

The earlier firmware scanned continuously (~150 mA) and drained a cell in ~20
hours. Deep sleep on ESP32 is a **full reboot** — `setup()` runs again and RAM is
gone — so all the work lives in `setup()` and `loop()` is never used. Only
`RTC_DATA_ATTR` variables and NVS survive a cycle.

Outside operating hours the station still wakes hourly, but only to resync NTP
and send a heartbeat. That chunking is not optional: the ESP32's deep-sleep RTC
runs off a 150 kHz RC oscillator that drifts 1–5%, so a single 30-hour sleep
(Saturday midnight → Monday 06:00) can overshoot by more than an hour.

## Layout

- `firmware-esp32/firmware-esp32.ino` — **the** firmware. Config defaults live at
  the top of the sketch (version-controlled); credentials live in `secrets.h`.
- `firmware-esp32/gltv7b_decode.*`, `firmware-esp32/station_auth.*` — **symlinks**
  into `lib/`. The Arduino IDE compiles every `.cpp` in the sketch folder, so the
  code flashed to the field is the exact code `pio test -e native` verifies.
  Copying instead of symlinking would ship untested crypto.
- `lib/gltv7b/` — pure decoder (manufacturer data `0x0f16`, bytes[6:8] LE,
  `0xFFFF` = dry sentinel)
- `lib/station_auth/` — HMAC-SHA256 payload signer (IND-62)
- `test/` — Unity unit tests, host-only

There is no `src/main.cpp` any more. Two entry points had already drifted apart
(one carried a sleep schedule, the other none, and their heartbeat payloads
differed for the same topic).

## Commands

```bash
pio test -e native      # decoder + signer unit tests (no hardware)
pio run  -e esp32dev    # compile check of the same sketch (hardware-gated flash)
```

Field flashing is done from the **Arduino IDE**: open `firmware-esp32/`, install
`NimBLE-Arduino` (h2zero) and `PubSubClient` (knolleary) from Library Manager,
select an ESP32 Dev Module board, flash.

macOS note: if host clang is blocked (`You have not agreed to the Xcode license`),
run the native tests containerized:

```bash
docker run --rm -v "$PWD":/fw -w /fw python:3.11-slim bash -c \
  "apt-get update -qq && apt-get install -y -qq build-essential libmbedtls-dev && pip install -q platformio && pio test -e native"
```

(`[env:native]` links `station_auth.cpp`, which calls `mbedtls_md_hmac` — the
`libmbedtls-dev` package above is required for that link to succeed. On this dev
machine the same headers/libs come from Homebrew (`brew install mbedtls`),
already reflected in `platformio.ini`'s `[env:native]` build_flags.)

## Site config (never commit credentials)

Copy `firmware-esp32/secrets.example.h` to `firmware-esp32/secrets.h` and fill
it in. That file is gitignored — this repo is public.

Everything that is *not* a credential (station id, operating hours, intervals,
ADC pin, battery thresholds) lives at the top of the sketch so changes are
reviewable in git. PlatformIO can override any of them per deployment:

```bash
pio run -e esp32dev -a "-DSCAN_INTERVAL_S=300 -DSTATION_ID=\"yard-2\""
```

The Arduino IDE has no build flags, so there the sketch defaults apply — edit the
sketch, don't invent a second config file.

### Operating hours

Default `06:00–23:59, Mon–Sat` (`OPS_START_HOUR`, `OPS_END_HOUR`,
`OPS_DAYS_MASK`). `OPS_DAYS_MASK` uses `tm_wday` bits: bit 0 = Sunday … bit 6 =
Saturday, so `0x7E` is Mon–Sat and `0x7F` is every day.

### Payload signing (IND-62)

Every fuel reading carries `station_id` and `sig`, HMAC-signed with
`SECRET_STATION_HMAC_KEY`. The backend (`FuelMqttService`) warn-logs and drops
any reading missing those fields or whose signature is wrong or stale — so that
key must match the backend's `.env` `STATION_HMAC_KEY` exactly, or none of this
station's readings are ever accepted. Verify by comparing hashes, never by
pasting the key into chat or a ticket:

```bash
docker exec irn-prod-api-1 printenv STATION_HMAC_KEY | tr -d '\n' | md5sum
```

## MQTT contract

| Topic | Direction | Retained | Why |
|---|---|---|---|
| `irn/fuel/<mac>` | station → backend | no | Unchanged. Payload shape and the HMAC-signed string must not be touched. |
| `irn/station/<id>/status` | station → backend | **no** | Liveness must never be retained — a restarted backend would receive a stale heartbeat and believe a dead station is alive. |
| `irn/station/<id>/schedule` | station → backend | **yes** | Static config. A restarted backend learns the schedule without waiting for the station to wake. |
| `irn/station/<id>/roster` | backend → station | **yes** | Published from `fuel_sensor`; must be available whenever the station wakes. |

Heartbeat carries `next_wake_at` — a promise that the station will be heard from
again before that instant. It is a **superset** of the old payload, so a backend
that only checks arrival time keeps working unchanged.

The station also registers an MQTT **Last Will** (`{"state":"lost"}`, not
retained). Planned sleep always ends with a clean `disconnect()`, so the broker
discards the will; it is published only when the ESP32 dies unexpectedly. Sudden
death is therefore detected *faster* than before, not slower.

Roster payload:

```json
{"rev": 7, "sensors": ["AABBCCDDEEFF", "112233445566"]}
```

If the broker has no retained roster, the station falls back to its NVS cache; if
that is empty too, it scans the full window and reports whatever it hears. The
firmware must never depend on backend changes having shipped first.

## Backend changes this expects (repo `indusia-ai-logistics`)

None of these block flashing — the firmware degrades gracefully without them.

1. `station-heartbeat.service.ts` — when `next_wake_at` is present, alert on
   `now > next_wake_at + grace` instead of `STATION_SILENCE_S`. Without this,
   every sleep cycle looks like an outage.
2. Publish the retained roster to `irn/station/<id>/roster` from `fuel_sensor`.
3. Consume `state:"lost"` (Last Will) → immediate critical alert.
4. Consume `missing[]` → per-sensor "not detected" signal.

## Edge topology (IND-44 edge buffering)

Devices publish to the **office-PC mosquitto** (LAN, 192.168.1.10:1883), NOT
directly to the VPS. The office broker bridges to the VPS over TLS 8883 with
QoS1 store-and-forward (broker config: `../mosquitto/`, in this same repo).

- `SECRET_MQTT_HOST` is always the office LAN IP, never the VPS public IP
- `SECRET_MQTT_USER`/`SECRET_MQTT_PASSWORD` are office-broker credentials (`station` user)
- The device-side WiFi is the office LAN (locoM2 dedicated wireless bridge), so
  LAN-class reliability applies

PubSubClient only supports QoS0 publish. That is intentional: the device→office
hop is LAN-only, and the bridge upgrades to QoS1 for the lossy office→VPS hop.

`ponytail`: device-side buffering across deep sleep is still deferred — it hinges
on the backend's `recorded_at` staleness tolerance (open item O1 in the design
doc). If that window is short, buffering is pointless.

## Hardware notes

Board: ESP32 DevKitC V4 with a **WROOM-32U** module (external 2.4G antenna).

- The `-U` variant **must** have its antenna attached before power-up — running
  it bare damages the RF output stage.
- Feed 3.3 V into the **`3V3` pin, never `VIN`**. Via VIN the current passes
  through the board's own regulator, which draws 5–10 mA continuously — enough to
  flip the solar budget from surplus to deficit. Consequence: do not plug USB in
  while the battery is connected.
- Removing the power LED saves another 2–3 mA.
- Battery sense is a 470k/470k divider into `VBAT_ADC_PIN` (default GPIO35, must
  be an ADC1 pin — ADC2 is unusable while WiFi is on). Set it to `-1` if the
  board has no divider; the sketch then skips the whole low-battery mechanism.
- Never fit an external pull-up on GPIO12: on WROOM modules a high GPIO12 at boot
  selects 1.8 V flash and the module fails to boot.

Measure deep-sleep current once with a multimeter in series on the battery lead —
the whole power budget is an estimate until that number exists.

## Provisioning (flagged, onboarding task)

The station publishes `sensor_id` = the sensor's BLE MAC (uppercase, no colons).
Each truck's `fuel_sensor.sensor_id` must be set to that MAC at onboarding or the
reading is ignored by ingest. Physical flash + range test is hardware-gated →
`docs/plans/ind44-hardware-checklist.md` in the `indusia-ai-logistics` repo.
