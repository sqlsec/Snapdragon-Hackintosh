// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EFastRpcPollPolicy.h.

#include "X1EFastRpcPollPolicy.h"

#include <assert.h>
#include <stdio.h>

static void
test_bounded_rpcs_stay_1ms(void)
{
	for (uint32_t it = 0; it < 100U; ++it) {
		assert(x1e_frpc_wait_delay_ms(3000U, it) == 1U);
		assert(x1e_frpc_wait_delay_ms(1U, it) == 1U);
	}
}

static void
test_unbounded_listener_monotonic_backoff(void)
{
	assert(x1e_frpc_wait_delay_ms(0U, 0U) == 1U);
	assert(x1e_frpc_wait_delay_ms(0U, 3U) == 1U);
	assert(x1e_frpc_wait_delay_ms(0U, 4U) == 2U);
	assert(x1e_frpc_wait_delay_ms(0U, 6U) == 5U);
	assert(x1e_frpc_wait_delay_ms(0U, 8U) == 10U);
	assert(x1e_frpc_wait_delay_ms(0U, 10U) == 25U);
	assert(x1e_frpc_wait_delay_ms(0U, 12U) == 50U);
	assert(x1e_frpc_wait_delay_ms(0U, 14U) == 100U);
	assert(x1e_frpc_wait_delay_ms(0U, 100000U) == 100U);

	uint32_t prev = 0U;
	for (uint32_t it = 0; it < 32U; ++it) {
		uint32_t cur = x1e_frpc_wait_delay_ms(0U, it);
		assert(cur >= prev);
		assert(cur >= 1U && cur <= X1E_FRPC_IDLE_MAX_SLEEP_MS);
		prev = cur;
	}
}

int
main(void)
{
	test_bounded_rpcs_stay_1ms();
	test_unbounded_listener_monotonic_backoff();
	printf("test_fastrpc_poll_policy: all assertions passed\n");
	return 0;
}
