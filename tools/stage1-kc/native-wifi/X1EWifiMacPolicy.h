// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifiMacPolicy.h: Clean-room, self-contained C++17 MAC address validation and
// boot-to-radio en0 MAC selection policy shared by X1EEthernet and X1EWifi.
//
// Design invariants:
//   - Zero IOKit/XNU header dependencies (compiles identically in kernel and host ASan/UBSan tests).
//   - Zero floating-point or SIMD instructions (-mgeneral-regs-only safe).
//   - Eliminates the boot-time en0/wifi0/WCN7850 MAC split and mid-boot address jump by
//     initializing en0 from IODeviceTree:/chosen/mac-address-wifi0 (fallback mac-address-en0,
//     then X1E_LAA_PREFIX:00:01) and making radio MAC handoff strictly idempotent.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_wifi_mac {

constexpr size_t kMacLen = 6u;

enum class MacSource : uint8_t {
    kFallbackLaa = 0u,
    kDtWifi0 = 1u,
    kDtEn0 = 2u,
};

inline const char *macSourceName(MacSource src)
{
    switch (src) {
    case MacSource::kDtWifi0:
        return "dt-wifi0";
    case MacSource::kDtEn0:
        return "dt-en0";
    case MacSource::kFallbackLaa:
    default:
        return "fallback-laa";
    }
}

// Returns true iff `mac` is a 6-byte non-zero unicast IEEE 802 MAC address
// (both globally administered hardware MACs and locally administered MACs are allowed;
// multicast/broadcast bit0==1 and all-zero 00:00:00:00:00:00 are rejected).
inline bool isValidUnicastMac(const uint8_t *mac, size_t len)
{
    if (!mac || len != kMacLen) {
        return false;
    }
    if ((mac[0] & 0x01u) != 0u) {
        return false;
    }
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

// Chooses the t=0 MAC for en0:
//   1. /chosen/mac-address-wifi0 if valid 6-byte unicast
//   2. /chosen/mac-address-en0   if valid 6-byte unicast
//   3. fallbackLaa               (X1E_LAA_PREFIX:00:01)
inline MacSource selectInitialEn0Mac(const uint8_t *wifi0Prop, size_t wifi0Len,
                                     const uint8_t *en0Prop, size_t en0Len,
                                     const uint8_t fallbackLaa[kMacLen],
                                     uint8_t outMac[kMacLen])
{
    if (isValidUnicastMac(wifi0Prop, wifi0Len)) {
        memcpy(outMac, wifi0Prop, kMacLen);
        return MacSource::kDtWifi0;
    }
    if (isValidUnicastMac(en0Prop, en0Len)) {
        memcpy(outMac, en0Prop, kMacLen);
        return MacSource::kDtEn0;
    }
    memcpy(outMac, fallbackLaa, kMacLen);
    return MacSource::kFallbackLaa;
}

// Returns true iff `hwMac` is a valid unicast MAC that differs from `currentMac`.
// Identical MACs return false so X1EWifi/X1EEthernet skip redundant ifnet_set_lladdr()
// and kIOMACAddress broadcasts; invalid/multicast/zero hwMac is always rejected.
inline bool shouldUpdateEn0Mac(const uint8_t currentMac[kMacLen],
                               const uint8_t hwMac[kMacLen])
{
    if (!currentMac || !isValidUnicastMac(hwMac, kMacLen)) {
        return false;
    }
    return memcmp(currentMac, hwMac, kMacLen) != 0;
}

} // namespace x1e_wifi_mac
