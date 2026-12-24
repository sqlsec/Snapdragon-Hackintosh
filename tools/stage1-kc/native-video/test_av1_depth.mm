// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build with the same frameworks as daemon/x1e_vt_encoderd.mm.
#include <cassert>
#define main x1e_daemon_main
#include "daemon/x1e_vt_encoderd.mm"
#undef main

int main() {
    // Main 4:2:0, high_bitdepth, twelve_bit, monochrome and 4:4:4.
    for (uint8_t bits : {0x0c, 0x4c, 0x6c, 0x5c, 0x40}) {
        const uint8_t config[] = {0x81, 12, bits, 0};
        x1e_vt_dec::DecStreamConfig cfg{};
        cfg.width = 3840;
        cfg.height = 2160;
        const bool accepted = x1e_vt_dec::parseAv1CConfig(config, sizeof(config), cfg);
        assert(accepted == (bits == 0x0c || bits == 0x4c));
        if (!accepted) continue;
        assert(cfg.bitDepth == (bits == 0x4c ? 10u : 8u));
        assert(cfg.pixelFormatFourcc() == (bits == 0x4c ? cc("x420") : cc("420v")));
    }
}
