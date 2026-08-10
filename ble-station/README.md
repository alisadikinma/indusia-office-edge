# BLE Yard Station (ESP32) — IND-44 Wave 4b

Passive GLTV7B fuel-beacon relay (FSD §9.5): parked trucks keep reporting fuel
even when the driver's phone is off. Decode logic is a byte-identical port of
`spikes/gltv7b/gltv7b_decode.py` (spike VERDICT: PASS on real hardware) — that
spike lives in the `indusia-ai-logistics` repo, the backend that consumes these
readings (`apps/api/src/fuel/fuel-mqtt.service.ts`).

## Layout

- `lib/gltv7b/` — pure decoder (manufacturer data `0x0f16`, bytes[6:8] LE, `0xFFFF` = dry sentinel)
- `src/main.cpp` — NimBLE passive scan → throttle `YARD_READ_INTERVAL_S` → MQTT
  `irn/fuel/{sensor_id}` (same ingest path as the phone) + heartbeat
  `irn/station/{id}/status` every `HEARTBEAT_INTERVAL_S`
- `test/test_decode/` — Unity unit tests, host-only

## Commands

```bash
pio test -e native      # decoder unit tests (no hardware)
pio run  -e esp32dev    # build flashable image (hardware-gated)
```

macOS note: if host clang is blocked (`You have not agreed to the Xcode license`),
run the native tests containerized:

```bash
docker run --rm -v "$PWD":/fw -w /fw python:3.11-slim bash -c \
  "apt-get update -qq && apt-get install -y -qq build-essential libmbedtls-dev && pip install -q platformio && pio test -e native"
```

(`[env:native]` links `station_auth.cpp`, which calls `mbedtls_md_hmac` — the
`libmbedtls-dev` package above is required for that link to succeed. On this
dev machine the same headers/libs come from Homebrew (`brew install mbedtls`),
already reflected in `platformio.ini`'s `[env:native]` build_flags.)

## Site config (never commit credentials)

Pass per-deployment values as build flags:

```bash
pio run -e esp32dev -a "-DWIFI_SSID=\"yard-wifi\" -DWIFI_PASS=\"…\" \
  -DMQTT_HOST=\"192.168.1.10\" -DMQTT_USER=\"station\" -DMQTT_PASSWORD_F=\"…\" \
  -DSTATION_ID=\"yard-1\" -DSTATION_HMAC_KEY=\"…\""
```

### Payload signing (IND-62)

Every fuel reading now carries `station_id` and `sig` fields, HMAC-signed
using `STATION_HMAC_KEY` (see `lib/station_auth/`). The backend
(`FuelMqttService`) warn-logs and drops any reading missing those fields or
whose signature is wrong or stale — so `STATION_HMAC_KEY` here must match the
backend's `.env` `STATION_HMAC_KEY` exactly, or that station's readings will
never be accepted.

### Edge topology (IND-44 edge buffering)

Devices publish to the **office-PC mosquitto** (LAN, 192.168.1.10:1883), NOT
directly to the VPS. The office broker bridges to the VPS over TLS 8883 with
QoS1 store-and-forward (broker config: `../mosquitto/`, in this same repo).
This means:

- `MQTT_HOST` is always the office LAN IP, never the VPS public IP
- `MQTT_USER`/`MQTT_PASSWORD_F` are the office-broker credentials (`station` user)
- The device-side WiFi is the office LAN (locoM2 dedicated wireless bridge),
  not a cellular/VPN link — so LAN-class reliability applies

### QoS note

PubSubClient only supports QoS0 publish. That is intentional: the device→office
hop is LAN-only (locoM2 dedicated link), and the bridge upgrades to QoS1 for the
lossy office→VPS internet hop. No device-side change is needed.

`ponytail`: device-side buffer still deferred (design open item #2 — add SD/RAM
ring buffer on ESP32 if locoM2 drop rate justifies it).

## Provisioning (flagged, onboarding task)

The station publishes `sensor_id` = the sensor's BLE MAC (uppercase, no
colons). Each truck's `fuel_sensor.sensor_id` must be set to that MAC at
onboarding or the reading is ignored by ingest. Physical flash + range test =
hardware-gated → `docs/plans/ind44-hardware-checklist.md` in the
`indusia-ai-logistics` repo.
