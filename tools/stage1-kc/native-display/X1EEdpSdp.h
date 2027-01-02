/* SPDX-License-Identifier: MIT */
/*
 * X1EEdpSdp.h — Clean-room Qualcomm eDP v1.4 (0x0AEA0000) Secondary Data Packet
 * (VSC SDP + CTA-861-G HDR DRM InfoFrame SDP) transmitter for X1E80100.
 *
 * Register map & packet layouts derived from:
 * - VESA DisplayPort 1.4a specification (Tables 2-117..2-120, 2-125)
 * - CTA-861-G specification (Table 42 Dynamic Range and Mastering InfoFrame)
 * - Qualcomm MSM DP v1.4 link-block hardware register specification
 */
#pragma once

#include <stdint.h>
#include <string.h>

namespace x1e_edp_sdp {

// Qualcomm eDP link block offsets relative to eDP link base (0x0AEA0400)
static constexpr uint32_t kMainlinkCtrlOff       = 0x000u;
static constexpr uint32_t kMainlinkFlushMask     = (3u << 23);
static constexpr uint32_t kMainlinkFlushUpdate   = (1u << 23); // UPDATE_SDP
static constexpr uint32_t kMisc1Misc0Off         = 0x02Cu;
static constexpr uint32_t kMisc1VscSdpBit        = (1u << 14); // MISC1 bit 6
static constexpr uint32_t kSdpCfgOff             = 0x228u;
static constexpr uint32_t kSdpCfgGen0En          = (1u << 17);
static constexpr uint32_t kSdpCfgGen1En          = (1u << 18);
static constexpr uint32_t kSdpCfg2Off            = 0x22Cu;
static constexpr uint32_t kSdpCfg2Gen0Valid      = (1u << 16);
static constexpr uint32_t kSdpCfg2Gen1Valid      = (1u << 17);
static constexpr uint32_t kSdpCfg3Off            = 0x24Cu;
static constexpr uint32_t kSdpCfg3UpdateBit      = (1u << 0);
static constexpr uint32_t kGeneric0BaseOff       = 0x300u; // 10 dwords (0x300..0x324)
static constexpr uint32_t kGeneric1BaseOff       = 0x328u; // 10 dwords (0x328..0x34C)

struct SdpPacket {
    uint8_t hb[4];
    uint8_t db[32];
};

// Decode active eDP Main-Link component bit depth from DP_MISC0[7:5].
static inline uint8_t detectLinkBpc(uint32_t misc1Misc0)
{
    const uint32_t code = (misc1Misc0 >> 5) & 0x7u;
    if (code == 0u) return 6u;
    if (code == 1u) return 8u;
    if (code == 2u) return 10u;
    if (code == 3u) return 12u;
    return 8u;
}

// DisplayPort 1.4 BCH(15,7) / GF(2^4) header parity byte (generator x^4 + x + 1).
static inline uint8_t dpSdpParityG0(uint8_t nibble)
{
    const uint8_t c0 = (nibble >> 0) & 1u;
    const uint8_t c1 = (nibble >> 1) & 1u;
    const uint8_t c2 = (nibble >> 2) & 1u;
    const uint8_t c3 = (nibble >> 3) & 1u;
    return static_cast<uint8_t>(
        (c3 << 0) |
        ((c0 ^ c3) << 1) |
        (c1 << 2) |
        (c2 << 3));
}

static inline uint8_t dpSdpParityG1(uint8_t nibble)
{
    const uint8_t c0 = (nibble >> 0) & 1u;
    const uint8_t c1 = (nibble >> 1) & 1u;
    const uint8_t c2 = (nibble >> 2) & 1u;
    const uint8_t c3 = (nibble >> 3) & 1u;
    return static_cast<uint8_t>(
        ((c0 ^ c3) << 0) |
        ((c0 ^ c1 ^ c3) << 1) |
        ((c1 ^ c2) << 2) |
        ((c2 ^ c3) << 3));
}

static inline uint8_t calcHeaderParity(uint8_t hb)
{
    uint8_t x0 = 0u;
    uint8_t x1 = 0u;
    for (unsigned i = 0u; i < 2u; ++i) {
        const uint8_t nib = static_cast<uint8_t>((hb >> (i * 4u)) & 0x0Fu);
        const uint8_t ci = static_cast<uint8_t>(nib ^ x1);
        x1 = static_cast<uint8_t>(x0 ^ dpSdpParityG1(ci));
        x0 = dpSdpParityG0(ci);
    }
    return static_cast<uint8_t>((x1 & 0x0Fu) | ((x0 & 0x0Fu) << 4));
}

static inline void packHeaderWords(const uint8_t hb[4], uint32_t out[2])
{
    out[0] = static_cast<uint32_t>(hb[0]) |
             (static_cast<uint32_t>(calcHeaderParity(hb[0])) << 8) |
             (static_cast<uint32_t>(hb[1]) << 16) |
             (static_cast<uint32_t>(calcHeaderParity(hb[1])) << 24);
    out[1] = static_cast<uint32_t>(hb[2]) |
             (static_cast<uint32_t>(calcHeaderParity(hb[2])) << 8) |
             (static_cast<uint32_t>(hb[3]) << 16) |
             (static_cast<uint32_t>(calcHeaderParity(hb[3])) << 24);
}

// Build DP 1.4 VSC SDP (Table 2-118): RGB, VESA full range, matching active wire bpc.
// bt2020 = true -> BT.2020 RGB (colorimetry 0x6), false -> sRGB (colorimetry 0x0).
static inline SdpPacket buildVscSdp(bool bt2020, uint8_t bpc)
{
    SdpPacket p;
    memset(&p, 0, sizeof(p));
    p.hb[0] = 0x00u; // SDP ID
    p.hb[1] = 0x07u; // VSC SDP
    p.hb[2] = 0x05u; // Rev 0x05: Pixel Encoding / Colorimetry Format
    p.hb[3] = 0x13u; // 19 valid data bytes

    // DB16[7:4]=Pixel Encoding (0=RGB), DB16[3:0]=Colorimetry (6=BT.2020 RGB, 0=sRGB)
    p.db[16] = bt2020 ? 0x06u : 0x00u;

    // DB17[7]=Dynamic Range (0=VESA full range), DB17[2:0]=BPC (0=6bpc, 1=8bpc, 2=10bpc)
    uint8_t bpcCode = 0x01u;
    if (bpc == 6u) bpcCode = 0x00u;
    else if (bpc == 8u) bpcCode = 0x01u;
    else if (bpc == 10u) bpcCode = 0x02u;
    else if (bpc == 12u) bpcCode = 0x03u;
    p.db[17] = bpcCode;

    // DB18[2:0]=Content Type (0=Not Defined)
    p.db[18] = 0x00u;
    return p;
}

static inline void putLe16(uint8_t *dst, uint16_t v)
{
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

// Build DP 1.4 InfoFrame SDP carrying CTA-861-G Dynamic Range & Mastering InfoFrame.
// eotf: 0=SDR gamma, 2=SMPTE ST 2084 PQ.
static inline SdpPacket buildHdrDrmInfoFrameSdp(uint8_t eotf,
                                                uint16_t maxNits = 993u,
                                                uint16_t maxFall = 496u,
                                                uint16_t minNits10k = 6u)
{
    SdpPacket p;
    memset(&p, 0, sizeof(p));
    p.hb[0] = 0x00u;
    p.hb[1] = 0x87u; // 0x80 | 0x07 (CTA-861-G DRM InfoFrame)
    p.hb[2] = 0x1Du; // Data byte count - 1 (30 - 1 = 29)
    p.hb[3] = 0x4Cu; // InfoFrame SDP v1.3 (0x13 << 2)

    p.db[0] = 0x01u; // CTA-861-G InfoFrame version 1
    p.db[1] = 0x1Au; // Payload length = 26 bytes
    p.db[2] = eotf;  // 0=SDR, 2=SMPTE ST 2084 PQ
    p.db[3] = 0x00u; // Static Metadata Descriptor ID = 0 (Type 1)

    // BT.2020 display primaries (0.00002 units) + D65 white point
    putLe16(&p.db[4],  35400u); // Red x   (0.708)
    putLe16(&p.db[6],  14600u); // Red y   (0.292)
    putLe16(&p.db[8],   8500u); // Green x (0.170)
    putLe16(&p.db[10], 39850u); // Green y (0.797)
    putLe16(&p.db[12],  6550u); // Blue x  (0.131)
    putLe16(&p.db[14],  2300u); // Blue y  (0.046)
    putLe16(&p.db[16], 15635u); // White x (0.3127)
    putLe16(&p.db[18], 16450u); // White y (0.3290)

    putLe16(&p.db[20], maxNits);    // Max display mastering luminance (cd/m^2)
    putLe16(&p.db[22], minNits10k); // Min display mastering luminance (0.0001 cd/m^2)
    putLe16(&p.db[24], maxNits);    // MaxCLL (cd/m^2)
    putLe16(&p.db[26], maxFall);    // MaxFALL (cd/m^2)
    return p;
}

template <typename WriteFn>
static inline void writeGenericSlot(WriteFn writeReg, uint32_t slotBaseOff, const SdpPacket &pkt)
{
    uint32_t hdr[2];
    packHeaderWords(pkt.hb, hdr);
    writeReg(slotBaseOff + 0x00u, hdr[0]);
    writeReg(slotBaseOff + 0x04u, hdr[1]);
    for (uint32_t i = 0u; i < 32u; i += 4u) {
        const uint32_t w = static_cast<uint32_t>(pkt.db[i]) |
                           (static_cast<uint32_t>(pkt.db[i + 1u]) << 8) |
                           (static_cast<uint32_t>(pkt.db[i + 2u]) << 16) |
                           (static_cast<uint32_t>(pkt.db[i + 3u]) << 24);
        writeReg(slotBaseOff + 0x08u + i, w);
    }
}

struct SdpStatus {
    uint8_t  wireBpc;
    uint32_t mainlinkCtrl;
    uint32_t misc1Misc0;
    uint32_t sdpCfg;
    uint32_t sdpCfg2;
};

template <typename ReadFn, typename WriteFn>
static inline SdpStatus applyHdrSdps(ReadFn readReg, WriteFn writeReg,
                                     bool enableVsc, bool bt2020,
                                     bool enableHdrDrm, uint8_t eotf,
                                     uint16_t maxNits = 993u, uint16_t maxFall = 496u,
                                     bool touchMiscVsc = true)
{
    uint32_t ml   = readReg(kMainlinkCtrlOff);
    uint32_t cfg  = readReg(kSdpCfgOff);
    uint32_t cfg2 = readReg(kSdpCfg2Off);
    uint32_t misc = readReg(kMisc1Misc0Off);
    const uint8_t wireBpc = detectLinkBpc(misc);

    // Ensure UPDATE_SDP flush mode so DP_SDP_CFG3 latches packets immediately
    if ((ml & kMainlinkFlushMask) != kMainlinkFlushUpdate) {
        ml = (ml & ~kMainlinkFlushMask) | kMainlinkFlushUpdate;
        writeReg(kMainlinkCtrlOff, ml);
    }

    if (enableVsc) {
        const SdpPacket vsc = buildVscSdp(bt2020, wireBpc);
        writeGenericSlot(writeReg, kGeneric0BaseOff, vsc);
        cfg  |= kSdpCfgGen0En;
        cfg2 |= kSdpCfg2Gen0Valid;
        if (touchMiscVsc)
            misc |= kMisc1VscSdpBit;
    } else {
        cfg  &= ~kSdpCfgGen0En;
        cfg2 &= ~kSdpCfg2Gen0Valid;
        if (touchMiscVsc)
            misc &= ~kMisc1VscSdpBit;
    }

    if (enableHdrDrm) {
        const SdpPacket drm = buildHdrDrmInfoFrameSdp(eotf, maxNits, maxFall, 6u);
        writeGenericSlot(writeReg, kGeneric1BaseOff, drm);
        cfg  |= kSdpCfgGen1En;
        cfg2 |= kSdpCfg2Gen1Valid;
    } else {
        cfg  &= ~kSdpCfgGen1En;
        cfg2 &= ~kSdpCfg2Gen1Valid;
    }

    writeReg(kSdpCfgOff, cfg);
    writeReg(kSdpCfg2Off, cfg2);
    if (touchMiscVsc)
        writeReg(kMisc1Misc0Off, misc);

    // Pulse UPDATE_SDP to latch new SDP payloads on next vertical blanking
    writeReg(kSdpCfg3Off, kSdpCfg3UpdateBit);
    writeReg(kSdpCfg3Off, 0u);

    SdpStatus st;
    st.wireBpc      = wireBpc;
    st.mainlinkCtrl = readReg(kMainlinkCtrlOff);
    st.misc1Misc0   = readReg(kMisc1Misc0Off);
    st.sdpCfg       = readReg(kSdpCfgOff);
    st.sdpCfg2      = readReg(kSdpCfg2Off);
    return st;
}

} // namespace x1e_edp_sdp
