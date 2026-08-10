#include "gltv7b_decode.h"

bool gltv7b_decode(const uint8_t* data, size_t len, Gltv7bReading* out) {
    if (data == nullptr || out == nullptr || len < GLTV7B_LEVEL_OFFSET + 2u) {
        return false;
    }
    // Little-endian, identical to the Python reference:
    // int.from_bytes(mfr[6:8], "little")
    const uint16_t raw = static_cast<uint16_t>(data[GLTV7B_LEVEL_OFFSET]) |
                         (static_cast<uint16_t>(data[GLTV7B_LEVEL_OFFSET + 1u]) << 8);
    out->raw_level = raw;
    out->valid = raw != GLTV7B_INVALID;
    return true;
}

bool gltv7b_is_gltv7b(const uint8_t* mfr_data, size_t len) {
    if (mfr_data == nullptr || len < 2u) {
        return false;
    }
    const uint16_t cid = static_cast<uint16_t>(mfr_data[0]) |
                         (static_cast<uint16_t>(mfr_data[1]) << 8);
    return cid == GLTV7B_COMPANY_ID;
}
