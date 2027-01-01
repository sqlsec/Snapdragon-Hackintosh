/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAwdlIdlePsPolicy.h: Clean-room demand-gating policy for macOS awdl0
 * idle power-save on X1E80100 WCN7850 (shared between WifiAwdlCore.h and
 * standalone host C11/C++17 ASan/UBSan unit tests).
 */

#ifndef X1E_AWDL_IDLE_PS_POLICY_H
#define X1E_AWDL_IDLE_PS_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_AWDL_IDLE_PS_OFF         0U /* mainline: passive services keep AWDL active */
#define X1E_AWDL_IDLE_PS_DEMAND_ONLY 1U /* ignore passive browse services; wake on explicit/advertiser/traffic */
#define X1E_AWDL_IDLE_PS_FORCE_QUIET 2U /* suppress AWDL hardware schedule until restored */

typedef struct {
	uint8_t  power_on;
	uint8_t  sleeping;
	uint8_t  suspended;
	uint8_t  sync_requested;
	uint8_t  idle_ps_mode;
	uint32_t explicit_awdl_active;
	uint32_t active_service_count;
	uint32_t userspace_service_count;
	uint32_t infra_airplay_active;
	uint32_t peer_traffic_active;
	uint32_t active_advertiser_count;
} x1e_awdl_demand_in_t;

static inline uint8_t
x1e_awdl_sanitize_idle_ps(uint32_t raw)
{
	return (raw > X1E_AWDL_IDLE_PS_FORCE_QUIET) ? (uint8_t)X1E_AWDL_IDLE_PS_FORCE_QUIET : (uint8_t)raw;
}

static inline int
x1e_awdl_policy_want_active(const x1e_awdl_demand_in_t *in)
{
	if (!in || !in->power_on || in->sleeping || in->suspended) {
		return 0;
	}
	if (in->idle_ps_mode >= X1E_AWDL_IDLE_PS_FORCE_QUIET) {
		return 0;
	}
	/* Explicit AWDL transfer/sync demand always activates awdl0 (AirDrop/Sidecar/Rapport). */
	if (in->sync_requested || in->explicit_awdl_active > 0U) {
		return 1;
	}
	/* Mainline mode 0 keeps AWDL active while passive Bonjour/sharingd service TLVs are registered. */
	if (in->idle_ps_mode == X1E_AWDL_IDLE_PS_OFF &&
	    (in->active_service_count > 0U || in->userspace_service_count > 0U)) {
		return 1;
	}
	/* Infrastructure AirPlay / Media Playing suppresses opportunistic AWDL & BLE hints. */
	if (in->infra_airplay_active > 0U) {
		return 0;
	}
	return (in->peer_traffic_active > 0U || in->active_advertiser_count > 0U) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_AWDL_IDLE_PS_POLICY_H */
