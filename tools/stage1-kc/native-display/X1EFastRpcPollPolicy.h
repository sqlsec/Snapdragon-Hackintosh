/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EFastRpcPollPolicy.h: Clean-room adaptive idle poll backoff policy for
 * X1E80100 ADSP FastRPC reverse-RPC listener waits (shared with host unit tests).
 */

#ifndef X1E_FASTRPC_POLL_POLICY_H
#define X1E_FASTRPC_POLL_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_FRPC_FAST_SPIN_ITERS   20U  /* 20 * 100 us = 2 ms burst spin */
#define X1E_FRPC_BOUNDED_SLEEP_MS   1U  /* bounded RPC timeoutMs > 0 */
#define X1E_FRPC_IDLE_MAX_SLEEP_MS 100U /* unbounded listener steady-state cap (10 Hz) */

/*
 * Return wait timeout in milliseconds for an invokeSync() poll iteration once
 * fastSpins have elapsed:
 *   - Bounded RPCs (timeout_ms > 0) always stay at 1 ms so boot/audio/sensors
 *     initialization incurs zero added latency or timeout risk.
 *   - Unbounded idle listeners (timeout_ms == 0, e.g., adsp_listener_next2)
 *     back off smoothly from 1 ms up to 100 ms (eliminating the ~293/s 1 ms
 *     IOSleep wakeup stream and 2-5 ms deadlines) while still waking
 *     immediately via thread_wakeup() whenever glinkRecvCb delivers a frame.
 */
static inline uint32_t
x1e_frpc_wait_delay_ms(uint32_t timeout_ms, uint32_t idle_iters)
{
	if (timeout_ms > 0U) {
		return X1E_FRPC_BOUNDED_SLEEP_MS;
	}
	if (idle_iters < 4U) {
		return 1U;
	}
	if (idle_iters < 6U) {
		return 2U;
	}
	if (idle_iters < 8U) {
		return 5U;
	}
	if (idle_iters < 10U) {
		return 10U;
	}
	if (idle_iters < 12U) {
		return 25U;
	}
	if (idle_iters < 14U) {
		return 50U;
	}
	return X1E_FRPC_IDLE_MAX_SLEEP_MS;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_FASTRPC_POLL_POLICY_H */
