// SPDX-License-Identifier: MIT
#include "X1EEdpSdp.h"
#include <assert.h>
#include <stdio.h>
#include <unordered_map>

int main()
{
    using namespace x1e_edp_sdp;

    // 1. Wire bpc auto-detection from DP_MISC0[7:5]
    assert(detectLinkBpc(0x00004021u) == 8u);
    assert(detectLinkBpc(0x00000021u) == 8u);
    assert(detectLinkBpc(0x00004041u) == 10u);
    assert(detectLinkBpc(0x00000001u) == 6u);

    // 2. VSC SDP matching 8 bpc wire (prevents TCON desync/blanking)
    SdpPacket vsc8 = buildVscSdp(true, 8u);
    assert(vsc8.db[16] == 0x06u); // RGB + BT.2020
    assert(vsc8.db[17] == 0x01u); // VESA full range + 8 bpc

    // 3. Register simulation on UEFI baseline (misc=0x4021 -> 8 bpc)
    std::unordered_map<uint32_t, uint32_t> regs;
    regs[kMainlinkCtrlOff] = 0x02000001u;
    regs[kMisc1Misc0Off]   = 0x00004021u;
    regs[kSdpCfgOff]       = 0x00100006u;
    regs[kSdpCfg2Off]      = 0x1b800004u;

    auto rd = [&](uint32_t off) -> uint32_t { return regs[off]; };
    auto wr = [&](uint32_t off, uint32_t val) { regs[off] = val; };

    // Isolated HDR DRM InfoFrame only (touchMiscVsc=false)
    SdpStatus st = applyHdrSdps(rd, wr, false, false, true, 2u, 993u, 496u, false);
    assert(st.wireBpc == 8u);
    assert(st.misc1Misc0 == 0x00004021u);
    assert((st.sdpCfg & kSdpCfgGen0En) == 0u);
    assert((st.sdpCfg & kSdpCfgGen1En) == kSdpCfgGen1En);

    // Combined 8-bpc VSC + HDR DRM InfoFrame
    st = applyHdrSdps(rd, wr, true, true, true, 2u, 993u, 496u, true);
    assert(st.wireBpc == 8u);
    assert((regs[kGeneric0BaseOff + 0x08u + 16u] & 0xFFFFu) == 0x0106u); // DB16=0x06, DB17=0x01 (8bpc!)

    printf("ALL X1EEdpSdp WIRE-BPC UNIT TESTS PASSED\n");
    return 0;
}
