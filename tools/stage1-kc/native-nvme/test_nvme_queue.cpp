// Host test for X1ENVMeQueue.h: an SSD that answers late, twice, in the wrong order, never, or does not stop.
#include "X1ENVMeQueue.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>
using namespace nvmeq;
static int bad = 0;
#define CK(c) do { if (!(c)) { bad++; printf("WRONG line %d: %s\n", __LINE__, #c); } } while (0)

struct Job { SQE c; uint64_t at; bool dma; bool answer; int times; uint16_t status; };
struct Ssd {                                    // also the Hw
    Ring q; std::vector<SQE> sq = std::vector<SQE>(32); std::vector<CQE> cq = std::vector<CQE>(32);
    uint64_t now = 0; unsigned taken = 0, put = 0, hostHead = 0; uint16_t phase = 1;
    std::deque<Job> jobs; std::vector<uint32_t> disk = std::vector<uint32_t>(1000);
    uint32_t buf = 0;                           // the one bounce buffer
    bool running = true, stops = true, starts = true, fatal = false, naps = true; int foreigns = 0, stopsSeen = 0, cut = 0;
    std::deque<Job> plan;                       // behaviour of the next commands; empty: 50 us, one answer
    bool bufBusy() const { for (auto &j : jobs) if (!j.dma) return true; return false; }
    Ssd() { q.sq = sq.data(); q.cq = cq.data(); q.entries = 32; q.qid = 1; }
    void post(const Job &j) {
        CK((put - hostHead) % 32 != 31);
        CQE &e = cq[put % 32]; e.dw0 = j.c.cdw10; e.cid = uint16_t(j.c.cdw0 >> 16); e.status = uint16_t(j.status << 1 | phase);
        put++; if (put % 32 == 0) phase ^= 1;
    }
    void run() {
        if (!running) return;
        for (size_t i = 0; i < jobs.size(); ) {
            Job &j = jobs[i];
            if (j.at > now) { i++; continue; }
            if (!j.dma) { j.dma = true; if (!j.status) { if ((j.c.cdw0 & 0xff) == 1) disk[j.c.cdw10] = buf; else if ((j.c.cdw0 & 0xff) == 2) buf = disk[j.c.cdw10]; } }
            if (j.answer) for (int k = 0; k < j.times; k++) post(j);
            jobs.erase(jobs.begin() + long(i));
        }
    }
    void doorbell(uint16_t, bool isCq, unsigned v) {
        if (isCq) { hostHead = v; return; }
        while (taken % 32 != v) {
            Job j = plan.empty() ? Job{ {}, 50, false, true, 1, 0 } : plan.front(); if (!plan.empty()) plan.pop_front();
            j.c = sq[taken % 32]; j.at = j.at == ~0ull ? ~0ull : now + j.at; taken++; jobs.push_back(j);
        }
    }
    void sync(void *, size_t) { run(); }
    void pause(uint32_t us) { now += us; run(); }
    bool nap() { if (!naps) return false; now += 1000; run(); return true; }
    bool broken() { return fatal; }
    void foreign(unsigned, unsigned) { foreigns++; }
    bool stop() { stopsSeen++; if (!stops) return false; now += 2000; run(); running = false; jobs.clear(); return true; }
    bool start() { if (!starts) return false; q.restart(); memset(cq.data(), 0, 512); taken = put = hostHead = 0; phase = 1; running = true; return true; }
    void cutOff() { cut++; running = false; }
    void say(const char *) {}
};
static SQE rw(bool write, uint32_t lba) { SQE c = {}; c.cdw0 = write ? 1 : 2; c.nsid = 1; c.cdw10 = lba; return c; }
static constexpr uint32_t kLimit = 30000000;
static int go(Ssd &s, Guard &g, bool w, uint32_t lba, uint32_t *v, bool may = true) {
    if (g.health != Health::kGood && !(may && recover(s, g))) return kRefused;      // as the driver: before the buffer is touched
    CK(!s.bufBusy());                                                               // never touch a buffer the SSD still has
    if (w) s.buf = *v;
    const int st = command(s, g, s.q, rw(w, lba), nullptr, kLimit, may);
    if (!st && !w) *v = s.buf;
    return st;
}
int main() {
    { Ssd s; Guard g; for (uint32_t i = 0; i < 200000; i++) { uint32_t v = i * 7u, r = 0; CK(go(s, g, true, i % 1000, &v) == 0); CK(go(s, g, false, i % 1000, &r) == 0 && r == v); } CK(!s.foreigns && !g.timeouts); }  // identifiers wrap
    { Ssd s; Guard g; for (uint32_t i = 0; i < 1000; i++) s.disk[i] = i + 5; uint32_t r = 0; s.plan.push_back({ {}, 12000000, false, true, 1, 0 });      // 12 s: slow, but right
      CK(go(s, g, false, 3, &r) == 0 && r == 8 && !g.timeouts); CK(go(s, g, false, 4, &r) == 0 && r == 9 && !s.foreigns); }
    { Ssd s; Guard g; for (uint32_t i = 0; i < 1000; i++) s.disk[i] = i + 5; uint32_t r = 0;                                                               // every answer twice
      for (uint32_t i = 0; i < 300; i++) { s.plan.push_back({ {}, 40, false, true, 2, 0 }); CK(go(s, g, false, i, &r) == 0 && r == i + 5); } CK(s.foreigns >= 290 && !g.timeouts); }
    { Ssd s; Guard g; s.disk[1] = 11; s.disk[2] = 22; uint32_t r = 0, v = 99; s.plan.push_back({ {}, 31000000, false, true, 1, 0 });                        // later than the limit: restart, asked again
      CK(go(s, g, false, 1, &r) == 0 && r == 11 && g.timeouts == 1 && g.restarts == 1); CK(go(s, g, false, 2, &r) == 0 && r == 22);
      s.plan.push_back({ {}, ~0ull, false, true, 1, 0 }); CK(go(s, g, true, 5, &v) == 0 && s.disk[5] == 99 && g.restarts == 2); }
    { Ssd s; Guard g; uint32_t v = 1; for (int i = 0; i < 2; i++) s.plan.push_back({ {}, ~0ull, false, true, 1, 0 }); CK(go(s, g, true, 5, &v) == kTimeout && g.health == Health::kGood); v = 2; CK(go(s, g, true, 5, &v) == 0 && s.disk[5] == 2 && g.inARow == 0); }
    { Ssd s; Guard g; uint32_t v = 1; for (int i = 0; i < 50; i++) s.plan.push_back({ {}, ~0ull, false, true, 1, 0 }); for (int i = 0; i < 5; i++) CK(go(s, g, true, 5, &v) < 0); CK(g.health == Health::kDead && s.cut == 1); }
    { Ssd s; Guard g; s.stops = false; uint32_t v = 7, r = 0; s.plan.push_back({ {}, 45000000, false, true, 1, 0 });                                       // does not stop: refused for good, buffer never touched again
      CK(go(s, g, true, 5, &v) == kRefused && g.health == Health::kDead); v = 8; CK(go(s, g, true, 6, &v) == kRefused && go(s, g, false, 5, &r) == kRefused && s.buf == 7 && s.stopsSeen == 1); }
    { Ssd s; Guard g; s.starts = false; uint32_t v = 7; s.plan.push_back({ {}, ~0ull, false, true, 1, 0 }); CK(go(s, g, true, 5, &v) == kRefused && g.health == Health::kDead); }
    { Ssd s; Guard g; s.fatal = true; uint32_t v = 7; s.plan.push_back({ {}, ~0ull, false, true, 1, 0 }); CK(go(s, g, true, 5, &v) == kRefused && g.health == Health::kDead && !s.stopsSeen && s.now < 2000000); }
    { Ssd s; Guard g; uint32_t v = 7, r = 0; s.plan.push_back({ {}, 40000000, false, true, 1, 0 });                                                          // before the sleep: no restart there, but before the next use
      CK(go(s, g, true, 5, &v, false) == kTimeout && g.health == Health::kStuck && !s.stopsSeen); CK(go(s, g, false, 5, &r, false) == kRefused);
      CK(go(s, g, false, 5, &r) == 0 && s.stopsSeen == 1 && g.health == Health::kGood); }
    { Ssd s; Guard g; s.disk[9] = 90; uint32_t other = 0; (void)other; s.plan.push_back({ {}, 300, false, true, 1, 0 }); s.plan.push_back({ {}, 20, false, true, 1, 0 });   // panic: another core's command is under way, answers out of order
      SQE c = rw(false, 9); c.cdw0 |= uint32_t(s.q.nextCid()) << 16; s.sq[0] = c; s.q.sent = 1; s.doorbell(1, false, 1);
      CK(command(s, g, s.q, rw(true, 8), nullptr, 5000000, false) == 0); CK(command(s, g, s.q, rw(true, 8), nullptr, 5000000, false) == 0);
      s.pause(1000); CK(command(s, g, s.q, rw(true, 8), nullptr, 5000000, false) == 0); CK(s.foreigns == 1 && !g.timeouts); }
    { Ssd s; Guard g; s.plan.push_back({ {}, 20, false, true, 1, 0x281 }); uint32_t r = 0; CK(go(s, g, false, 9, &r) == 0x281 && g.health == Health::kGood); }
    { srand(7); Ssd s; Guard g; std::vector<uint32_t> model(1000); uint32_t n = 0, err = 0;                                                                 // random mixture: a read that succeeds is always right
      for (int i = 0; i < 3000; i++) {
          const int k = rand() % 40; if (k == 0) s.plan.push_back({ {}, 31000000ull + uint64_t(rand()), false, true, 1, 0 }); else if (k == 1) s.plan.push_back({ {}, uint64_t(rand() % 20000000), false, true, 1, 0 });
          else if (k == 2) s.plan.push_back({ {}, uint64_t(rand() % 3000), false, true, 2, 0 }); else if (k == 3) s.plan.push_back({ {}, ~0ull, false, true, 1, 0 });
          s.naps = rand() % 8 != 0;
          const uint32_t a = uint32_t(rand() % 1000); uint32_t v = ++n, r = 0;
          if (rand() % 2) { if (go(s, g, true, a, &v) == 0) model[a] = v; else { err++; uint32_t x = 0; while (go(s, g, false, a, &x) != 0 && g.health != Health::kDead) {} model[a] = x; } }
          else if (go(s, g, false, a, &r) == 0) CK(r == model[a]);
          if (g.health == Health::kDead) { Ssd t; t.disk = s.disk; s = t; s.q.sq = s.sq.data(); s.q.cq = s.cq.data(); g = Guard(); } }
      CK(g.restarts + err > 0); }
    printf(bad ? "%d WRONG\n" : "nvme queue: all ok\n", bad); return bad != 0;
}
