#include "station_auth.h"

#include <mbedtls/md.h>
#include <stdio.h>
#include <string.h>

void station_auth_hmac_hex(const char* key, const char* message, char* out_hex) {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    unsigned char digest[32];
    mbedtls_md_hmac(info, reinterpret_cast<const unsigned char*>(key), strlen(key),
                     reinterpret_cast<const unsigned char*>(message), strlen(message), digest);
    // First 8 bytes only (IND-62 design: 2^64 search space is proportionate
    // to the LAN-spoofing threat model, keeps the MQTT payload small).
    for (int i = 0; i < 8; i++) {
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    }
}

void station_auth_sign(const char* key, const char* sensor_id, uint16_t raw_level,
                        const char* recorded_at, const char* station_id, char* out_hex) {
    // IND-62 length-prefix fix (must stay byte-identical to the backend's
    // computeStationSig, apps/api/src/fuel/station-auth.util.ts): every
    // STRING field is prefixed with "{strlen}:" before the `|`-joined value,
    // so a literal `|` inside a field can never shift the field boundaries
    // and make two different (recordedAt, stationId) splits sign identically.
    // raw_level stays bare — it is numeric-only and can't contain `|`.
    //
    // strlen() here matches JS's `.length` (UTF-16 code units) only because
    // every string field in this codebase is pure ASCII: sensor_id is a
    // 12-char hex BLE MAC, recorded_at is an ISO-8601 timestamp, station_id
    // is an ASCII identifier (e.g. "yard-1"). For ASCII, byte count and
    // UTF-16 code-unit count are the same number. If station_id ever became
    // non-ASCII (e.g. accented characters), strlen()'s byte count would
    // diverge from JS .length's UTF-16 count and signatures would stop
    // matching — this assumption would need revisiting then.
    //
    // sensor_id (12-char MAC) + raw_level (5 digits) + recorded_at (ISO-8601,
    // ~24 chars) + station_id + 3 separators + 3 length-prefixes (each up to
    // "NNN:" = 4 bytes for a 3-digit length) comfortably fits well under 192
    // bytes for these field sizes — same sizing convention as main.cpp's
    // publishReading() payload buffer.
    char message[192];
    snprintf(message, sizeof(message), "%zu:%s|%u|%zu:%s|%zu:%s",
              strlen(sensor_id), sensor_id,
              static_cast<unsigned int>(raw_level),
              strlen(recorded_at), recorded_at,
              strlen(station_id), station_id);
    station_auth_hmac_hex(key, message, out_hex);
}
