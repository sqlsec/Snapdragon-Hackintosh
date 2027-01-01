// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for X1EVpuIdlePolicy.h (ASan/UBSan, C++17).

#include "X1EVpuIdlePolicy.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    // Sanitize timeout bounds
    assert(x1e_vpu_sanitize_idle_ms(0u) == 0u);
    assert(x1e_vpu_sanitize_idle_ms(1u) == 500u);
    assert(x1e_vpu_sanitize_idle_ms(499u) == 500u);
    assert(x1e_vpu_sanitize_idle_ms(500u) == 500u);
    assert(x1e_vpu_sanitize_idle_ms(5000u) == 5000u);
    assert(x1e_vpu_sanitize_idle_ms(300000u) == 300000u);
    assert(x1e_vpu_sanitize_idle_ms(999999u) == 300000u);

    // Null guard
    assert(!x1e_vpu_should_collapse(nullptr));

    x1e_vpu_idle_input_t in{};
    in.idle_timeout_ms = 5000u;
    in.sys_ready = true;
    in.idle_since_ms = 10000ULL;
    in.now_ms = 15000ULL;
    assert(x1e_vpu_should_collapse(&in));

    // Not yet elapsed
    in.now_ms = 14999ULL;
    assert(!x1e_vpu_should_collapse(&in));

    // Feature disabled -> never collapse
    in.now_ms = 20000ULL;
    in.idle_timeout_ms = 0u;
    assert(!x1e_vpu_should_collapse(&in));
    in.idle_timeout_ms = 5000u;

    // Already powered down -> no-op
    in.sys_ready = false;
    assert(!x1e_vpu_should_collapse(&in));
    in.sys_ready = true;

    // Active encode session blocks collapse
    in.active_enc_sessions = 1u;
    assert(!x1e_vpu_should_collapse(&in));
    in.active_enc_sessions = 0u;

    // Active decode session blocks collapse
    in.active_dec_sessions = 1u;
    assert(!x1e_vpu_should_collapse(&in));
    in.active_dec_sessions = 0u;

    // Quarantined DMA session blocks collapse
    in.quarantined_sessions = 1u;
    assert(!x1e_vpu_should_collapse(&in));
    in.quarantined_sessions = 0u;

    // Clock skew / unset idle timestamp rejected safely
    in.idle_since_ms = 0ULL;
    assert(!x1e_vpu_should_collapse(&in));
    in.idle_since_ms = 25000ULL;
    assert(!x1e_vpu_should_collapse(&in));

    // Circuit breaker blocks auto-collapse
    in.idle_since_ms = 10000ULL;
    in.now_ms = 20000ULL;
    in.circuit_tripped = true;
    assert(!x1e_vpu_should_collapse(&in));
    in.circuit_tripped = false;
    assert(x1e_vpu_should_collapse(&in));

    // Circuit breaker trip thresholds
    assert(!x1e_vpu_should_trip(0u, 0u));
    assert(!x1e_vpu_should_trip(1u, 0u));
    assert(x1e_vpu_should_trip(2u, 0u));
    assert(x1e_vpu_should_trip(0u, 1u));
    assert(x1e_vpu_should_trip(1u, 1u));

    // Manual collapse check
    assert(x1e_vpu_can_collapse_now(true, 0u, 0u, 0u));
    assert(!x1e_vpu_can_collapse_now(false, 0u, 0u, 0u));
    assert(!x1e_vpu_can_collapse_now(true, 1u, 0u, 0u));
    assert(!x1e_vpu_can_collapse_now(true, 0u, 1u, 0u));
    assert(!x1e_vpu_can_collapse_now(true, 0u, 0u, 1u));

    puts("test_vpu_idle_policy: all assertions passed");
    return 0;
}
