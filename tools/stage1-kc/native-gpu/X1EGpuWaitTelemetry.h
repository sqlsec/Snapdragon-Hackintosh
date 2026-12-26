// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuWaitTelemetry.h: Clean-room lockless cumulative Ring 0 / Ring 1 GPU
// fence-wait latency histograms (host-tested without IOKit).
#pragma once

#include <stdint.h>
#include <stddef.h>
#ifdef X1E_HOST_TEST
#include <stdio.h>
#else
#include <libkern/libkern.h>
#endif

namespace x1e_gpu_wait {

static constexpr uint32_t kNumRings    = 2u; // 0 = WindowServer (Ring 0), 1 = Apps/Compute (Ring 1)
static constexpr uint32_t kNumBuckets  = 5u; // <250us, <1ms, <4ms, <11ms (90Hz), >=11ms

static inline uint32_t bucketForNs(uint64_t dtNs)
{
    if (dtNs < 250000ULL)   return 0u; // < 250 us
    if (dtNs < 1000000ULL)  return 1u; // < 1 ms
    if (dtNs < 4000000ULL)  return 2u; // < 4 ms
    if (dtNs < 11000000ULL) return 3u; // < 11 ms (90 Hz frame budget)
    return 4u;                         // >= 11 ms
}

struct RingWaitStats {
    uint64_t count               = 0ULL;
    uint64_t totalNs             = 0ULL;
    uint64_t maxNs               = 0ULL;
    uint64_t timeouts            = 0ULL;
    uint64_t buckets[kNumBuckets] = {};
};

struct WaitTelemetry {
    RingWaitStats ring[kNumRings] = {};

    void record(uint32_t ringIdx, uint64_t dtNs, bool timedOut) {
        const uint32_t r = (ringIdx < kNumRings) ? ringIdx : 1u;
        auto &st = ring[r];
        __atomic_fetch_add(&st.count, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&st.totalNs, dtNs, __ATOMIC_RELAXED);
        if (timedOut)
            __atomic_fetch_add(&st.timeouts, 1ULL, __ATOMIC_RELAXED);
        const uint32_t b = bucketForNs(dtNs);
        __atomic_fetch_add(&st.buckets[b], 1ULL, __ATOMIC_RELAXED);

        uint64_t curMax = __atomic_load_n(&st.maxNs, __ATOMIC_RELAXED);
        while (dtNs > curMax &&
               !__atomic_compare_exchange_n(&st.maxNs, &curMax, dtNs, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }

    RingWaitStats snapshot(uint32_t ringIdx) const {
        RingWaitStats out{};
        if (ringIdx >= kNumRings)
            return out;
        const auto &st = ring[ringIdx];
        out.count    = __atomic_load_n(&st.count, __ATOMIC_RELAXED);
        out.totalNs  = __atomic_load_n(&st.totalNs, __ATOMIC_RELAXED);
        out.maxNs    = __atomic_load_n(&st.maxNs, __ATOMIC_RELAXED);
        out.timeouts = __atomic_load_n(&st.timeouts, __ATOMIC_RELAXED);
        for (uint32_t b = 0; b < kNumBuckets; ++b)
            out.buckets[b] = __atomic_load_n(&st.buckets[b], __ATOMIC_RELAXED);
        return out;
    }

    // Format compact non-destructive ring wait stats for sysctl / IORegistry.
    size_t format(char *buf, size_t sz) const {
        if (!buf || !sz)
            return 0u;
        const RingWaitStats r0 = snapshot(0u);
        const RingWaitStats r1 = snapshot(1u);
        const uint64_t r0AvgUs = r0.count ? (r0.totalNs / r0.count / 1000ULL) : 0ULL;
        const uint64_t r1AvgUs = r1.count ? (r1.totalNs / r1.count / 1000ULL) : 0ULL;
        int n = snprintf(buf, sz,
            "waitR0=n:%llu,us:%llu,avg:%llu,max:%llu,tmo:%llu,h:%llu/%llu/%llu/%llu/%llu "
            "waitR1=n:%llu,us:%llu,avg:%llu,max:%llu,tmo:%llu,h:%llu/%llu/%llu/%llu/%llu",
            static_cast<unsigned long long>(r0.count),
            static_cast<unsigned long long>(r0.totalNs / 1000ULL),
            static_cast<unsigned long long>(r0AvgUs),
            static_cast<unsigned long long>(r0.maxNs / 1000ULL),
            static_cast<unsigned long long>(r0.timeouts),
            static_cast<unsigned long long>(r0.buckets[0]),
            static_cast<unsigned long long>(r0.buckets[1]),
            static_cast<unsigned long long>(r0.buckets[2]),
            static_cast<unsigned long long>(r0.buckets[3]),
            static_cast<unsigned long long>(r0.buckets[4]),
            static_cast<unsigned long long>(r1.count),
            static_cast<unsigned long long>(r1.totalNs / 1000ULL),
            static_cast<unsigned long long>(r1AvgUs),
            static_cast<unsigned long long>(r1.maxNs / 1000ULL),
            static_cast<unsigned long long>(r1.timeouts),
            static_cast<unsigned long long>(r1.buckets[0]),
            static_cast<unsigned long long>(r1.buckets[1]),
            static_cast<unsigned long long>(r1.buckets[2]),
            static_cast<unsigned long long>(r1.buckets[3]),
            static_cast<unsigned long long>(r1.buckets[4]));
        if (n < 0) {
            buf[0] = '\0';
            return 0u;
        }
        return (static_cast<size_t>(n) < sz) ? static_cast<size_t>(n) : (sz - 1u);
    }
};

} // namespace x1e_gpu_wait
