// HMAC-SHA256 signer for yard-station MQTT payloads — unit tests
// (pio test -e native). Cross-language parity: the RFC 4231 vector here MUST
// match apps/api/src/fuel/station-auth.util.spec.ts's assertion exactly —
// proves the firmware's mbedtls call and the backend's Node crypto call
// agree on byte order/truncation/case before they ever talk over MQTT.
#include <unity.h>

#include "station_auth.h"

#include <string.h>

void setUp(void) {}
void tearDown(void) {}

// RFC 4231 Test Case 2: Key="Jefe", Data="what do ya want for nothing?"
// Full HMAC-SHA256 = 5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843
// First 8 bytes hex = 5bdcc146bf60754e.
static void test_hmac_hex_matches_rfc4231_case2(void) {
    char out[17];
    station_auth_hmac_hex("Jefe", "what do ya want for nothing?", out);
    TEST_ASSERT_EQUAL_STRING("5bdcc146bf60754e", out);
}

// Regression guard (IND-62 threat model): station_auth_sign must fold ALL
// FOUR fields into the signed message. A copy-paste bug that silently drops
// station_id from the message would let any station forge any other
// station's identity. Same sensor/raw/timestamp/key, two different
// station_id values, MUST produce two different signatures.
static void test_sign_differs_by_station_id(void) {
    char sig_a[17];
    char sig_b[17];
    station_auth_sign("dev-key", "AABBCCDDEEFF", 12345, "2026-08-06T10:00:00Z", "yard-1", sig_a);
    station_auth_sign("dev-key", "AABBCCDDEEFF", 12345, "2026-08-06T10:00:00Z", "yard-2", sig_b);
    TEST_ASSERT_FALSE(strcmp(sig_a, sig_b) == 0);
}

// IND-62 collision regression (mirrors the backend's station-auth.util.spec.ts
// case): before the length-prefix fix, a `|` inside recorded_at/station_id
// let two different (recordedAt, stationId) splits sign identically —
// (sensor_id="X", raw_level=1, recorded_at="Y|Z", station_id="W") and
// (sensor_id="X", raw_level=1, recorded_at="Y", station_id="Z|W") both
// built the unprefixed message "X|1|Y|Z|W". With length prefixes the two
// inputs build different messages ("1:X|1|3:Y|Z|1:W" vs "1:X|1|1:Y|3:Z|W")
// and MUST sign differently — a passing test here proves the port carries
// the actual fix, not just a superficially similar message format.
static void test_sign_differs_when_pipe_shifts_field_boundary(void) {
    char sig_a[17];
    char sig_b[17];
    station_auth_sign("dev-key", "X", 1, "Y|Z", "W", sig_a);
    station_auth_sign("dev-key", "X", 1, "Y", "Z|W", sig_b);
    TEST_ASSERT_FALSE(strcmp(sig_a, sig_b) == 0);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_hmac_hex_matches_rfc4231_case2);
    RUN_TEST(test_sign_differs_by_station_id);
    RUN_TEST(test_sign_differs_when_pipe_shifts_field_boundary);
    return UNITY_END();
}
