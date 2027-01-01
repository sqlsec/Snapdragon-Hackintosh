/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host ASan/UBSan unit tests for X1E80100 runtime PSCI CPU_SUSPEND idle policy.
 */

#include "x1e_psci_idle_policy.h"

#include <assert.h>
#include <stdio.h>

static x1e_psci_decision_in_t
make_base_in(void)
{
	x1e_psci_decision_in_t in{};
	in.mode = X1E_IDLE_MODE_CORE;
	in.psci_ready = true;
	in.osi_active = false;
	in.circuit_tripped = false;
	in.irq_pending = false;
	in.cluster_all_idle = false;
	in.domain_all_idle = false;
	in.rem_ticks = 24000ULL;         /* 1000 us @ 24 MHz */
	in.min_core_ticks = 14400ULL;    /* 600 us @ 24 MHz */
	in.cluster_rem_ticks = 72000ULL; /* 3000 us @ 24 MHz */
	in.min_cluster_ticks = 60000ULL; /* 2500 us @ 24 MHz */
	in.domain_rem_ticks = 240000ULL; /* 10000 us @ 24 MHz */
	in.min_domain_ticks = 216000ULL; /* 9000 us @ 24 MHz */
	in.core_param = X1E_PSCI_DEFAULT_CORE_PARAM;
	in.cluster_param = X1E_PSCI_DEFAULT_CLUSTER_PARAM;
	in.domain_param = X1E_PSCI_DEFAULT_DOMAIN_PARAM;
	return in;
}

static void
test_safe_retention_guard(void)
{
	/* Verify ARM DEN0022D SMC function IDs (0x8400000E is SYSTEM_SUSPEND, not SET_SUSPEND_MODE). */
	assert(X1E_PSCI_FN_VERSION == 0x84000000U);
	assert(X1E_PSCI_FN_FEATURES == 0x8400000AU);
	assert(X1E_PSCI_FN_SET_SUSPEND_MODE == 0x8400000FU);
	assert(X1E_PSCI_FN_SET_SUSPEND_MODE != 0x8400000EU);
	assert(X1E_PSCI_FN_CPU_SUSPEND_64 == 0xC4000001U);

	assert(!x1e_psci_param_is_safe_retention(0U));
	assert(x1e_psci_param_is_safe_retention(0x00000004U));  /* cpu-sleep-0 */
	assert(x1e_psci_param_is_safe_retention(0x01000044U));  /* cluster-sleep-0 */
	assert(x1e_psci_param_is_safe_retention(0x01000054U));  /* cluster-sleep-1 */
	assert(x1e_psci_param_is_safe_retention(0x0200C354U));  /* domain-sleep-0 */

	/* Reject Original StateID Powerdown bit (bit 16) */
	assert(!x1e_psci_param_is_safe_retention(0x00010004U));
	assert(!x1e_psci_param_is_safe_retention(0x01010044U));
	assert(!x1e_psci_param_is_safe_retention(0x0201C354U));

	/* Reject Extended StateID Powerdown bit (bit 30) */
	assert(!x1e_psci_param_is_safe_retention(0x40000004U));
	assert(!x1e_psci_param_is_safe_retention(0x41000044U));
	assert(!x1e_psci_param_is_safe_retention(0x4200C354U));
	assert(!x1e_psci_param_is_safe_retention(0xFFFFFFFFU));
}

static void
test_remaining_and_min_horizons(void)
{
	assert(x1e_psci_remaining_ticks(UINT64_MAX, 1000ULL) == UINT64_MAX);
	assert(x1e_psci_remaining_ticks(1000ULL, 1000ULL) == 0ULL);
	assert(x1e_psci_remaining_ticks(999ULL, 1000ULL) == 0ULL);
	assert(x1e_psci_remaining_ticks(2500ULL, 1000ULL) == 1500ULL);

	const uint64_t all_far[4] = { UINT64_MAX, 100000ULL, 80000ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(all_far, 10000ULL) == 70000ULL);

	const uint64_t one_near[4] = { UINT64_MAX, 100000ULL, 10500ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(one_near, 10000ULL) == 500ULL);

	const uint64_t race_zero[4] = { UINT64_MAX, 100000ULL, 0ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(race_zero, 10000ULL) == 0ULL);

	uint64_t dom_dls[12];
	for (int i = 0; i < 12; i++) {
		dom_dls[i] = 500000ULL;
	}
	dom_dls[7] = 250000ULL;
	assert(x1e_psci_domain_min_remaining(dom_dls, 0xFFFU, 10000ULL) == 240000ULL);
	assert(x1e_psci_domain_min_remaining(dom_dls, 0U, 10000ULL) == 0ULL);
	/* Inactive CPU ignored */
	dom_dls[11] = 0ULL;
	assert(x1e_psci_domain_min_remaining(dom_dls, 0x7FFU, 10000ULL) == 240000ULL);
	/* Active CPU with deadline=0 conservatively returns 0 */
	assert(x1e_psci_domain_min_remaining(dom_dls, 0xFFFU, 10000ULL) == 0ULL);
}

static void
test_modes_and_guards(void)
{
	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_WFI;
	auto d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_WFI && d.power_state == 0U);

	in = make_base_in();
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x4U);

	in.rem_ticks = in.min_core_ticks;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);
	in.rem_ticks = in.min_core_ticks - 1ULL;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in.rem_ticks = UINT64_MAX;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);

	in = make_base_in();
	in.irq_pending = true;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.psci_ready = false;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.circuit_tripped = true;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.core_param = 0x40000004U;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.mode = X1E_IDLE_MODE_PROBE_ONCE;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_PROBE_ONCE && d.power_state == 0x4U);
	in.rem_ticks = 100ULL;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.mode = 99;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);
}

static void
test_osi_cluster_and_domain_modes(void)
{
	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_CLUSTER;
	in.osi_active = true;
	in.cluster_all_idle = true;

	auto d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	in.cluster_all_idle = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	in.cluster_all_idle = true;
	in.cluster_rem_ticks = in.min_cluster_ticks - 1ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	in.cluster_rem_ticks = in.min_cluster_ticks + 1000ULL;
	in.osi_active = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	/* Mode 4: 3-tier OSI domain -> cluster -> core -> WFI */
	in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_DOMAIN;
	in.osi_active = true;
	in.cluster_all_idle = true;
	in.domain_all_idle = true;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_DOMAIN && d.power_state == 0x0200C354U);

	/* Domain horizon too short -> cleanly demote to cluster */
	in.domain_rem_ticks = in.min_domain_ticks - 1ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	/* Unsafe domain powerdown param -> cleanly demote to cluster */
	in.domain_rem_ticks = in.min_domain_ticks + 1000ULL;
	in.domain_param = 0x4200C354U;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	/* Cluster also not all idle -> demote to core */
	in.domain_all_idle = false;
	in.cluster_all_idle = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	/* Core also too short -> WFI */
	in.rem_ticks = 100ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_WFI);
}

static void
test_circuit_breaker_and_osi_denied(void)
{
	uint32_t errs = 0U;
	bool tripped = false;

	for (int i = 0; i < 10; i++) {
		assert(x1e_psci_classify_result(true, X1E_PSCI_RET_DENIED, &errs, &tripped) ==
		    X1E_PSCI_RES_OSI_DENIED);
	}
	assert(errs == 0U && !tripped);

	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_INVALID_PARAMS, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 1U && !tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_DENIED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 2U && !tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_SUCCESS, &errs, &tripped) ==
	    X1E_PSCI_RES_OK);
	assert(errs == 0U && !tripped);

	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(!tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(!tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 3U && tripped);
}

static void
test_version_validation(void)
{
	assert(x1e_psci_version_supports_idle(0x00010001, 0x3));
	assert(x1e_psci_version_supports_idle(0x00010000, 0x0));
	assert(!x1e_psci_version_supports_idle(0x00000002, 0x0));
	assert(!x1e_psci_version_supports_idle(-1, 0x3));
	assert(!x1e_psci_version_supports_idle(0x00010001, -1));
}

int
main(void)
{
	test_safe_retention_guard();
	test_remaining_and_min_horizons();
	test_modes_and_guards();
	test_osi_cluster_and_domain_modes();
	test_circuit_breaker_and_osi_denied();
	test_version_validation();
	printf("test_psci_idle_policy: all assertions passed\n");
	return 0;
}
