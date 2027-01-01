// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for X1EWifiMacPolicy.h:
//   1. Valid unicast MAC acceptance (global hardware OUI & LAA)
//   2. Multicast / broadcast / all-zero / wrong-length / null rejection
//   3. Boot t=0 initial en0 MAC priority (dt-wifi0 > dt-en0 > fallback-laa)
//   4. Radio handoff idempotence (identical MAC skips update; mismatched valid MAC updates; invalid rejects)

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "X1EWifiMacPolicy.h"

namespace {

void testValidAndInvalidUnicastMacs()
{
    const uint8_t globalHw[6] = { 0xc8, 0xdd, 0x12, 0x34, 0x56, 0x78 };
    const uint8_t laaMac[6]   = { 0x02, 0x11, 0x22, 0x33, 0x00, 0x01 };
    const uint8_t mcast1[6]   = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x01 };
    const uint8_t mcast2[6]   = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t bcast[6]    = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    const uint8_t zero[6]     = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t longBuf[8]  = { 0xc8, 0xdd, 0x12, 0x34, 0x56, 0x78, 0x99, 0xaa };

    assert(x1e_wifi_mac::isValidUnicastMac(globalHw, 6u));
    assert(x1e_wifi_mac::isValidUnicastMac(laaMac, 6u));

    assert(!x1e_wifi_mac::isValidUnicastMac(nullptr, 6u));
    assert(!x1e_wifi_mac::isValidUnicastMac(globalHw, 0u));
    assert(!x1e_wifi_mac::isValidUnicastMac(globalHw, 5u));
    assert(!x1e_wifi_mac::isValidUnicastMac(longBuf, 7u));
    assert(!x1e_wifi_mac::isValidUnicastMac(mcast1, 6u));
    assert(!x1e_wifi_mac::isValidUnicastMac(mcast2, 6u));
    assert(!x1e_wifi_mac::isValidUnicastMac(bcast, 6u));
    assert(!x1e_wifi_mac::isValidUnicastMac(zero, 6u));
}

void testInitialEn0SelectionAndFallback()
{
    const uint8_t wifi0[6]    = { 0xc8, 0xdd, 0x11, 0x22, 0x33, 0x44 };
    const uint8_t en0[6]      = { 0x02, 0xaa, 0xbb, 0xcc, 0x00, 0x01 };
    const uint8_t fallback[6] = { 0x02, 0xde, 0xad, 0xbe, 0x00, 0x01 };
    const uint8_t zero[6]     = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t mcast[6]    = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x00 };
    uint8_t out[6] = {};

    // 1. Valid wifi0 wins over en0 and fallback
    auto src = x1e_wifi_mac::selectInitialEn0Mac(wifi0, 6u, en0, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kDtWifi0);
    assert(strcmp(x1e_wifi_mac::macSourceName(src), "dt-wifi0") == 0);
    assert(memcmp(out, wifi0, 6u) == 0);

    // 2. Missing/invalid wifi0 falls back to valid en0
    src = x1e_wifi_mac::selectInitialEn0Mac(mcast, 6u, en0, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kDtEn0);
    assert(strcmp(x1e_wifi_mac::macSourceName(src), "dt-en0") == 0);
    assert(memcmp(out, en0, 6u) == 0);

    src = x1e_wifi_mac::selectInitialEn0Mac(zero, 6u, en0, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kDtEn0);
    assert(memcmp(out, en0, 6u) == 0);

    src = x1e_wifi_mac::selectInitialEn0Mac(wifi0, 5u, en0, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kDtEn0);
    assert(memcmp(out, en0, 6u) == 0);

    // 3. Both missing or invalid -> fallback LAA
    src = x1e_wifi_mac::selectInitialEn0Mac(nullptr, 0u, zero, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kFallbackLaa);
    assert(strcmp(x1e_wifi_mac::macSourceName(src), "fallback-laa") == 0);
    assert(memcmp(out, fallback, 6u) == 0);

    src = x1e_wifi_mac::selectInitialEn0Mac(mcast, 6u, mcast, 6u, fallback, out);
    assert(src == x1e_wifi_mac::MacSource::kFallbackLaa);
    assert(memcmp(out, fallback, 6u) == 0);
}

void testRadioHandoffIdempotence()
{
    const uint8_t hwMac[6]   = { 0xc8, 0xdd, 0xaa, 0xbb, 0xcc, 0xdd };
    const uint8_t laaMac[6]  = { 0x02, 0x11, 0x22, 0x33, 0x00, 0x01 };
    const uint8_t mcast[6]   = { 0x03, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t zero[6]    = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    // Identical MAC (ADT matched WCN7850 from t=0): strictly idempotent, no update/broadcast!
    assert(!x1e_wifi_mac::shouldUpdateEn0Mac(hwMac, hwMac));

    // Different valid hardware MAC (machine without X1E_WIFI_HW_MAC): update permitted so Wi-Fi works
    assert(x1e_wifi_mac::shouldUpdateEn0Mac(laaMac, hwMac));

    // Invalid hardware MAC (multicast / all-zero / null): always rejected
    assert(!x1e_wifi_mac::shouldUpdateEn0Mac(laaMac, mcast));
    assert(!x1e_wifi_mac::shouldUpdateEn0Mac(laaMac, zero));
    assert(!x1e_wifi_mac::shouldUpdateEn0Mac(laaMac, nullptr));
    assert(!x1e_wifi_mac::shouldUpdateEn0Mac(nullptr, hwMac));
}

} // namespace

int main()
{
    testValidAndInvalidUnicastMacs();
    testInitialEn0SelectionAndFallback();
    testRadioHandoffIdempotence();
    printf("test_wifi_mac_policy: ALL 3 SUITES PASS\n");
    return 0;
}
