// SPDX-License-Identifier: MIT
// Host ASan/UBSan tests for Stage 3 Always-On Hardware PQ backlight luminance curve.
#define X1E_BACKLIGHT_HOST_TEST 1
#include "X1EBacklight.h"
#include "X1EDpuPqLut.h"

#include <cstdio>
#include <cstdint>

using namespace x1e_bl;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static void testTargetMilliNitsForPq()
{
    // 0 nits turns PQ off (display blackout / sleep)
    CHECK(targetMilliNitsForPq(0ULL, 5u, 993u) == 0u);

    // Below minNits clamps to minNits * 1000
    CHECK(targetMilliNitsForPq(1ULL << 16, 5u, 993u) == 5000u);

    // Sub-nit precision preserved for low brightness notches (e.g. 9.702 nits)
    const uint64_t q9702 = (9702ULL << 16) / 1000ULL;
    const uint32_t m9702 = targetMilliNitsForPq(q9702, 5u, 993u);
    CHECK(m9702 >= 9701u && m9702 <= 9703u);

    // Above maxNits clamps to 993000 mN
    CHECK(targetMilliNitsForPq(1600ULL << 16, 5u, 993u) == 993000u);
}

static void testUniform16NotchesAndHdrPeak()
{
    // Representative macOS CoreBrightness 16-notch curve (5..667 nits) + HDR EDR peak (800, 993 nits)
    // Verify strictly increasing PQ white code across ALL 16 notches (including 15/16 -> 16/16!)
    // and seamless continuation into HDR peak without any SDR<->PQ mode boundary.
    const uint32_t notchMilliNits[] = {
        9702u, 15000u, 23000u, 34000u, 49000u, 70000u, 98000u, 140000u,
        175000u, 218000u, 272000u, 347373u, 429050u, 533480u, 667000u,
        800000u, 993000u
    };
    uint16_t prevCode = 0u;
    for (uint32_t mN : notchMilliNits) {
        const uint64_t q16 = (static_cast<uint64_t>(mN) << 16) / 1000ULL;
        const uint32_t outMn = targetMilliNitsForPq(q16, 5u, 993u);
        const uint16_t code = x1e_pq_lut::gammaToPqCode10MilliNits(1023u, outMn, 220u);
        CHECK(code > prevCode);
        prevCode = code;
    }
    // Verify 15/16 (533.48 nits) vs 16/16 (667.00 nits) has a clear ~25-code perceptual step (no flat plateau)
    const uint16_t c15 = x1e_pq_lut::gammaToPqCode10MilliNits(1023u, 533480u, 220u);
    const uint16_t c16 = x1e_pq_lut::gammaToPqCode10MilliNits(1023u, 667000u, 220u);
    const uint16_t cPeak = x1e_pq_lut::gammaToPqCode10MilliNits(1023u, 993000u, 220u);
    CHECK(c16 - c15 >= 20u);
    CHECK(cPeak - c16 >= 40u);
}

static void testSleepWakeAndDesyncRecovery()
{
    using x1e_pq_lut::PqUpdateAction;
    using x1e_pq_lut::decidePqUpdate;

    // 1. Initial boot entry: activeMilliNits == 0 -> full TCON 0x51 + HDR SDP enter
    CHECK(decidePqUpdate(429048u, false, 0u, 0x00u, false) == PqUpdateAction::kFullEnterPq);

    // 2. Normal steady-state brightness ramp: active & ctrl == 0x51 -> pure LUT swap
    CHECK(decidePqUpdate(533477u, false, 429048u, 0x51u, false) == PqUpdateAction::kSteadyLutOnly);

    // 3. Clamshell sleep exit always runs even when displayOff == true
    CHECK(decidePqUpdate(0u, true, 429048u, 0x51u, false) == PqUpdateAction::kExitPq);
    CHECK(decidePqUpdate(0u, false, 429048u, 0x51u, false) == PqUpdateAction::kExitPq);

    // 4. Clamshell sleep race: stale in-flight apply() arriving after displayOff=true MUST skip
    //    (prevents re-enabling DSPP_GC PQ LUT or clobbering activeMilliNits after 0x0344=0x00)
    CHECK(decidePqUpdate(429048u, true, 0u, 0x00u, false) == PqUpdateAction::kSkipOff);
    CHECK(decidePqUpdate(429048u, true, 429048u, 0x51u, false) == PqUpdateAction::kSkipOff);

    // 5. Clamshell wake: forceReinit=true ALWAYS forces full 0x51 + HDR SDP re-entry
    //    even if cached activeMilliNits/ctrl appeared active
    CHECK(decidePqUpdate(429048u, false, 429048u, 0x51u, true) == PqUpdateAction::kFullEnterPq);
    CHECK(decidePqUpdate(429048u, false, 0u, 0x00u, true) == PqUpdateAction::kFullEnterPq);

    // 6. Desynced TCON recovery: activeMilliNits != 0 but ctrl != 0x51 -> self-heals via full enter
    CHECK(decidePqUpdate(429048u, false, 429048u, 0x00u, false) == PqUpdateAction::kFullEnterPq);
    CHECK(decidePqUpdate(429048u, false, 429048u, 0x10u, false) == PqUpdateAction::kFullEnterPq);
}

int main()
{
    testTargetMilliNitsForPq();
    testUniform16NotchesAndHdrPeak();
    testSleepWakeAndDesyncRecovery();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_backlight_hdr: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("test_backlight_hdr: PASS\n");
    return 0;
}
