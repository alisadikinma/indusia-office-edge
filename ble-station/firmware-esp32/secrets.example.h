// Template kredensial untuk firmware-esp32.ino (varian Arduino IDE).
//
// CARA PAKAI: salin file ini menjadi `secrets.h` di folder yang sama, lalu isi
// nilai aslinya. `secrets.h` sudah di-gitignore — repo ini PUBLIC, jadi file
// itu tidak boleh pernah ikut ter-commit.
//
//     cp secrets.example.h secrets.h
//
// Nilai asli disimpan di brankas kredensial IRN, bukan di repo, bukan di chat.
#pragma once

// --- WiFi yard ---
#define SECRET_WIFI_SSID      "GANTI_SSID"
#define SECRET_WIFI_PASSWORD  "GANTI_PASSWORD"

// --- Broker MQTT lokal (PC kantor, lihat ../../mosquitto/) ---
#define SECRET_MQTT_HOST      "192.168.x.x"
#define SECRET_MQTT_PORT      1883
#define SECRET_MQTT_USER      "station"
#define SECRET_MQTT_PASSWORD  "GANTI_PASSWORD_MQTT"

// --- Kunci tanda tangan pembacaan (IND-62) ---
// HARUS identik dengan STATION_HMAC_KEY di environment backend; kalau meleset
// satu karakter pun, setiap pembacaan ditolak "invalid signature".
//
// Kunci inilah satu-satunya pembeda pembacaan BBM asli dari yang dipalsukan.
// Kredensial broker saja tidak cukup: yang bocor kredensial broker hanya bisa
// mengirim pesan, yang bocor kunci ini bisa mengarang level BBM truk mana pun
// dan backend akan mempercayainya.
#define SECRET_STATION_HMAC_KEY "GANTI_DENGAN_KUNCI_HMAC_64_HEX"
