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
static constexpr uint32_t kNominalVoltageMv = 7720u;
static constexpr uint32_t kMinDesignVoltageMv = 5000u;
static constexpr uint32_t kMaxDesignVoltageMv = 25000u;
static constexpr uint32_t kEmaWindow = 8u;
static constexpr uint64_t kAcDisconnectDebounceNs = 1500000000ULL; // 1.5 s

// Qualcomm sc8280xp/x1e80100 BAT_STATUS.temperature is signed centi-Celsius
// (e.g. 2950 = 29.50 C; verified against mainline Linux qcom_battmgr.c
// DIV_ROUND_CLOSEST(temp, 10) -> 295 deci-C on Yoga Slim 7x).
static inline bool tempCentiCValid(uint32_t rawTemp)
{
    const int32_t t = static_cast<int32_t>(rawTemp);
    return t > -4000 && t < 12000;
}

static inline int32_t tempCentiC(uint32_t rawTemp)
{
    return static_cast<int32_t>(rawTemp);
}

static inline uint32_t effectiveNominalMv(uint32_t designMv)
{
    if (designMv >= kMinDesignVoltageMv && designMv <= kMaxDesignVoltageMv)
        return designMv;
    return kNominalVoltageMv;
}

static inline uint32_t capacityToMah(uint32_t value, uint32_t powerUnit, uint32_t designMv = kNominalVoltageMv)
{
    if (powerUnit != 0u)
        return value;
    const uint32_t mv = effectiveNominalMv(designMv);
    return static_cast<uint32_t>((static_cast<uint64_t>(value) * 1000ULL) / mv);
}

// Debounces brief AC disconnect glitches (< 1.5 s USB-C PD renegotiations) while
// allowing instant AC reconnects (0 ms delay), matching macOS AppleSmartBattery behavior.
struct ExternalDebounce {
    bool     initialized = false;
    bool     effectiveExternal = false;
    bool     disconnectPending = false;
    uint64_t disconnectSinceNs = 0ULL;
    uint32_t absorbedGlitches = 0u;

    void reset() {
        initialized = false;
        effectiveExternal = false;
        disconnectPending = false;
        disconnectSinceNs = 0ULL;
    }

    bool observe(bool rawExternal, uint64_t nowNs, bool *outNeedsRecheck = nullptr) {
        if (outNeedsRecheck)
            *outNeedsRecheck = false;
        if (!initialized) {
            initialized = true;
            effectiveExternal = rawExternal;
            disconnectPending = false;
            disconnectSinceNs = 0ULL;
            return effectiveExternal;
        }
        if (rawExternal) {
            if (disconnectPending) {
                ++absorbedGlitches;
                disconnectPending = false;
                disconnectSinceNs = 0ULL;
            }
            effectiveExternal = true;
            return true;
        }
        // rawExternal == false
        if (!effectiveExternal) {
            disconnectPending = false;
            disconnectSinceNs = 0ULL;
            return false;
        }
        if (!disconnectPending) {
            disconnectPending = true;
            disconnectSinceNs = nowNs;
            if (outNeedsRecheck)
                *outNeedsRecheck = true;
            return true;
        }
        if (nowNs >= disconnectSinceNs && (nowNs - disconnectSinceNs) >= kAcDisconnectDebounceNs) {
            effectiveExternal = false;
            disconnectPending = false;
            disconnectSinceNs = 0ULL;
            return false;
        }
        if (outNeedsRecheck)
            *outNeedsRecheck = true;
        return true;
    }
};

// Comparable digest of user-visible IOPMPowerSource state used to suppress redundant
// updateStatus() broadcasts when a 5-second BAT_STATUS poll shows no meaningful change.
struct PublishDigest {
    bool     external = false;
    bool     charging = false;
    bool     full = false;
    bool     limitEnabled = false;
    bool     limitHeld = false;
    bool     limitPending = false;
    int32_t  percent = 0;
    int32_t  amperageMa = 0;
    uint32_t voltageMv = 0;
    uint32_t curCap = 0;
    uint32_t fullCap = 0;
    uint32_t designCap = 0;
    uint32_t cycleCount = 0;
    uint32_t tempDeciK = 0;
    uint32_t tteMin = kUnknownMinutes;
    uint32_t ttfMin = kUnknownMinutes;
    uint32_t chgSource = 0;
    uint32_t appliedStop = 100u;
    uint32_t powerUnit = 0;
};

static inline uint32_t absDiffU32(uint32_t a, uint32_t b)
{
    return (a >= b) ? (a - b) : (b - a);
}

static inline uint32_t absDiffI32(int32_t a, int32_t b)
{
    const int64_t d = static_cast<int64_t>(a) - static_cast<int64_t>(b);
    return static_cast<uint32_t>(d < 0 ? -d : d);
}

static inline bool shouldPublishUpdate(bool hasPrev, const PublishDigest &prev, const PublishDigest &cur)
{
    if (!hasPrev)
        return true;
    if (prev.external != cur.external ||
        prev.charging != cur.charging ||
        prev.full != cur.full ||
        prev.limitEnabled != cur.limitEnabled ||
        prev.limitHeld != cur.limitHeld ||
        prev.limitPending != cur.limitPending ||
        prev.percent != cur.percent ||
        prev.fullCap != cur.fullCap ||
        prev.designCap != cur.designCap ||
        prev.cycleCount != cur.cycleCount ||
        prev.tteMin != cur.tteMin ||
        prev.ttfMin != cur.ttfMin ||
        prev.chgSource != cur.chgSource ||
        prev.appliedStop != cur.appliedStop ||
        prev.powerUnit != cur.powerUnit)
        return true;

    // Sign or zero-crossing transition on current must publish immediately.
    const bool prevZero = (prev.amperageMa == 0);
    const bool curZero  = (cur.amperageMa == 0);
    if (prevZero != curZero || (!curZero && (prev.amperageMa < 0) != (cur.amperageMa < 0)))
        return true;
    if (absDiffI32(prev.amperageMa, cur.amperageMa) >= 25u)
        return true;
    if (absDiffU32(prev.voltageMv, cur.voltageMv) >= 25u)
        return true;
    if (absDiffU32(prev.tempDeciK, cur.tempDeciK) >= 5u) // >= 0.5 C
        return true;
    if ((cur.curCap == 0u) != (prev.curCap == 0u) ||
        (cur.fullCap > 0u && ((cur.curCap >= cur.fullCap) != (prev.curCap >= prev.fullCap))) ||
        absDiffU32(prev.curCap, cur.curCap) >= 50u)
        return true;

    return false;
}

struct RateSample {
    bool valid = false;
    bool negative = false;
    int32_t milliamps = 0;
};

// Battmgr status.rate is a signed 32-bit value; 0xFFFFFFFF and INT32_MIN are
// invalid sentinels, never currents. powerUnit 0 = mWh/mW (convert mW->mA via
// pack voltage), 1 = mAh/mA. Sign is negative when discharging OR the
// signed rate is negative, so negative discharge samples cannot flip positive.
static inline RateSample decodeRate(uint32_t rawRate, uint32_t powerUnit,
                                     uint32_t voltageMv, bool discharging)
{
    RateSample out;
    if (rawRate == 0xFFFFFFFFu || rawRate == 0x80000000u || powerUnit > 1u) return out;
    const int32_t signedRate = static_cast<int32_t>(rawRate);

    if (signedRate == 0) {
        out.valid = true;
        return out;
    }

    const uint64_t magnitude = signedRate < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(signedRate))
        : static_cast<uint64_t>(signedRate);
    uint64_t milliamps = magnitude;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv || voltageMv == 0xFFFFFFFFu) return out;
        milliamps = (magnitude * 1000ULL) / voltageMv;
    }

    out.valid = true;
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
    const int64_t delta = static_cast<int64_t>(amperageMa) - e.avgMa;
    e.avgMa += static_cast<int32_t>(delta / kEmaWindow);
    if (e.samples != 0xFFFFFFFFu) ++e.samples;
}

// BAT_STATUS and the two time replies arrive independently. A late reply for
// one direction must not extend the lifetime of the other.
struct TimeReply {
    uint32_t seconds = kUnknownTime;
    uint64_t deadline = 0;

    void update(uint32_t value, uint64_t expires) {
        seconds = value == 0u ? kUnknownTime : value;
        deadline = seconds == kUnknownTime ? 0u : expires;
    }

    bool expire(uint64_t now) {
        if (!deadline || now < deadline) return false;
        *this = {};
        return true;
    }
};

struct TimeState {
    Estimator current;
    TimeReply empty;
    TimeReply full;
    uint64_t statusDeadline = 0;

    void observe(int32_t ma, uint64_t now, uint64_t expires, bool changedSource) {
        if (changedSource) *this = {};
        expire(now);
        estimatorObserve(current, ma);
        statusDeadline = expires;
    }

    bool expire(uint64_t now) {
        if (statusDeadline && now >= statusDeadline) {
            *this = {};
            return true;
        }
        const bool expiredEmpty = empty.expire(now);
        const bool expiredFull = full.expire(now);
        return expiredEmpty || expiredFull;
    }
};

struct Inputs {
    bool external = false;
    bool charging = false;
    bool full = false;
    uint32_t curCap = 0;
    uint32_t fullCap = 0;
    uint32_t powerUnit = 1; // 0 = mWh, 1 = mAh
    uint32_t voltageMv = 0;
};

struct Estimate {
    uint32_t tteSec = kUnknownTime;
    uint32_t ttfSec = kUnknownTime;
};

static inline uint32_t secondsToMinutes(uint32_t seconds)
{
    if (seconds == kUnknownTime) return kUnknownMinutes;
    uint64_t minutes = (static_cast<uint64_t>(seconds) + 59ULL) / 60ULL;
    if (minutes > kMaxMinutes) minutes = kMaxMinutes;
    return static_cast<uint32_t>(minutes);
}

// Clamp to kMaxSeconds so a valid estimate never collides with 65535 minutes.
static inline uint32_t secondsForCapacity(uint32_t capacity, int32_t amperageMa,
                                          uint32_t powerUnit, uint32_t voltageMv)
{
    if (!capacity || capacity == 0xFFFFFFFFu || amperageMa == 0 || powerUnit > 1u)
        return kUnknownTime;
    const uint64_t magnitude = amperageMa < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(amperageMa))
        : static_cast<uint64_t>(amperageMa);

    uint64_t seconds = 0u;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv || voltageMv == 0xFFFFFFFFu) return kUnknownTime;
        const uint64_t divisor = magnitude * static_cast<uint64_t>(voltageMv);
        seconds = (static_cast<uint64_t>(capacity) * 3600000ULL) / divisor;
    } else {
        seconds = (static_cast<uint64_t>(capacity) * 3600ULL) / magnitude;
    }
    if (seconds == 0u) seconds = 1u;
    if (seconds > kMaxSeconds) seconds = kMaxSeconds;
    return static_cast<uint32_t>(seconds);
}

// Prefer a live firmware time. Keep 0 for a known endpoint (full on AC,
// empty on battery). A charge limit can pause charging below full capacity.
static inline Estimate computeEstimate(const Inputs &in, const TimeState &state)
{
    Estimate out;
    if (!state.statusDeadline) return out;
    if (in.external && in.full) {
        out.ttfSec = 0u;
        return out;
    }
    const int32_t ma = state.current.avgMa;
    if (!in.external && !in.charging) {
        out.tteSec = state.empty.seconds;
        if (in.curCap == 0u) {
            out.tteSec = 0u;
        } else if (out.tteSec == kUnknownTime && ma < 0) {
            out.tteSec = secondsForCapacity(in.curCap, ma, in.powerUnit, in.voltageMv);
        }
    } else if (in.external && in.charging) {
        out.ttfSec = state.full.seconds;
        if (out.ttfSec == kUnknownTime && ma > 0 && in.fullCap != 0u &&
            in.fullCap != 0xFFFFFFFFu && in.curCap != 0xFFFFFFFFu) {
            out.ttfSec = in.fullCap <= in.curCap ? 0u :
                secondsForCapacity(in.fullCap - in.curCap, ma, in.powerUnit, in.voltageMv);
        }
    }
    return out;
}

} // namespace x1e_batt_policy
