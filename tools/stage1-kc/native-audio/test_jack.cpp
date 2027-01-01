// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for X1EJack.h, X1EHeadphones.h and X1EHeadset.h against simulated hardware.
//   g++ -std=c++17 -Wall -Wno-misleading-indentation -g -O1 -fsanitize=address,undefined test_jack.cpp -o /tmp/t && /tmp/t
// The simulation stops at any access to a block without clock, any unknown register and any wrong order: amplifier on before
// its supplies or while unmuted, supplies off under a running amplifier, louder than the limit. Every single bus access is
// then made to fail once, and the amplifier has to be off at the end each time.
#include "X1EHeadset.h"
#include <cstdio>
#include <cstdlib>
#include <map>
using namespace x1e_jack;
struct Sim {
    std::map<uint64_t, uint32_t> reg; bool vt = true, up = true, chip = true, rxClk = false, flaky = false; int opened = 0, writes = 0, n = 0; bool busOn[2] = {}, pulsed[2] = {};
    uint8_t c[0x4000] = {}, sl[0x600] = {}; int failAt = 0, acc = 0, slept = 0, stuckGain = 0; uint32_t ver = 0x208; bool amp = false, everAmp = false; uint32_t loudest = 99;
    uint8_t txsl[0x600] = {}; bool plugged = false, cond = false; int volts = 1000, wobble = 0;
    void plug(bool in) { plugged = in; edge(); }
    void edge() { bool n = (c[0x3014] & 0x80) && ((c[0x3014] & 0x20) ? plugged : !plugged); if (n && !cond) c[0x346E] |= 0x10; cond = n; }
    bool micLive() { uint32_t k = m(kTxBus, 0x104C) & 1; return (m(kTxBus, 0x1224 + k * 0x40) == 0x02000101u) && txsl[0x120 + k * 0x10] == 2 && txsl[0x122 + k * 0x10] == 1 && txsl[0x124 + k * 0x10] == 1
        && (c[0x3023] & 0xC0) == 0x40 && (c[0x3023] & 0x3F) == 0x10 && (c[0x3410] & 0xF0) == 0x30 && (c[0x3409] & 0x20) && (c[0x3408] & 0x18) == 0x18 && !(c[0x300F] & 0x20) && !(c[0x3127] & 0x90)
        && (m(kTxMacro, 0x400) & 0x3F) == 0x24 && (m(kTxMacro, 0x100) & 15) == 2 && (m(kTxMacro, 0x104) & 3) == 1 && !(m(kTxMacro, 0x404) & 0xE6) && m(kTxMacro, 0x40C) == 26 && m(kVaMacro, 0xD0) == 0xCC && m(kVaMacro, 0xD4) == 0xCC && m(kVaMacro, 0xD8) == 0xCC && m(kVaMacro, 8) == 1 && !m(kTxMacro, 0xD0) && !m(kTxMacro, 0xD4) && (m(kTxMacro, 0x42C) & 0x3F) == 0x0A && !(c[0x300F] & 0x80); }
    bool micOff() { uint32_t k = m(kTxBus, 0x104C) & 1; return !(m(kTxBus, 0x1224 + k * 0x40) >> 24) && !txsl[0x120 + k * 0x10] && !(c[0x3023] & 0xC0) && !(c[0x3409] & 0xF0) && (m(kTxMacro, 0x400) & 0x30) == 0x10; }
    uint32_t &m(Block b, uint32_t o) { return reg[(uint64_t(b) << 32) | o]; }
    void bad(const char *t, Block b, uint32_t o) { printf("BAD %s block %u offset %#x\n", t, b, o); exit(1); }
    bool ready() { return up; }
    bool vote(uint32_t id) { if (id == 0x312) { rxClk = vt; return vt; } return false; }
    bool open(Block) { opened++; return true; }
    void check(Block b, uint32_t o, bool w) {
        if (!rxClk || opened < kBlocks) bad("not ready", b, o);
        if ((o & 3) || o >= kSize[b]) bad("range", b, o);
        if (b == kRxBus && !((m(kRxMacro, 0x108) & 1) && (m(kRxMacro, 0x100) & 3) == 3 && (m(kRxMacro, 0x104) & 1))) bad("bus without clock", b, o);
        if (b == kTxBus && !((m(kTxMacro, 0x8) & 1) && (m(kTxMacro, 0) & 1) && (m(kTxMacro, 4) & 1))) bad("bus without clock", b, o);
        if (!w) return;
        writes++;
        bool ok = b == kPin191 ? o <= 4 : b == kLpi ? (o % 0x1000 == 0 && o <= 0x5000) : b == kSlew ? o == 0xA000 : b == kRxMacro ? ((o >= 0x100 && o <= 0x108) || (o >= 0x180 && o <= 0x18C) || (o >= 0x200 && o <= 0x220) || o == 0x28 || o == 0x3C || o == 0x81C || o == 0x85C || (o >= 0x400 && o <= 0x440) || (o >= 0x4C0 && o <= 0x500 && ver >= 0x205) || (o >= 0x480 && o <= 0x4C0 && ver < 0x205))
                : b == kTxMacro ? (o <= 8 || o == 0x90 || o == 0xD0 || o == 0xD4 || o == 0x42C || o == 0x100 || o == 0x104 || o == 0x400 || o == 0x404 || o == 0x40C || o == 0x418) : b == kVaMacro ? (o == 8 || o == 0xD0 || o == 0xD4 || o == 0xD8) : b == kAudioCc ? o == 0xA0 : b == kLpassCc ? o == 0xC010 : b == kRxBus ? ((o >= 0x1124 && o <= 0x1174) || (o >= 0x1224 && o <= 0x1274)) : b == kTxBus ? (o >= 0x1224 && o <= 0x1274) : false;
        if (!ok) bad("write not allowed", b, o);
    }
    uint32_t rd(Block b, uint32_t o) {
        check(b, o, false);
        if (b == kRxBus || b == kTxBus) {
            bool rx = b == kRxBus, on = busOn[!rx] && chip && (m(kPin191, 4) & 2);
            if (o == 0) return 0x02000000; if (o == 0x104C) return m(b, o); if (o == 0x5064) return busOn[!rx]; if (o == 0x1090) return on ? 1u << 2 : 0;
            // address 2 u 0217 010d 00: lo bytes = [ver|unique, mfg hi, mfg lo, part hi], hi = [part lo, class]
            if (o == 0x538) return on ? (0x20u | (rx ? 4 : 3)) | 0x02u << 8 | 0x17u << 16 | 0x01u << 24 : 0; if (o == 0x53c) return on ? 0x000du : 0;
            bad("bus read", b, o);
        }
        return m(b, o);
    }
    void wr(Block b, uint32_t o, uint32_t v) {
        check(b, o, true);
        if ((b == kAudioCc || b == kLpassCc) && (m(b, o) & 2) && !(v & 2)) pulsed[b == kLpassCc] = true;
        if (b == kSlew && ((v ^ m(b, o)) & ~0x3F3Fu)) bad("foreign slew bits", b, o);
        m(b, o) = v;
        if (b == kPin191 && o == 4 && !(v & 2)) { amp = false; busReset(); }
        if (b == kRxMacro && amp && (o == 0x400 || o == rp()) && !(v & 0x10)) loud();
    }
    uint32_t rp() { return ver >= 0x205 ? 0x4C0 : 0x480; }
    bool muted() { return (m(kRxMacro, 0x400) & 0x10) && (m(kRxMacro, rp()) & 0x10); }
    void loud() { uint32_t g = c[0x30D3] & 0x1F, r = c[0x30D6] & 0x1F; if (r < g) g = r; if (g < loudest) loudest = g; if (g < kGainLoudest) bad("too loud", kPin191, g); }
    void busReset() { for (auto &x : c) x = 0; for (auto &x : sl) x = 0; for (auto &x : txsl) x = 0; cond = false; c[0x3014] = 0x39; c[0x3015] = 8; c[0x3023] = 0x10; c[0x30D2] = 0x50; c[0x3009] = 0x0C; c[0x30D3] = c[0x30D6] = 0x80; c[0x3401] = 1; c[0x3402] = 2; c[0x3403] = 3; c[0x3404] = 4; c[0x34B0] = 0x0A; }
    uint32_t codecVersion() { return ver; }
    bool fail() { return ++acc == failAt; }
    bool bankSwitch(Block b) { if (b != kRxBus && b != kTxBus) bad("bank", b, 0); if (fail()) return false; m(b, 0x104C) ^= 1; return true; }
    bool live() { uint32_t k = m(kRxBus, 0x104C) & 1; return (m(kRxBus, 0x1124 + k * 0x40) >> 24) == 3 && sl[0x120 + k * 0x10] == 3 && sl[0x128 + k * 0x10] == 1 && sl[0x122 + k * 0x10] == 3 && (m(kRxBus, 0x1224 + k * 0x40) >> 24) == 1 && sl[0x220 + k * 0x10] == 1; }
    bool busWrite(Block b, uint8_t d, uint16_t r, uint8_t v) {
        if (d != 1 || !(m(kPin191, 4) & 2)) bad("write to a chip in reset", b, r);
        if (fail()) return false;
        if (b == kRxBus) { if (r >= 0x600) bad("port", b, r); sl[r] = v; return true; }
        if (r < 0x600) { if (r < 0x100 || r >= 0x140) bad("mic port", b, r); txsl[r] = v; return true; }
        if (r == 0x3471) { c[0x346E] &= ~v; return true; }
        if (r == 0x3014) { c[r] = v; edge(); return true; }
        if (stuckGain && (r == 0x30D3 || r == 0x30D6)) return true;
        if (r >= 0x3000 && r < 0x34D5) {} else bad("chip register", b, r);
        uint8_t old = c[r]; c[r] = v;
        if (r == 0x3009) {
            bool on = v & 0xC0;
            if (on && !amp) { if (!muted() || !live() || (c[0x3008] & 0xC1) != 0xC1 || (v & 0x30) != 0x30 || !(c[0x3465] & 3) || !(c[0x3466] & 3) || !(c[0x30D3] & 0x20) || (c[0x3409] & 3) != 3 || (c[0x3408] & 3) != 3) bad("amplifier too early", b, r); everAmp = true; loud(); }
            if (!on && amp && !muted()) bad("amplifier off while audible", b, r);
            amp = on;
        }
        if (r == 0x3008 && amp && (old & ~v & 0xC1)) bad("supply off under the amplifier", b, r);
        if ((r == 0x30D3 || r == 0x30D6) && amp) loud();
        return true;
    }
    bool busUp(Block b) { int i = b == kTxBus; check(b, 0, false); if (!pulsed[i]) bad("bus without reset", b, 0); return busOn[i] = true; }
    bool busRead(Block b, uint8_t d, uint16_t r, uint8_t *v) { if (d != 1) bad("chip read", b, r); if (b == kRxBus) { if (fail()) return false; *v = sl[r]; return true; } if (fail()) return false; if (r < 0x600) { *v = txsl[r]; return true; }
        if (r == 0x3126) { bool on = (c[0x3023] & 0xC0) == 0x40 && (c[0x3015] & 0x81) == 0x81 && (c[0x3120] & 0x98) == 0x98 && (c[0x3121] & 0x70) == 0x10 && !(c[0x30D2] & 0x50); int u = wobble > 0 && wobble-- ? 3000 : volts; *v = on && plugged ? uint8_t(u * 10 / 125 > 255 ? 255 : u * 10 / 125) : 255; return true; }
        *v = uint8_t(c[r] + (flaky ? n++ : 0)); return true; }
    void us(uint32_t) {} void ms(uint32_t) {} void say(const char *) {}
};
#define T(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); return 1; } } while (0)
int main() {
    {
        Sim s; s.m(kSlew, 0xA000) = 0x00550000; Result r; T(run(s, r)); T(r.step == 9 && r.rx.unique == 4 && r.tx.unique == 3 && r.tx.dev == 1 && r.id[0] == 1 && r.id[4] == 0x0A);
        T((s.m(kSlew, 0xA000) >> 16) == 0x55 && (s.m(kSlew, 0xA000) & 0x3f3f) == 0x1515); T(!(s.m(kPin191, 4) & 2) && !(s.m(kRxMacro, 0x108) & 1) && !(s.m(kTxMacro, 8) & 1));
        T(run(s, r)); }
    { Sim s; s.vt = false; Result r; T(!run(s, r) && s.writes == 0 && s.opened == 0); }
    { Sim s; s.up = false; Result r; T(!run(s, r) && s.writes == 0); }
    { Sim s; s.chip = false; Result r; T(!run(s, r) && r.step == 9 && !r.tx.dev && !(s.m(kPin191, 4) & 2)); }
    { Sim s; s.flaky = true; Result r; T(!run(s, r) && !r.stable); }
    int total = 0;
    for (uint32_t ver : { 0x208u, 0x200u, 0u }) {
        Sim s; s.ver = ver ? ver : 0x208; Result r; Amp a = {}; Phones<Sim> p{ s, a }; if (!ver) s.ver = 0x208;
        T(powerUp(s, r) && p.init(r));
        for (int k = 0; k < 3; k++) { T(p.start() && s.amp && !s.muted() && s.live()); p.louder(2); T(p.stop() && !s.amp && !s.live() && s.muted() && !(s.c[0x3008] & 0xC1) && !(s.c[0x3009] & 0xF0) && !a.buck && !a.fly); if (!k && !total) total = s.acc; }
        p.louder(100); T(a.gain == kGainLoudest && p.decibelsTimes10() == -60); T(p.start()); p.louder(-100); T(a.gain == kGainQuietest && p.decibelsTimes10() == -300); T(p.gainIsSafe());
        p.kill(); T(!s.amp && !(s.m(kPin191, 4) & 2) && s.muted()); T(!p.start()); T(powerUp(s, r) && p.init(r) && p.start() && p.stop()); p.kill();
    }
    { Sim s; s.stuckGain = 1; Result r; Amp a = {}; Phones<Sim> p{ s, a }; T(powerUp(s, r) && !p.init(r) && !p.start() && !s.everAmp); p.kill(); }
    int started = 0;
    for (int f = 1; f <= total + 2; f++) { // every single bus access fails once
        Sim s; s.failAt = f; Result r; Amp a = {}; Phones<Sim> p{ s, a };
        bool ok = powerUp(s, r) && p.init(r) && p.start(); if (ok) { started++; T(s.amp && !s.muted()); if (!p.stop()) p.kill(); } else if (r.step > 1) p.kill();
        T(!s.amp && (s.muted() || !s.everAmp));
    }
    printf("headphones: %d bus accesses, each failed once, amplifier always off at the end (%d of those runs had sound first)\n", total, started);
    // plug detection, headset microphone, everything together
    int all = 0;
    auto life = [&](Sim &s, int volts, uint32_t want) -> int {   // 0 = good, 1 = something failed cleanly, 2 = wrong
        s.volts = volts; Result r; Amp a = {}; PlugState ps = {}; Phones<Sim> p{ s, a }; Plug<Sim> d{ p, ps }; Mic<Sim> mic{ p, d };
        s.m(kVaMacro, 0xD0) = s.m(kVaMacro, 0xD4) = s.m(kVaMacro, 0xD8) = 0xEE; s.m(kVaMacro, 8) = 1;
        s.m(kTxMacro, 0xD0) = s.m(kTxMacro, 0xD4) = 0x0E; s.m(kTxMacro, 0x42C) = 0x25;
        bool good = powerUp(s, r) && p.init(r) && mic.init() && d.init();
        if (good) { p.louder(100); good = p.gainIsSafe() && a.gain == kGainLoudest; }
        for (int k = 0; good && k < 2; k++) {
            if (!s.failAt && (d.poll() || ps.type)) return 2;     // nothing plugged, no event
            s.plug(true); for (int i = 0; i < 4 && !d.poll(); i++) {}
            if (ps.failed >= 100) { good = false; break; }
            if (!s.failAt && (ps.type != want || d.poll())) return 2;
            if (ps.type == kNothing) { good = false; break; }
            if (!s.failAt && ((s.c[0x3023] & 0xC0) || (s.c[0x30D2] & 0x50) != 0x50)) return 2;
            good = p.start(); if (!good) break; if (!s.amp || s.muted()) return 2;
            good = mic.start(); if (!good) { mic.stop(); break; } if (!s.micLive() || !s.amp || !s.live()) return 2;
            good = mic.stop(); if (good && (!s.micOff() || !s.amp || !s.live())) return 2; if (!good) break;
            good = mic.start() && p.stop(); if (!good) break; if (!s.micLive() || s.amp) return 2;
            good = mic.stop(); if (!good) break;
            s.plug(false); for (int i = 0; i < 4 && !d.poll(); i++) {}
            if (ps.failed >= 100) { good = false; break; }
            if (ps.type != kNothing) return 2;
        }
        if (r.step > 1) p.kill();
        if (s.amp || (s.everAmp && !s.muted()) || (r.step > 1 && (s.m(kPin191, 4) & 2))) return 2;
        if (!s.failAt) all = s.acc;
        return good ? 0 : 1;
    };
    { Sim s; T(life(s, 0, kHeadphones) == 0); } { Sim s; T(life(s, 3000, kHeadphones) == 0); } { Sim s; s.wobble = 4; T(life(s, 1200, kHeadset) == 0); }
    { Sim s; s.plugged = true; Result r; Amp a = {}; PlugState ps = {}; Phones<Sim> p{ s, a }; Plug<Sim> d{ p, ps }; T(powerUp(s, r) && p.init(r) && d.init() && d.poll() && ps.type == kHeadset); s.plug(false); T(d.poll() && !ps.type); s.plug(true); T(d.poll() && ps.type == kHeadset); p.kill(); }
    { Sim s; T(life(s, 1200, kHeadset) == 0); }
    int survived = 0;
    for (int f = 1; f <= all; f++) { Sim s; s.failAt = f; int e = life(s, 1200, kHeadset); if (e == 2) printf("failed access %d\n", f); T(e != 2); survived += !e; }
    printf("headset: %d bus accesses, each failed once, always a clean end (%d runs simply went on)\n", all, survived);
    puts("jack test: all cases OK"); return 0;
}
