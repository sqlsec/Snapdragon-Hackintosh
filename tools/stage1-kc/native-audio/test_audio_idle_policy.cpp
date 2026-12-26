// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EAudioIdlePolicy.h.

#include "X1EAudioIdlePolicy.h"

#include <assert.h>
#include <stdio.h>

int
main(void)
{
	/* Zero remaining always returns 0 */
	assert(x1e_audio_pop_sleep_step_ms(0ULL, false, false) == 0U);
	assert(x1e_audio_pop_sleep_step_ms(0ULL, true, true) == 0U);

	/* Active playback/capture stays strictly capped at 3 ms */
	assert(x1e_audio_pop_sleep_step_ms(1ULL, true, false) == 1U);
	assert(x1e_audio_pop_sleep_step_ms(3ULL, true, false) == 3U);
	assert(x1e_audio_pop_sleep_step_ms(10ULL, true, false) == 3U);
	assert(x1e_audio_pop_sleep_step_ms(100ULL, true, false) == 3U);

	/* Synchronous bring-up / command waits stay strictly capped at 3 ms */
	assert(x1e_audio_pop_sleep_step_ms(200ULL, false, true) == 3U);
	assert(x1e_audio_pop_sleep_step_ms(2ULL, false, true) == 2U);

	/* Idle worker loop sleeps full slice up to 100 ms (no 2-5 ms timer spam) */
	assert(x1e_audio_pop_sleep_step_ms(100ULL, false, false) == 100U);
	assert(x1e_audio_pop_sleep_step_ms(500ULL, false, false) == 100U);
	assert(x1e_audio_pop_sleep_step_ms(40ULL, false, false) == 40U);

	printf("test_audio_idle_policy: all assertions passed\n");
	return 0;
}
