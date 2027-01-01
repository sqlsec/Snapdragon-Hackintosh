/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVpuIdlePolicy.h: Clean-room opt-in idle GDSC auto-collapse policy for
 * Qualcomm VPU33 (Iris) hardware video codec on X1E80100.
 */

#ifndef X1E_VPU_IDLE_POLICY_H
#define X1E_VPU_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_VPU_IDLE_OFF_DISABLED   0u
#define X1E_VPU_IDLE_MIN_MS         500u
#define X1E_VPU_IDLE_DEFAULT_ON_MS  5000u
#define X1E_VPU_IDLE_MAX_MS         300000u
#define X1E_VPU_IDLE_MAX_FAILS      2u

static inline uint32_t x1e_vpu_sanitize_idle_ms(uint32_t ms)
{
    if (ms == 0u)
        return X1E_VPU_IDLE_OFF_DISABLED;
    if (ms < X1E_VPU_IDLE_MIN_MS)
        return X1E_VPU_IDLE_MIN_MS;
    if (ms > X1E_VPU_IDLE_MAX_MS)
        return X1E_VPU_IDLE_MAX_MS;
    return ms;
}

typedef struct {
    uint32_t idle_timeout_ms;
    bool     sys_ready;
    bool     circuit_tripped;
    uint32_t active_enc_sessions;
    uint32_t active_dec_sessions;
    uint32_t quarantined_sessions;
    uint64_t now_ms;
    uint64_t idle_since_ms;
} x1e_vpu_idle_input_t;

/*
 * Circuit breaker: latch auto-collapse OFF after repeated collapse failures or
 * a single failed cold re-wake after an idle collapse, keeping VPU safely warm.
 */
static inline bool x1e_vpu_should_trip(uint32_t collapse_fails, uint32_t rewake_fails)
{
    return (collapse_fails >= X1E_VPU_IDLE_MAX_FAILS) || (rewake_fails >= 1u);
}

/*
 * Returns true iff it is safe and due to collapse VPU33 MVS0/MVS0C GDSCs and
 * issue PAS_SHUTDOWN:
 *   - feature is enabled (idle_timeout_ms > 0) and circuit breaker is not tripped
 *   - VPU firmware/clocks are currently powered up (sys_ready)
 *   - zero active encode sessions, zero active decode sessions, AND zero
 *     quarantined sessions holding pinned DMA buffers
 *   - elapsed idle time >= idle_timeout_ms (monotonic, wrap-safe guard)
 */
static inline bool x1e_vpu_should_collapse(const x1e_vpu_idle_input_t *in)
{
    if (!in)
        return false;
    if (in->idle_timeout_ms == 0u || !in->sys_ready || in->circuit_tripped)
        return false;
    if (in->active_enc_sessions != 0u ||
        in->active_dec_sessions != 0u ||
        in->quarantined_sessions != 0u)
        return false;
    if (in->idle_since_ms == 0ULL || in->now_ms < in->idle_since_ms)
        return false;
    return (in->now_ms - in->idle_since_ms) >= (uint64_t)in->idle_timeout_ms;
}

/*
 * Returns true iff an explicit manual idle collapse (ctrl=102) is safe right now.
 */
static inline bool x1e_vpu_can_collapse_now(bool sys_ready,
                                            uint32_t active_enc_sessions,
                                            uint32_t active_dec_sessions,
                                            uint32_t quarantined_sessions)
{
    return sys_ready &&
           active_enc_sessions == 0u &&
           active_dec_sessions == 0u &&
           quarantined_sessions == 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_VPU_IDLE_POLICY_H */
