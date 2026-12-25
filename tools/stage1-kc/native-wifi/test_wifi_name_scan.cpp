// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for WifiNameScan.h (named scans for hidden Wi-Fi networks).
#include "WifiNameScan.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

static void testRequestMultiple()
{
    uint8_t req[0x814] = {};
    auto put32 = [&](size_t at, uint32_t v) {
        req[at] = uint8_t(v);
        req[at + 1] = uint8_t(v >> 8);
        req[at + 2] = uint8_t(v >> 16);
        req[at + 3] = uint8_t(v >> 24);
    };
    const char *saved[] = {"attic", "cafe", "lab-hidden"};
    for (uint32_t k = 0; k < 3; ++k) {
        const size_t at = SHENG_WIFI_SCAN_SSIDS + k * SHENG_WIFI_SCAN_SSID_ENTRY;
        put32(at, 1);
        put32(at + 4, uint32_t(std::strlen(saved[k])));
        std::memcpy(req + at + 8, saved[k], std::strlen(saved[k]));
    }
    put32(SHENG_WIFI_SCAN_SSID_COUNT, 4);   // three names plus the zeroed wildcard entry
    put32(SHENG_WIFI_SCAN_TYPE, 1);

    struct sheng_wifi_scan_multiple parsed;
    assert(sheng_wifi_scan_multiple_parse(req, sizeof req, &parsed) == 0);
    assert(parsed.named == 3 && parsed.wildcard == 1 && parsed.scan_type == 1);
    assert(parsed.length[2] == 10 && std::memcmp(parsed.ssid[2], "lab-hidden", 10) == 0);

    x1e_wifi_scan_names names;
    x1e_wifi_scan_names_from_multiple(&parsed, &names);
    assert(names.count == 3 && names.length[0] == 5 && names.length[1] == 4 && names.length[2] == 10);
    assert(std::memcmp(names.ssid[0], "attic", 5) == 0 && std::memcmp(names.ssid[2], "lab-hidden", 10) == 0);

    // Ten named entries without a wildcard are valid on the wire, but only nine fit the Apple80211 ask.
    uint8_t ten[0x814] = {};
    auto put32ten = [&](size_t at, uint32_t v) { std::memcpy(ten + at, &v, 4); };
    for (uint32_t k = 0; k < 10; ++k) {
        const size_t at = SHENG_WIFI_SCAN_SSIDS + k * SHENG_WIFI_SCAN_SSID_ENTRY;
        put32ten(at, 1);
        put32ten(at + 4, 2);
        ten[at + 8] = uint8_t('a' + k);
        ten[at + 9] = 'x';
    }
    put32ten(SHENG_WIFI_SCAN_SSID_COUNT, 10);
    put32ten(SHENG_WIFI_SCAN_TYPE, 1);
    assert(sheng_wifi_scan_multiple_parse(ten, sizeof ten, &parsed) == 0);
    x1e_wifi_scan_names_from_multiple(&parsed, &names);
    assert(names.count == X1E_WIFI_SCAN_NAMES_MAX);

    // Wildcard only: no name to probe.
    put32ten(SHENG_WIFI_SCAN_SSID_COUNT, 1);
    std::memset(ten + SHENG_WIFI_SCAN_SSIDS, 0, SHENG_WIFI_SCAN_SSID_ENTRY);
    assert(sheng_wifi_scan_multiple_parse(ten, sizeof ten, &parsed) == 0 && parsed.named == 0 && parsed.wildcard == 1);
    x1e_wifi_scan_names_from_multiple(&parsed, &names);
    assert(names.count == 0);

    // Invalid: too many entries, too long a name, shorter than the scan-type field.
    put32ten(SHENG_WIFI_SCAN_SSID_COUNT, SHENG_WIFI_SCAN_SSID_MAX + 1);
    assert(sheng_wifi_scan_multiple_parse(ten, sizeof ten, &parsed) == -1);
    put32ten(SHENG_WIFI_SCAN_SSID_COUNT, 1);
    put32ten(SHENG_WIFI_SCAN_SSIDS, 1);
    put32ten(SHENG_WIFI_SCAN_SSIDS + 4, 33);
    assert(sheng_wifi_scan_multiple_parse(ten, sizeof ten, &parsed) == -1);
    assert(sheng_wifi_scan_multiple_parse(ten, SHENG_WIFI_SCAN_TYPE + 3, &parsed) == -1);
}

static void testNamesAndHeldList()
{
    x1e_wifi_scan_names names;
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_names_from_single(reinterpret_cast<const uint8_t *>("cafe"), 4, &names));
    assert(names.count == 1 && names.length[0] == 4 && std::memcmp(names.ssid[0], "cafe", 4) == 0);
    assert(!x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("cafe"), 4));   // duplicate
    assert(!x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>(""), 0));       // wildcard is not a name
    assert(!x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("toolong"), 33));
    assert(x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("attic"), 5));
    assert(x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("lab-hidden"), 10));

    // Hidden entries (empty or all-zero) never claim a name; a visible exact match does.
    const uint8_t zeros[6] = {};
    assert(x1e_wifi_scan_ssid_hidden(nullptr, 4) && x1e_wifi_scan_ssid_hidden(zeros, 0) &&
           x1e_wifi_scan_ssid_hidden(zeros, 6) && x1e_wifi_scan_ssid_hidden(zeros, 33));
    const uint8_t visible[] = "attic";
    assert(!x1e_wifi_scan_ssid_hidden(visible, 5));
    x1e_wifi_scan_names missing = names;
    assert(!x1e_wifi_scan_names_drop_visible(&missing, zeros, 6));
    assert(!x1e_wifi_scan_names_drop_visible(&missing, zeros, 0));
    assert(missing.count == 3);
    assert(!x1e_wifi_scan_names_drop_visible(&missing, reinterpret_cast<const uint8_t *>("caf"), 3));
    assert(x1e_wifi_scan_names_drop_visible(&missing, reinterpret_cast<const uint8_t *>("cafe"), 4));
    assert(missing.count == 2 && missing.length[0] == 5 && missing.length[1] == 10);
    assert(x1e_wifi_scan_names_drop_visible(&missing, reinterpret_cast<const uint8_t *>("attic"), 5));
    assert(missing.count == 1 && missing.length[0] == 10 && std::memcmp(missing.ssid[0], "lab-hidden", 10) == 0);
    assert(!x1e_wifi_scan_names_drop_visible(&missing, reinterpret_cast<const uint8_t *>("attic"), 5));   // already gone
    assert(missing.count == 1);
    assert(x1e_wifi_scan_names_drop_visible(&missing, reinterpret_cast<const uint8_t *>("lab-hidden"), 10));
    assert(missing.count == 0);

    // A name the list does not have at all stays.
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("hidden"), 6));
    assert(!x1e_wifi_scan_names_drop_visible(&names, reinterpret_cast<const uint8_t *>("visible"), 7));
    assert(names.count == 1);
    // An all-zero requested "name" is still probed (only list entries are judged hidden).
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_names_add(&names, zeros, 6));
    assert(!x1e_wifi_scan_names_drop_visible(&names, zeros, 6));
}

static void testProbeChannels()
{
    const uint32_t freq[] = {
        2412, 2437, 2462, 2472,   // 2.4: first/second active, disabled, no-IR
        5180, 5200, 5260, 5500, 5745, 5975,   // 5: two active, two no-IR/radar, one active, 6 GHz
        5180, 2412,   // duplicates
    };
    const uint32_t flags[] = {
        0, 0, X1E_WIFI_CHAN_DISABLED, X1E_WIFI_CHAN_NO_IR | X1E_WIFI_CHAN_NO_20MHZ,
        0, 0, X1E_WIFI_CHAN_NO_IR, X1E_WIFI_CHAN_NO_IR | X1E_WIFI_CHAN_RADAR, 0, 0,
        0, 0,
    };
    uint32_t out[8] = {};
    const uint32_t n = x1e_wifi_scan_probe_channels(freq, flags, sizeof freq / sizeof freq[0], out, 8);
    assert(n == 5);
    assert(out[0] == 5180 && out[1] == 5200 && out[2] == 5745 && out[3] == 2412 && out[4] == 2437);
    // A cap limits the list without duplicating or reading past it.
    std::memset(out, 0, sizeof out);
    assert(x1e_wifi_scan_probe_channels(freq, flags, sizeof freq / sizeof freq[0], out, 3) == 3);
    assert(out[0] == 5180 && out[1] == 5200 && out[2] == 5745);
    // No active channel in a band: only the other band is returned.
    const uint32_t only2[] = {2412, 2462};
    const uint32_t f2[] = {0, X1E_WIFI_CHAN_DISABLED};
    assert(x1e_wifi_scan_probe_channels(only2, f2, 2, out, 8) == 1 && out[0] == 2412);
    assert(x1e_wifi_scan_probe_channels(nullptr, flags, 1, out, 8) == 0);
    assert(x1e_wifi_scan_probe_channels(freq, flags, 1, nullptr, 8) == 0);

    // When no hardware channel snapshot exists yet, the request fallback must not turn 6 GHz or unknown frequencies
    // into 2.4/5 GHz named probes, and must remove duplicates/unsupported entries.
    const uint32_t requested[] = {5955, 2400, 2412, 5180, 7125, 2484, 2412, 5180, 5925, 2417};
    std::memset(out, 0, sizeof out);
    const uint32_t nfallback = x1e_wifi_scan_probe_request_frequencies(requested,
                                                                        sizeof requested / sizeof requested[0], out, 6);
    assert(nfallback == 4 && out[0] == 2412 && out[1] == 5180 && out[2] == 2484 && out[3] == 2417);
    assert(x1e_wifi_scan_probe_request_frequencies(nullptr, 1, out, 6) == 0);
    assert(x1e_wifi_scan_probe_request_frequencies(requested, 1, nullptr, 6) == 0);
    assert(x1e_wifi_scan_probe_request_frequencies(requested, 1, out, 0) == 0);
}

static void testKnownNetworks()
{
    x1e_wifi_known_network known[3] = {};
    known[0].length = 5;
    std::memcpy(known[0].ssid, "attic", 5);
    known[1].length = 4;
    std::memcpy(known[1].ssid, "cafe", 4);
    known[1].last_probe_ms = 1000;
    known[2].length = 10;
    std::memcpy(known[2].ssid, "lab-hidden", 10);
    known[2].last_probe_ms = 9000;

    x1e_wifi_scan_names names;
    x1e_wifi_scan_names_clear(&names);
    // cafe and lab-hidden are in their retry window; attic has not been probed yet.
    assert(x1e_wifi_scan_known_collect(&names, known, 3, 10000, X1E_WIFI_KNOWN_PROBE_RETRY_MS) == 1);
    assert(names.count == 1 && names.length[0] == 5 && std::memcmp(names.ssid[0], "attic", 5) == 0);

    // Once the retry interval elapses for cafe, both due names are appended in table order.
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_known_collect(&names, known, 3, 16000, X1E_WIFI_KNOWN_PROBE_RETRY_MS) == 2);
    assert(names.count == 2 && names.length[0] == 5 && names.length[1] == 4);
    assert(std::memcmp(names.ssid[1], "cafe", 4) == 0);

    // A named request already carrying names is never rewritten or appended to.
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_names_add(&names, reinterpret_cast<const uint8_t *>("request"), 7));
    assert(x1e_wifi_scan_known_collect(&names, known, 3, 16000, X1E_WIFI_KNOWN_PROBE_RETRY_MS) == 0);
    assert(names.count == 1 && names.length[0] == 7);

    // The scan-name limit bounds a larger table; invalid names in the table are ignored.
    x1e_wifi_known_network many[X1E_WIFI_KNOWN_MAX] = {};
    for (uint32_t i = 0; i < X1E_WIFI_KNOWN_MAX; ++i) {
        many[i].length = 1;
        many[i].ssid[0] = uint8_t('a' + i);
    }
    many[1].length = 0;
    many[2].length = 33;
    x1e_wifi_scan_names_clear(&names);
    assert(x1e_wifi_scan_known_collect(&names, many, X1E_WIFI_KNOWN_MAX, 10000,
                                       X1E_WIFI_KNOWN_PROBE_RETRY_MS) == X1E_WIFI_SCAN_NAMES_MAX);
    assert(names.count == X1E_WIFI_SCAN_NAMES_MAX && names.length[0] == 1 && names.ssid[1][0] == 'd');
    assert(x1e_wifi_scan_known_collect(nullptr, many, 1, 10000, X1E_WIFI_KNOWN_PROBE_RETRY_MS) == 0);
    assert(x1e_wifi_scan_known_collect(&names, nullptr, 1, 10000, X1E_WIFI_KNOWN_PROBE_RETRY_MS) == 0);
}

int main()
{
    testRequestMultiple();
    testNamesAndHeldList();
    testProbeChannels();
    testKnownNetworks();
    std::printf("test_wifi_name_scan: ALL_PASSED\n");
    return 0;
}
