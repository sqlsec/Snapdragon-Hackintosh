// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Pure dfin (FinishDelayedFrames) decision policy for the X1E VT paravirtual decoder.
// Separated from X1EVtDecoder.h so host tests can exercise every state row without
// Foundation / Metal / video dependencies.
#pragma once

#include <cstddef>
#include <cstdint>

namespace x1e_vt_dec {

enum class DfinAction : uint8_t {
    kReplyOk,      // send dfin reply with err=0
    kReplyInvalid, // send dfin reply with err=-12903
    kWaitDrain,    // queue finishWanted and let the worker drain pending frames
};

struct DfinDecision {
    DfinAction action = DfinAction::kReplyOk;
    bool logUnexpected = false; // not started but pending frames (should never happen)
};

// State table (docs/YOGA-NEXT-GOAL/index.md Y5):
//   faulted                                   -> -12903
//   not faulted, no pending frames            -> 0
//   stopping, pending frames                  -> -12903
//   not started, pending frames               -> -12903 (+ log; unexpected)
//   running normally, pending frames          -> wait drain (existing behavior)
static inline DfinDecision decideDfin(bool started, bool stopping, bool faulted,
                                      size_t pendingFrames) {
    if (faulted) return {DfinAction::kReplyInvalid, false};
    if (pendingFrames == 0u) return {DfinAction::kReplyOk, false};
    if (stopping) return {DfinAction::kReplyInvalid, false};
    if (!started) return {DfinAction::kReplyInvalid, true};
    return {DfinAction::kWaitDrain, false};
}

} // namespace x1e_vt_dec
