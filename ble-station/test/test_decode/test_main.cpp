// GLTV7B advertisement decoder — unit tests (pio test -e native).
// Fixtures mirror spikes/gltv7b/test_gltv7b_decode.py exactly: the decode MUST
// stay byte-identical with the Python reference proven on real hardware.
#include <unity.h>

#include "gltv7b_decode.h"

void setUp(void) {}
void tearDown(void) {}

// Real-capture-shaped beacon: bytes[6:8] = 66 72 little-endian -> 0x7266.
static void test_decodes_raw_level_le(void) {
    const uint8_t adv[] = {0x01, 0x22, 0x33, 0x23, 0x05, 0x01, 0x66, 0x72, 0x0c, 0x0d, 0x00, 0x01};
    Gltv7bReading r;
    TEST_ASSERT_TRUE(gltv7b_decode(adv, sizeof(adv), &r));
    TEST_ASSERT_EQUAL_UINT16(0x7266, r.raw_level);
    TEST_ASSERT_TRUE(r.valid);
}

// 0xFFFF = dry/no-medium sentinel — NOT a level (must never feed the anomaly delta).
static void test_ffff_is_dry_sentinel(void) {
    const uint8_t adv[] = {0x01, 0x22, 0x33, 0x23, 0x05, 0x01, 0xFF, 0xFF, 0x0c, 0x0d, 0x00, 0x01};
    Gltv7bReading r;
    TEST_ASSERT_TRUE(gltv7b_decode(adv, sizeof(adv), &r));
    TEST_ASSERT_EQUAL_UINT16(0xFFFF, r.raw_level);
    TEST_ASSERT_FALSE(r.valid);
}

// Payload shorter than offset+width cannot carry a level.
static void test_too_short_rejected(void) {
    const uint8_t adv[] = {0x01, 0x22, 0x33, 0x23, 0x05, 0x01, 0x66};
    Gltv7bReading r;
    TEST_ASSERT_FALSE(gltv7b_decode(adv, sizeof(adv), &r));
}

// Company id filter helper: manufacturer data leads with 0x0f16 little-endian.
static void test_company_id_filter(void) {
    const uint8_t md_ok[] = {0x16, 0x0f, 0x01, 0x02};
    const uint8_t md_no[] = {0x4c, 0x00, 0x01, 0x02}; // Apple beacon
    TEST_ASSERT_TRUE(gltv7b_is_gltv7b(md_ok, sizeof(md_ok)));
    TEST_ASSERT_FALSE(gltv7b_is_gltv7b(md_no, sizeof(md_no)));
    TEST_ASSERT_FALSE(gltv7b_is_gltv7b(md_ok, 1));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_decodes_raw_level_le);
    RUN_TEST(test_ffff_is_dry_sentinel);
    RUN_TEST(test_too_short_rejected);
    RUN_TEST(test_company_id_filter);
    return UNITY_END();
}
