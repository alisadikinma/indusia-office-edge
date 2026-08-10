// GLTV7B BLE advertisement decoder — C++ port of spikes/gltv7b/gltv7b_decode.py
// (parse_adv/adv_to_reading), proven on real hardware 2026-06-29 (spike VERDICT PASS).
// Pure functions, no Arduino deps — unit-tested in the `native` env.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Manufacturer-data company id carried by the GLTV7B beacon.
#define GLTV7B_COMPANY_ID 0x0F16u
// bytes [6:8] of the manufacturer-data VALUE (after the 2-byte company id)
// carry the 16-bit raw level, little-endian.
#define GLTV7B_LEVEL_OFFSET 6u
// 0xFFFF = dry / no medium / fault — a sentinel, never a real level.
#define GLTV7B_INVALID 0xFFFFu

typedef struct {
    uint16_t raw_level;
    bool valid; // false when raw_level is the 0xFFFF dry sentinel
} Gltv7bReading;

// Decode the manufacturer-data VALUE bytes (company id already stripped).
// Returns false when the payload is too short to carry a level.
bool gltv7b_decode(const uint8_t* data, size_t len, Gltv7bReading* out);

// True when raw manufacturer data (company id prefix INCLUDED, little-endian)
// belongs to a GLTV7B beacon.
bool gltv7b_is_gltv7b(const uint8_t* mfr_data, size_t len);
