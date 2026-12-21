// SPDX-License-Identifier: MIT
// Pure battery rate/time policy for the X1E AppleSmartBattery publisher.
// Host-tested without IOKit; X1EGopDisplay.cpp and X1EBattery.h consume it.
#pragma once
#include <stdint.h>

namespace x1e_batt_policy {

static constexpr uint32_t kUnknownTime = 0xFFFFFFFFu;
static constexpr uint32_t kUnknownMinutes = 65535u;
static constexpr uint32_t kMaxMinutes = 65534u;
static constexpr uint32_t kMaxSeconds = kMaxMinutes * 60u;
static constexpr uint32_t kMinValidVoltageMv = 3000u;
static constexpr uint32_t kEmaWindow = 8u;

struct RateSample {
    bool valid = false;
    bool negative = false;
    int32_t milliamps = 0;
    uint32_t magnitude = 0;
};

// Battmgr status.rate is a signed 32-bit magnitude; 0xFFFFFFFF and INT32_MIN are
// invalid sentinels, never currents. powerUnit 0 = mWh/mW (convert mW->mA via
// pack voltage), non-zero = mAh/mA. Sign is negative when discharging OR the
// signed rate is negative, so negative discharge samples cannot flip positive.
static inline RateSample decodeRate(uint32_t rawRate, uint32_t powerUnit,
                                     uint32_t voltageMv, bool discharging)
{
    RateSample out;
    if (rawRate == 0xFFFFFFFFu) return out;
    const int32_t signedRate = static_cast<int32_t>(rawRate);
    const int32_t int32Min = (-2147483647 - 1);
    if (signedRate == int32Min) return out;

    if (signedRate == 0) {
        out.valid = true;
        return out;
    }

    const uint64_t magnitude = signedRate < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(signedRate))
        : static_cast<uint64_t>(signedRate);
    uint64_t milliamps = magnitude;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv) return out;
        milliamps = (magnitude * 1000ULL) / voltageMv;
    }
    if (milliamps > 0x7FFFFFFFULL) milliamps = 0x7FFFFFFFULL;

    out.valid = true;
    out.magnitude = static_cast<uint32_t>(milliamps);
    out.negative = (milliamps != 0ULL) && (discharging || signedRate < 0);
    out.milliamps = out.negative
        ? -static_cast<int32_t>(milliamps)
        : static_cast<int32_t>(milliamps);
    return out;
}

// Bounded EMA of recent nonzero current samples. A zero sample invalidates the
// average (no divide-by-zero, no stale estimate), and a sign change resets it
// immediately so charge/discharge transitions do not linger near 0 mA.
struct Estimator {
    int32_t avgMa = 0;
    bool valid = false;
    uint32_t samples = 0;
};

static inline void estimatorReset(Estimator &e)
{
    e.avgMa = 0;
    e.valid = false;
    e.samples = 0;
}

static inline void estimatorObserve(Estimator &e, int32_t amperageMa)
{
    if (amperageMa == 0) {
        estimatorReset(e);
        return;
    }
    if (!e.valid || ((amperageMa > 0) != (e.avgMa > 0))) {
        e.avgMa = amperageMa;
        e.valid = true;
        e.samples = 1;
        return;
    }
    const int32_t delta = amperageMa - e.avgMa;
    e.avgMa += delta / static_cast<int32_t>(kEmaWindow);
    if (e.avgMa == 0) e.avgMa = amperageMa;
    if (e.samples != 0xFFFFFFFFu) ++e.samples;
}

struct Inputs {
    bool external = false;
    bool charging = false;
    bool full = false;             // external && !charging && !discharging && pct>=98
    bool discharging = false;
    bool rawTteValid = false;
    bool rawTtfValid = false;
    uint32_t rawTteSec = 0;        // 0 and kUnknownTime are invalid
    uint32_t rawTtfSec = 0;
    uint32_t curCap = 0;
    uint32_t fullCap = 0;
    uint32_t powerUnit = 1;        // 0 = mWh, non-zero = mAh
    uint32_t voltageMv = 0;
    bool estimatorStale = false;   // no fresh BAT_STATUS within bound
};

struct Estimate {
    uint32_t tteSec = 0;
    uint32_t ttfSec = 0;
    bool tteValid = false;
    bool ttfValid = false;
    bool tteFallback = false;
    bool ttfFallback = false;
    uint32_t tteMinutes = kUnknownMinutes;
    uint32_t ttfMinutes = kUnknownMinutes;
};

static inline uint32_t secondsToMinutes(uint32_t seconds, bool valid)
{
    if (!valid || seconds == kUnknownTime) return kUnknownMinutes;
    uint64_t minutes = (static_cast<uint64_t>(seconds) + 59ULL) / 60ULL;
    if (minutes > kMaxMinutes) minutes = kMaxMinutes;
    return static_cast<uint32_t>(minutes);
}

// Convert a capacity delta to seconds at a signed current. Rejects zero current,
// unknown pack voltage for mWh data and overflow; clamps to kMaxSeconds so a
// valid estimate never collides with the 65535-minute "unknown" sentinel.
static inline bool secondsForCapacity(uint32_t capacity, int32_t amperageMa,
                                       uint32_t powerUnit, uint32_t voltageMv,
                                       uint32_t &outSeconds)
{
    if (capacity == 0u || amperageMa == 0) return false;
    const uint64_t magnitude = amperageMa < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(amperageMa))
        : static_cast<uint64_t>(amperageMa);
    if (magnitude == 0u) return false;

    uint64_t seconds = 0u;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv) return false;
        const uint64_t divisor = magnitude * static_cast<uint64_t>(voltageMv);
        if (divisor == 0u) return false;
        seconds = (static_cast<uint64_t>(capacity) * 3600000ULL) / divisor;
    } else {
        seconds = (static_cast<uint64_t>(capacity) * 3600ULL) / magnitude;
    }
    if (seconds == 0u) seconds = 1u;
    if (seconds > kMaxSeconds) seconds = kMaxSeconds;
    outSeconds = static_cast<uint32_t>(seconds);
    return true;
}

// Resolve effective time-to-empty/full. Raw battmgr replies win when valid and
// non-zero; otherwise bounded EMA estimates fill the gap. Full-on-AC yields a
// real 0-minute time-to-full instead of leaving the 65535 sentinel.
static inline Estimate computeEstimate(const Inputs &in, const Estimator &est)
{
    Estimate out;

    if (in.rawTteValid && in.rawTteSec != 0u && in.rawTteSec != kUnknownTime) {
        out.tteSec = in.rawTteSec;
        out.tteValid = true;
        out.tteMinutes = secondsToMinutes(out.tteSec, true);
    }
    if (in.rawTtfValid && in.rawTtfSec != 0u && in.rawTtfSec != kUnknownTime) {
        out.ttfSec = in.rawTtfSec;
        out.ttfValid = true;
        out.ttfMinutes = secondsToMinutes(out.ttfSec, true);
    }

    if (in.external && !in.charging && in.full) {
        out.ttfSec = 0u;
        out.ttfValid = true;
        out.ttfMinutes = 0u;
        out.ttfFallback = true;
    }

    if (!out.tteValid && !in.external && !in.charging) {
        if (in.curCap == 0u) {
            out.tteSec = 0u;
            out.tteValid = true;
            out.tteMinutes = 0u;
            out.tteFallback = true;
        } else if (!in.estimatorStale && est.valid && est.avgMa < 0) {
            uint32_t seconds = 0u;
            if (secondsForCapacity(in.curCap, est.avgMa, in.powerUnit,
                                   in.voltageMv, seconds)) {
                out.tteSec = seconds;
                out.tteValid = true;
                out.tteFallback = true;
                out.tteMinutes = secondsToMinutes(seconds, true);
            }
        }
    }

    if (!out.ttfValid && in.charging && in.external &&
        !in.estimatorStale && est.valid && est.avgMa > 0) {
        if (in.fullCap > in.curCap) {
            uint32_t seconds = 0u;
            if (secondsForCapacity(in.fullCap - in.curCap, est.avgMa, in.powerUnit,
                                   in.voltageMv, seconds)) {
                out.ttfSec = seconds;
                out.ttfValid = true;
                out.ttfFallback = true;
                out.ttfMinutes = secondsToMinutes(seconds, true);
            }
        } else if (in.fullCap != 0u && in.curCap >= in.fullCap) {
            out.ttfSec = 0u;
            out.ttfValid = true;
            out.ttfMinutes = 0u;
            out.ttfFallback = true;
        }
    }

    return out;
}

static inline uint32_t selectTimeRemainingMinutes(bool charging, bool full,
                                                   bool external,
                                                   const Estimate &e)
{
    const bool wantFull = charging || (external && full);
    if (wantFull) return e.ttfValid ? e.ttfMinutes : kUnknownMinutes;
    return e.tteValid ? e.tteMinutes : kUnknownMinutes;
}

} // namespace x1e_batt_policy
