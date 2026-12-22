// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for the X1E VT dfin state table.
#include "X1EVtDfinPolicy.h"

#include <cstdio>
#include <cstdlib>

using x1e_vt_dec::DfinAction;
using x1e_vt_dec::DfinDecision;
using x1e_vt_dec::decideDfin;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

static DfinDecision expect(bool started, bool stopping, bool faulted, size_t pending,
                           DfinAction action, bool logUnexpected) {
    DfinDecision d = decideDfin(started, stopping, faulted, pending);
    if (d.action != action || d.logUnexpected != logUnexpected) {
        std::fprintf(stderr,
                     "FAIL state started=%d stopping=%d faulted=%d pending=%zu: "
                     "got action=%d log=%d expected action=%d log=%d\n",
                     started ? 1 : 0, stopping ? 1 : 0, faulted ? 1 : 0, pending,
                     (int)d.action, d.logUnexpected, (int)action, logUnexpected);
        std::exit(1);
    }
    return d;
}

int main() {
    // faulted -> -12903, regardless of pending/start/stop.
    expect(true, false, true, 0, DfinAction::kReplyInvalid, false);
    expect(true, false, true, 3, DfinAction::kReplyInvalid, false);
    expect(false, true, true, 2, DfinAction::kReplyInvalid, false);

    // not faulted, no pending frames -> 0 (including stopping and never-started).
    expect(true, false, false, 0, DfinAction::kReplyOk, false);
    expect(true, true, false, 0, DfinAction::kReplyOk, false);
    expect(false, false, false, 0, DfinAction::kReplyOk, false);
    expect(false, true, false, 0, DfinAction::kReplyOk, false);

    // stopping with pending frames -> -12903.
    expect(true, true, false, 1, DfinAction::kReplyInvalid, false);
    expect(true, true, false, 8, DfinAction::kReplyInvalid, false);
    expect(false, true, false, 2, DfinAction::kReplyInvalid, false);

    // not started with pending frames -> -12903 and log (should not occur).
    expect(false, false, false, 1, DfinAction::kReplyInvalid, true);
    expect(false, false, false, 5, DfinAction::kReplyInvalid, true);

    // running normally with pending frames -> wait for drain.
    expect(true, false, false, 1, DfinAction::kWaitDrain, false);
    expect(true, false, false, 8, DfinAction::kWaitDrain, false);

    std::printf("PASS: test_vt_dfin_policy (rows=5)\n");
    return 0;
}
