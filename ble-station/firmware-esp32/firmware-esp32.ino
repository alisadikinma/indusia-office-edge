// Varian Arduino IDE dari ble-station (versi PlatformIO ada di ../src/main.cpp).
// Perilaku di kabel harus identik: topic, bentuk payload, dan string yang
// ditandatangani HMAC sama persis — backend memverifikasi keduanya dengan kode
// yang sama (apps/api/src/fuel/station-auth.util.ts).
//
// SEMUA RAHASIA ada di secrets.h, yang di-gitignore dan tidak ikut repo. Salin
// secrets.example.h jadi secrets.h lalu isi nilainya sebelum compile.
#include "secrets.h"

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h> // Pastikan library ArduinoJson sudah terinstall
#include <time.h>        // Library untuk NTP Time
#include <vector>        // Library untuk antrean (queue)
#include <map>           // Throttle per-sensor

#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

#include <mbedtls/md.h>  // Library bawaan ESP32 untuk HMAC-SHA256

// =======================
// WiFi & MQTT Credentials
// =======================
// Nilainya datang dari secrets.h — jangan pernah ditulis balik ke file ini.
const char* ssid = SECRET_WIFI_SSID;
const char* password = SECRET_WIFI_PASSWORD;

const char* mqtt_server = SECRET_MQTT_HOST;
const int mqtt_port = SECRET_MQTT_PORT;
const char* mqtt_user = SECRET_MQTT_USER;
const char* mqtt_pass = SECRET_MQTT_PASSWORD;

// =======================
// Security & HMAC Config
// =======================
// Harus sama persis dengan STATION_HMAC_KEY di environment backend, kalau tidak
// setiap pembacaan ditolak "invalid signature". Verifikasi dengan membandingkan
// hash-nya, jangan dengan menempelkan kuncinya ke chat/tiket:
//   docker exec irn-prod-api-1 printenv STATION_HMAC_KEY | tr -d '\n' | md5sum
const char* STATION_HMAC_KEY = SECRET_STATION_HMAC_KEY;

// Identitas station. Dipakai DUA tempat: di dalam payload fuel (ikut ditandatangani
// HMAC) dan sebagai segmen topic heartbeat. Sebelumnya topic hardcode
// "irn/station/1/status" sementara payload bilang "yard-1", jadi
// StationHeartbeatService melacak station "1" yang tidak pernah kirim BBM dan
// station "yard-1" yang tidak pernah kirim heartbeat.
const char* STATION_ID = "yard-1";

// =======================
// GLTV7B Advertisement Decode
// =======================
// Referensi yang sudah terbukti di hardware asli (spikes/gltv7b + repo
// indusia-office-edge `ble-station/lib/gltv7b`): manufacturer data diawali
// company ID little-endian 0x0F16, lalu bytes[6:8] dari SISA data (setelah 2
// byte company ID) adalah raw level 16-bit little-endian. 0xFFFF = probe kering,
// BUKAN level.
const uint16_t GLTV7B_COMPANY_ID = 0x0F16;
const size_t   GLTV7B_LEVEL_OFFSET = 6;
const uint16_t GLTV7B_INVALID = 0xFFFF;

// Jeda minimum antar publish untuk SATU sensor. Disamakan dengan
// YARD_READ_INTERVAL_S di app_config — tanpa ini setiap siklus scan (~4 dtk)
// mempublikasi ulang sensor yang sama dan backend membuangnya sebagai duplikat.
const unsigned long YARD_READ_INTERVAL_MS = 60000;

WiFiClient espClient;
PubSubClient client(espClient);

// =======================
// NTP & Sleep Configuration
// =======================
const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = 7 * 3600; // UTC+7 (WIB)
const int   daylightOffset_sec = 0;

// Setel Waktu Mulai Tidur
const int jamMulaiTidur = 22;  
const int menitMulaiTidur = 30; // Tidur jam 22:30

// Setel Waktu Bangun
const int jamTargetBangun = 6;  
const int menitTargetBangun = 0; // Bangun jam 06:00

#define uS_TO_S_FACTOR 1000000ULL

// =======================
// Heartbeat Configuration
// =======================
unsigned long lastHeartbeat = 0;
const unsigned long heartbeatInterval = 30000; // Interval heartbeat 30 detik

// =======================
// BLE Setup & MQTT Queue
// =======================
BLEScan *pBLEScan;
int scanTime = 3; // Durasi scan per siklus (detik)

struct SensorData {
    String topic;
    String payload;
};

std::vector<SensorData> mqttQueue;
portMUX_TYPE queueMutex = portMUX_INITIALIZER_UNLOCKED;

// =======================
// Crypto Functions (Station Auth)
// =======================
void station_auth_hmac_hex(const char* key, const char* message, char* out_hex) {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    unsigned char digest[32];
    mbedtls_md_hmac(info, reinterpret_cast<const unsigned char*>(key), strlen(key),
                    reinterpret_cast<const unsigned char*>(message), strlen(message), digest);
    // Ambil 8 byte pertama untuk dijadikan signature hex 16 karakter
    for (int i = 0; i < 8; i++) {
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    }
}

void station_auth_sign(const char* key, const char* sensor_id, uint16_t raw_level,
                      const char* recorded_at, const char* station_id, char* out_hex) {
    char message[192];
    // Format serialization length-prefix agar aman dari injeksi separator
    snprintf(message, sizeof(message), "%zu:%s|%u|%zu:%s|%zu:%s",
             strlen(sensor_id), sensor_id,
             static_cast<unsigned int>(raw_level),
             strlen(recorded_at), recorded_at,
             strlen(station_id), station_id);
    station_auth_hmac_hex(key, message, out_hex);
}

// =======================
// Helper: Convert Bytes to Hex String
// =======================
String bytesToHex(const String& data) {
    String hexStr = "";
    for (size_t i = 0; i < data.length(); i++) {
        char buf[3];
        sprintf(buf, "%02X", (uint8_t)data[i]);
        hexStr += buf;
    }
    return hexStr;
}

// Benar hanya jika manufacturer data memang milik GLTV7B. Nama BLE ("YB_...")
// bukan bukti yang cukup — nama bisa diubah lewat app vendor, dan device lain
// boleh saja memakai awalan yang sama, sementara layout byte di bawah ini
// khusus GLTV7B.
bool gltv7bIsGltv7b(const String& mfr) {
    if (mfr.length() < 2) return false;
    const uint16_t cid = (uint16_t)(uint8_t)mfr[0] | ((uint16_t)(uint8_t)mfr[1] << 8);
    return cid == GLTV7B_COMPANY_ID;
}

// Mengembalikan false kalau data terlalu pendek untuk memuat level. `outValid`
// false berarti sentinel 0xFFFF (probe kering) — nilainya terbaca, tapi itu
// BUKAN level dan tidak boleh dipublikasikan: backend akan membuangnya, dan
// kalau lolos konversi liter akan menghasilkan k*65535+b liter palsu yang
// membuat pembacaan berikutnya terlihat seperti pencurian BBM besar.
bool gltv7bDecode(const String& mfr, uint16_t* outRaw, bool* outValid) {
    // +2 = lewati company ID, offset+2 = butuh dua byte level itu sendiri.
    if (mfr.length() < 2 + GLTV7B_LEVEL_OFFSET + 2) return false;
    const uint8_t lo = (uint8_t)mfr[2 + GLTV7B_LEVEL_OFFSET];
    const uint8_t hi = (uint8_t)mfr[2 + GLTV7B_LEVEL_OFFSET + 1];
    const uint16_t raw = (uint16_t)lo | ((uint16_t)hi << 8);
    *outRaw = raw;
    *outValid = (raw != GLTV7B_INVALID);
    return true;
}

// Throttle per-sensor. Hanya disentuh dari callback BLE (satu task), jadi tidak
// perlu mutex — beda dengan mqttQueue yang dibaca loop().
std::map<String, unsigned long> lastPublishedAt;

// =======================
// BLE Callback for YB_ Sensors
// =======================
class GLTV7BCallbacks: public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        String macAddress = advertisedDevice.getAddress().toString().c_str();

        // FILTER: company ID manufacturer data, bukan nama device. serviceData
        // sengaja tidak dipakai lagi — layout byte-nya berbeda, jadi men-decode
        // offset yang sama di sana menghasilkan angka yang salah tapi masuk akal.
        if (!advertisedDevice.haveManufacturerData()) {
            return;
        }
        String mfr = advertisedDevice.getManufacturerData();
        if (!gltv7bIsGltv7b(mfr)) {
            return;
        }

        uint16_t raw_level = 0;
        bool levelValid = false;
        if (!gltv7bDecode(mfr, &raw_level, &levelValid)) {
            return; // advertisement terpotong — tidak memuat level
        }
        if (!levelValid) {
            return; // sentinel 0xFFFF (kering) — jangan pernah dikirim sebagai level
        }

        // mac_address disimpan backend dalam SATU bentuk kanonik: tanpa
        // pemisah, HURUF BESAR (apps/api/src/fuel/mac-address.util.ts).
        String cleanMac = macAddress;
        cleanMac.replace(":", "");
        cleanMac.toUpperCase();

        // Throttle: satu publish per sensor per YARD_READ_INTERVAL_MS.
        const unsigned long nowMs = millis();
        std::map<String, unsigned long>::iterator it = lastPublishedAt.find(cleanMac);
        if (it != lastPublishedAt.end() && (nowMs - it->second) < YARD_READ_INTERVAL_MS) {
            return;
        }
        lastPublishedAt[cleanMac] = nowMs;

        // Ambil waktu Unix dari NTP. time() selalu UTC (gmtOffset_sec hanya
        // memengaruhi localtime untuk jadwal tidur), jadi akhiran "Z" benar.
        time_t now;
        time(&now);
        struct tm timeinfo;
        gmtime_r(&now, &timeinfo);
        char timeStringBuff[30];
        strftime(timeStringBuff, sizeof(timeStringBuff), "%Y-%m-%dT%H:%M:%SZ", &timeinfo);

        // Parameter data yang akan ditandatangani
        String sensor_id = cleanMac;
        String recorded_at = String(timeStringBuff);
        String station_id = String(STATION_ID);

        // Buat Signature (sig) HMAC secara otomatis di ESP32
        char sig_hex[17];
        station_auth_sign(STATION_HMAC_KEY, sensor_id.c_str(), raw_level, recorded_at.c_str(), station_id.c_str(), sig_hex);

        StaticJsonDocument<512> doc;
        doc["sensor_id"] = sensor_id;
        // uint16_t, JANGAN String — backend menolak raw_level yang bertipe string
        // (fuel-mqtt.service.ts: `typeof body.raw_level !== 'number'`).
        doc["raw_level"] = raw_level;
        doc["recorded_at"] = recorded_at;
        doc["source"] = "yard_station";
        doc["station_id"] = station_id;
        doc["sig"] = String(sig_hex);

        String topic = "irn/fuel/" + cleanMac;

        char jsonBuffer[512];
        serializeJson(doc, jsonBuffer);

        // SIMPAN KE ANTREAN (THREAD-SAFE)
        portENTER_CRITICAL(&queueMutex);
        mqttQueue.push_back({topic, String(jsonBuffer)});
        portEXIT_CRITICAL(&queueMutex);
    }
};

// =======================
// MQTT Reconnect
// =======================
void reconnect() {
    while (!client.connected()) {
        if (WiFi.status() != WL_CONNECTED) {
            Serial.print("WiFi terputus. Mencoba menyambung ulang");
            WiFi.disconnect();
            WiFi.begin(ssid, password);
            while (WiFi.status() != WL_CONNECTED) {
                delay(500);
                Serial.print(".");
            }
            Serial.println("\nWiFi Connected!");
        }

        Serial.print("Connecting MQTT...");
        String clientId = "ESP32CAM-";
        clientId += String((uint32_t)ESP.getEfuseMac(), HEX);

        if (client.connect(clientId.c_str(), mqtt_user, mqtt_pass)) {
            Serial.println(" Connected!");
            String statusTopic = String("irn/station/") + STATION_ID + "/status";
            client.publish(statusTopic.c_str(), "{\"status\":\"ESP32 YB-Sensor Reader Online\"}");
            lastHeartbeat = millis();
        } else {
            Serial.print(" Failed, rc=");
            Serial.print(client.state());
            Serial.println(" try again in 2 seconds");
            delay(2000);
        }
    }
}

// =======================
// Setup
// =======================
void setup() {
    Serial.begin(115200);

    // 1. Connect WiFi
    WiFi.begin(ssid, password);
    Serial.print("Connecting WiFi");
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.println("\nWiFi Connected!");

    // 2. Setup & Sync Time (NTP)
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
    struct tm timeinfo;
    if(!getLocalTime(&timeinfo)){
        Serial.println("Gagal mendapatkan waktu dari NTP! Restarting...");
        delay(2000);
        ESP.restart();
    }
    Serial.println(&timeinfo, "Sistem Aktif. Waktu saat ini: %H:%M:%S");

    // 3. Setup MQTT
    client.setServer(mqtt_server, mqtt_port);
    client.setBufferSize(1024);

    // 4. Setup BLE Scan
    BLEDevice::init("");
    pBLEScan = BLEDevice::getScan();
    pBLEScan->setAdvertisedDeviceCallbacks(new GLTV7BCallbacks());
    pBLEScan->setActiveScan(true);
    pBLEScan->setInterval(100);
    pBLEScan->setWindow(99);
}

// =======================
// Loop
// =======================
void loop() {
    // --- 1. CEK WAKTU TIDUR ---
    struct tm timeinfo;
    if (getLocalTime(&timeinfo)) {
        int waktuSekarangMenit = (timeinfo.tm_hour * 60) + timeinfo.tm_min;
        int waktuMulaiTidurMenit = (jamMulaiTidur * 60) + menitMulaiTidur;
        int waktuBangunMenit = (jamTargetBangun * 60) + menitTargetBangun;

        bool isWaktuTidur = false;

        if (waktuMulaiTidurMenit > waktuBangunMenit) {
            if (waktuSekarangMenit >= waktuMulaiTidurMenit || waktuSekarangMenit < waktuBangunMenit) {
                isWaktuTidur = true;
            }
        }
        else {
            if (waktuSekarangMenit >= waktuMulaiTidurMenit && waktuSekarangMenit < waktuBangunMenit) {
                isWaktuTidur = true;
            }
        }

        if (isWaktuTidur) {
            Serial.println("\nMasuk jendela waktu tidur! Menghitung durasi...");
            
            int detikSekarang = (timeinfo.tm_hour * 3600) + (timeinfo.tm_min * 60) + timeinfo.tm_sec;
            int detikTarget = (jamTargetBangun * 3600) + (menitTargetBangun * 60);
            int durasiTidur = detikTarget - detikSekarang;
            
            if (durasiTidur <= 0) {
                durasiTidur += 86400;
            }
            
            Serial.println("ESP32 akan Deep Sleep selama " + String(durasiTidur) + " detik.");
            
            client.disconnect();
            WiFi.disconnect(true);
            WiFi.mode(WIFI_OFF);
            
            esp_sleep_enable_timer_wakeup(durasiTidur * uS_TO_S_FACTOR);
            Serial.flush();
            esp_deep_sleep_start();
        }
    }

    // --- 2. RUTINITAS MQTT & BLE ---
    if (!client.connected()) {
        reconnect();
    }
    client.loop();

    // --- 3. MQTT HEARTBEAT (Non-Blocking) ---
    unsigned long currentMillis = millis();
    if (currentMillis - lastHeartbeat >= heartbeatInterval) {
        lastHeartbeat = currentMillis;
        
        StaticJsonDocument<200> hbDoc;
        hbDoc["status"] = "online";
        hbDoc["uptime_s"] = currentMillis / 1000;
        
        char hbBuffer[200];
        serializeJson(hbDoc, hbBuffer);
        
        String statusTopic = String("irn/station/") + STATION_ID + "/status";
        client.publish(statusTopic.c_str(), hbBuffer);
        Serial.print("Heartbeat sent: ");
        Serial.println(hbBuffer);
    }

    // --- 4. PEMINDAIAN BLE ---
    BLEScanResults *foundDevices = pBLEScan->start(scanTime, false);
    pBLEScan->clearResults();

    // --- 5. PUBLISH DATA DARI ANTREAN BLE ---
    portENTER_CRITICAL(&queueMutex);
    std::vector<SensorData> tempQueue = mqttQueue; 
    mqttQueue.clear(); 
    portEXIT_CRITICAL(&queueMutex);

    for (size_t i = 0; i < tempQueue.size(); i++) {
        if (client.connected()) {
            client.publish(tempQueue[i].topic.c_str(), tempQueue[i].payload.c_str());
            Serial.print("Published Signed YB Sensor -> ");
            Serial.println(tempQueue[i].payload);
            delay(50);
        }
    }
    
    delay(1000);
}