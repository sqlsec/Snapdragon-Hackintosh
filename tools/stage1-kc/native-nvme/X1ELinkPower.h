// SPDX-License-Identifier: BSD-2-Clause-Patent
// PCIe link sleep (ASPM L1) between a root port and its device, SSD power state table (NVMe APST).
// Written from the PCIe and NVMe specifications. Pure logic, see test_link_power.cpp.
#pragma once
#include <stdint.h>

namespace linkpower {
static constexpr uint32_t kParfPmCtrl = 0x20u, kParfNoL1 = 1u << 5;         // Qualcomm wrapper: "request not to enter L1"
static constexpr uint32_t kParfCntL1 = 0xc0cu, kParfCntL11 = 0xc84u, kParfCntL12 = 0xc88u;
static constexpr uint32_t kSubAspm = 0xcu;                                   // L1SS control 1: ASPM L1.2 and L1.1

template <class M> uint32_t findCap(const M &m, uint32_t id) {
    if (!((m.r32(4u) >> 16) & 0x10u)) return 0;
    uint32_t p = m.r32(0x34u) & 0xfcu;
    for (int i = 0; p >= 0x40u && i < 48; i++) { const uint32_t h = m.r32(p); if ((h & 0xffu) == id) return p; p = (h >> 8) & 0xfcu; }
    return 0;
}
template <class M> uint32_t findExt(const M &m, uint32_t id) {
    uint32_t p = 0x100u;
    for (int i = 0; p >= 0x100u && p < 0xf00u && i < 48; i++) {
        const uint32_t h = m.r32(p);
        if (!h || h == 0xffffffffu) return 0;
        if ((h & 0xffffu) == id) return p;
        p = (h >> 20) & 0xffcu;
    }
    return 0;
}
struct Link {
    bool known = false;
    uint32_t rpCap = 0, epCap = 0, rpSub = 0, epSub = 0, rpLink = 0, epLink = 0;
    uint32_t rpCtl0 = 0, epCtl0 = 0, rpSub0 = 0, epSub0 = 0, parf0 = 0;     // what the firmware left
    int level = 0;

    template <class M> bool look(const M &rp, const M &ep, const M &parf) {
        if (known) return true;
        const uint32_t id = ep.r32(0);
        if (!id || id == 0xffffffffu) return false;
        rpCap = findCap(rp, 0x10u); epCap = findCap(ep, 0x10u);
        if (!rpCap || !epCap) return false;
        rpSub = findExt(rp, 0x1eu); epSub = findExt(ep, 0x1eu);
        rpLink = rp.r32(rpCap + 0xcu); epLink = ep.r32(epCap + 0xcu);
        rpCtl0 = rp.r32(rpCap + 0x10u) & 0xffffu; epCtl0 = ep.r32(epCap + 0x10u) & 0xffffu;
        rpSub0 = rpSub ? rp.r32(rpSub + 8u) : 0; epSub0 = epSub ? ep.r32(epSub + 8u) : 0;
        parf0 = parf.r32(kParfPmCtrl);
        return known = true;
    }
    bool deepReady() const { return rpSub && epSub && (rpSub0 & kSubAspm) && (rpSub0 & kSubAspm) == (epSub0 & kSubAspm); }
    // status half is written as 0: its set bits are write-one-to-clear
    template <class M> static void ctl(const M &m, uint32_t cap, uint32_t base, uint32_t aspm) { m.w32(cap + 0x10u, (base & 0xfffcu) | aspm); }

    // 0 off, 1 L1, 2 L1 with the substates the firmware prepared. Returns the level reached, negative on refusal. Nobody may use the device meanwhile.
    template <class M> int set(const M &rp, const M &ep, const M &parf, int want) {
        if (want < 0 || want > 2 || !look(rp, ep, parf)) return -1;
        if (want && (!(rpLink & 0x800u) || !(epLink & 0x800u))) return -2;   // one end cannot do L1
        const uint32_t rc = rp.r32(rpCap + 0x10u), ec = ep.r32(epCap + 0x10u);
        if (rc == 0xffffffffu || ec == 0xffffffffu) return -3;
        ctl(ep, epCap, ec, 0u); ctl(rp, rpCap, rc, 0u);                      // device first when switching off
        level = 0;
        if (!want) { parf.w32(kParfPmCtrl, parf0); return 0; }
        if (want == 2 && !deepReady()) want = 1;
        const uint32_t sub = want == 2 ? kSubAspm : 0u;                      // substates may only change while L1 is off
        if (epSub) ep.w32(epSub + 8u, (epSub0 & ~kSubAspm) | (epSub0 & sub));
        if (rpSub) rp.w32(rpSub + 8u, (rpSub0 & ~kSubAspm) | (rpSub0 & sub));
        parf.w32(kParfPmCtrl, parf0 & ~kParfNoL1);
        ctl(rp, rpCap, rc, 2u); ctl(ep, epCap, ec, 2u);                      // root port first when switching on
        if ((rp.r32(rpCap + 0x10u) & 3u) != 2u || (ep.r32(epCap + 0x10u) & 3u) != 2u) {
            ctl(ep, epCap, ec, 0u); ctl(rp, rpCap, rc, 0u); parf.w32(kParfPmCtrl, parf0);
            return -4;
        }
        return level = want;
    }
};

// NVMe autonomous power state transitions from the Identify Controller page. Returns how many sleep states are used.
static inline int apstTable(const uint8_t *id, uint64_t table[32], uint32_t maxLatencyUs) {
    for (int i = 0; i < 32; i++) table[i] = 0;
    const int last = id[263];
    if (!(id[265] & 1u) || last > 31) return 0;
    uint64_t target = 0; int used = 0;
    for (int s = last; s >= 0; s--) {
        table[s] = target;                                                   // from state s: the next deeper sleep state after its idle time
        const uint8_t *d = id + 2048 + 32 * s;
        if (!(d[3] & 2u)) continue;                                          // operational state
        const uint64_t lat = uint64_t(d[4] | d[5] << 8 | d[6] << 16 | uint32_t(d[7]) << 24) + (d[8] | d[9] << 8 | d[10] << 16 | uint32_t(d[11]) << 24);
        if (lat > maxLatencyUs) continue;
        uint64_t ms = lat * 50u / 1000u;                                     // idle at least 50 times the wake-up cost
        if (ms < 100u) ms = 100u; if (ms > 0xffffffu) ms = 0xffffffu;
        target = uint64_t(s) << 3 | ms << 8; used++;
    }
    return used;
}

} // namespace linkpower
