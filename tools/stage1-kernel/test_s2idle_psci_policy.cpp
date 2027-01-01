// SPDX-License-Identifier: MIT
// Host unit tests for x1e_s2idle_psci_policy.h (ASan/UBSan, C++17).

#include "x1e_s2idle_psci_policy.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    // Verify ARM DEN0022D function IDs & retention params
    static_assert(X1E_S2IDLE_PSCI_FN_VERSION == 0x84000000U, "PSCI_VERSION");
    static_assert(X1E_S2IDLE_PSCI_FN_FEATURES == 0x8400000AU, "PSCI_FEATURES");
    static_assert(X1E_S2IDLE_PSCI_FN_CPU_SUSPEND_64 == 0xC4000001U, "PSCI_CPU_SUSPEND_64");

    assert(x1e_s2idle_psci_param_is_retention(X1E_S2IDLE_PARAM_CORE_RET));
    assert(x1e_s2idle_psci_param_is_retention(X1E_S2IDLE_PARAM_DOMAIN_RET));
    assert(!x1e_s2idle_psci_param_is_retention(X1E_S2IDLE_PARAM_CORE_RET | X1E_S2IDLE_STATE_TYPE_ORIG_PD));
    assert(!x1e_s2idle_psci_param_is_retention(X1E_S2IDLE_PARAM_DOMAIN_RET | X1E_S2IDLE_STATE_TYPE_EXT_PD));

    // Version checks
    assert(x1e_s2idle_psci_version_ok(0x00010001, 0x3));
    assert(x1e_s2idle_psci_version_ok(0x00010000, 0x0));
    assert(!x1e_s2idle_psci_version_ok(0x00000002, 0x0));
    assert(!x1e_s2idle_psci_version_ok(-1, 0x3));
    assert(!x1e_s2idle_psci_version_ok(0x00010001, -1));

    // Poll clamping
    assert(x1e_s2idle_sanitize_poll_ms(0u) == 10u);
    assert(x1e_s2idle_sanitize_poll_ms(9u) == 10u);
    assert(x1e_s2idle_sanitize_poll_ms(50u) == 50u);
    assert(x1e_s2idle_sanitize_poll_ms(250u) == 250u);
    assert(x1e_s2idle_sanitize_poll_ms(999u) == 500u);

    // Decision logic
    x1e_s2idle_wait_in_t in{};
    in.mode = X1E_S2IDLE_PSCI_DOMAIN;
    in.psci_ready = true;
    in.is_boot_cpu = true;
    in.core_param = X1E_S2IDLE_PARAM_CORE_RET;
    in.domain_param = X1E_S2IDLE_PARAM_DOMAIN_RET;

    auto out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_DOMAIN);
    assert(out.param == X1E_S2IDLE_PARAM_DOMAIN_RET);

    // Secondary CPU BEFORE freeze handshake MUST stay on WFI
    in.is_boot_cpu = false;
    in.secondary_frozen = false;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_WFI);

    // Secondary CPU AFTER freeze handshake enters domain retention
    in.secondary_frozen = true;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_DOMAIN);
    assert(out.param == X1E_S2IDLE_PARAM_DOMAIN_RET);

    // Pending IRQ skips PSCI -> WFI
    in.irq_pending = true;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_WFI);
    in.irq_pending = false;

    // Downgrade from domain (e.g. PC mode) falls back cleanly to core retention
    in.domain_downgraded = true;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_CORE);
    assert(out.param == X1E_S2IDLE_PARAM_CORE_RET);
    in.domain_downgraded = false;

    // Mode CORE always selects 0x4
    in.mode = X1E_S2IDLE_PSCI_CORE;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_CORE);
    assert(out.param == X1E_S2IDLE_PARAM_CORE_RET);

    // Mode OFF or tripped circuit breaker -> WFI
    in.mode = X1E_S2IDLE_PSCI_OFF;
    assert(x1e_s2idle_decide_wait(&in).action == X1E_S2IDLE_WAIT_WFI);
    in.mode = X1E_S2IDLE_PSCI_DOMAIN;
    in.circuit_tripped = true;
    assert(x1e_s2idle_decide_wait(&in).action == X1E_S2IDLE_WAIT_WFI);
    in.circuit_tripped = false;

    // Power-down bit in domain_param rejected cleanly -> falls back to core
    in.domain_param = X1E_S2IDLE_PARAM_DOMAIN_RET | X1E_S2IDLE_STATE_TYPE_EXT_PD;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_CORE);
    assert(out.param == X1E_S2IDLE_PARAM_CORE_RET);

    // Power-down bit in BOTH params rejected -> WFI
    in.core_param = X1E_S2IDLE_PARAM_CORE_RET | X1E_S2IDLE_STATE_TYPE_ORIG_PD;
    out = x1e_s2idle_decide_wait(&in);
    assert(out.action == X1E_S2IDLE_WAIT_WFI);

    // Return-code classification & circuit breaker
    assert(x1e_s2idle_classify_rc(X1E_S2IDLE_WAIT_DOMAIN, 0) == X1E_S2IDLE_RC_OK);
    assert(x1e_s2idle_classify_rc(X1E_S2IDLE_WAIT_DOMAIN, X1E_S2IDLE_PSCI_RET_DENIED) == X1E_S2IDLE_RC_OSI_DENIED);
    assert(x1e_s2idle_classify_rc(X1E_S2IDLE_WAIT_DOMAIN, X1E_S2IDLE_PSCI_RET_INVALID_PARAMS) == X1E_S2IDLE_RC_DOWNGRADE_CORE);
    assert(x1e_s2idle_classify_rc(X1E_S2IDLE_WAIT_DOMAIN, X1E_S2IDLE_PSCI_RET_NOT_SUPPORTED) == X1E_S2IDLE_RC_HARD_ERROR);
    assert(x1e_s2idle_classify_rc(X1E_S2IDLE_WAIT_CORE, X1E_S2IDLE_PSCI_RET_DENIED) == X1E_S2IDLE_RC_HARD_ERROR);
    assert(!x1e_s2idle_should_trip(0u, 0ULL));
    assert(!x1e_s2idle_should_trip(2u, 7ULL));
    assert(x1e_s2idle_should_trip(3u, 3ULL));
    assert(x1e_s2idle_should_trip(1u, 8ULL));
    assert(x1e_s2idle_should_trip(0u, 8ULL));

    puts("test_s2idle_psci_policy: all assertions passed");
    return 0;
}
