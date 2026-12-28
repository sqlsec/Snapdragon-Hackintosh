// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for X1ELowPower.h: low-power caps only lower CPU/GPU ceilings and
// preserve lower thermal ceilings.
#include "X1ELowPower.h"

#include <assert.h>
#include <stdio.h>

int main()
{
    using namespace x1e_lowpower;

    // Off: every thermal value passes through unchanged.
    for (uint32_t lvl = 0; lvl <= 12u; ++lvl)
        assert(clampCpu(lvl, false) == lvl);
    for (int32_t opp = 0; opp <= 13; ++opp)
        assert(clampGpu(opp, false) == opp);

    // On: high thermal ceilings are lowered to the validated low-power caps.
    assert(clampCpu(12u, true) == kCpuMaxLevel);
    assert(clampCpu(9u, true) == kCpuMaxLevel);
    assert(clampGpu(13, true) == kGpuMaxOpp);
    assert(clampGpu(3, true) == kGpuMaxOpp);

    // On: a lower thermal ceiling (including critical/off states) always wins;
    // low-power mode never raises a ceiling.
    assert(clampCpu(1u, true) == 1u);
    assert(clampCpu(0u, true) == 0u);
    assert(clampGpu(1, true) == 1);
    assert(clampGpu(0, true) == 0);
    assert(clampGpu(-1, true) == -1);

    // Out-of-table CPU values are clamped to the top before applying the cap.
    assert(clampCpu(99u, false) == 12u);
    assert(clampCpu(99u, true) == kCpuMaxLevel);

    const Limits off = apply(12u, 13, false);
    assert(off.cpuMaxLevel == 12u && off.gpuMaxOpp == 13);

    const Limits on = apply(12u, 13, true);
    assert(on.cpuMaxLevel == kCpuMaxLevel && on.gpuMaxOpp == kGpuMaxOpp);

    const Limits thermal = apply(2u, 1, true);
    assert(thermal.cpuMaxLevel == 2u && thermal.gpuMaxOpp == 1);

    // Toggling mode is idempotent.
    assert(apply(12u, 13, true).cpuMaxLevel == apply(12u, 13, true).cpuMaxLevel);
    assert(apply(12u, 13, true).gpuMaxOpp == apply(12u, 13, true).gpuMaxOpp);

    printf("PASS: test_lowpower_policy (CPU/GPU low-power + thermal clamp)\n");
    return 0;
}
