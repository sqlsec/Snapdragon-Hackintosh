// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulation for X1EJackDelay.h: a pretended sound processor and macOS on one clock, same rules as jackFill() and jackAnswer().
//   g++ -std=c++17 -O2 test_jack_delay.cpp -o /tmp/t && /tmp/t        (a long run; also passes under ASan/UBSan)
#include "X1EJackDelay.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <random>
using namespace x1e_jack;
struct R { double lead = 0, age = 0; long late = 0, gaps = 0, seen = 0, miss = 0; };
static R run(Delay d, double early, double hiccup, uint32_t io, unsigned seed) {
    std::mt19937 g(seed); auto u = [&](double m) { return m * (g() % 10001) / 10000.0; }; const double P = d.period, poll = pollUs(d) * 0.048;
    auto lag = [&] { return u(poll) + (g() % 400 ? 0 : u(hiccup)); }; R r;
    { double t = 100000 + u(480), pos = (int64_t)t, play = t + 200, hostT = t + u(io), done = 0; std::deque<double> q; Anchor a;
      auto wrote = [&](double at) { while (hostT + io * 0.25 <= at) { done = hostT + io + d.out; hostT += io; } return done; };
      for (uint32_t i = 0; i < d.depth; i++) { play += P; q.push_back(play - early); pos += P; }
      for (int n = 0; n < 60000; n++) { double fin = q.front(); q.pop_front(); double at = std::max(t, fin) + lag(); t = at; if (at > play - early) { r.gaps++; play = at + early; }
          int64_t by; if (a.step((int64_t)(at - pos), a.settled ? d.period / 4 : 1 << 30, by)) { r.seen++; pos += by; } else if (!a.n && !a.settled) { a.ref = a.low; a.settled = true; }
          r.lead = std::max(r.lead, pos + P - at); if (n > 200 && wrote(at) < pos + P) r.late++; play += P; q.push_back(play - early); pos += P; } }
    { double t = 100000, first = t + u(900), cap = t, last = 0; Anchor a; // microphone: blocks arrive full
      for (int n = 1; n < 60000; n++) { double at = std::max(last, first + n * P) + lag(); last = at; if (n > 80) { r.age = std::max(r.age, at - cap); if (at - cap > d.in) r.miss++; }
          cap += P; int64_t by; if (a.step((int64_t)(at - cap), a.settled ? d.period / 2 : 6, by)) cap += by; if (!a.n) a.settled = true; } }
    return r; }
int main() { int bad = 0; for (uint32_t m = 0; m < kDelays; m++) for (double hic : { 0., 96. }) { R w; for (unsigned s = 1; s <= 8; s++) { R r = run(kDelay[m], 24, hic, 64, s); w.lead = std::max(w.lead, r.lead); w.age = std::max(w.age, r.age); w.late += r.late; w.gaps += r.gaps; w.seen += r.seen; w.miss += r.miss; }
        const Delay &d = kDelay[m]; bool wrong = !hic && (w.late || w.gaps || w.seen || w.miss); wrong |= m < 3 && (w.late || w.gaps || w.miss); wrong |= w.gaps > 0 && !w.seen && w.gaps > 50; bad += wrong;
        printf("level %u %ux%u out %u in %u, hiccups %2.0f: ahead %4.0f behind %4.0f unfinished %ld gaps %ld (noticed %ld) missing %ld%s\n", 78 + m, d.depth, d.period, d.out, d.in, hic, w.lead, w.age, w.late, w.gaps, w.seen, w.miss, wrong ? " WRONG" : ""); }
    // a real pause must be noticed and taken back once
    { Anchor a; int64_t by = 0; for (int i = 0; i < 64; i++) (void)a.step(-200 + i % 9, 1 << 30, by); a.ref = a.low; int hits = 0; int64_t off = 0; for (int i = 0; i < 640; i++) if (a.step(-200 + i % 9 + (i > 100 ? 90 : 0) - off, 30, by)) { hits++; off += by; } if (hits != 1 || off != 90) { bad++; printf("WRONG anchor %d %ld\n", hits, (long)off); } }
    printf("sound delay test: %d wrong\n", bad); return bad != 0; }
