// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1ECdspIrqPolicy.h: Pure-integer GICv3 SPI affinity offload policy for
// Qualcomm X1E80100 CDSP IPCC (INTID 261 -> CPU 9).
// Zero IOKit/XNU dependencies, 0 FP/SIMD; shared by X1ECdspService.cpp and host tests.
#ifndef X1E_CDSP_IRQ_POLICY_H
#define X1E_CDSP_IRQ_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_CDSP_DEFAULT_IRQ_CPU  9u
#define X1E_CDSP_MAX_SMP_SLOTS    16u

static inline bool x1e_cdsp_can_arm_spi(bool storm_tripped)
{
    return !storm_tripped;
}

static inline uint32_t x1e_cdsp_online_cpus(uint32_t secondary_running)
{
    return (secondary_running < X1E_CDSP_MAX_SMP_SLOTS)
               ? (secondary_running + 1u)
               : X1E_CDSP_MAX_SMP_SLOTS;
}

static inline uint32_t x1e_cdsp_select_irq_cpu(uint32_t preferred_cpu, uint32_t online_cpus)
{
    const uint32_t ncpus = (online_cpus == 0u) ? 1u
                         : ((online_cpus <= X1E_CDSP_MAX_SMP_SLOTS) ? online_cpus : X1E_CDSP_MAX_SMP_SLOTS);
    if (ncpus <= 1u || preferred_cpu == 0u)
        return 0u;
    if (preferred_cpu < ncpus)
        return preferred_cpu;
    if (ncpus > 4u) {
        const uint32_t pool = ncpus - 4u;
        return (ncpus - 1u) - ((preferred_cpu - ncpus) % pool);
    }
    return 1u + ((preferred_cpu - 1u) % (ncpus - 1u));
}

typedef int (*x1e_cdsp_set_affinity_fn)(uint32_t intid, uint32_t logical_cpu);

static inline int x1e_cdsp_route_spi_offload(uint32_t intid,
                                             uint32_t preferred_cpu,
                                             uint32_t online_cpus,
                                             x1e_cdsp_set_affinity_fn set_affinity_fn,
                                             uint32_t *applied_cpu,
                                             int success_code,
                                             int not_ready_code)
{
    if (applied_cpu)
        *applied_cpu = 0u;
    if (!set_affinity_fn)
        return not_ready_code;
    const uint32_t ncpus = (online_cpus == 0u) ? 1u
                         : ((online_cpus <= X1E_CDSP_MAX_SMP_SLOTS) ? online_cpus : X1E_CDSP_MAX_SMP_SLOTS);
    const uint32_t primary = x1e_cdsp_select_irq_cpu(preferred_cpu, ncpus);
    if (primary == 0u)
        return success_code;
    int rc = set_affinity_fn(intid, primary);
    if (rc == success_code) {
        if (applied_cpu)
            *applied_cpu = primary;
        return success_code;
    }
    if (rc != not_ready_code)
        return rc;
    for (uint32_t cand = ncpus - 1u; cand >= 1u; --cand) {
        if (cand == primary)
            continue;
        rc = set_affinity_fn(intid, cand);
        if (rc == success_code) {
            if (applied_cpu)
                *applied_cpu = cand;
            return success_code;
        }
        if (rc != not_ready_code)
            return rc;
    }
    return rc;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_CDSP_IRQ_POLICY_H */
