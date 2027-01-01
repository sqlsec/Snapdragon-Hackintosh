/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Clean-room ARM PSCI v1.1 retention-state policy for X1E80100 S2Idle
 * (clamshell suspend-to-idle) in osfmk/arm64/x1e_s2idle.c.
 *
 * Shared between XNU and standalone C11/C++17 host ASan/UBSan unit tests.
 * References ARM DEN0022D (PSCI 1.1) and ARM DEN0028C (SMCCC 1.3) only.
 */

#ifndef X1E_S2IDLE_PSCI_POLICY_H
#define X1E_S2IDLE_PSCI_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_S2IDLE_PSCI_FN_VERSION          0x84000000U
#define X1E_S2IDLE_PSCI_FN_FEATURES         0x8400000AU
#define X1E_S2IDLE_PSCI_FN_CPU_SUSPEND_64   0xC4000001U

#define X1E_S2IDLE_PSCI_RET_SUCCESS         ((int32_t)0)
#define X1E_S2IDLE_PSCI_RET_NOT_SUPPORTED   ((int32_t)-1)
#define X1E_S2IDLE_PSCI_RET_INVALID_PARAMS  ((int32_t)-2)
#define X1E_S2IDLE_PSCI_RET_DENIED          ((int32_t)-3)

#define X1E_S2IDLE_STATE_TYPE_ORIG_PD       (1U << 16)
#define X1E_S2IDLE_STATE_TYPE_EXT_PD        (1U << 30)

#define X1E_S2IDLE_PARAM_CORE_RET           0x00000004U /* cpu-sleep-0 (ret) */
#define X1E_S2IDLE_PARAM_DOMAIN_RET         0x0200C354U /* domain-sleep-0 (ret) */

#define X1E_S2IDLE_MAX_CONSEC_ERRS          3U
#define X1E_S2IDLE_MAX_TOTAL_ERRS           8ULL
#define X1E_S2IDLE_POLL_MIN_MS              10U
#define X1E_S2IDLE_POLL_DEFAULT_MS          50U
#define X1E_S2IDLE_POLL_MAX_MS              500U

typedef enum {
	X1E_S2IDLE_PSCI_OFF    = 0, /* Pure WFI (mainline default) */
	X1E_S2IDLE_PSCI_CORE   = 1, /* PSCI cpu-sleep-0 (0x4, PC & OSI safe) */
	X1E_S2IDLE_PSCI_DOMAIN = 2, /* PSCI OSI domain-sleep-0 (0x0200c354) w/ core fallback */
} x1e_s2idle_psci_mode_t;

typedef enum {
	X1E_S2IDLE_WAIT_WFI    = 0,
	X1E_S2IDLE_WAIT_CORE   = 1,
	X1E_S2IDLE_WAIT_DOMAIN = 2,
} x1e_s2idle_wait_action_t;

typedef enum {
	X1E_S2IDLE_RC_OK               = 0,
	X1E_S2IDLE_RC_OSI_DENIED       = 1, /* Normal OSI race; retry/fallback to core */
	X1E_S2IDLE_RC_DOWNGRADE_CORE   = 2, /* INVALID_PARAMS on domain (e.g. PC mode) -> use core */
	X1E_S2IDLE_RC_HARD_ERROR       = 3, /* Counts toward circuit breaker */
} x1e_s2idle_rc_class_t;

static inline bool
x1e_s2idle_psci_param_is_retention(uint32_t param)
{
	return (param & (X1E_S2IDLE_STATE_TYPE_ORIG_PD | X1E_S2IDLE_STATE_TYPE_EXT_PD)) == 0U;
}

static inline bool
x1e_s2idle_psci_version_ok(int32_t ver_raw, int32_t suspend_feat)
{
	if (ver_raw < 0 || suspend_feat < 0) {
		return false;
	}
	uint32_t major = (((uint32_t)ver_raw) >> 16) & 0xFFFFU;
	return major >= 1U;
}

static inline uint32_t
x1e_s2idle_sanitize_poll_ms(uint32_t ms)
{
	if (ms < X1E_S2IDLE_POLL_MIN_MS) {
		return X1E_S2IDLE_POLL_MIN_MS;
	}
	if (ms > X1E_S2IDLE_POLL_MAX_MS) {
		return X1E_S2IDLE_POLL_MAX_MS;
	}
	return ms;
}

typedef struct {
	int      mode;
	bool     psci_ready;
	bool     circuit_tripped;
	bool     domain_downgraded;
	bool     is_boot_cpu;
	bool     secondary_frozen;
	bool     irq_pending;
	uint32_t core_param;
	uint32_t domain_param;
} x1e_s2idle_wait_in_t;

typedef struct {
	x1e_s2idle_wait_action_t action;
	uint32_t                 param;
} x1e_s2idle_wait_out_t;

static inline x1e_s2idle_wait_out_t
x1e_s2idle_decide_wait(const x1e_s2idle_wait_in_t *in)
{
	x1e_s2idle_wait_out_t out;
	out.action = X1E_S2IDLE_WAIT_WFI;
	out.param = 0U;

	if (!in || !in->psci_ready || in->circuit_tripped || in->irq_pending) {
		return out;
	}
	if (in->mode <= X1E_S2IDLE_PSCI_OFF || in->mode > X1E_S2IDLE_PSCI_DOMAIN) {
		return out;
	}
	/* Secondary CPUs must stay on WFI until frozen handshake completes. */
	if (!in->is_boot_cpu && !in->secondary_frozen) {
		return out;
	}

	if (in->mode == X1E_S2IDLE_PSCI_DOMAIN && !in->domain_downgraded) {
		if (x1e_s2idle_psci_param_is_retention(in->domain_param)) {
			out.action = X1E_S2IDLE_WAIT_DOMAIN;
			out.param = in->domain_param;
			return out;
		}
	}

	if (x1e_s2idle_psci_param_is_retention(in->core_param)) {
		out.action = X1E_S2IDLE_WAIT_CORE;
		out.param = in->core_param;
	}
	return out;
}

static inline x1e_s2idle_rc_class_t
x1e_s2idle_classify_rc(x1e_s2idle_wait_action_t action, int32_t rc)
{
	if (rc == X1E_S2IDLE_PSCI_RET_SUCCESS) {
		return X1E_S2IDLE_RC_OK;
	}
	if (action == X1E_S2IDLE_WAIT_DOMAIN) {
		if (rc == X1E_S2IDLE_PSCI_RET_DENIED) {
			return X1E_S2IDLE_RC_OSI_DENIED;
		}
		if (rc == X1E_S2IDLE_PSCI_RET_INVALID_PARAMS) {
			return X1E_S2IDLE_RC_DOWNGRADE_CORE;
		}
	}
	return X1E_S2IDLE_RC_HARD_ERROR;
}

static inline bool
x1e_s2idle_should_trip(uint32_t consec_errs, uint64_t total_errs)
{
	return (consec_errs >= X1E_S2IDLE_MAX_CONSEC_ERRS) ||
	       (total_errs >= X1E_S2IDLE_MAX_TOTAL_ERRS);
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_S2IDLE_PSCI_POLICY_H */
