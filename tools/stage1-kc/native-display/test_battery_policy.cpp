// SPDX-License-Identifier: MIT
// Host tests (ASan/UBSan) for signed battery rate decoding and EMA time estimates.
#include "X1EBatteryPolicy.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>

using namespace x1e_batt_policy;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static uint32_t rawNeg(int32_t v)
{
    return static_cast<uint32_t>(v);
}

static void testDecodeRate()
{
    // Positive charge current in mAh/mA.
    RateSample r = decodeRate(1327u, 1u, 8814u, false);
    CHECK(r.valid && !r.negative && r.magnitude == 1327u && r.milliamps == 1327);

    // Negative discharge sample must stay negative (old code rejected sign bit).
    r = decodeRate(rawNeg(-3013), 1u, 8814u, true);
    CHECK(r.valid && r.negative && r.magnitude == 3013u && r.milliamps == -3013);

    // Discharging flag with positive magnitude -> negative.
    r = decodeRate(1500u, 1u, 8814u, true);
    CHECK(r.valid && r.negative && r.milliamps == -1500);

    // Signed negative wins even if discharging flag was not set.
    r = decodeRate(rawNeg(-900), 1u, 8814u, false);
    CHECK(r.valid && r.negative && r.milliamps == -900);

    // Charging with a negative raw sample stays negative per sign contract.
    r = decodeRate(rawNeg(-200), 1u, 8814u, false);
    CHECK(r.valid && r.milliamps == -200);

    // mWh -> mW converted to mA with pack voltage; negative keeps sign.
    r = decodeRate(26300u, 0u, 8814u, false);
    CHECK(r.valid && r.milliamps == static_cast<int32_t>((26300ULL * 1000ULL) / 8814ULL));
    r = decodeRate(rawNeg(-26300), 0u, 8814u, true);
    CHECK(r.valid && r.negative && r.milliamps == -static_cast<int32_t>((26300ULL * 1000ULL) / 8814ULL));

    // Invalid voltage for mWh conversion is rejected; zero is always zero.
    r = decodeRate(26300u, 0u, 2999u, false);
    CHECK(!r.valid && r.milliamps == 0);
    r = decodeRate(0u, 0u, 2500u, false);
    CHECK(r.valid && r.milliamps == 0 && !r.negative);

    // Invalid sentinels.
    r = decodeRate(0xFFFFFFFFu, 1u, 8814u, true);
    CHECK(!r.valid && r.milliamps == 0);
    r = decodeRate(0x80000000u, 1u, 8814u, true);
    CHECK(!r.valid && r.milliamps == 0);

    // Largest positive signed sample converts without overflow.
    r = decodeRate(0x7FFFFFFFu, 0u, 3000u, false);
    CHECK(r.valid && r.milliamps == static_cast<int32_t>((0x7FFFFFFFULL * 1000ULL) / 3000ULL));
}

static void testEstimatorEmaAndJumps()
{
    Estimator e;
    estimatorObserve(e, -1000);
    CHECK(e.valid && e.avgMa == -1000 && e.samples == 1u);
    estimatorObserve(e, -2000);
    CHECK(e.valid && e.avgMa == -1125); // -1000 + (-1000/8)
    estimatorObserve(e, -3000);
    CHECK(e.valid && e.avgMa == -1359); // -1125 + (-1875/8 = -234)
    CHECK(e.samples == 3u);

    // Sign flip resets immediately (no lingering through 0 mA).
    estimatorObserve(e, 2500);
    CHECK(e.valid && e.avgMa == 2500 && e.samples == 1u);

    // Zero current invalidates; no stale average / divide-by-zero.
    estimatorObserve(e, 0);
    CHECK(!e.valid && e.avgMa == 0 && e.samples == 0u);
    estimatorReset(e);
    CHECK(!e.valid && e.samples == 0u);
}

static void testTimeEstimates()
{
    Estimator e;
    estimatorObserve(e, -3000);
    Inputs in;
    in.curCap = 6000u;
    in.fullCap = 6500u;
    in.powerUnit = 1u;
    in.voltageMv = 8500u;
    in.discharging = true;
    Estimate out = computeEstimate(in, e);
    CHECK(out.tteValid && out.tteFallback && !out.ttfValid);
    CHECK(out.tteSec == 7200u && out.tteMinutes == 120u);
    CHECK(out.ttfMinutes == kUnknownMinutes);
    CHECK(selectTimeRemainingMinutes(false, false, false, out) == 120u);

    // mWh/mW capacity path (voltage included).
    estimatorReset(e);
    estimatorObserve(e, -3000);
    in = Inputs{};
    in.curCap = 50000u;
    in.fullCap = 55000u;
    in.powerUnit = 0u;
    in.voltageMv = 8500u;
    in.discharging = true;
    out = computeEstimate(in, e);
    const uint32_t expectedSec = static_cast<uint32_t>((50000ULL * 3600000ULL) / (3000ULL * 8500ULL));
    CHECK(out.tteValid && out.tteFallback && out.tteSec == expectedSec);
    CHECK(out.tteMinutes == (expectedSec + 59u) / 60u);

    // Charging fallback uses capacity delta to full.
    estimatorReset(e);
    estimatorObserve(e, 2000);
    in = Inputs{};
    in.external = true;
    in.charging = true;
    in.curCap = 4000u;
    in.fullCap = 6000u;
    in.powerUnit = 1u;
    in.voltageMv = 8800u;
    out = computeEstimate(in, e);
    CHECK(out.ttfValid && out.ttfFallback && !out.tteValid);
    CHECK(out.ttfSec == 3600u && out.ttfMinutes == 60u);
    CHECK(selectTimeRemainingMinutes(true, false, true, out) == 60u);

    // Full on AC: real 0-minute time-to-full, not 65535.
    estimatorReset(e);
    in = Inputs{};
    in.external = true;
    in.charging = false;
    in.full = true;
    in.curCap = 6000u;
    in.fullCap = 6000u;
    out = computeEstimate(in, e);
    CHECK(out.ttfValid && out.ttfFallback && out.ttfSec == 0u && out.ttfMinutes == 0u);
    CHECK(selectTimeRemainingMinutes(false, true, true, out) == 0u);

    // Raw battmgr reply wins when valid; zero and kUnknownTime are invalid.
    estimatorReset(e);
    estimatorObserve(e, -3000);
    in = Inputs{};
    in.rawTteValid = true;
    in.rawTteSec = 1234u;
    in.rawTtfValid = true;
    in.rawTtfSec = 100u;
    in.curCap = 6000u;
    in.powerUnit = 1u;
    out = computeEstimate(in, e);
    CHECK(out.tteValid && !out.tteFallback && out.tteSec == 1234u && out.tteMinutes == 21u);
    CHECK(out.ttfValid && !out.ttfFallback && out.ttfSec == 100u && out.ttfMinutes == 2u);

    in.rawTteSec = 0u;
    in.rawTtfSec = kUnknownTime;
    in.external = true;
    in.charging = true;
    in.curCap = 5900u;
    in.fullCap = 6000u;
    out = computeEstimate(in, e);
    CHECK(!out.tteValid && !out.ttfValid); // raw invalid, no matching fallback direction

    // Zero current / no EMA: unknown, never fabricated from division.
    estimatorReset(e);
    in = Inputs{};
    in.curCap = 6000u;
    in.fullCap = 6500u;
    in.powerUnit = 1u;
    in.discharging = true;
    out = computeEstimate(in, e);
    CHECK(!out.tteValid && out.tteMinutes == kUnknownMinutes);
    uint32_t sec = 123u;
    CHECK(!secondsForCapacity(6000u, 0, 1u, 8500u, sec));
    CHECK(!secondsForCapacity(6000u, -1000, 0u, 2999u, sec));

    // Overflow clamps to kMaxSeconds/kMaxMinutes (not 65535 sentinel).
    estimatorReset(e);
    estimatorObserve(e, -1);
    in = Inputs{};
    in.curCap = 4000000000u;
    in.powerUnit = 1u;
    in.discharging = true;
    out = computeEstimate(in, e);
    CHECK(out.tteValid && out.tteSec == kMaxSeconds && out.tteMinutes == kMaxMinutes);

    // Stale estimator (no fresh status update): no fabricated fallback.
    estimatorReset(e);
    estimatorObserve(e, -3000);
    in = Inputs{};
    in.curCap = 6000u;
    in.powerUnit = 1u;
    in.discharging = true;
    in.estimatorStale = true;
    out = computeEstimate(in, e);
    CHECK(!out.tteValid && out.tteMinutes == kUnknownMinutes);

    // Full-on-AC does not depend on the estimator being fresh.
    in = Inputs{};
    in.external = true;
    in.full = true;
    in.curCap = 6000u;
    in.fullCap = 6000u;
    in.estimatorStale = true;
    out = computeEstimate(in, e);
    CHECK(out.ttfValid && out.ttfSec == 0u && out.ttfMinutes == 0u);
}

int main()
{
    testDecodeRate();
    testEstimatorEmaAndJumps();
    testTimeEstimates();
    if (gFailures) {
        std::fprintf(stderr, "%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("battery-policy: ok\n");
    return 0;
}
