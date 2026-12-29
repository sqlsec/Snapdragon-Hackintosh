// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host ASan+UBSan unit test for X1EAdspAutoload.h (native IOBSD ADSP autoload).
#include "X1EAdspAutoload.h"

#include <cassert>
#include <cerrno>
#include <cstdio>

using namespace x1e_adsp_autoload;

static void testFirstTrySuccess()
{
    Config cfg{};
    State st{};
    uint32_t probes = 0u, sleeps = 0u, triggers = 0u;
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        []() { return 0; },
        []() { return 0; },
        [&]() { probes++; return 0; },
        [&]() { triggers++; return 0; },
        [&](uint32_t) { sleeps++; },
        &st);
    assert(out == Outcome::kTriggered);
    assert(st.attempts == 1u);
    assert(st.lastProbeRc == 0);
    assert(st.lastTriggerRc == 0);
    assert(probes == 1u && sleeps == 0u && triggers == 1u);
}

static void testEnoentBackoffThenSuccess()
{
    Config cfg{};
    cfg.maxAttempts = 10u;
    cfg.retryDelayMs = 500u;
    State st{};
    uint32_t probes = 0u, sleeps = 0u, triggers = 0u;
    uint32_t totalSleepMs = 0u;
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        []() { return 0; },
        []() { return 0; },
        [&]() {
            probes++;
            return (probes < 4u) ? ENOENT : 0;
        },
        [&]() { triggers++; return 0; },
        [&](uint32_t ms) {
            sleeps++;
            totalSleepMs += ms;
        },
        &st);
    assert(out == Outcome::kTriggered);
    assert(st.attempts == 4u);
    assert(st.lastProbeRc == 0);
    assert(probes == 4u);
    assert(sleeps == 3u);
    assert(totalSleepMs == 1500u);
    assert(triggers == 1u);
}

static void testBootArgDisabled()
{
    assert(resolveEnabled(false, 0u) == true);
    assert(resolveEnabled(true, 1u) == true);
    assert(resolveEnabled(true, 0u) == false);

    Config cfg{};
    cfg.enabled = resolveEnabled(true, 0u);
    State st{};
    uint32_t probes = 0u, triggers = 0u, sleeps = 0u;
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        []() { return 0; },
        []() { return 0; },
        [&]() { probes++; return 0; },
        [&]() { triggers++; return 0; },
        [&](uint32_t) { sleeps++; },
        &st);
    assert(out == Outcome::kDisabled);
    assert(st.attempts == 0u);
    assert(probes == 0u && triggers == 0u && sleeps == 0u);
}

static void testConcurrentManualDedup()
{
    // Case 1: already brought up (stage >= 12) before first probe
    {
        Config cfg{};
        State st{};
        uint32_t probes = 0u, triggers = 0u;
        const Outcome out = runAutoloadLoop(
            cfg, EBUSY,
            []() { return kStageGlinkUp; },
            []() { return 0; },
            [&]() { probes++; return 0; },
            [&]() { triggers++; return 0; },
            [](uint32_t) {},
            &st);
        assert(out == Outcome::kSkippedAlreadyUp);
        assert(probes == 0u && triggers == 0u);
    }

    // Case 2: manual sysctl starts running mid-backoff
    {
        Config cfg{};
        cfg.maxAttempts = 8u;
        State st{};
        int32_t running = 0;
        uint32_t probes = 0u, triggers = 0u;
        const Outcome out = runAutoloadLoop(
            cfg, EBUSY,
            []() { return 0; },
            [&]() { return running; },
            [&]() { probes++; return ENOENT; },
            [&]() { triggers++; return 0; },
            [&](uint32_t) {
                if (probes == 2u) running = 1; // manual sysctl took over
            },
            &st);
        assert(out == Outcome::kSkippedInFlight);
        assert(probes == 2u && triggers == 0u);
    }

    // Case 3: TOCTOU race where triggerMode(2) CAS loses and returns EBUSY
    {
        Config cfg{};
        State st{};
        uint32_t triggers = 0u;
        const Outcome out = runAutoloadLoop(
            cfg, EBUSY,
            []() { return 0; },
            []() { return 0; },
            []() { return 0; },
            [&]() { triggers++; return EBUSY; },
            [](uint32_t) {},
            &st);
        assert(out == Outcome::kSkippedInFlight);
        assert(triggers == 1u && st.lastTriggerRc == EBUSY);
    }
}

static void testExhaustedWindow()
{
    Config cfg{};
    cfg.maxAttempts = 5u;
    cfg.retryDelayMs = 500u;
    State st{};
    uint32_t probes = 0u, sleeps = 0u, triggers = 0u;
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        []() { return 0; },
        []() { return 0; },
        [&]() { probes++; return ENOENT; },
        [&]() { triggers++; return 0; },
        [&](uint32_t) { sleeps++; },
        &st);
    assert(out == Outcome::kExhausted);
    assert(st.attempts == 5u);
    assert(st.lastProbeRc == ENOENT);
    assert(probes == 5u && sleeps == 4u && triggers == 0u);
}

static void testTriggerError()
{
    Config cfg{};
    State st{};
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        []() { return 0; },
        []() { return 0; },
        []() { return 0; },
        []() { return ENOMEM; },
        [](uint32_t) {},
        &st);
    assert(out == Outcome::kTriggerError);
    assert(st.lastTriggerRc == ENOMEM);
}

static void testTriggerMode2PostGlinkIdempotency()
{
    // Once native autoload reaches StGlinkUp (12), a subsequent triggerMode(2)
    // from legacy com.x1e.audio-enable.plist or manual sysctl must skip cleanly (rc=0)
    // without launching a second full ADSP reload that tears down live GLINK.
    for (int32_t s = 0; s < kStageGlinkUp; ++s)
        assert(!shouldSkipMode2Trigger(s));
    assert(shouldSkipMode2Trigger(kStageGlinkUp));
    assert(shouldSkipMode2Trigger(kStageGlinkUp + 1));

    int32_t stage = 0;
    int32_t running = 0;
    uint32_t reloadsLaunched = 0u;
    auto fakeTriggerMode2 = [&]() -> int {
        if (shouldSkipMode2Trigger(stage))
            return 0;
        if (running != 0)
            return EBUSY;
        running = 1;
        reloadsLaunched++;
        stage = kStageGlinkUp;
        running = 0;
        return 0;
    };

    Config cfg{};
    State st{};
    const Outcome out = runAutoloadLoop(
        cfg, EBUSY,
        [&]() { return stage; },
        [&]() { return running; },
        []() { return 0; },
        fakeTriggerMode2,
        [](uint32_t) {},
        &st);
    assert(out == Outcome::kTriggered);
    assert(reloadsLaunched == 1u && stage == kStageGlinkUp);

    // Legacy plist / manual sysctl invokes triggerMode(2) after autoload completed:
    assert(fakeTriggerMode2() == 0);
    assert(reloadsLaunched == 1u);
}

int main()
{
    testFirstTrySuccess();
    testEnoentBackoffThenSuccess();
    testBootArgDisabled();
    testConcurrentManualDedup();
    testExhaustedWindow();
    testTriggerError();
    testTriggerMode2PostGlinkIdempotency();
    puts("PASS X1EAdspAutoload: first-try, ENOENT backoff, boot-arg off, manual dedup, exhaustion, error, mode2 idempotency");
    return 0;
}
