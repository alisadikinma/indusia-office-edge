// HMAC-SHA256 signer for yard-station MQTT payloads (IND-62).
// Pure logic, no Arduino/BLE deps — unit-tested in the `native` env, mirroring
// lib/gltv7b's pattern (see gltv7b_decode.h). MUST stay byte-for-byte
// consistent with the backend's `computeStationSig`
// (apps/api/src/fuel/station-auth.util.ts) — same key, same message format,
// same truncation — so a signature produced here verifies there and vice
// versa. Wiring this into the actual MQTT publish call (src/main.cpp) is a
// separate phase; this library only provides the pure signing function.
#pragma once

#include <stddef.h>
#include <stdint.h>

// HMAC-SHA256(key, message) via mbedtls, lowercase hex of the FIRST 8 BYTES
// of the 32-byte digest, written into out_hex (caller-provided buffer,
// >= 17 bytes: 16 hex chars + null terminator). Exposed separately from
// station_auth_sign so both the RFC 4231 test vector (proves the raw HMAC
// call is correct) and station_auth_sign (proves the message format is
// correct) can be tested independently.
void station_auth_hmac_hex(const char* key, const char* message, char* out_hex);

// Builds the
// "{strlen(sensor_id)}:{sensor_id}|{raw_level}|{strlen(recorded_at)}:{recorded_at}|{strlen(station_id)}:{station_id}"
// message (same field order and length-prefix scheme as the backend's
// computeStationSig, apps/api/src/fuel/station-auth.util.ts — every STRING
// field is prefixed with its own length + ':' so a literal '|' inside a
// field can't shift field boundaries and collide two different splits onto
// the same signed string; raw_level is left bare since it's numeric-only)
// and signs it via station_auth_hmac_hex. out_hex must be a caller-provided
// buffer of >= 17 bytes.
void station_auth_sign(const char* key, const char* sensor_id, uint16_t raw_level,
                        const char* recorded_at, const char* station_id, char* out_hex);
