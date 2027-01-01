/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioIdlePolicy.h: Clean-room idle wait-step policy for X1EAudioEngine
 * (eliminates ~290/s 3 ms idle poll wakeups when speaker & mic are stopped).
 */

#ifndef X1E_AUDIO_IDLE_POLICY_H
#define X1E_AUDIO_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_AUDIO_ACTIVE_POLL_STEP_MS 3U
#define X1E_AUDIO_IDLE_POLL_STEP_MS   100U

/*
 * Compute the sleep slice (ms) for popAnswer().
 *   - While audio output/input is streaming or during synchronous GPR command
 *     waits (is_sync_cmd), keep the 3 ms cap for low-latency PCM periods and
 *     bring-up replies.
 *   - While completely idle (!active_stream && !is_sync_cmd), allow sleeping
 *     up to 100 ms per slice (woken immediately via IOLockWakeup on CoreAudio
 *     StartOutput/StartInput or incoming GLINK packets), eliminating the ~290/s
 *     2-5 ms timer deadlines that fragment PSCI cluster/domain idle horizons.
 */
static inline uint32_t
x1e_audio_pop_sleep_step_ms(uint64_t remaining_ms, bool active_stream, bool is_sync_cmd)
{
	if (remaining_ms == 0ULL) {
		return 0U;
	}
	uint32_t cap = (active_stream || is_sync_cmd)
	    ? X1E_AUDIO_ACTIVE_POLL_STEP_MS
	    : X1E_AUDIO_IDLE_POLL_STEP_MS;
	return (remaining_ms > (uint64_t)cap) ? cap : (uint32_t)remaining_ms;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_AUDIO_IDLE_POLICY_H */
