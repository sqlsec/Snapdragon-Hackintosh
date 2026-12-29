// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdspAutoload.h: Pure host-testable policy and retry loop for native kernel
// IOBSD-triggered ADSP full-image autoload (retiring com.x1e.audio-enable.plist).
// Kept free of IOKit/XNU headers so X1EGopDisplay.cpp and host ASan/UBSan tests
// execute the exact same state machine.
#pragma once

#include <stdint.h>

namespace x1e_adsp_autoload {

static constexpr uint32_t kDefaultRetryDelayMs = 500u;
static constexpr uint32_t kDefaultMaxAttempts  = 60u; // ~30 s total window
static constexpr int32_t  kStageGlinkUp        = 12;  // x1e_adsp_pas::StGlinkUp

enum class Outcome : int32_t {
    kPending          = 0,
    kDisabled         = 1, // x1e-adsp-autoload=0
    kSkippedAlreadyUp = 2, // ADSP PAS stage >= 12 already active
    kSkippedInFlight  = 3, // Concurrent manual/boot trigger already running or EBUSY
    kTriggered        = 4, // triggerMode(2) launched cleanly
    kExhausted        = 5, // Firmware remained unreadable for entire retry window
    kTriggerError     = 6, // triggerMode(2) returned non-EBUSY error
};

enum class StepAction : uint8_t {
    kTriggerNow    = 0,
    kSleepAndRetry = 1,
    kStop          = 2,
};

struct Config {
    bool     enabled      = true;
    uint32_t maxAttempts  = kDefaultMaxAttempts;
    uint32_t retryDelayMs = kDefaultRetryDelayMs;
};

struct State {
    uint32_t attempts      = 0u;
    int32_t  lastProbeRc   = 0;
    int32_t  lastTriggerRc = 0;
    Outcome  outcome       = Outcome::kPending;
};

static inline bool resolveEnabled(bool hasBootArg, uint32_t bootArgValue)
{
    return hasBootArg ? (bootArgValue != 0u) : true;
}

// Guard x1e_adsp_pas::triggerMode(2) against double-loading full ADSP when a
// legacy LaunchDaemon (com.x1e.audio-enable.plist) or manual sysctl fires after
// native kernel autoload has already reached StGlinkUp (12).
static inline bool shouldSkipMode2Trigger(int32_t pasStage)
{
    return pasStage >= kStageGlinkUp;
}

static inline StepAction decideStep(const Config &cfg, uint32_t attemptIndex,
                                    int32_t pasStage, int32_t pasRunning,
                                    int32_t fwProbeRc, Outcome *outStopOutcome)
{
    if (outStopOutcome) *outStopOutcome = Outcome::kPending;
    if (!cfg.enabled) {
        if (outStopOutcome) *outStopOutcome = Outcome::kDisabled;
        return StepAction::kStop;
    }
    if (pasStage >= kStageGlinkUp) {
        if (outStopOutcome) *outStopOutcome = Outcome::kSkippedAlreadyUp;
        return StepAction::kStop;
    }
    if (pasRunning != 0) {
        if (outStopOutcome) *outStopOutcome = Outcome::kSkippedInFlight;
        return StepAction::kStop;
    }
    if (fwProbeRc == 0) {
        return StepAction::kTriggerNow;
    }
    const uint32_t limit = cfg.maxAttempts ? cfg.maxAttempts : 1u;
    if (attemptIndex + 1u < limit) {
        return StepAction::kSleepAndRetry;
    }
    if (outStopOutcome) *outStopOutcome = Outcome::kExhausted;
    return StepAction::kStop;
}

static inline const char *outcomeName(Outcome o)
{
    switch (o) {
    case Outcome::kPending:          return "pending";
    case Outcome::kDisabled:         return "disabled";
    case Outcome::kSkippedAlreadyUp: return "already_up";
    case Outcome::kSkippedInFlight:  return "in_flight";
    case Outcome::kTriggered:        return "triggered";
    case Outcome::kExhausted:        return "exhausted";
    case Outcome::kTriggerError:     return "trigger_error";
    }
    return "unknown";
}

// Run the bounded backoff retry loop in a dedicated async kernel thread (never
// inside an IOService matching callback or start()).
template <typename ReadStageFn, typename ReadRunningFn, typename ProbeFwFn,
          typename TriggerMode2Fn, typename SleepMsFn>
static inline Outcome runAutoloadLoop(const Config &cfg,
                                      int32_t ebusyErrno,
                                      ReadStageFn &&readStage,
                                      ReadRunningFn &&readRunning,
                                      ProbeFwFn &&probeFw,
                                      TriggerMode2Fn &&triggerMode2,
                                      SleepMsFn &&sleepMs,
                                      State *outState = nullptr)
{
    State st{};
    if (!cfg.enabled) {
        st.outcome = Outcome::kDisabled;
        if (outState) *outState = st;
        return st.outcome;
    }

    const uint32_t limit = cfg.maxAttempts ? cfg.maxAttempts : 1u;
    for (uint32_t attempt = 0u; attempt < limit; ++attempt) {
        const int32_t stage = readStage();
        const int32_t running = readRunning();
        if (stage >= kStageGlinkUp) {
            st.outcome = Outcome::kSkippedAlreadyUp;
            break;
        }
        if (running != 0) {
            st.outcome = Outcome::kSkippedInFlight;
            break;
        }

        const int32_t probeRc = probeFw();
        st.attempts = attempt + 1u;
        st.lastProbeRc = probeRc;

        Outcome stopReason = Outcome::kPending;
        const StepAction act = decideStep(cfg, attempt, stage, running, probeRc, &stopReason);
        if (act == StepAction::kTriggerNow) {
            // Re-check idempotency immediately before launching triggerMode(2).
            if (readStage() >= kStageGlinkUp) {
                st.outcome = Outcome::kSkippedAlreadyUp;
                break;
            }
            if (readRunning() != 0) {
                st.outcome = Outcome::kSkippedInFlight;
                break;
            }
            const int32_t trc = triggerMode2();
            st.lastTriggerRc = trc;
            if (trc == 0) {
                st.outcome = Outcome::kTriggered;
            } else if (trc == ebusyErrno) {
                st.outcome = Outcome::kSkippedInFlight;
            } else {
                st.outcome = Outcome::kTriggerError;
            }
            break;
        }
        if (act == StepAction::kSleepAndRetry) {
            sleepMs(cfg.retryDelayMs);
            continue;
        }
        st.outcome = stopReason;
        break;
    }

    if (outState) *outState = st;
    return st.outcome;
}

} // namespace x1e_adsp_autoload
