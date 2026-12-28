// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for R1b: protection before policy.
// All high temperatures are synthetic host inputs; no hardware is touched.
#include "X1EProtection.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

using namespace x1e_protect;

static SensorSample allValid(int32_t tempMc)
{
    SensorSample s = {};
    s.anyValid = true;
    s.validMask = 0x1Fu;
    s.overallMc = tempMc;
    s.clusterMaxMc[0] = s.clusterMaxMc[1] = s.clusterMaxMc[2] = tempMc;
    s.gpuMaxMc = tempMc;
    s.nspMaxMc = tempMc;
    return s;
}

static SensorSample partialValid(int32_t tempMc, uint32_t mask)
{
    SensorSample s = allValid(tempMc);
    s.validMask = mask;
    return s;
}

static void testThermalSequence95()
{
    // 95 C configuration: 94 -> 95 -> 100 -> 96 -> 91 -> 90 C
    // expected thr 0 -> 1 -> 2 -> 1 -> 1 -> 0 (host-simulated temperatures only).
    const int32_t temps[] = { 94000, 95000, 100000, 96000, 91000, 90000 };
    const ThermalState expect[] = {
        ThermalState::Normal, ThermalState::Soft, ThermalState::Critical,
        ThermalState::Soft, ThermalState::Soft, ThermalState::Normal,
    };
    const uint32_t expectCpu[] = { 12u, 8u, 1u, 8u, 8u, 12u };
    const int32_t expectGpu[] = { 11, 9, 2, 9, 9, 11 };

    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    for (unsigned i = 0; i < sizeof(temps) / sizeof(temps[0]); ++i) {
        now += 250000000ULL;
        ProtectionUpdate u = updateProtection(st, allValid(temps[i]), now, 95, false);
        assert(u.sensor == SensorState::Valid);
        assert(st.thermal == expect[i]);
        assert(u.thermalCpuCap == expectCpu[i]);
        assert(u.thermalGpuCap == expectGpu[i]);
        assert(u.boostAllowed);
        if (i == 1) {
            // 94 -> 95 tightens CPU 12->8; must wake executor and skip hold.
            assert(u.capTightened && u.wakeExecutor && u.skipHold);
        }
        if (i == 2) {
            // 95 -> 100 tightens 8->1, GPU 9->2; alert not triggered for valid heat.
            assert(u.capTightened && u.wakeExecutor && !u.alert && !u.experimentStopped);
        }
        if (i == 3) {
            // 100 -> 96 relaxes to soft but retains GPU/CPU soft ceiling.
            assert(u.capRelaxed && !u.capTightened);
        }
        if (i == 5) {
            // 91 -> 90 reaches <= limit-5 and returns to Normal.
            assert(u.capRelaxed);
        }
    }
    assert(st.thermal == ThermalState::Normal && st.finalCpuCap == 12u && st.finalGpuCap == 11);
}

static void testGpuTiers()
{
    // Existing GPU tiers with hysteresis preserved:
    // <76 -> 13, 76..80 keeps 13 unless already lower, >=80 -> 12/11, >=86 -> 11,
    // Soft -> 9, Critical -> 2.
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    auto step = [&](int32_t mc) {
        now += 250000000ULL;
        updateProtection(st, allValid(mc), now, 95, false);
        return st.gpuOpp;
    };
    assert(step(75000) == 13);
    assert(step(77000) == 13); // not yet >=80, previous 13 stays
    assert(step(81000) == 12); // >=80, previous 13 -> 12
    assert(step(87000) == 11); // >=86
    assert(step(90000) == 11); // Normal at <=90, still >=86
    assert(step(95000) == 9);  // Soft
    assert(step(100000) == 2); // Critical
    assert(step(70000) == 13); // back under 76
}

static void testNoSamplesAndFailure()
{
    // No sample at all -> Failed conservative gear, alert once, experiment stopped.
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    SensorSample none = {};
    ProtectionUpdate u = updateProtection(st, none, now, 95, false);
    assert(u.sensor == SensorState::Failed);
    assert(u.thermal == ThermalState::Critical);
    assert(u.thermalCpuCap == 1u && u.thermalGpuCap == 2);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
    assert(u.alert && u.experimentStopped && !u.boostAllowed);
    assert(u.capTightened && u.wakeExecutor && u.skipHold);

    // Subsequent failure does not re-alert, but stays stopped.
    now += 250000000ULL;
    u = updateProtection(st, none, now, 95, false);
    assert(!u.alert && u.experimentStopped && !u.boostAllowed);
    assert(st.finalCpuCap == 1u && st.finalGpuCap == 2);

    // Establish a soft ceiling, then go stale (<3 invalid samples): never relax, no boost.
    ProtectionState st2 = {};
    now = 1000000000ULL;
    updateProtection(st2, allValid(96000), now, 95, false);
    assert(st2.finalCpuCap == 8u && st2.finalGpuCap == 9);
    assert(st2.boostAllowed);
    now += 250000000ULL;
    u = updateProtection(st2, none, now, 95, false);
    assert(u.sensor == SensorState::Stale);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 9); // not relaxed
    assert(!u.boostAllowed && !u.capTightened && !u.experimentStopped);
    now += 250000000ULL;
    u = updateProtection(st2, none, now, 95, false);
    assert(u.sensor == SensorState::Stale && u.finalCpuCap == 8u && !u.boostAllowed);
    now += 250000000ULL;
    // Third consecutive invalid sample -> Failed; conservative min(prev, 1/2).
    u = updateProtection(st2, none, now, 95, false);
    assert(u.sensor == SensorState::Failed && u.experimentStopped && u.alert);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
    assert(u.capTightened && u.wakeExecutor && u.skipHold);
}

static void testPartialInvalid()
{
    // Partial sensor loss must never relax an existing ceiling.
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    updateProtection(st, allValid(96000), now, 95, false); // soft 8/9
    assert(st.finalCpuCap == 8u && st.finalGpuCap == 9 && st.boostAllowed);

    // Cold partial sample (only clusters valid, GPU missing): no relaxation.
    now += 250000000ULL;
    ProtectionUpdate u = updateProtection(st, partialValid(60000, 0x07u), now, 95, false);
    assert(u.sensor == SensorState::Partial);
    assert(!u.boostAllowed);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 9);
    assert(!u.capRelaxed);

    // Hot partial sample that is stricter may tighten (protection can always tighten).
    now += 250000000ULL;
    u = updateProtection(st, partialValid(100000, 0x07u), now, 95, false);
    assert(u.sensor == SensorState::Partial);
    assert(u.thermal == ThermalState::Critical);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
    assert(u.capTightened && !u.boostAllowed);
}

static void testLowPowerOverlap()
{
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    ProtectionUpdate u = updateProtection(st, allValid(60000), now, 95, true);
    assert(u.sensor == SensorState::Valid);
    assert(u.thermal == ThermalState::Normal);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 2); // LPM caps CPU 8 / GPU 2
    assert(u.capTightened && u.wakeExecutor && u.skipHold); // LPM overlap tightened from 12/13
    assert(u.boostAllowed);

    // Critical thermal + LPM keeps the stricter critical limits.
    now += 250000000ULL;
    u = updateProtection(st, allValid(101000), now, 95, true);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);

    // LPM off again: thermal remains critical, no relaxation above critical.
    now += 250000000ULL;
    u = updateProtection(st, allValid(101000), now, 95, false);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
}

static void testSleepWakeResample()
{
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    updateProtection(st, allValid(70000), now, 95, false);
    assert(st.boostAllowed);

    beginSleep(st);
    assert(st.sleeping && !st.boostAllowed);
    now += 1000000000ULL;
    // During sleep a valid sample does not re-enable boost.
    updateProtection(st, allValid(70000), now, 95, false);
    assert(st.boostAllowed == false);

    // Wake without a fresh sample: still no boost, existing cap unchanged.
    endSleep(st);
    now += 250000000ULL;
    ProtectionUpdate u = updateProtection(st, SensorSample{}, now, 95, false);
    assert(!u.boostAllowed);
    assert(st.finalCpuCap == 12u);

    // Wake with fresh valid sample re-enables boost and applies current temperature.
    now += 250000000ULL;
    u = updateProtection(st, allValid(70000), now, 95, false);
    assert(u.sensor == SensorState::Valid && u.boostAllowed);
}

static void testFinalDemandEnforcement()
{
    // Queued request was computed under cap 12; cap tightens to 8 before send.
    FinalDemandInput q = {};
    q.raw[0] = 12u; q.raw[1] = 10u; q.raw[2] = 12u;
    q.floor[0] = 12u; q.floor[1] = 5u; q.floor[2] = 10u;
    q.hwMaxLvl = 12u;
    q.thermalCapLvl = 12u;
    q.lowPower = false;
    q.generation = 7u;
    q.expectedGeneration = 7u;
    q.prevCapLvl = 12u;
    q.newCapLvl = 12u;
    FinalDemand d = enforceFinalDemand(q);
    assert(!d.skipHold && !d.recompute && d.effectiveCap == 12u);
    assert(d.lvl[0] == 12u && d.lvl[1] == 10u && d.lvl[2] == 12u);

    // Cap tightened while queued: recompute, skip hold, cap applied to every cluster.
    q.prevCapLvl = 12u;
    q.newCapLvl = 8u;
    q.thermalCapLvl = 8u;
    d = enforceFinalDemand(q);
    assert(d.capDropped && d.skipHold && d.recompute);
    assert(d.effectiveCap == 8u);
    assert(d.lvl[0] == 8u && d.lvl[1] == 8u && d.lvl[2] == 8u);

    // Floor beats demand, then cap still wins.
    q.newCapLvl = 6u; q.thermalCapLvl = 6u; q.floor[1] = 5u; q.raw[1] = 2u;
    d = enforceFinalDemand(q);
    assert(d.lvl[1] == 5u && d.lvl[0] == 6u);

    // Generation changed during send -> immediate recompute even without cap change.
    q.prevCapLvl = 12u; q.newCapLvl = 12u; q.thermalCapLvl = 12u;
    q.generation = 8u; q.expectedGeneration = 7u;
    d = enforceFinalDemand(q);
    assert(d.recompute && !d.skipHold);

    // Hardware max and LPM stack with thermal ceiling (min of all).
    q.generation = 8u; q.expectedGeneration = 8u;
    q.hwMaxLvl = 10u; q.thermalCapLvl = 9u; q.lowPower = true;
    d = enforceFinalDemand(q);
    assert(d.effectiveCap == 8u); // min(hw 10, thermal 9, LPM 8)
    q.lowPower = false;
    d = enforceFinalDemand(q);
    assert(d.effectiveCap == 9u); // min(hw 10, thermal 9)

    // GPU: raw 13/12/11 under a dynamic cap of 11 all clamp to 11.
    for (int32_t raw = 11; raw <= 13; ++raw)
        assert(clampGpuDemand(raw, 0, 13, 11, false) == 11);
    assert(clampGpuDemand(13, 6, 13, 11, false) == 11);
    assert(clampGpuDemand(4, 6, 13, 11, false) == 6); // floor beats demand
    assert(clampGpuDemand(12, 0, 11, 13, false) == 11); // hardware fuse max
    assert(clampGpuDemand(12, 0, 13, 13, true) == 2); // LPM cap
    bool capDropped = false;
    assert(clampGpuDemand(12, 0, 13, 11, false, &capDropped, 13) == 11 && capDropped);
    capDropped = false;
    assert(clampGpuDemand(12, 0, 13, 11, false, &capDropped, 11) == 11 && !capDropped);
}

static void testPartialDomainTimeout()
{
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    updateProtection(st, allValid(70000), now, 95, false);
    assert(st.sensor == SensorState::Valid && st.finalCpuCap == 12u &&
           st.finalGpuCap == 13);

    // GPU domain missing while clusters remain valid: Partial inside the
    // per-domain timeout, then escalates to Failed once GPU has been missing
    // longer than staleAfter (1.5 s), even though other domains stay valid.
    ProtectionUpdate u = {};
    for (uint32_t i = 0; i < 6u; ++i) {
        now += 250000000ULL;
        u = updateProtection(st, partialValid(70000, 0x07u), now, 95, false);
        assert(u.sensor == SensorState::Partial);
        assert(!u.boostAllowed && !st.experimentStopped);
        assert(st.finalCpuCap == 12u && st.finalGpuCap == 13); // never relaxes
    }
    now += 250000000ULL; // GPU last valid 1.75 s ago (> 1.5 s)
    u = updateProtection(st, partialValid(70000, 0x07u), now, 95, false);
    assert(u.sensor == SensorState::Failed);
    assert(u.thermal == ThermalState::Critical);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
    assert(u.alert && u.experimentStopped && u.capTightened && u.wakeExecutor &&
           u.skipHold);
    assert(!u.boostAllowed);

    // New generation resets the per-domain timeout base: the same partial mask
    // is Partial again rather than inheriting the old generation's timeout.
    ProtectionState fresh = {};
    now = 1000000000ULL;
    updateProtection(fresh, allValid(70000), now, 95, false, 1u);
    now += 1800000000ULL;
    u = updateProtection(fresh, partialValid(70000, 0x07u), now, 95, false, 2u);
    assert(u.generationChanged && u.sensor == SensorState::Partial);
    assert(fresh.finalCpuCap == 12u && fresh.finalGpuCap == 13);

    // A domain that has never been valid in this generation also escalates
    // after the per-domain timeout.
    ProtectionState neverGpu = {};
    now = 1000000000ULL;
    u = updateProtection(neverGpu, partialValid(70000, 0x07u), now, 95, false);
    assert(u.sensor == SensorState::Partial && !u.boostAllowed);
    now += 1600000000ULL;
    u = updateProtection(neverGpu, partialValid(70000, 0x07u), now, 95, false);
    assert(u.sensor == SensorState::Failed && u.experimentStopped && u.alert);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
}

static void testLowPowerNoSample()
{
    // LPM cap application uses existing thermal state only (no sampling).
    ProtectionState st = {};
    uint64_t now = 1000000000ULL;
    updateProtection(st, allValid(70000), now, 95, false);
    assert(st.finalCpuCap == 12u && st.finalGpuCap == 13);
    const uint32_t validMaskBefore = st.validMask;
    const uint64_t lastValidBefore = st.lastAnyValidNs;
    ProtectionUpdate u = applyLowPowerCap(st, true);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 2);
    assert(u.capTightened && u.wakeExecutor && u.skipHold && !u.capRelaxed);
    assert(st.validMask == validMaskBefore && st.lastAnyValidNs == lastValidBefore);
    assert(u.thermal == st.thermal && u.boostAllowed == st.boostAllowed);
    // Soft thermal ceiling + LPM keeps the stricter per-component limit.
    ProtectionState st2 = {};
    now = 1000000000ULL;
    updateProtection(st2, allValid(96000), now, 95, false);
    u = applyLowPowerCap(st2, true);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 2 && u.capTightened);
    // Turning LPM off restores the thermal ceiling (relaxation, not a tighten).
    u = applyLowPowerCap(st2, false);
    assert(u.finalCpuCap == 8u && u.finalGpuCap == 9);
    assert(u.capRelaxed && !u.capTightened && !u.skipHold);
    // LPM on a 95C critical state remains critical CPU1 / GPU2.
    ProtectionState st3 = {};
    now = 1000000000ULL;
    updateProtection(st3, allValid(101000), now, 95, false);
    u = applyLowPowerCap(st3, true);
    assert(u.finalCpuCap == 1u && u.finalGpuCap == 2);
}

static void testFinalSendAudit()
{
    FinalSendAudit a = {12u, 12u, 5u, 5u, false, false, {12u, 10u, 8u}};
    assert(!finalSendNeedsReschedule(a));

    // Cap tightened during the send while a previously written domain is high.
    a.capTightenedDuring = true;
    a.endEffectiveCap = 8u;
    a.appliedLvl[0] = 12u;
    assert(finalSendNeedsReschedule(a));

    // LPM/effective cap lower at the end (no explicit flag) still reschedules.
    a = {12u, 8u, 5u, 5u, false, false, {8u, 8u, 8u}};
    assert(finalSendNeedsReschedule(a));

    // Generation changed during or after the send.
    a = {12u, 12u, 5u, 6u, false, false, {12u, 12u, 12u}};
    assert(finalSendNeedsReschedule(a));
    a = {12u, 12u, 5u, 5u, false, true, {12u, 12u, 12u}};
    assert(finalSendNeedsReschedule(a));

    // A previously written domain above the final cap is caught directly.
    a = {8u, 8u, 5u, 5u, false, false, {12u, 8u, 8u}};
    assert(finalSendNeedsReschedule(a));
    a.appliedLvl[0] = 8u;
    assert(!finalSendNeedsReschedule(a));
}

int main()
{
    testThermalSequence95();
    testGpuTiers();
    testNoSamplesAndFailure();
    testPartialInvalid();
    testPartialDomainTimeout();
    testLowPowerOverlap();
    testLowPowerNoSample();
    testSleepWakeResample();
    testFinalDemandEnforcement();
    testFinalSendAudit();
    printf("test_protection_chain: PASS (95C hysteresis, per-domain timeout, LPM, sleep, failure, final clamp)\n");
    return 0;
}
