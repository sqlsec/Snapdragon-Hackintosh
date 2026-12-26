// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EGpuWaitTelemetry.h
#define X1E_HOST_TEST 1
#include "X1EGpuWaitTelemetry.h"

#include <cstdio>
#include <cstring>

using namespace x1e_gpu_wait;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

int main()
{
    CHECK(bucketForNs(0ULL) == 0u);
    CHECK(bucketForNs(249999ULL) == 0u);
    CHECK(bucketForNs(250000ULL) == 1u);
    CHECK(bucketForNs(999999ULL) == 1u);
    CHECK(bucketForNs(1000000ULL) == 2u);
    CHECK(bucketForNs(3999999ULL) == 2u);
    CHECK(bucketForNs(4000000ULL) == 3u);
    CHECK(bucketForNs(10999999ULL) == 3u);
    CHECK(bucketForNs(11000000ULL) == 4u);

    WaitTelemetry wt{};
    wt.record(0u, 100000ULL, false);    // R0 <250us
    wt.record(0u, 500000ULL, false);    // R0 <1ms
    wt.record(0u, 12000000ULL, true);   // R0 >=11ms + timeout
    wt.record(1u, 2000000ULL, false);   // R1 <4ms
    wt.record(1u, 6000000ULL, false);   // R1 <11ms
    wt.record(99u, 200000ULL, false);   // out-of-range clamps to R1

    auto r0 = wt.snapshot(0u);
    CHECK(r0.count == 3ULL);
    CHECK(r0.totalNs == 12600000ULL);
    CHECK(r0.maxNs == 12000000ULL);
    CHECK(r0.timeouts == 1ULL);
    CHECK(r0.buckets[0] == 1ULL && r0.buckets[1] == 1ULL && r0.buckets[2] == 0ULL &&
          r0.buckets[3] == 0ULL && r0.buckets[4] == 1ULL);

    auto r1 = wt.snapshot(1u);
    CHECK(r1.count == 3ULL);
    CHECK(r1.totalNs == 8200000ULL);
    CHECK(r1.maxNs == 6000000ULL);
    CHECK(r1.timeouts == 0ULL);
    CHECK(r1.buckets[0] == 1ULL && r1.buckets[2] == 1ULL && r1.buckets[3] == 1ULL);

    char buf[256] = {};
    size_t len = wt.format(buf, sizeof(buf));
    CHECK(len > 0u);
    CHECK(std::strstr(buf, "waitR0=n:3,us:12600,avg:4200,max:12000,tmo:1,h:1/1/0/0/1") != nullptr);
    CHECK(std::strstr(buf, "waitR1=n:3,us:8200,avg:2733,max:6000,tmo:0,h:1/0/1/1/0") != nullptr);

    if (gFailures) {
        std::fprintf(stderr, "test_gpu_wait_telemetry: %d FAILURES\n", gFailures);
        return 1;
    }
    std::printf("test_gpu_wait_telemetry: ALL PASSED\n");
    return 0;
}
