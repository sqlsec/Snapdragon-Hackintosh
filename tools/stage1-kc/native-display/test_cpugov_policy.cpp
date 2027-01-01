// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit tests for X1EPowerState and X1ECpuGovPolicy.
#define X1E_HOST_TEST 1
#include "X1EPowerState.h"
#include "X1ECpuGovPolicy.h"

#include <cstdio>
#include <cstdlib>

using namespace x1e_power;
using namespace x1e_cpugov;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static void testPowerProfileResolution()
{
    CHECK(resolveEffectiveMode(kProfileAuto, false) == kModePerformance);
    CHECK(resolveEffectiveMode(kProfileAuto, true) == kModeEfficiency);
    CHECK(resolveEffectiveMode(kProfilePerformance, true) == kModePerformance);
    CHECK(resolveEffectiveMode(kProfileEfficiency, false) == kModeEfficiency);
    CHECK(resolveEffectiveMode(kProfileLowPower, false) == kModeLowPower);
    CHECK(resolveEffectiveMode(kProfileLowPower, true) == kModeLowPower);
    CHECK(resolveEffectiveMode(99u, true) == kModeEfficiency);
    CHECK(resolveEffectiveMode(99u, false) == kModePerformance);
}

static void testAcPerformanceMatchesMainline()
{
    // Light browser load on AC: maxU=40% still jumps to level 12 (3.42 GHz) as in mainline.
    GovInputs in{};
    in.mode = kModePerformance;
    in.maxU[0] = 40u;
    in.sumU[0] = 55u;
    in.totalBusyPct = 60u;
    in.busiestCluster = 0u;
    in.top1Cluster = 0u;
    in.top2Cluster = 1u;
    auto d0 = decideClusterTarget(0u, in);
    CHECK(d0.targetLvl == 12u && d0.reason == kReasonLoad);

    // HID inputBoost on AC lifts top1 & top2 to level 10 (2.98 GHz) and 3rd cluster to level 5.
    GovInputs ui{};
    ui.mode = kModePerformance;
    ui.inputBoost = true;
    ui.top1Cluster = 0u;
    ui.top2Cluster = 1u;
    ui.totalBusyPct = 20u;
    CHECK(decideClusterTarget(0u, ui).targetLvl == 10u);
    CHECK(decideClusterTarget(1u, ui).targetLvl == 10u);
    CHECK(decideClusterTarget(2u, ui).targetLvl == 5u);

    // Storage I/O boost on AC hits full ioBoostLvl (12 = 3.42 GHz).
    GovInputs io{};
    io.mode = kModePerformance;
    io.ioBoost = true;
    io.ioBoostLvl = 12u;
    io.maxU[0] = 8u;
    auto dio = decideClusterTarget(0u, io);
    CHECK(dio.targetLvl == 12u && dio.reason == kReasonIoBoost);

    // AC poll intervals & hold ticks remain unchanged.
    CHECK(pollIntervalMs(kModePerformance, true, true) == 8u);
    CHECK(pollIntervalMs(kModePerformance, false, false) == 16u);
    CHECK(holdTicksForRaise(kModePerformance, true) == 16u);
    CHECK(holdTicksForRaise(kModePerformance, false) == 6u);
}

static void testBatteryEfficiencyCurveAndEClusterCap()
{
    // Light browser load on battery (maxU=25%): stays at level 3 (1.19 GHz), NOT 3.42 GHz!
    GovInputs in{};
    in.mode = kModeEfficiency;
    in.maxU[0] = 25u;
    in.sumU[0] = 45u;
    in.maxU[1] = 2u;
    in.maxU[2] = 3u;
    in.totalBusyPct = 50u;
    in.busiestCluster = 0u;
    in.top1Cluster = 0u;
    in.top2Cluster = 1u;
    auto d0 = decideClusterTarget(0u, in);
    CHECK(d0.targetLvl == 3u && d0.reason == kReasonLoad);
    CHECK(decideClusterTarget(1u, in).targetLvl == 0u);
    CHECK(decideClusterTarget(2u, in).targetLvl == 0u);

    // Heavy single-core burst on battery: 84% -> 2.98 GHz (lvl 10), >=88% unlocks full 3.42 GHz (lvl 12).
    in.maxU[0] = 84u;
    CHECK(decideClusterTarget(0u, in).targetLvl == 10u);
    in.maxU[0] = 90u;
    CHECK(decideClusterTarget(0u, in).targetLvl == 12u);

    // Single-cluster UI boost on battery lifts ONLY top1Cluster to 1.67 GHz (lvl 5); c1/c2 stay 0.
    GovInputs ui{};
    ui.mode = kModeEfficiency;
    ui.inputBoost = true;
    ui.top1Cluster = 0u;
    ui.top2Cluster = 1u;
    ui.totalBusyPct = 20u;
    auto u0 = decideClusterTarget(0u, ui);
    CHECK(u0.targetLvl == 5u && u0.reason == kReasonInputBoost);
    CHECK(decideClusterTarget(1u, ui).targetLvl == 0u);
    CHECK(decideClusterTarget(2u, ui).targetLvl == 0u);

    // Battery I/O boost caps at level 5 (1.67 GHz), not 3.42 GHz.
    GovInputs io{};
    io.mode = kModeEfficiency;
    io.ioBoost = true;
    io.ioBoostLvl = 12u;
    io.maxU[0] = 8u;
    auto dio = decideClusterTarget(0u, io);
    CHECK(dio.targetLvl == 5u && dio.reason == kReasonIoBoost);

    // E-cluster (cluster 2) running a heavy background daemon (maxU=85%, single core) is capped at 1.67 GHz!
    GovInputs bg{};
    bg.mode = kModeEfficiency;
    bg.maxU[2] = 85u;
    bg.sumU[2] = 95u;
    bg.totalBusyPct = 100u;
    bg.busiestCluster = 2u;
    auto ecap = decideClusterTarget(2u, bg);
    CHECK(ecap.targetLvl == 5u && ecap.reason == kReasonEClusterCap);

    // Moderate multi-thread browsing (totalBusyPct=200%, 16% of 12 cores) must NOT bypass E-cluster cap!
    bg.totalBusyPct = 200u;
    bg.sumU[2] = 150u;
    auto ecap2 = decideClusterTarget(2u, bg);
    CHECK(ecap2.targetLvl == 5u && ecap2.reason == kReasonEClusterCap);

    // Real chip-wide multi-core workload (totalBusyPct >= 450) unlocks cluster 2 to 3.42 GHz!
    bg.totalBusyPct = 480u;
    bg.sumU[2] = 280u;
    auto efull = decideClusterTarget(2u, bg);
    CHECK(efull.targetLvl == 12u);

    // Battery poll intervals are relaxed when idle and back off further in deep idle.
    CHECK(pollIntervalMs(kModePerformance, false, false, true) == 16u);
    CHECK(pollIntervalMs(kModeEfficiency, false, false) == 40u);
    CHECK(pollIntervalMs(kModeEfficiency, false, false, true) == 150u);
    CHECK(pollIntervalMs(kModeEfficiency, true, true) == 16u);
    CHECK(pollIntervalMs(kModeLowPower, false, false) == 50u);
    CHECK(pollIntervalMs(kModeLowPower, false, false, true) == 200u);
    CHECK(lidPollIntervalMs(true) == 150u);
    CHECK(lidPollIntervalMs(false) == 50u);
    CHECK(holdTicksForRaise(kModeEfficiency, true) == 4u);
    CHECK(holdTicksForRaise(kModeEfficiency, false) == 2u);
}

static void testClusterSmootherAntiOscillation()
{
    ClusterSmoother sm{};
    uint32_t outMax[3] = {}, outSum[3] = {};

    // AC Performance mode: transparent zero-lag passthrough.
    uint32_t rMax0[3] = { 10u, 5u, 5u }, rSum0[3] = { 15u, 8u, 8u };
    sm.filter(kModePerformance, rMax0, rSum0, outMax, outSum);
    CHECK(outMax[0] == 10u);
    uint32_t rMaxSpike[3] = { 90u, 5u, 5u }, rSumSpike[3] = { 95u, 8u, 8u };
    sm.filter(kModePerformance, rMaxSpike, rSumSpike, outMax, outSum);
    CHECK(outMax[0] == 90u);
    CHECK(sm.stepUp(0u, kModePerformance, 0u, 12u) == 12u);

    // Battery Efficiency mode: 1-tick 90% timer spike from 10% baseline is damped (50%),
    // and never jumps to 3.42 GHz turbo!
    sm.reset();
    sm.filter(kModeEfficiency, rMax0, rSum0, outMax, outSum);
    sm.filter(kModeEfficiency, rMaxSpike, rSumSpike, outMax, outSum);
    CHECK(outMax[0] == 50u); // (10 + 90 + 1) >> 1 = 50
    // Ticks 1..4 are held <= 2.19 GHz (lvl 7) by the 5-tick (~120 ms) sustained-turbo gate.
    CHECK(sm.stepUp(0u, kModeEfficiency, 3u, 12u) == 6u);
    CHECK(sm.stepUp(0u, kModeEfficiency, 6u, 12u) == 7u);
    CHECK(sm.stepUp(0u, kModeEfficiency, 7u, 12u) == 7u);
    CHECK(sm.stepUp(0u, kModeEfficiency, 7u, 12u) == 7u);
    // 5th consecutive high-demand tick unlocks ramp (+2 OPPs/tick): 7 -> 9 -> 11 -> 12.
    CHECK(sm.stepUp(0u, kModeEfficiency, 7u, 12u) == 9u);
    CHECK(sm.stepUp(0u, kModeEfficiency, 9u, 12u) == 11u);
    CHECK(sm.stepUp(0u, kModeEfficiency, 11u, 12u) == 12u);

    // Instant UI responsiveness up to 1.92 GHz (lvl 6) from 710 MHz (lvl 0).
    CHECK(sm.stepUp(1u, kModeEfficiency, 0u, 5u) == 5u);
    CHECK(sm.stepUp(1u, kModeEfficiency, 0u, 6u) == 6u);

    // Sustained 95% load converges >= 88% within 4 ticks (~96 ms).
    sm.reset();
    sm.filter(kModeEfficiency, rMax0, rSum0, outMax, outSum);
    uint32_t rSust[3] = { 95u, 0u, 0u }, sSust[3] = { 95u, 0u, 0u };
    sm.filter(kModeEfficiency, rSust, sSust, outMax, outSum); // 53
    sm.filter(kModeEfficiency, rSust, sSust, outMax, outSum); // 74
    sm.filter(kModeEfficiency, rSust, sSust, outMax, outSum); // 85
    sm.filter(kModeEfficiency, rSust, sSust, outMax, outSum); // 90
    CHECK(outMax[0] >= 88u);
}

static void testLowPowerAndThermalCap()
{
    GovInputs in{};
    in.mode = kModeLowPower;
    in.maxU[0] = 75u;
    in.maxU[2] = 80u;
    in.totalBusyPct = 120u;
    in.top1Cluster = 0u;
    CHECK(decideClusterTarget(0u, in).targetLvl == 8u);
    auto e = decideClusterTarget(2u, in);
    CHECK(e.targetLvl == 3u && e.reason == kReasonEClusterCap);

    // Thermal cap overrides all modes.
    in.thermalMaxLvl = 2u;
    auto th = decideClusterTarget(0u, in);
    CHECK(th.targetLvl == 2u && th.reason == kReasonThermalCap);
}

static void testTelemetryResidencyAndFlightRecorder()
{
    Telemetry t{};
    uint32_t lvls[3] = { 0u, 3u, 12u };
    // First call establishes baseline timestamp (0 dt).
    t.recordSlice(lvls, kModeEfficiency, 1000000000ULL);
    CHECK(t.govTicks == 1ULL && t.modeTimeNs[kModeEfficiency] == 0ULL);

    // 100 ms in {0, 3, 12}
    t.recordSlice(lvls, kModeEfficiency, 1100000000ULL);
    CHECK(t.modeTimeNs[kModeEfficiency] == 100000000ULL);
    CHECK(t.oppTimeNs[0][0] == 100000000ULL);
    CHECK(t.oppTimeNs[1][3] == 100000000ULL);
    CHECK(t.oppTimeNs[2][12] == 100000000ULL);

    // 100 ms in {12, 3, 0} -> c0 avg should be (710400 + 3417600)/2 = 2064000 kHz
    lvls[0] = 12u; lvls[2] = 0u;
    t.recordSlice(lvls, kModePerformance, 1200000000ULL);
    CHECK(t.avgKhz(0u) == 2064000u);
    CHECK(t.avgKhz(1u) == 1190400u);
    CHECK(t.avgKhz(2u) == 2064000u);

    // Sleep gap > 5 s is ignored instead of polluting residency.
    t.recordSlice(lvls, kModePerformance, 1200000000ULL + 10000000000ULL);
    CHECK(t.modeTimeNs[kModePerformance] == 100000000ULL);

    // Ring buffer wraps cleanly past 64 entries.
    for (uint32_t i = 0; i < 80u; ++i) {
        t.recordTransition(1000u + i, i % 3u, 0u, 5u, kReasonInputBoost, 22u, kModeEfficiency);
    }
    CHECK(t.freqChanges == 80ULL);
    CHECK(t.reasonCounts[kReasonInputBoost] == 80ULL);
    CHECK(t.traceCount == kTraceRingSize);
    CHECK(t.traceHead == 80u);
    CHECK(t.trace[(t.traceHead - 1u) % kTraceRingSize].uptimeMs == 1079u);
}

int main()
{
    testPowerProfileResolution();
    testAcPerformanceMatchesMainline();
    testBatteryEfficiencyCurveAndEClusterCap();
    testClusterSmootherAntiOscillation();
    testLowPowerAndThermalCap();
    testTelemetryResidencyAndFlightRecorder();
    if (gFailures) {
        std::fprintf(stderr, "%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("test_cpugov_policy: ALL PASSED\n");
    return 0;
}
