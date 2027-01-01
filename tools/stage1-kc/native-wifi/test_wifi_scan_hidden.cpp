// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "WifiScan.h"

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

int main()
{
    uint8_t raw[SHENG_WIFI_SCAN_MULTIPLE_BYTES]{};
    sheng_wifi_scan_multiple parsed{};
    const uint8_t *ssid = nullptr;
    uint32_t len = 0;

    // Case 1: airportd Auto-Join packs 1 hidden SSID + 1 wildcard entry
    memset(raw, 0, sizeof(raw));
    put32(raw + SHENG_WIFI_SCAN_SSID_COUNT, 2u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + 4u, 9u);
    memcpy(raw + SHENG_WIFI_SCAN_SSIDS + 8u, "hidden-5g", 9u);
    // Entry 1: length=0 (wildcard)
    put32(raw + SHENG_WIFI_SCAN_SSIDS + SHENG_WIFI_SCAN_SSID_ENTRY + 4u, 0u);
    put32(raw + SHENG_WIFI_SCAN_TYPE, 1u);
    assert(sheng_wifi_scan_multiple_parse(raw, sizeof(raw), &parsed) == 0);
    assert(parsed.named == 1u && parsed.wildcard == 1u);
    sheng_wifi_scan_multiple_target(&parsed, &ssid, &len);
    assert(ssid != nullptr && len == 9u && memcmp(ssid, "hidden-5g", 9u) == 0);

    // Case 2: 2 hidden SSIDs + wildcard -> rotation probes both
    memset(raw, 0, sizeof(raw));
    put32(raw + SHENG_WIFI_SCAN_SSID_COUNT, 3u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + 4u, 9u);
    memcpy(raw + SHENG_WIFI_SCAN_SSIDS + 8u, "hidden-5g", 9u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + SHENG_WIFI_SCAN_SSID_ENTRY + 4u, 6u);
    memcpy(raw + SHENG_WIFI_SCAN_SSIDS + SHENG_WIFI_SCAN_SSID_ENTRY + 8u, "lab-5g", 6u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + 2u * SHENG_WIFI_SCAN_SSID_ENTRY + 4u, 0u);
    assert(sheng_wifi_scan_multiple_parse(raw, sizeof(raw), &parsed) == 0);
    assert(parsed.named == 2u && parsed.wildcard == 1u);
    sheng_wifi_scan_multiple_target_at(&parsed, 0u, &ssid, &len);
    assert(len == 9u && memcmp(ssid, "hidden-5g", 9u) == 0);
    sheng_wifi_scan_multiple_target_at(&parsed, 1u, &ssid, &len);
    assert(len == 6u && memcmp(ssid, "lab-5g", 6u) == 0);
    sheng_wifi_scan_multiple_target_at(&parsed, 2u, &ssid, &len);
    assert(len == 9u && memcmp(ssid, "hidden-5g", 9u) == 0);

    // Case 3: pure wildcard only -> NULL / 0
    memset(raw, 0, sizeof(raw));
    put32(raw + SHENG_WIFI_SCAN_SSID_COUNT, 1u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + 4u, 0u);
    assert(sheng_wifi_scan_multiple_parse(raw, sizeof(raw), &parsed) == 0);
    assert(parsed.named == 0u && parsed.wildcard == 1u);
    sheng_wifi_scan_multiple_target(&parsed, &ssid, &len);
    assert(ssid == nullptr && len == 0u);

    // Case 4: defensive bounds checks (nullptr and malformed named > SHENG_WIFI_SCAN_SSID_MAX)
    sheng_wifi_scan_multiple_target_at(nullptr, 0u, &ssid, &len);
    assert(ssid == nullptr && len == 0u);
    parsed.named = SHENG_WIFI_SCAN_SSID_MAX + 5u;
    parsed.length[3] = 4u;
    memcpy(parsed.ssid[3], "test", 4u);
    sheng_wifi_scan_multiple_target_at(&parsed, 13u, &ssid, &len);
    assert(ssid == parsed.ssid[3] && len == 4u);

    // Case 5: pure single named SSID (wildcard == 0) and empty count == 0
    memset(raw, 0, sizeof(raw));
    put32(raw + SHENG_WIFI_SCAN_SSID_COUNT, 1u);
    put32(raw + SHENG_WIFI_SCAN_SSIDS + 4u, 9u);
    memcpy(raw + SHENG_WIFI_SCAN_SSIDS + 8u, "hidden-5g", 9u);
    assert(sheng_wifi_scan_multiple_parse(raw, sizeof(raw), &parsed) == 0);
    assert(parsed.named == 1u && parsed.wildcard == 0u);
    sheng_wifi_scan_multiple_target_at(&parsed, 0u, &ssid, &len);
    assert(len == 9u && memcmp(ssid, "hidden-5g", 9u) == 0);
    memset(raw, 0, sizeof(raw));
    put32(raw + SHENG_WIFI_SCAN_SSID_COUNT, 0u);
    assert(sheng_wifi_scan_multiple_parse(raw, sizeof(raw), &parsed) == 0);
    assert(parsed.named == 0u && parsed.wildcard == 0u);
    sheng_wifi_scan_multiple_target_at(&parsed, 0u, &ssid, &len);
    assert(ssid == nullptr && len == 0u);

    puts("test_wifi_scan_hidden: ALL_PASSED");
    return 0;
}
