// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sound over DisplayPort, the controller's side: which packets go out between the picture lines. The samples come from the sound
// processor by themselves (native-audio/X1EScreenSound.h). No hardware access of its own, tested by test_dp_sound.cpp.
#pragma once
#include <stdint.h>
#include "X1ETypecDp.h"

namespace x1e_typec_dp {

// Parity byte of a packet header byte: two 4-bit symbols through the (15,13) code of the DisplayPort standard.
static inline uint8_t dpParity(uint8_t value)
{
    auto mix = [](uint32_t c, const uint8_t (&rows)[4]) {
        uint32_t out = 0u;
        for (uint32_t i = 0; i < 4u; ++i) out |= uint32_t(__builtin_parity(c & rows[i])) << i;
        return out;
    };
    static constexpr uint8_t kG0[4] = { 0x8u, 0x9u, 0x2u, 0x4u }, kG1[4] = { 0x9u, 0xBu, 0x6u, 0xCu };
    uint32_t x0 = 0u, x1 = 0u;
    for (uint32_t nibble = 0; nibble < 2u; ++nibble) {
        const uint32_t c = ((value >> (4u * nibble)) & 0xFu) ^ x1;
        x1 = x0 ^ mix(c, kG1);
        x0 = mix(c, kG0);
    }
    return uint8_t(x1 | (x0 << 4));
}
static inline uint32_t dpHeaderPair(uint8_t first, uint8_t second)
{
    return first | (uint32_t(dpParity(first)) << 8) | (uint32_t(second) << 16) | (uint32_t(dpParity(second)) << 24);
}

static constexpr uint32_t kDpSoundCfg = 0x600u, kDpSoundClock = 0x610u, kDpPacketCfg = 0x628u, kDpPacketCfg2 = 0x62Cu, kDpLevels = 0x444u;
struct DpSoundPacket { uint32_t reg; uint8_t type, hb2, hb3; };

static inline void dpSoundOff(const MmioOps &io) { io.wr32(io.ctx, kDpSoundCfg, io.rd32(io.ctx, kDpSoundCfg) & ~1u); (void)io.rd32(io.ctx, kDpSoundCfg); }

static inline void dpSoundOn(const MmioOps &io, uint32_t mbps, uint32_t lanes, uint32_t channels)
{
    io.wr32(io.ctx, kDpPacketCfg, io.rd32(io.ctx, kDpPacketCfg) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6) | (1u << 20));
    io.wr32(io.ctx, kDpPacketCfg2, io.rd32(io.ctx, kDpPacketCfg2) & ~3u);
    const DpSoundPacket packets[] = {
        { 0x640u, 0x02u, 0x00u, uint8_t(channels - 1u) },                        // samples
        { 0x630u, 0x01u, 0x17u, 0x11u << 2 },                                    // time stamps
        { 0x6A8u, 0x84u, 0x1Bu, 0x11u << 2 },                                    // what kind of sound
        { 0x678u, 0x05u, 0x0Fu, 0x00u },                                         // copy management
        { 0x690u, 0x06u, 0x0Fu, uint8_t(io.rd32(io.ctx, 0x694u) >> 16) },        // recording code
    };
    for (const auto &p : packets) {
        io.wr32(io.ctx, p.reg, dpHeaderPair(0u, p.type));
        io.wr32(io.ctx, p.reg + 4u, dpHeaderPair(p.hb2, p.hb3));
    }
    const uint32_t rate = mbps >= 8100u ? 3u : mbps >= 5400u ? 2u : mbps >= 2700u ? 1u : 0u;
    io.wr32(io.ctx, kDpSoundClock, (rate << 4) | (1u << 31) | (1u << 8) | (1u << 14));
    const uint32_t level = lanes >= 4u ? 5u : lanes == 2u ? 8u : 14u;
    io.wr32(io.ctx, kDpLevels, (io.rd32(io.ctx, kDpLevels) & 0xFE0u) | level);
    io.wr32(io.ctx, kDpSoundCfg, io.rd32(io.ctx, kDpSoundCfg) | 1u);
    (void)io.rd32(io.ctx, kDpSoundCfg);
}

// Does the screen take sound at all? CTA-861 block, "basic audio".
static inline bool edidHasSound(const uint8_t *edid, uint32_t length)
{
    for (uint32_t at = 128u; at + 128u <= length; at += 128u)
        if (edid[at] == 2u && (edid[at + 3u] & 0x40u)) return true;
    return false;
}

} // namespace x1e_typec_dp
