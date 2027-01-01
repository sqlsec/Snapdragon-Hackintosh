// SPDX-License-Identifier: BSD-2-Clause-Patent
// Three software interrupters for an xHCI controller that has only one in hardware.
// AppleUSBXHCI needs 0 = commands and ports, 1 = transfers, 2 = isochronous transfers. The hardware writes every event into
// a private ring; the event thread sorts them into the three rings AppleUSBXHCI allocated. Pure logic without IOKit, tested
// by test_usb_soft_ir.cpp. Register and TRB layout: xHCI specification, sections 4.9, 5.5.2 and 6.4.
#pragma once
#include <stdint.h>

namespace softir {
static constexpr uint32_t kCount = 3u, kTrbs = 1024u; // AppleUSBXHCIInterrupter: one segment of 0x400 TRBs
struct Trb { uint64_t param; uint32_t status; uint32_t control; };
static_assert(sizeof(Trb) == 16, "TRB size");

struct Ring {
    uint32_t iman, imod, erstsz;
    uint64_t erstba, erdp, base;   // base: DMA address of the segment, from the first ERDP write after a reset
    volatile Trb *va; uint64_t vaFor;
    uint32_t prod, cycle, fresh;
};

struct State {
    Ring ir[kCount];
    volatile Trb *hw; uint64_t hwPhys;
    uint32_t hwIdx, hwCycle, hwReady, gen;

    void controllerReset() { for (auto &r : ir) r.fresh = 1; hwReady = 0; gen++; }
    static uint32_t consumer(const Ring &r) { return uint32_t(((r.erdp & ~0xfULL) - r.base) / 16u); }
    bool usable(uint32_t n) const {
        const Ring &r = ir[n];
        return !r.fresh && r.base && r.va && r.vaFor == r.base && consumer(r) < kTrbs;
    }
    bool pending(uint32_t n) const { return usable(n) && consumer(ir[n]) != ir[n].prod; }
    bool full(uint32_t n) const { return ((ir[n].prod + 1u) % kTrbs) == consumer(ir[n]); }

    // reg: offset inside the 0x20-byte interrupter register set
    uint32_t read32(uint32_t n, uint32_t reg) const {
        const Ring &r = ir[n];
        switch (reg) {
        case 0x00: return (r.iman & 2u) | (pending(n) ? 1u : 0u);
        case 0x04: return r.imod;
        case 0x08: return r.erstsz;
        case 0x10: case 0x18: return uint32_t(read64(n, reg));
        case 0x14: case 0x1c: return uint32_t(read64(n, reg - 4u) >> 32);
        }
        return 0;
    }
    uint64_t read64(uint32_t n, uint32_t reg) const {
        const Ring &r = ir[n];
        if (reg == 0x10) return r.erstba;
        if (reg == 0x18) return r.erdp | (pending(n) ? 8u : 0u);
        return read32(n, reg);
    }
    void write32(uint32_t n, uint32_t reg, uint32_t v) {
        Ring &r = ir[n];
        if (reg == 0x00) r.iman = v & 2u;
        else if (reg == 0x04) r.imod = v;
        else if (reg == 0x08) r.erstsz = v;
    }
    // true: channel 0 was (re)armed, the caller must program the hardware interrupter now
    bool write64(uint32_t n, uint32_t reg, uint64_t v) {
        Ring &r = ir[n];
        if (reg == 0x18) { r.erdp = v & ~0xfULL; return false; }
        if (reg != 0x10) return false;
        r.erstba = v;
        if (r.fresh && r.erdp) { r.base = r.erdp; r.prod = 0; r.cycle = 1; r.fresh = 0; }
        if (n != 0) return false;
        if (!hwReady) {
            for (uint32_t i = 0; i < kTrbs; i++) { hw[i].param = 0; hw[i].status = 0; hw[i].control = 0; }
            hwIdx = 0; hwCycle = 1; hwReady = 1; gen++;
        }
        return true;
    }

    bool peek(Trb *out) const {
        if (!hwReady) return false;
        const uint32_t c = __atomic_load_n(&hw[hwIdx].control, __ATOMIC_ACQUIRE);
        if ((c & 1u) != hwCycle) return false;
        *out = { hw[hwIdx].param, hw[hwIdx].status, c };
        return true;
    }
    // false: no room or ring not mapped yet; the event stays in the hardware ring
    bool deliver(uint32_t n, const Trb &e) {
        if (!usable(n) || full(n)) return false;
        Ring &r = ir[n];
        volatile Trb *t = &r.va[r.prod];
        t->param = e.param; t->status = e.status;
        __atomic_store_n(&t->control, (e.control & ~1u) | r.cycle, __ATOMIC_RELEASE);
        if (++r.prod == kTrbs) { r.prod = 0; r.cycle ^= 1u; }
        if (++hwIdx == kTrbs) { hwIdx = 0; hwCycle ^= 1u; }
        return true;
    }
    uint64_t hwErdp() const { return (hwPhys + hwIdx * 16u) | 8u; }
};

// Which channel AppleUSBXHCI expects an event on. epType: endpoint context type (1 / 5 = isochronous).
static inline uint32_t route(uint32_t control, uint32_t epType) {
    if (((control >> 10) & 0x3fu) != 32u) return 0;
    return (epType == 1u || epType == 5u) ? 2u : 1u;
}

// Transfer TRBs name an interrupter (status bits 22..31). The hardware has only number 0, so clear the field in every TRB
// the hardware has not seen yet, right before the doorbell. Events are routed by endpoint type, never by this field.
// Mem: rd32(phys), rd64(phys), wr32(phys, value).
struct Retag {
    uint64_t cur, ctxDeq; uint32_t cycle, set;
    // ctxDeq: TR dequeue pointer of the output endpoint context; epState: 1 = running (then the pointer is stale)
    template <class Mem> uint32_t doorbell(Mem &m, uint64_t deq, uint32_t epState, uint32_t *changed) {
        if (!set || epState != 1u || deq != ctxDeq) { cur = deq & ~0xfULL; cycle = uint32_t(deq & 1u); ctxDeq = deq; set = 1; }
        uint32_t seen = 0; *changed = 0;
        for (uint32_t i = 0; i < 8192u && cur; i++) {
            const uint32_t c = m.rd32(cur + 12u);
            if ((c & 1u) != cycle) break;
            const uint32_t type = (c >> 10) & 0x3fu, st = m.rd32(cur + 8u);
            if (!type || type > 8u) break;               // not a transfer TRB: leave memory alone
            if (st >> 22) { m.wr32(cur + 8u, st & 0x3fffffu); (*changed)++; }
            seen++;
            if (type == 6u) { cur = m.rd64(cur) & ~0xfULL; if (c & 2u) cycle ^= 1u; }
            else cur += 16u;
        }
        return seen;
    }
};
} // namespace softir
