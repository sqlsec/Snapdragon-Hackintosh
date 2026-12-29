// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Owned by the Bluetooth worker. AWDL can leave channel 6 briefly between
// availability windows. Only the release of scan protection may be deferred.
struct x1e_bt_coex_hold {
    uint64_t clear_since_ms;
    bool pending;
};

static inline bool x1e_bt_coex_target(struct x1e_bt_coex_hold *hold, bool enabled,
                                      bool requested, bool applied, uint64_t now_ms)
{
    if (!enabled || requested || !applied) {
        hold->pending = false;
        return enabled && requested;
    }

    if (!hold->pending || now_ms < hold->clear_since_ms) {
        hold->clear_since_ms = now_ms;
        hold->pending = true;
    }
    if (now_ms - hold->clear_since_ms < 1250u)
        return true;

    hold->pending = false;
    return false;
}
