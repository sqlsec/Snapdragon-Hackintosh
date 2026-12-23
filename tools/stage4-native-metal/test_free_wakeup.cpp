// Host test: c++ -std=c++17 -Wall -Werror test_free_wakeup.cpp -o /tmp/t && /tmp/t
#include "X1EFreeWakeup.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)
static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

// Updates of `work` seconds, started the way SkyLight uses the answer.
static double rate(double refresh, double work)
{
    double start = 100.0;
    int updates = 0;
    for (; start < 102.0; ++updates) {
        const double done = start + work;
        const double grid = (std::floor(done / refresh) + 1.0) * refresh;
        const double answer = x1e_wake::next(grid, done, start, refresh) + x1e_wake::updaterDelay;
        start = start < answer - 1.25 * refresh ? done : std::fmax(answer, done);
    }
    return updates / (start - 100.0);
}

// The second object must be an idle, disconnected placeholder. A live
// external display, a stale rate, or a malformed property cancels fallback.
static void testPanelProbe()
{
    using namespace x1e_panel;
    const auto panel = [](int mhz, int flips = 3, int online = missing, int extHz = missing) {
        Probe p{};
        p.observe(0, mhz, flips, online, extHz);
        return p;
    };
    const auto rate = [](Probe p, int mhz = missing, int flips = 0, int online = missing, int extHz = missing) {
        p.observe(1, mhz, flips, online, extHz);
        return p.result();
    };
    for (int hz : {60, 90}) {
        CHECK(rate(panel(hz * 1000 - 1)) == unsigned(hz));
        CHECK(rate(panel(hz * 1000 + 1000), missing, 0, 0) == unsigned(hz));
        CHECK(!rate(panel(hz * 1000 + 1001)));
        CHECK(!rate(panel(hz * 1000 - 1001)));
    }
    const Probe good = panel(89999);
    CHECK(!good.result() && !rate(Probe{}));
    Probe extra = good;
    extra.observe(0, 89999, 1, missing, missing);
    CHECK(!rate(extra));
    extra = good;
    extra.observe(1, missing, 0, 0, missing);
    CHECK(!rate(extra));
    for (int bad : {-2, missing, 0, 50000, 120000, 144000}) CHECK(!rate(panel(bad)));
    for (int bad : {-2, 90000}) CHECK(!rate(good, bad));
    CHECK(!rate(panel(90000, 0)) && !rate(panel(90000, 1, 0)) && !rate(panel(90000, 1, missing, 90)));
    CHECK(!rate(good, missing, 1) && !rate(good, missing, 0, 1) && !rate(good, missing, 0, 0, 120));
    for (int bad : {-2, missing}) {
        Probe unknown = good;
        unknown.observe(bad, missing, 0, missing, missing);
        CHECK(!unknown.result() && !rate(good, missing, bad));
    }
}

static void testPanelGrid()
{
    using namespace x1e_panel;
    for (unsigned hz : {60u, 90u}) {
        const auto word = pack(1000, hz, false);
        CHECK(usable(1, 0, word, 1000) && usable(1, 0, word, 2800));
        CHECK(!usable(1, 0, word, 999) && !usable(1, 0, word, 2801));
        CHECK(!usable(1, 0, 0, 1000) && !usable(1, 0, pack(1000, hz, true), 1000));
        CHECK(!usable(0, 0, word, 1000) && !usable(2, 0, word, 1000));
        CHECK(!usable(0x100000001ULL, 0, word, 1000));
        CHECK(!usable(1, 266667, word, 1000) && !usable(1, ~0ULL, word, 1000));
        CHECK(!usable(1, 0, pack(1000, 120, false), 1000));

        Cadence c{};
        const double frame = 1.0 / hz;
        const auto feed = [&](double now) { return c.accept(now + frame, now, hz); };
        for (int i = 0; i < 10; ++i) CHECK(!feed(1 + i * 2 * frame));   // only double frames
        for (int i = 0; i < 10; ++i) CHECK(!feed(2 + i / 120.0));      // different display rate
        for (int i = 0; i <= 3; ++i) CHECK(feed(3 + i * frame) == (i == 3));
        CHECK(feed(3 + 5 * frame) && feed(3 + 8 * frame));              // dropped frames
        CHECK(!c.accept(3 + 9 * frame, 3 + 8 * frame, hz == 60 ? 90 : 60));
        for (int i = 0; i <= 3; ++i) CHECK(feed(4 + i * frame) == (i == 3));
        CHECK(!feed(4) && !feed(5));                                     // rollback, idle
        for (int i = 1; i <= 3; ++i) CHECK(feed(5 + i * frame) == (i == 3));
        CHECK(!c.accept(5 + 5 * frame, 5 + 4 * frame, 0));
        CHECK(!c.accept(NAN, 6, hz) && !c.accept(INFINITY, 6, hz) && !c.accept(6, 7, hz));
        CHECK(!c.accept(0, 0, hz) && !c.accept(6, NAN, hz));
        CHECK(!c.sampling.test_and_set() && !feed(6));                   // contended callback
        c.sampling.clear();
    }
}

int main()
{
    using namespace x1e_wake;
    const double f = 1.0 / 120.0;
    CHECK(near(next(0.0, 5.0, 4.999, f), 0.0));              // no grid
    CHECK(near(next(5.01, 5.0, 0.0, f), 5.01));              // nothing drawn yet
    CHECK(near(next(5.01, 5.0, 4.999, 0.0), 5.01));          // unknown rate
    CHECK(near(next(5.01, 5.0, 3.9, f), 5.01));              // idle
    CHECK(near(next(5.01, 5.0, 5.001, f), 5.01));            // start after now
    CHECK(near(next(5.01, 5.0, 4.998, f), 4.998 + f - updaterDelay));
    CHECK(near(next(5.003, 5.0, 4.998, f), 5.003));          // the grid is earlier
    CHECK(near(next(5.01, 5.0, 4.991, f), 4.991 + 1.25 * f + 0.001));
    CHECK(near(next(5.01, 5.0, 4.98, f), 5.0));
    CHECK(4.991 < next(5.01, 5.0, 4.991, f) + updaterDelay - 1.25 * f);   // SkyLight updates at once
    CHECK(near(startOf(5.0, 4.999), 4.999) && near(startOf(5.0, 4.99), 5.0) && near(startOf(5.0, 0.0), 5.0));
    CHECK(near(refreshOf(200000, 24e6), f) && near(refreshOf(8333333, 24e6), 0.008333333));   // ticks, nanoseconds
    CHECK(near(refreshOf(266667, 24e6), 266667 / 24e6) && refreshOf(0, 24e6) == 0.0 && refreshOf(~0ull, 24e6) == 0.0);
    CHECK(refreshOf(1, 24e6) == 0.0 && near(refreshOf(8333333, 1e9), 0.008333333) && refreshOf(200000, 0.0) == 0.0);
    CHECK(validHz(119.73) && validHz(90) && !validHz(0) && !validHz(1000) && !validHz(NAN));

    CHECK(rate(f, 0.009) > 110.0);                           // a late update is followed at once
    CHECK(rate(f, 0.004) < 121.5 && rate(1.0 / 90.0, 0.004) < 91.5);   // each display keeps its own rate

    Table<2> t;
    int a = 0, b = 0, c = 0;
    Display *x = t.find(&a), *y = t.find(&b);
    CHECK(x && y && x != y && t.find(&a) == x && !t.find(&c) && !t.find(nullptr));
    testPanelProbe();
    testPanelGrid();
    std::puts("free wakeup: ok");
}
