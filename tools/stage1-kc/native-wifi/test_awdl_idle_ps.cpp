// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EAwdlIdlePsPolicy.h.

#include "X1EAwdlIdlePsPolicy.h"

#include <assert.h>
#include <stdio.h>

static x1e_awdl_demand_in_t
make_passive_idle(void)
{
	x1e_awdl_demand_in_t in{};
	in.power_on = 1U;
	in.sleeping = 0U;
	in.suspended = 0U;
	in.sync_requested = 0U;
	in.idle_ps_mode = X1E_AWDL_IDLE_PS_OFF;
	in.explicit_awdl_active = 0U;
	in.active_service_count = 7U; /* typical macOS background sharingd/AirPlay browse TLVs */
	in.userspace_service_count = 0U;
	in.infra_airplay_active = 1U;
	in.peer_traffic_active = 0U;
	in.active_advertiser_count = 0U;
	return in;
}

int
main(void)
{
	assert(x1e_awdl_policy_want_active(nullptr) == 0);
	assert(x1e_awdl_sanitize_idle_ps(0U) == 0U);
	assert(x1e_awdl_sanitize_idle_ps(1U) == 1U);
	assert(x1e_awdl_sanitize_idle_ps(2U) == 2U);
	assert(x1e_awdl_sanitize_idle_ps(99U) == 2U);

	/* Mode 0 (mainline default): passive services keep AWDL active */
	x1e_awdl_demand_in_t in = make_passive_idle();
	assert(x1e_awdl_policy_want_active(&in) == 1);

	/* Power/sleep/suspend always suppress */
	in.power_on = 0U;
	assert(x1e_awdl_policy_want_active(&in) == 0);
	in.power_on = 1U;
	in.sleeping = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 0);
	in.sleeping = 0U;
	in.suspended = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 0);

	/* Mode 1 (demand-only): passive services alone drop AWDL hardware schedule */
	in = make_passive_idle();
	in.idle_ps_mode = X1E_AWDL_IDLE_PS_DEMAND_ONLY;
	assert(x1e_awdl_policy_want_active(&in) == 0);

	/* Mode 1 immediately wakes on explicit AirDrop/Sidecar demand or sync request */
	in.explicit_awdl_active = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 1);
	in.explicit_awdl_active = 0U;
	in.sync_requested = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 1);
	in.sync_requested = 0U;

	/* Mode 1 wakes on active advertiser/peer traffic when infra AirPlay isn't suppressing */
	in.infra_airplay_active = 0U;
	in.active_advertiser_count = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 1);
	in.infra_airplay_active = 1U;
	assert(x1e_awdl_policy_want_active(&in) == 0);

	/* Mode 2 (force-quiet): suppresses even explicit demand until restored */
	in = make_passive_idle();
	in.explicit_awdl_active = 1U;
	in.idle_ps_mode = X1E_AWDL_IDLE_PS_FORCE_QUIET;
	assert(x1e_awdl_policy_want_active(&in) == 0);

	printf("test_awdl_idle_ps: all assertions passed\n");
	return 0;
}
