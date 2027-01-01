// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for X1EUsbSoftIr.h: one hardware event ring sorted into the three rings AppleUSBXHCI reads.
//   g++ -std=c++17 -Wall -Wextra -g -O1 -fsanitize=address,undefined test_usb_soft_ir.cpp -o /tmp/t && /tmp/t
#include "X1EUsbSoftIr.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>

using namespace softir;

static int wrong = 0;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x) && ++wrong <= 20)                                                                                     \
            printf("WRONG line %d: %s\n", __LINE__, #x);                                                               \
    } while (0)

static Trb hwRing[kTrbs], ring[kCount][kTrbs];
static const uint64_t kRingAt[kCount] = {0xe01000000, 0xe01010000, 0xe01020000};
static const uint64_t kErstAt = 0xe0200000;

// The controller: writes events with its own cycle bit and stops when the ring is full.
struct Hardware {
    uint32_t at = 0, cycle = 1;
    bool put(const State &s, Trb t)
    {
        if ((at + 1) % kTrbs == s.hwIdx)
            return false;
        t.control = (t.control & ~1u) | cycle;
        hwRing[at] = t;
        if (++at == kTrbs) {
            at = 0;
            cycle ^= 1;
        }
        return true;
    }
};

// AppleUSBXHCI's side of one interrupter.
struct Consumer {
    uint32_t at = 0, cycle = 1;
};

static void arm(State &s, uint32_t n)
{
    memset(ring[n], 0, sizeof(ring[n]));
    s.write32(n, 0x04, 0x140);
    s.write32(n, 0x08, 1);
    s.write64(n, 0x18, kRingAt[n]);
    CHECK(s.write64(n, 0x10, kErstAt + n * 64) == (n == 0)); // only channel 0 programs the hardware
    s.write32(n, 0x00, s.read32(n, 0x00) | 2);
}

static void testRoute()
{
    CHECK(route(32u << 10, 5) == 2); // isochronous in
    CHECK(route(32u << 10, 1) == 2); // isochronous out
    CHECK(route(32u << 10, 2) == 1); // bulk
    CHECK(route(32u << 10, 4) == 1); // control
    CHECK(route(33u << 10, 5) == 0); // command completion
    CHECK(route(34u << 10, 0) == 0); // port change
}

static void testSorting()
{
    State s{};
    s.hw = hwRing;
    s.hwPhys = 0xe03000000;
    srand(1);
    long total = 0;
    for (int round = 0; round < 6; round++) {
        Trb t;
        s.controllerReset();
        CHECK(!s.peek(&t));
        for (uint32_t n = 0; n < kCount; n++) {
            CHECK(!s.pending(n));
            arm(s, n);
        }
        CHECK(s.read32(1, 0x08) == 1 && s.read64(1, 0x10) == kErstAt + 64 && s.read64(2, 0x18) == kRingAt[2]);
        CHECK(s.read32(0, 0x00) & 2);
        Hardware hw;
        Consumer user[kCount];
        std::deque<uint64_t> want[kCount];
        uint64_t id = 1;
        const int slow = round % 3; // how rarely the rings are read, up to overflowing them
        bool mapped = round % 2;
        if (!mapped)
            for (auto &r : s.ir) {
                r.va = nullptr;
                r.vaFor = 0;
            }
        for (int step = 0; step < 60000; step++) {
            for (int k = rand() % (round == 4 ? 40 : 9); k--;) {
                const uint32_t n = rand() % kCount;
                if (!hw.put(s, {id, 0, (n == 0 ? 33u : 32u) << 10 | n << 16}))
                    break;
                want[n].push_back(id++);
            }
            if (step == 50) {
                for (uint32_t n = 0; n < kCount; n++) {
                    s.ir[n].va = ring[n];
                    s.ir[n].vaFor = s.ir[n].base;
                }
                mapped = true;
            }
            if (!mapped)
                CHECK(!s.pending(1));
            while (s.peek(&t)) {
                const uint32_t ep = (t.control >> 16) & 31;
                if (!s.deliver(route(t.control, ep == 2 ? 5 : 2), t))
                    break;
            }
            if (step == 30000) // sleep and wake without a reset: the saved registers are written back
                for (uint32_t n = 0; n < kCount; n++) {
                    const uint64_t erdp = s.read64(n, 0x18) & ~8ull, erst = s.read64(n, 0x10);
                    const uint32_t prod = s.ir[n].prod;
                    s.write64(n, 0x18, erdp);
                    s.write64(n, 0x10, erst);
                    CHECK(s.ir[n].prod == prod);
                }
            for (uint32_t n = 0; n < kCount; n++) {
                if (!mapped || rand() % (1 + slow * 300))
                    continue;
                const bool pending = s.pending(n);
                CHECK(((s.read64(n, 0x18) >> 3) & 1) == pending);
                CHECK((s.read32(n, 0x00) & 1) == pending);
                uint32_t got = 0;
                Consumer &u = user[n];
                while (got < kTrbs && (ring[n][u.at].control & 1) == u.cycle) {
                    CHECK(!want[n].empty() && ring[n][u.at].param == want[n].front());
                    if (!want[n].empty())
                        want[n].pop_front();
                    if (++u.at == kTrbs) {
                        u.at = 0;
                        u.cycle ^= 1;
                    }
                    got++;
                }
                total += got;
                CHECK((got > 0) == pending);
                s.write64(n, 0x18, (kRingAt[n] + u.at * 16) | 8);
                CHECK(!s.pending(n));
            }
        }
    }
    CHECK(total > 100000);
    printf("events sorted: %ld\n", total);
}

struct Memory {
    std::unordered_map<uint64_t, uint32_t> words;
    long writes = 0;
    uint32_t rd32(uint64_t p)
    {
        const auto i = words.find(p);
        return i == words.end() ? 0 : i->second;
    }
    uint64_t rd64(uint64_t p) { return rd32(p) | uint64_t(rd32(p + 4)) << 32; }
    void wr32(uint64_t p, uint32_t v)
    {
        words[p] = v;
        writes++;
    }
};

// Two 64-entry segments linked in a circle. The hardware must never meet an entry that names interrupter 1 or 2.
static void testRetag()
{
    Memory m;
    const uint64_t segment[2] = {0xe02000000, 0xe05000000};
    const int last = 63;
    auto put = [&](uint64_t at, uint64_t param, uint32_t status, uint32_t control) {
        m.words[at] = uint32_t(param);
        m.words[at + 4] = param >> 32;
        m.words[at + 8] = status;
        m.words[at + 12] = control;
    };
    static const uint32_t kTypes[7] = {1, 2, 3, 4, 5, 7, 8};
    Retag tag{};
    int seg = 0, at = 0, hwSeg = 0, hwAt = 0;
    uint32_t cycle = 1, hwCycle = 1, state = 1, changed = 0;
    uint64_t dequeue = segment[0] | 1;
    long entries = 0;
    srand(3);
    for (int r = 0; r < 20000; r++) {
        for (int k = 1 + rand() % 20; k--;) {
            put(segment[seg] + at * 16, 0x1234, uint32_t(rand() % 3) << 22 | (rand() & 0x3fffff),
                kTypes[rand() % 7] << 10 | cycle);
            if (++at == last) { // link entry; the one at the end of the circle toggles the cycle bit
                put(segment[seg] + at * 16, segment[seg ^ 1], 0x400000, 6u << 10 | cycle | (seg ? 2 : 0));
                if (seg)
                    cycle ^= 1;
                seg ^= 1;
                at = 0;
            }
        }
        tag.doorbell(m, dequeue, state, &changed);
        state = 1;
        while ((m.rd32(segment[hwSeg] + hwAt * 16 + 12) & 1) == hwCycle) {
            const uint32_t control = m.rd32(segment[hwSeg] + hwAt * 16 + 12);
            CHECK((m.rd32(segment[hwSeg] + hwAt * 16 + 8) >> 22) == 0);
            entries++;
            if (((control >> 10) & 63) == 6) {
                if (control & 2)
                    hwCycle ^= 1;
                hwSeg ^= 1;
                hwAt = 0;
            } else {
                hwAt++;
            }
        }
        if (rand() % 50 == 0) { // the endpoint was stopped: its context now holds the real dequeue pointer
            dequeue = (segment[hwSeg] + hwAt * 16) | hwCycle;
            state = 3;
        }
    }
    CHECK(entries > 100000);
    // Stopped and given new entries at the very same place: they have to be looked at again.
    Retag again{};
    const uint64_t place = 0xe06000000;
    for (int round = 0; round < 2; round++) {
        put(place, 0x1234, 0x400000 | 64, 1u << 10 | 1);
        CHECK(again.doorbell(m, place | 1, 3, &changed) == 1 && changed == 1 && m.rd32(place + 8) == 64);
    }
    // Nothing that is not a transfer entry may be written to.
    m.words.clear();
    m.writes = 0;
    Retag fresh{};
    CHECK(fresh.doorbell(m, 0, 1, &changed) == 0);
    put(segment[0], 1, 0x400000, 23u << 10 | 1);
    CHECK(fresh.doorbell(m, segment[0] | 1, 3, &changed) == 0 && m.writes == 0);
    printf("transfer entries checked: %ld\n", entries);
}

int main()
{
    testRoute();
    testRetag();
    testSorting();
    printf("wrong: %d\n", wrong);
    return wrong != 0;
}
