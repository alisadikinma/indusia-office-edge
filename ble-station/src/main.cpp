// IRN Cargo BLE yard station (IND-44 Wave 4b, FSD §9.5).
//
// ESP32 passive listener: hears GLTV7B fuel-level advertisements from parked
// trucks (no connection, no request — the sensor broadcasts ~1/s) and relays
// them over the yard WiFi to the SAME backend ingest path the driver phone
// uses: MQTT `irn/fuel/{sensor_id}` with {sensor_id, raw_level, recorded_at}.
// A heartbeat on `irn/station/{STATION_ID}/status` lets the backend raise a
// "station mati" alert when the relay goes silent.
//
// Provisioning note (flagged): sensor_id published here is the sensor's BLE
// MAC (uppercase, no colons). At onboarding, fuel_sensor.sensor_id for each
// truck must be set to that MAC — see docs/plans/ind44-hardware-checklist.md.
//
// Flash/range testing is HARDWARE-GATED — nothing here claims a physical pass.
//
// Edge topology (IND-44 edge buffering, 2026-07-11):
// Devices publish to the OFFICE-PC mosquitto (LAN, 192.168.1.10:1883), NOT
// directly to the VPS. The office broker bridges to the VPS over TLS 8883
// with QoS1 store-and-forward (office broker config: indusia-office-edge repo).
// PubSubClient only supports QoS0 publish — that's fine: the device->office
// hop is LAN-only (locoM2 dedicated link), and the bridge upgrades to QoS1
// for the lossy office->VPS internet hop. No device-side change needed.
// ponytail: device-side buffer still deferred (design open item #2 — add
// SD/RAM ring buffer if locoM2 drop rate justifies it).

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <time.h>

#include <map>
#include <string>

#include "gltv7b_decode.h"
#include "station_auth.h"

// ── site config (override via build_flags, never commit real credentials) ──
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
#ifndef MQTT_HOST
#define MQTT_HOST "192.168.1.10"
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef MQTT_USER
#define MQTT_USER ""
#endif
#ifndef MQTT_PASSWORD_F
#define MQTT_PASSWORD_F ""
#endif
#ifndef STATION_ID
#define STATION_ID "yard-1"
#endif
#ifndef STATION_HMAC_KEY
#define STATION_HMAC_KEY ""
#endif
#ifndef YARD_READ_INTERVAL_S
#define YARD_READ_INTERVAL_S 60
#endif
#ifndef HEARTBEAT_INTERVAL_S
#define HEARTBEAT_INTERVAL_S 30
#endif

static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);

// Per-sensor publish throttle (YARD_READ_INTERVAL_S) — the beacon fires ~1/s,
// the backend only needs one reading per interval (dedup exists server-side too).
static std::map<std::string, uint32_t> lastPublishedAt;
static uint32_t readingsRelayed = 0;

static std::string macToSensorId(const NimBLEAddress& addr) {
    std::string raw = addr.toString(); // "aa:bb:cc:dd:ee:ff"
    std::string id;
    for (char c : raw) {
        if (c != ':') id += static_cast<char>(toupper(c));
    }
    return id;
}

static void isoTimestamp(char* buf, size_t len) {
    time_t now = time(nullptr);
    struct tm tm_utc;
    gmtime_r(&now, &tm_utc);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
}

static void publishReading(const std::string& sensorId, uint16_t rawLevel) {
    char ts[24];
    isoTimestamp(ts, sizeof(ts));
    char topic[64];
    snprintf(topic, sizeof(topic), "irn/fuel/%s", sensorId.c_str());
    char sigHex[17];
    station_auth_sign(STATION_HMAC_KEY, sensorId.c_str(), rawLevel, ts, STATION_ID, sigHex);
    char payload[224];
    snprintf(payload, sizeof(payload),
             "{\"sensor_id\":\"%s\",\"raw_level\":%u,\"recorded_at\":\"%s\",\"source\":\"yard_station\","
             "\"station_id\":\"%s\",\"sig\":\"%s\"}",
             sensorId.c_str(), rawLevel, ts, STATION_ID, sigHex);
    // QoS0 — bridge upgrades to QoS1 for the VPS hop (PubSubClient has no QoS1 publish)
    if (mqtt.publish(topic, payload)) {
        readingsRelayed++;
    }
}

class AdvCallbacks : public NimBLEAdvertisedDeviceCallbacks {
    void onResult(NimBLEAdvertisedDevice* dev) override {
        if (!dev->haveManufacturerData()) return;
        const std::string md = dev->getManufacturerData();
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(md.data());
        if (!gltv7b_is_gltv7b(bytes, md.size())) return;

        Gltv7bReading reading;
        if (!gltv7b_decode(bytes + 2, md.size() - 2, &reading)) return;
        if (!reading.valid) return; // 0xFFFF dry sentinel — never relay as a level

        const std::string sensorId = macToSensorId(dev->getAddress());
        const uint32_t nowS = millis() / 1000;
        auto it = lastPublishedAt.find(sensorId);
        if (it != lastPublishedAt.end() && nowS - it->second < YARD_READ_INTERVAL_S) {
            return; // throttled
        }
        lastPublishedAt[sensorId] = nowS;
        publishReading(sensorId, reading.raw_level);
    }
};

static void publishHeartbeat() {
    char ts[24];
    isoTimestamp(ts, sizeof(ts));
    char topic[64];
    snprintf(topic, sizeof(topic), "irn/station/%s/status", STATION_ID);
    char payload[160];
    snprintf(payload, sizeof(payload),
             "{\"station_id\":\"%s\",\"ts\":\"%s\",\"uptime_s\":%lu,\"readings_relayed\":%lu}",
             STATION_ID, ts, static_cast<unsigned long>(millis() / 1000),
             static_cast<unsigned long>(readingsRelayed));
    // QoS0 — bridge upgrades to QoS1 for the VPS hop (PubSubClient has no QoS1 publish)
    mqtt.publish(topic, payload);
}

static void ensureConnections() {
    if (WiFi.status() != WL_CONNECTED) {
        WiFi.begin(WIFI_SSID, WIFI_PASS);
        for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(500);
    }
    while (!mqtt.connected() && WiFi.status() == WL_CONNECTED) {
        mqtt.setServer(MQTT_HOST, MQTT_PORT);
        if (!mqtt.connect(STATION_ID, MQTT_USER, MQTT_PASSWORD_F)) delay(2000);
    }
}

void setup() {
    Serial.begin(115200);
    ensureConnections();
    configTime(0, 0, "pool.ntp.org"); // UTC — backend stores instants

    NimBLEDevice::init("");
    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(new AdvCallbacks(), /*wantDuplicates=*/true);
    scan->setActiveScan(false); // PASSIVE — the GLTV7B broadcasts unsolicited
    scan->setInterval(100);
    scan->setWindow(99);
    scan->start(0, nullptr, false); // continuous
}

void loop() {
    ensureConnections();
    mqtt.loop();

    static uint32_t lastHeartbeatS = 0;
    const uint32_t nowS = millis() / 1000;
    if (nowS - lastHeartbeatS >= HEARTBEAT_INTERVAL_S) {
        lastHeartbeatS = nowS;
        publishHeartbeat();
    }
    delay(100);
}
