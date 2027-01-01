// SPDX-License-Identifier: BSD-2-Clause-Patent
// One NVMe queue pair, one command at a time, and what happens when an answer is late or never comes.
// Written from the NVMe Base Specification. No hardware access here (Hw does that), see test_nvme_queue.cpp.
//
// Rules: 1. An answer counts only for the command with its identifier. Any other answer is taken off the queue and ignored.
//        2. After a timeout the SSD may still use the command's memory. Nobody touches that memory until the controller has confirmed
//           its stop (CSTS.RDY = 0: it has given up all commands and all access to memory). Then it starts anew and the command is sent again.
//        3. If it does not stop, or reports a fatal error, the SSD stays refused until the restart. An error is better than wrong data.
#pragma once
#include <stdint.h>

namespace nvmeq {
struct SQE {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(SQE) == 64, "SQE");
struct CQE {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(CQE) == 16, "CQE");

enum : int { kTimeout = -1, kRefused = -3, kFatal = -4 };          // 0 and more: the SSD's own status. -2 is the driver's write protection

struct Ring {
    SQE *sq = nullptr;
    volatile CQE *cq = nullptr;
    unsigned entries = 0;                       // a power of two
    uint16_t qid = 0;
    volatile uint16_t lastCid = 0;              // identifiers go on over a restart, so that an old answer never fits
    // Plain counters: a processor stopped by a panic between two steps leaves no half-changed position behind.
    volatile uint32_t sent = 0, seen = 0;
    unsigned tail() const { return sent % entries; }
    unsigned head() const { return seen % entries; }
    uint16_t phase() const { return uint16_t(((seen / entries) & 1u) ^ 1u); }
    void restart() { sent = 0; seen = 0; }         // only while the controller is stopped
    uint16_t nextCid() { uint16_t n = lastCid; do n = uint16_t(n + 1u); while (n == 0u || n == 0xffffu); lastCid = n; return n; }
};

// Hw: doorbell(qid, isCq, value), broken() (fatal status or gone), sync(address, bytes) for the processor's cache,
//     pause(us), nap() (about 1 ms, lets others run; false = not possible here), foreign(got, wanted)
template <class Hw> int exchange(Hw &hw, Ring &q, SQE cmd, uint32_t *dw0, uint32_t limitUs)
{
    const uint16_t cid = q.nextCid();
    cmd.cdw0 = (cmd.cdw0 & 0xffffu) | uint32_t(cid) << 16;
    SQE *slot = &q.sq[q.tail()];
    *slot = cmd;
    hw.sync(slot, sizeof(SQE));
    q.sent = q.sent + 1u;
    hw.doorbell(q.qid, false, q.tail());
    uint32_t sinceLook = 0;
    for (uint32_t us = 0; us < limitUs; ) {
        volatile CQE *c = &q.cq[q.head()];
        hw.sync(const_cast<CQE *>(c), sizeof(CQE));
        if ((c->status & 1u) == q.phase()) {
            hw.sync(const_cast<CQE *>(c), sizeof(CQE));             // the rest of the entry only after the phase bit
            const uint16_t got = c->cid, status = c->status;
            const uint32_t word = c->dw0;
            q.seen = q.seen + 1u;
            hw.doorbell(q.qid, true, q.head());
            if (got != cid) { hw.foreign(got, cid); continue; }
            if (dw0) *dw0 = word;
            return (status >> 1) & 0x7fff;
        }
        uint32_t step = us < 200u ? 1u : 10u;
        if (us >= 5000u && hw.nap()) step = 1000u;
        else hw.pause(step);
        us += step;
        sinceLook += step;
        if (sinceLook >= 100000u) {
            sinceLook = 0;
            if (hw.broken()) return kFatal;
        }
    }
    return kTimeout;
}

// What the driver may do with the controller right now.
enum class Health : uint8_t { kGood, kStuck, kDead };
struct Guard {
    volatile Health health = Health::kGood;
    volatile bool restarting = false;           // the queues are being set up: a panic must not use them
    uint32_t timeouts = 0, restarts = 0, inARow = 0;
};

// Hw in addition: stop() (true: RDY = 0 seen), start() (queues as new, true = it takes commands), cutOff() (no more bus access), say(text)
// True: the controller is usable and no old command can touch memory any more.
template <class Hw> bool recover(Hw &hw, Guard &g)
{
    if (g.health == Health::kGood) return true;
    if (g.health == Health::kDead) return false;
    g.restarting = true;
    bool ok = false;
    if (++g.inARow > 3u) hw.say("keeps failing after restarts");
    else if (hw.broken()) hw.say("fatal status");
    else if (!hw.stop()) hw.say("does not stop");
    else ok = hw.start();
    if (ok) { g.health = Health::kGood; g.restarts++; }
    else { hw.cutOff(); g.health = Health::kDead; hw.say("SSD refused until the restart"); }
    g.restarting = false;
    return ok;
}

// A command with everything around it. mayRestart: false in a panic, in the last step before the sleep and during the start itself.
template <class Hw> int command(Hw &hw, Guard &g, Ring &q, const SQE &cmd, uint32_t *dw0, uint32_t limitUs, bool mayRestart)
{
    for (int go = 0; ; go++) {
        if (g.health == Health::kDead || (g.health == Health::kStuck && (!mayRestart || !recover(hw, g)))) return kRefused;
        const int st = exchange(hw, q, cmd, dw0, limitUs);
        if (st >= 0) { g.inARow = 0; return st; }
        g.timeouts++;
        g.health = Health::kStuck;
        if (!mayRestart) return st;
        if (!recover(hw, g)) return kRefused;
        if (go) return st;                      // sent twice, no answer twice
    }
}
} // namespace nvmeq
