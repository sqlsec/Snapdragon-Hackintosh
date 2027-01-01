// SPDX-License-Identifier: MIT
#include "X1EGlTable.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <random>
#define T(x) do { if (!(x)) { printf("GL table FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
struct O { int refs = 1; }; using Tab = x1e_gl::Table<O>; using namespace x1e_gl;
static void drop(Tab::Drop &d) { for (uint32_t i = 0; i < d.n; i++) { T(d.o[i]->refs == 1); d.o[i]->refs--; } d.n = 0; }
int main() {
    static Tab t{}; int A, B; Tab::Client win{ &A, 0, false, false }, draw{ &A, 0, false, false }, other{ &B, 0, false, false }; Tab::Drop d{}; uint64_t g = 0; O *o = nullptr;
    T(t.shape(win, 5, 5) == kNoSurface); T(t.setId(win, 7, 3) == kOk && t.shape(win, 640, 480) == kOk); T(t.buffer(win, 0, &o) == kNotFound);
    O a[2], b[2], c[2]; T(t.reg(draw, 7, &a[0], &a[1], 9, &g, d) == kOk && g && !d.n); T(t.buffer(win, 1, &o) == kOk && o == &a[1]); T(t.buffer(win, 2, &o) == kNotFound);
    T(t.setId(other, 7, 0) == kOk && t.buffer(other, 0, &o) == kNotFound);                    // same number, other process: nothing to see
    uint64_t g2; T(t.reg(draw, 7, &b[0], &b[1], 9, &g2, d) == kOk && g2 != g && d.n == 2); drop(d); T(!a[0].refs && !a[1].refs);
    t.unreg(draw, 7, g, d); T(!d.n);                                                          // old number: ignored
    T(t.find(&A, 7, false)->width == 640); t.unreg(draw, 7, g2, d); T(d.n == 2); drop(d); T(t.buffer(win, 0, &o) == kNotFound && t.find(&A, 7, false));
    T(t.reg(draw, 7, &c[0], &c[1], 9, &g, d) == kOk); t.close(win, d); T(!d.n && t.find(&A, 7, false)); t.close(draw, d); T(d.n == 2 && !t.find(&A, 7, false)); drop(d); t.close(draw, d); T(!d.n);
    T(t.setId(win, 8, 0) == kClosed && t.reg(draw, 8, &a[0], &a[1], 0, &g, d) == kClosed && !t.find(&A, 8, false)); t.close(other, d);
    { Tab::Client w{ &A, 0, false, false }; for (uint32_t i = 1; i <= kMaxPerTask; i++) T(t.find(&A, i, true)); T(t.setId(w, 3, 0) == kOk && t.setId(w, 99, 0) == kFull && w.sid == 3); for (auto &x : t.e) x = {}; }
    // random life of 12 connections in 3 processes: nothing lost, nothing released twice, nothing left at the end
    std::mt19937 r(5); int P[3]; long made = 0, freed = 0; auto rel = [&](Tab::Drop &q) { for (uint32_t i = 0; i < q.n; i++) { T(q.o[i]->refs == 1); q.o[i]->refs = 0; delete q.o[i]; freed++; } q.n = 0; };
    static Tab::Client cl[12]; for (int i = 0; i < 12; i++) cl[i] = { &P[i % 3], 0, false, false }; std::map<int, std::pair<uint32_t, uint64_t>> reg;
    for (int n = 0; n < 400000; n++) { int i = r() % 12; auto &k = cl[i]; uint32_t s = 1 + r() % 24; switch (r() % 8) {
        case 0: case 1: t.setId(k, s, n); break; case 2: t.shape(k, r() % 2000, r() % 2000); break;
        case 3: case 4: { O *x = new O, *y = new O; made += 2; uint64_t q; if (t.reg(k, s, x, y, 1, &q, d) == kOk) reg[i] = { s, q }; else { delete x; delete y; made -= 2; } rel(d); break; }
        case 5: if (reg.count(i)) { t.unreg(k, reg[i].first, reg[i].second, d); rel(d); } break; case 6: if (t.buffer(k, r() % 2, &o) == kOk) T(o->refs == 1); break;
        default: if (!(r() % 8)) { t.close(k, d); rel(d); k = { &P[i % 3], 0, false, false }; reg.erase(i); } } }
    for (auto &k : cl) { t.close(k, d); rel(d); } T(made == freed); for (auto &x : t.e) T(!x.used); printf("OpenGL window table: OK (%ld buffers)\n", made); }
