#pragma once

#include <stdint.h>

// hwSetup has already checked the active link and WCN7850 endpoint. On the
// Latitude 7455 the bridge can still block upstream DMA during BHI (#107).
template <typename Registers>
static bool wifiEnableRootBme(Registers &dbi)
{
    // Qualcomm 17cb:0111, PCI Express capability (0x10), Root Port type (4).
    if (dbi.r32(0) != 0x011117cbu || (dbi.r32(0x70) & 0x00f000ffu) != 0x00400010u)
        return false;

    constexpr uint16_t busMaster = 1u << 2;
    const uint16_t command = dbi.r32(0x04) & 0xffffu;
    if (command == 0xffffu)
        return false;
    if (command & busMaster)
        return true;

    // A dword read-modify-write would acknowledge adjacent W1C STATUS bits.
    const uint16_t enabled = command | busMaster;
    dbi.w16(0x04, enabled);
    return (dbi.r32(0x04) & 0xffffu) == enabled;
}
