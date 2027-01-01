// SPDX-License-Identifier: BSD-2-Clause-Patent
// Headphone jack, part 2: stereo sound through the WCD9385, Class AB "LOHIFI" as Linux uses on WCD9385 laptops.
// Written after the register sequences of Linux wcd938x.c, wcd-clsh-v2.c, lpass-rx-macro.c, qcom.c and the ALSA UCM files.
// Rules: the amplifier only starts muted, after its volume was read back as low; any failed access = chip into reset.
#pragma once
#include "X1EJack.h"

namespace x1e_jack {
static constexpr uint32_t kGainQuietest = 0x18u; // -30 dB, 1.5 dB per step, 0 = +6 dB (which is the power-on value!)
static constexpr uint32_t kGainLoudest  = 0x08u; // -6 dB, limit (macOS sets the volume below it)
static constexpr uint32_t kDigitalGain  = 0x00u; // 0 dB in the digital block

struct Amp { uint32_t stride, gain, buck, fly, bad; uint8_t rx, tx; bool ready, on; };

template <class Hw> struct Phones {
    Hw &h; Amp &a;

    // ---- chip registers, reached through the control bus ----
    void up(uint16_t reg, uint8_t mask, uint8_t val) {
        uint8_t v = 0;
        if (!h.busRead(kTxBus, a.tx, reg, &v)) { a.bad++; return; }
        if (!h.busWrite(kTxBus, a.tx, reg, uint8_t((v & ~mask) | (val & mask)))) a.bad++;
    }
    bool is(uint16_t reg, uint8_t mask, uint8_t val) {
        uint8_t v = 0;
        return h.busRead(kTxBus, a.tx, reg, &v) && (v & mask) == val;
    }

    // ---- once after power-up: wcd938x_io_init ----
    bool init(const Result &r) {
        a.tx = uint8_t(r.tx.dev); a.rx = uint8_t(r.rx.dev); a.gain = kGainQuietest; a.buck = a.fly = a.bad = 0; a.on = false;
        const uint32_t v = h.codecVersion();   // major << 8 | minor
        a.stride = (v && v < 0x205u) ? 0x80u : 0xC0u;
        up(0x3103u, 0x0E, 0x0E); up(0x3103u, 0x80, 0x80); h.ms(2); up(0x3103u, 0x40, 0x40); h.ms(2);
        up(0x312Au, 0x10, 0x00); up(0x3029u, 0xF0, 0x80); up(0x3001u, 0x80, 0x80); up(0x3001u, 0x40, 0x40); h.ms(11);
        up(0x3001u, 0x40, 0x00); up(0x3132u, 0xF0, 0x00); up(0x3140u, 0x1F, 0x15); up(0x3141u, 0x1F, 0x15);
        up(0x30DDu, 0xC0, 0x80); up(0x345Bu, 0x02, 0x02); up(0x31E1u, 0xFF, 0x14); up(0x31DFu, 0x1F, 0x08);
        // microphone request timing and filters are left alone: Mic::init() sets them
        up(0x30E2u, 0xC0, 0xC0);               // surge protection for both channels
        setGain();
        return a.ready = (a.bad == 0 && gainIsSafe());
    }

    void setGain() { up(0x30D3u, 0x3F, uint8_t(0x20u | a.gain)); up(0x30D6u, 0x3F, uint8_t(0x20u | a.gain)); }
    bool gainIsSafe() {
        return a.gain >= kGainLoudest && a.gain <= kGainQuietest && is(0x30D3u, 0x3F, uint8_t(0x20u | a.gain)) &&
               is(0x30D6u, 0x3F, uint8_t(0x20u | a.gain));
    }
    void louder(int steps) {
        const int g = int(a.gain) - steps;
        a.gain = g < int(kGainLoudest) ? kGainLoudest : g > int(kGainQuietest) ? kGainQuietest : uint32_t(g);
        if (a.ready) setGain();
    }
    int decibelsTimes10() const { return 60 - int(a.gain) * 15; }

    // ---- digital block ----
    uint32_t p(uint32_t ch, uint32_t off) const { return 0x400u + ch * a.stride + off; }
    void mute(bool on) { for (uint32_t c = 0; c < 2u; c++) set(h, kRxMacro, p(c, 0x00u), 0x10u, on ? 0x10u : 0u); }
    void digitalOn() {
        set(h, kRxMacro, 0x180u, 0xFFu, 0x05u); set(h, kRxMacro, 0x188u, 0xFFu, 0x06u); // left <- RX0, right <- RX1
        set(h, kRxMacro, 0x184u, 0xFFu, 0x00u); set(h, kRxMacro, 0x18Cu, 0xFFu, 0x00u);
        for (uint32_t c = 0; c < 2u; c++) {
            set(h, kRxMacro, p(c, 0x00u), 0x1Fu, 0x14u);                               // 48 kHz, muted
            set(h, kRxMacro, p(c, 0x34u), 0x07u, 0x02u);                               // output delay
            set(h, kRxMacro, p(c, 0x40u), 0x01u, 0x01u);                               // modulator clock
            set(h, kRxMacro, p(c, 0x0Cu), 0x03u, 0x03u);
            set(h, kRxMacro, c ? 0x3Cu : 0x28u, 0x80u, 0x80u);
            set(h, kRxMacro, c ? 0x85Cu : 0x81Cu, 0x20u, 0x00u);
            set(h, kRxMacro, p(c, 0x10u), 0x03u, 0x03u);
        }
        set(h, kRxMacro, 0x200u, 1u, 1u); h.wr(kRxMacro, 0x220u, 0xC0u); set(h, kRxMacro, 0x21Cu, 0x0Fu, 0u);
        set(h, kRxMacro, 0x20Cu, 0x3Fu, 0x1Cu); set(h, kRxMacro, 0x208u, 0x07u, 0u);
        for (uint32_t c = 0; c < 2u; c++) {
            set(h, kRxMacro, p(c, 0x04u), 0x4Au, 0x48u);                               // supply tracking, look-ahead; no compander
            set(h, kRxMacro, p(c, 0x08u), 0x01u, 0x01u);
            set(h, kRxMacro, p(c, 0x00u), 0x20u, 0x20u);                               // clock on, still muted
            h.us(50);
            h.wr(kRxMacro, p(c, 0x14u), kDigitalGain);
        }
    }
    void digitalOff() {
        mute(true);
        for (uint32_t c = 0; c < 2u; c++) {
            set(h, kRxMacro, p(c, 0x40u), 0x01u, 0u); set(h, kRxMacro, p(c, 0x00u), 0x20u, 0u);
            set(h, kRxMacro, p(c, 0x00u), 0x40u, 0x40u); set(h, kRxMacro, p(c, 0x00u), 0x40u, 0u);
            set(h, kRxMacro, p(c, 0x04u), 0x48u, 0u);
        }
        set(h, kRxMacro, 0x200u, 1u, 0u);
        set(h, kRxMacro, 0x180u, 0xFFu, 0u); set(h, kRxMacro, 0x188u, 0xFFu, 0u);
    }

    // ---- audio bus: port 1 = left+right, port 2 = supply tracking (device tree: swr1) ----
    bool ports(bool on) {
        struct Port { uint32_t interval, hctrl, lane, words, channels; };
        static const Port kPort[2] = { { 0x03u, 0xF0u, 1u, 1u, 3u }, { 0x1Fu, 0x63u, 0u, 7u, 1u } };
        const uint32_t next = (h.rd(kRxBus, 0x104Cu) & 1u) ^ 1u, m = next * 0x40u;
        const uint16_t s = uint16_t(next * 0x10u);
        bool ok = true;
        for (uint32_t i = 0; i < 2u; i++) {
            const Port &q = kPort[i];
            const uint32_t b = 0x1124u + 0x100u * i;
            h.wr(kRxBus, b + m, q.interval);
            h.wr(kRxBus, b + 0x04u + m, q.lane);
            h.wr(kRxBus, b + 0x08u, q.words);
            h.wr(kRxBus, b + 0x10u + m, q.hctrl);
            const uint16_t d = uint16_t(0x100u * (i + 1u));
            uint8_t v = 0;
            ok = h.busRead(kRxBus, a.rx, uint16_t(d + 2u), &v) && h.busWrite(kRxBus, a.rx, uint16_t(d + 2u), uint8_t(v & 0xF0u)) && ok;
            ok = h.busWrite(kRxBus, a.rx, uint16_t(d + 3u), uint8_t(q.words)) && ok;
            ok = h.busWrite(kRxBus, a.rx, uint16_t(d + 0x22u + s), uint8_t(q.interval)) && ok;
            ok = h.busWrite(kRxBus, a.rx, uint16_t(d + 0x24u + s), 0u) && ok;
            ok = h.busWrite(kRxBus, a.rx, uint16_t(d + 0x28u + s), uint8_t(q.lane)) && ok;
            ok = h.busWrite(kRxBus, a.rx, uint16_t(d + 0x20u + s), uint8_t(on ? q.channels : 0u)) && ok;
            h.wr(kRxBus, b + m, q.interval | (on ? q.channels << 24 : 0u));
        }
        return h.bankSwitch(kRxBus) && ok;
    }

    // ---- amplifier supplies: wcd_clsh_v3_state_hph_l/_r in mode CLS_AB_LOHIFI, called once per channel ----
    void supplyOn() {
        up(0x3008u, 0x02, 0x00);
        up(0x3008u, 0x04, 0x04); up(0x30A8u, 0xF0, 0x80);
        up(0x30AFu, 0xE0, 0xA0); h.us(110); up(0x3099u, 0x02, 0x02); up(0x3098u, 0xFF, 0x1C);
        up(0x3138u, 0x20, 0x20); up(0x30BFu, 0xF0, 0xC0); up(0x30D1u, 0x0E, 0x02);
        if (++a.fly == 1u) { up(0x30A5u, 0xE0, 0xE0); up(0x3008u, 0x40, 0x40); h.us(110); up(0x30AFu, 0xE0, 0xE0); h.us(550); }
        up(0x30C7u, 0x0F, 0x0A); up(0x30C7u, 0xF0, 0xA0); h.us(110);
        up(0x3008u, 0x08, 0x08);
        if (++a.buck == 1u) { up(0x3008u, 0x80, 0x80); h.us(510); up(0x3098u, 0xFF, 0x3A); h.us(550); }
        up(0x3009u, 0x0C, 0x04);
    }
    void supplyOff() {
        up(0x3009u, 0x0C, 0x00);
        if (a.fly && --a.fly == 0u) { up(0x30A5u, 0xE0, 0xE0); up(0x3008u, 0x40, 0x00); h.us(110); up(0x30AFu, 0xE0, 0xE0); h.us(550); }
        if (a.buck && --a.buck == 0u) { up(0x3008u, 0x80, 0x00); h.us(510); up(0x3098u, 0xFF, 0x3A); h.us(550); }
        up(0x3138u, 0x20, 0x00); up(0x30BFu, 0xF0, 0x80); up(0x30D1u, 0x0E, 0x06);
        up(0x3008u, 0x04, 0x00); up(0x30A8u, 0xF0, 0x70); up(0x3008u, 0x08, 0x00);
    }

    // Call while the sound processor already delivers samples. False: nothing audible was switched on, chip must be reset
    bool start() {
        if (!a.ready) return false;
        a.bad = 0;
        h.say("a digital path, muted"); digitalOn();
        h.say("b audio bus ports"); if (!ports(true)) return false;
        h.ms(5);
        h.say("c converter clocks and converters");
        up(0x3408u, 0x01, 0x01); up(0x3008u, 0x01, 0x01);
        up(0x340Du, 0x40, 0x00); up(0x340Eu, 0x40, 0x00); up(0x340Fu, 0x40, 0x00);
        up(0x3408u, 0x02, 0x02); up(0x3128u, 0x10, 0x10);
        up(0x3409u, 0x01, 0x01); up(0x344Eu, 0x04, 0x04); up(0x30D9u, 0x80, 0x00);
        up(0x3409u, 0x02, 0x02); up(0x344Eu, 0x08, 0x08);
        up(0x3133u, 0x1F, 0x02); up(0x3414u, 0x02, 0x00); up(0x3136u, 0x1F, 0x02); up(0x3414u, 0x01, 0x00);
        setGain();
        h.say("d amplifier supplies");
        for (uint32_t c = 0; c < 2u; c++) {
            supplyOn();
            up(0x3009u, 0x0C, 0x08); up(0x3009u, c ? 0x10 : 0x20, c ? 0x10 : 0x20); up(0x3009u, 0x0C, 0x04); h.us(110);
            up(c ? 0x3466u : 0x3465u, 0x07, 0x03);     // stops the amplifier by itself if the samples stop
        }
        if (a.bad || !gainIsSafe()) return false;
        h.say("e amplifier on, still muted");
        a.on = true;
        up(0x3009u, 0xC0, 0xC0); h.ms(21);
        up(0x313Au, 0x02, 0x02); up(0x3008u, 0x02, 0x02);
        if (a.bad || !gainIsSafe()) return false;
        mute(false);
        h.say("f sound on");
        return true;
    }

    // Reverse order. False: not everything was confirmed, chip must be reset
    bool stop() {
        a.bad = 0;
        digitalMuteAndWait();
        up(0x3009u, 0xC0, 0x00); h.ms(22);
        if (a.bad) return false;                       // never take the supplies away: kill() tries again, then resets
        a.on = false;
        for (uint32_t c = 0; c < 2u; c++) {
            up(0x3009u, c ? 0x10 : 0x20, 0x00); up(c ? 0x3466u : 0x3465u, 0x07, 0x00); supplyOff();
        }
        up(0x3133u, 0x1F, 0x01); up(0x3136u, 0x1F, 0x01);
        up(0x3409u, 0x03, 0x00); up(0x344Eu, 0x0C, 0x00);
        up(0x3008u, 0xC1, 0x00); up(0x3408u, 0x03, 0x00);
        const bool ok = ports(false);
        digitalOff();
        return ok && !a.bad;
    }
    void digitalMuteAndWait() { mute(true); h.ms(21); }

    // Chip into reset: always possible, even if the buses do not answer
    void kill() {
        if (!a.stride) { a.ready = false; park(h); return; } // power-up failed early: nothing was configured yet
        mute(true); h.ms(2);
        if (a.on) { up(0x3009u, 0xC0, 0x00); h.ms(5); }
        a.on = a.ready = false;
        park(h);
        digitalOff();
    }
};
} // namespace x1e_jack
