// SPDX-License-Identifier: BSD-2-Clause-Patent
// Headphone jack, part 3: what is plugged in, and the headset microphone (ADC2 on AMIC2, MIC BIAS2 at 1.8 V).
// Written after the register sequences of Linux wcd938x.c, wcd-mbhc-v2.c, lpass-tx-macro.c, qcom.c, the ALSA UCM files and
// the board values in the Linux file x1e80100-medion-sprchrgd-14-s1.dts (headset below 1700 mV, headphones below 50 mV, TX port 1 -> bus port 2).
#pragma once
#include "X1EHeadphones.h"

namespace x1e_jack {
enum PlugType : uint32_t { kNothing = 0, kHeadphones = 1, kHeadset = 2 };
struct PlugState { uint32_t type, events, failed, tries; uint8_t raw; int32_t mv; };

template <class Hw> struct Plug {
    Phones<Hw> &p; PlugState &s;

    // wcd_mbhc_initialise: arm the switch inside the socket, waiting for "plugged in"
    bool init() {
        s = {};
        p.a.bad = 0;
        p.up(0x31B1u, 0x1F, 0x08);                          // 2 uA on the switch contact
        p.up(0x3014u, 0x80, 0x00);
        p.up(0x3014u, 0x18, 0x18); p.up(0x3014u, 0x05, 0x05); // both contacts normally open
        p.up(0x3122u, 0x0F, 0x06); p.up(0x3120u, 0x03, 0x02); // 96 ms debounce
        p.up(0x3015u, 0x01, 0x01); p.up(0x3120u, 0x80, 0x80); // bias and clock of the detector
        p.up(0x3121u, 0x03, 0x02);
        p.up(0x3023u, 0x3F, 0x10);                          // microphone supply 1.8 V, still off
        for (uint16_t r = 0x3474u; r <= 0x3476u; r++) p.up(r, 0xFF, 0x00);
        (void)ack(0xFFu);
        p.up(0x346Bu, 0x10, 0x00);
        p.up(0x3014u, 0x20, 0x20); p.up(0x3014u, 0x80, 0x80);
        return p.a.bad == 0;
    }
    bool ack(uint8_t bits) {
        if (p.h.busWrite(kTxBus, p.a.tx, 0x3471u, bits)) return true;
        p.a.bad++;
        return false;
    }

    // Call regularly. True: s.type may have changed. s.failed counts polls in a row without an answer from the chip
    bool poll() {
        uint8_t v = 0, m = 0;
        if (!p.h.busRead(kTxBus, p.a.tx, 0x346Eu, &v)) { s.failed++; return false; }
        if (!(v & 0x10u)) { s.failed = 0; return false; }
        if (!p.h.busRead(kTxBus, p.a.tx, 0x3014u, &m)) { s.failed++; return false; }
        // until it is acknowledged the event stays pending, so a failed access is simply tried again
        const uint8_t turned = uint8_t(m ^ 0x20u);
        if (!ack(0x10u)) { s.failed++; return false; }
        bool ok = false;
        for (uint32_t i = 0; i < 5u && !ok; i++) ok = p.h.busWrite(kTxBus, p.a.tx, 0x3014u, turned);
        if (!ok) { s.failed = 100u; return false; }         // the detector would miss the next change: start the chip again
        s.failed = 0; s.events++;
        s.type = (m & 0x20u) ? classify() : uint32_t(kNothing);
        return true;
    }

    // Voltage on the microphone contact, with the microphone supply on
    int measure() {
        uint8_t v = 0;
        p.up(0x3015u, 0x06, 0x00); p.up(0x3120u, 0x10, 0x10); p.up(0x3120u, 0x08, 0x00); p.up(0x3015u, 0x80, 0x00);
        p.up(0x3121u, 0x70, 0x10); p.up(0x3015u, 0x80, 0x80); p.up(0x3120u, 0x08, 0x08);
        p.h.ms(10);
        const bool ok = p.h.busRead(kTxBus, p.a.tx, 0x3126u, &v);
        p.up(0x3120u, 0x08, 0x00);
        s.raw = v;
        return ok ? int(v) * 125 / 10 : -1;
    }
    static uint32_t typeOf(int mv) { return mv >= 50 && mv <= 1700 ? uint32_t(kHeadset) : uint32_t(kHeadphones); }

    uint32_t classify() {
        p.a.bad = 0;
        p.up(0x30D2u, 0x50, 0x00); p.up(0x3120u, 0x04, 0x00);
        p.up(0x3024u, 0x1C, 0x10); p.up(0x3024u, 0x80, 0x80);
        supply(true);
        p.h.ms(200);
        // three equal answers in a row; a plug pushed in slowly gives wrong ones first. Unclear = headphones: sound works anyway
        uint32_t last = kNothing, same = 0;
        for (s.tries = 0; s.tries < 15u && same < 3u; s.tries++) {
            s.mv = measure();
            const uint32_t t = typeOf(s.mv);
            const bool sure = s.mv >= 0 && s.mv <= 1700;
            same = !sure ? 0 : t == last ? same + 1u : 1u;
            last = t;
            if (same < 3u) p.h.ms(60);
        }
        supply(false);
        p.up(0x3120u, 0x18, 0x00); p.up(0x3015u, 0xF0, 0x00); p.up(0x3121u, 0x70, 0x00);
        p.up(0x30D2u, 0x50, 0x50);
        return same >= 3u && !p.a.bad ? last : uint32_t(kHeadphones);
    }

    // MIC BIAS2 with the clocks it needs
    void supply(bool on) {
        if (on) {
            p.up(0x3409u, 0xF0, 0xF0); p.up(0x3408u, 0x10, 0x10); p.up(0x3417u, 0x01, 0x01);
            p.up(0x3023u, 0xC0, 0x40); p.h.ms(2);
        } else {
            p.up(0x3023u, 0xC0, 0x00);
            p.up(0x3417u, 0x01, 0x00); p.up(0x3408u, 0x18, 0x00); p.up(0x3409u, 0xF0, 0x00);
        }
    }
};

template <class Hw> struct Mic {
    Phones<Hw> &p; Plug<Hw> &d;

    // the part of wcd938x_io_init that Phones::init() leaves out
    bool init() {
        p.a.bad = 0;
        static const uint8_t kReq[5] = { 0x55, 0x44, 0x11, 0x00, 0x00 };
        for (uint32_t i = 0; i < 5u; i++) p.up(uint16_t(0x34D0u + i), 0xFF, kReq[i]);
        p.up(0x306Eu, 0xE0, 0xE0);
        // tx_macro_component_probe: clock of the two bus microphone inputs. Without it only zeros arrive
        p.h.wr(kTxMacro, 0x0D0u, 0u); p.h.wr(kTxMacro, 0x0D4u, 0u);
        set(p.h, kTxMacro, 0x42Cu, 0x3Fu, 0x0Au);
        return p.a.bad == 0;
    }

    // bus port 2 <- chip port 1, channel 2 (ADC2)
    bool port(bool on) {
        Hw &h = p.h;
        const uint32_t next = (h.rd(kTxBus, 0x104Cu) & 1u) ^ 1u, m = next * 0x40u, b = 0x1224u;
        const uint16_t d = 0x100u, s = uint16_t(next * 0x10u);
        const uint8_t dev = p.a.tx;
        uint8_t v = 0;
        h.wr(kTxBus, b + m, 0x0101u);                       // offset 1, every second slot
        h.wr(kTxBus, b + 0x04u + m, 0u);
        h.wr(kTxBus, b + 0x08u, 0u);
        h.wr(kTxBus, b + 0x10u + m, 0xF0u);
        bool ok = h.busRead(kTxBus, dev, uint16_t(d + 2u), &v) && h.busWrite(kTxBus, dev, uint16_t(d + 2u), uint8_t(v & 0xF0u));
        ok = h.busWrite(kTxBus, dev, uint16_t(d + 3u), 0u) && ok;
        ok = h.busWrite(kTxBus, dev, uint16_t(d + 0x22u + s), 1u) && ok;
        ok = h.busWrite(kTxBus, dev, uint16_t(d + 0x24u + s), 1u) && ok;
        ok = h.busWrite(kTxBus, dev, uint16_t(d + 0x28u + s), 0u) && ok;
        ok = h.busWrite(kTxBus, dev, uint16_t(d + 0x20u + s), on ? 2u : 0u) && ok;
        h.wr(kTxBus, b + m, 0x0101u | (on ? 2u << 24 : 0u));
        return h.bankSwitch(kTxBus) && ok;
    }

    void digitalMute(bool on) { set(p.h, kTxMacro, 0x400u, 0x10u, on ? 0x10u : 0u); }
    void highPass(uint32_t cut) {
        set(p.h, kTxMacro, 0x404u, 0x60u, cut << 5);
        set(p.h, kTxMacro, 0x418u, 3u, 2u); set(p.h, kTxMacro, 0x418u, 3u, 1u);
    }

    // Call while the sound processor already waits for samples. False: call stop()
    bool start() {
        Hw &h = p.h;
        p.a.bad = 0;
        set(h, kTxMacro, 0x400u, 0x1Fu, 0x14u);             // 48 kHz, muted
        set(h, kTxMacro, 0x104u, 3u, 1u); set(h, kTxMacro, 0x100u, 0x0Fu, 2u); set(h, kTxMacro, 0x404u, 0x86u, 0u);
        const bool ok = port(true);
        d.supply(true);
        p.up(0x3127u, 0x90, 0x00);                          // ADC2 listens to AMIC2, no HDR
        p.up(0x300Fu, 0x1F, 0x00);
        p.up(0x3457u, 0x03, 0x02); p.up(0x300Fu, 0x20, 0x20);
        p.up(0x3410u, 0xF0, 0x30); p.up(0x3409u, 0x20, 0x20); p.up(0x300Fu, 0x20, 0x00);
        p.up(0x3408u, 0x18, 0x18); p.up(0x3405u, 0xFF, 0x00);
        if (!ok || p.a.bad) return false;
        set(h, kTxMacro, 0x400u, 0x20u, 0x20u);
        highPass(2u); h.ms(6);                              // settle quickly at 150 Hz, then down to 4 Hz
        h.wr(kTxMacro, 0x40Cu, 26u);                        // +26 dB, as Linux sets it
        h.ms(100); digitalMute(false);
        h.ms(200); highPass(0u);
        return true;
    }
    bool stop() {
        p.a.bad = 0;
        digitalMute(true);
        p.up(0x3410u, 0xF0, 0x00); d.supply(false);
        const bool ok = port(false);
        set(p.h, kTxMacro, 0x400u, 0x20u, 0u); set(p.h, kTxMacro, 0x100u, 0x0Fu, 0u);
        return ok && !p.a.bad;
    }
};
} // namespace x1e_jack
