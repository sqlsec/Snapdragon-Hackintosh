// SPDX-License-Identifier: BSD-2-Clause-Patent
// Headphone jack, part 1: power up the WCD9385, find it on both SoundWire buses, read its ID, switch it off again.
// No sound path, amplifier or microphone supply is touched. Order and values: Linux wcd938x.c, lpass-rx-macro.c,
// lpass-tx-macro.c, lpasscc-sc8280xp.c, pinctrl-sm8550-lpass-lpi.c. Pure logic, hardware behind Hw: tested by test_jack.cpp.
// Board facts (MEDION 14 S1 Elite): the codec's reset line is TLMM GPIO 191.
#pragma once
#include <stdint.h>

namespace x1e_jack {
enum Block : uint32_t { kPin191, kLpi, kSlew, kRxMacro, kTxMacro, kAudioCc, kLpassCc, kVaMacro, kRxBus, kTxBus, kBlocks };
static constexpr uint64_t kPhys[kBlocks] = { 0x0F1BF000ULL, 0x06E80000ULL, 0x07250000ULL, 0x06AC0000ULL, 0x06AE0000ULL,
                                             0x06B6C000ULL, 0x06EA0000ULL, 0x06D44000ULL, 0x06AD0000ULL, 0x06D30000ULL };
static constexpr uint32_t kSize[kBlocks] = { 0x1000u, 0x20000u, 0x10000u, 0x1000u, 0x1000u, 0x1000u, 0x12000u, 0x1000u, 0x10000u, 0x10000u };

struct Half { uint32_t version, link, status, dev, unique, part, mfg; };
struct Result { int32_t step; uint32_t clk; Half rx, tx; uint8_t id[5]; uint32_t idOk, stable; };

template <class Hw> static void set(Hw &h, Block b, uint32_t off, uint32_t mask, uint32_t val)
{
    h.wr(b, off, (h.rd(b, off) & ~mask) | (val & mask));
}

template <class Hw> static void findCodec(Hw &h, Block bus, Half &o)
{
    o.version = h.rd(bus, 0x00u); o.link = h.rd(bus, 0x5064u); o.status = h.rd(bus, 0x1090u);
    for (uint32_t d = 1; d <= 11u; d++) {
        if (!((o.status >> (d * 2u)) & 3u)) continue;
        const uint32_t lo = h.rd(bus, 0x530u + d * 8u), hi = h.rd(bus, 0x534u + d * 8u);
        const uint32_t mfg = (((lo >> 8) & 0xffu) << 8) | ((lo >> 16) & 0xffu), part = ((lo >> 24) << 8) | (hi & 0xffu);
        if (o.dev && !(mfg == 0x0217u && part == 0x010du)) continue;
        o.dev = d; o.unique = lo & 0xfu; o.mfg = mfg; o.part = part;
        if (mfg == 0x0217u && part == 0x010du) return;
    }
}

template <class Hw> static void park(Hw &h)
{
    h.say("switching the chip off again");
    h.wr(kPin191, 4u, 0u);                       // reset asserted
    set(h, kRxMacro, 0x108u, 1u, 0u);            // both buses lose their clock
    set(h, kTxMacro, 0x008u, 1u, 0u);
}

// true: the chip answered with a plausible ID on the control (TX) bus and is present on the audio (RX) bus
template <class Hw> static bool powerUp(Hw &h, Result &r)
{
    r = {};
    r.step = 1; h.say("1 clock for the headphone block");
    if (!h.ready()) { h.say("STOP: sound is not up yet"); return false; }
    if (!h.vote(0x312u)) { h.say("STOP: no clock for the headphone block"); return false; } // RX_CORE_TX_MCLK
    r.clk = 1u;
    if (h.vote(0x313u)) r.clk |= 2u;                                                       // its 2x clock
    for (uint32_t b = 0; b < kBlocks; b++) if (!h.open(Block(b))) { h.say("STOP: mapping failed"); return false; }

    r.step = 2; h.say("2 chip held in reset, bus pins connected");
    h.wr(kPin191, 4u, 0u);
    h.wr(kPin191, 0u, (7u << 6) | (1u << 9));    // GPIO, no pull, 16 mA, output
    for (uint32_t p = 0; p < 6u; p++) h.wr(kLpi, p * 0x1000u, (1u << 2) | ((p == 0u || p == 3u) ? 0u : 2u)); // data lines: bus hold
    set(h, kSlew, 0xA000u, 0x3F3Fu, 0x1515u);    // slew rate 1 for pins 0..5

    r.step = 3; h.say("3 headphone block clocks");
    set(h, kRxMacro, 0x100u, 3u, 3u); set(h, kRxMacro, 0x104u, 2u, 0u); set(h, kRxMacro, 0x104u, 1u, 1u);
    set(h, kRxMacro, 0x108u, 1u, 1u);
    r.step = 4; h.say("4 headset microphone block clocks");
    // va_macro_probe: bus microphone clocks undivided, then a short reset of that part. Built-in microphones do not use it
    for (uint32_t o = 0x0D0u; o <= 0x0D8u; o += 4u) set(h, kVaMacro, o, 0xEEu, 0xCCu);
    set(h, kVaMacro, 0x008u, 2u, 2u); set(h, kVaMacro, 0x008u, 1u, 1u); set(h, kVaMacro, 0x008u, 2u, 0u);
    set(h, kTxMacro, 0x090u, 1u, 1u); set(h, kTxMacro, 0x000u, 1u, 1u); set(h, kTxMacro, 0x004u, 1u, 1u);
    set(h, kTxMacro, 0x008u, 1u, 1u);

    r.step = 5; h.say("5 bus resets, chip out of reset");
    set(h, kAudioCc, 0x00A0u, 2u, 2u); (void)h.rd(kAudioCc, 0x00A0u); h.us(20); set(h, kAudioCc, 0x00A0u, 2u, 0u);
    set(h, kLpassCc, 0xC010u, 2u, 2u); (void)h.rd(kLpassCc, 0xC010u); h.us(20); set(h, kLpassCc, 0xC010u, 2u, 0u);
    h.ms(2);
    h.wr(kPin191, 4u, 2u); h.ms(5);

    r.step = 6; h.say("6 headphone bus");
    (void)h.busUp(kRxBus); findCodec(h, kRxBus, r.rx);
    r.step = 7; h.say("7 control bus");
    (void)h.busUp(kTxBus); findCodec(h, kTxBus, r.tx);

    r.step = 8; h.say("8 reading the chip ID");
    static const uint16_t kReg[5] = { 0x3401u, 0x3402u, 0x3403u, 0x3404u, 0x34B0u }; // CHIP_ID0..3, EFUSE_REG_0 (variant)
    if (r.tx.dev && r.tx.mfg == 0x0217u && r.tx.part == 0x010du) {
        r.idOk = 1u; r.stable = 1u;
        for (uint32_t round = 0; round < 3u; round++)
            for (uint32_t i = 0; i < 5u; i++) {
                uint8_t v = 0;
                if (!h.busRead(kTxBus, uint8_t(r.tx.dev), kReg[i], &v)) { r.idOk = 0; continue; }
                if (round && v != r.id[i]) r.stable = 0;
                r.id[i] = v;
            }
    }
    r.step = 9;
    return r.idOk && r.stable && r.rx.mfg == 0x0217u && r.rx.part == 0x010du;
}
// Detection only: always switched off again (nothing to switch off if the blocks were never opened)
template <class Hw> static bool run(Hw &h, Result &r)
{
    const bool ok = powerUp(h, r);
    if (r.step > 1) park(h);
    return ok;
}
} // namespace x1e_jack
