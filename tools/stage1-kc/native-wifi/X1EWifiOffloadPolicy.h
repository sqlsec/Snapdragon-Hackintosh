// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Pure integer hardware-offload, PCIe MRRS, TX wake-coalescing, dynamic link-speed,
// lazy stats-snapshot, and IRQ-affinity policy shared by X1EEthernet.cpp, X1EWifi.cpp,
// and host ASan+UBSan+TSan unit tests (test_wifi_hw_offload.cpp).
//
// Strictly integer-only (0 FP/SIMD) so ARM64 kext builds pass -mgeneral-regs-only -Werror.
#ifndef X1E_WIFI_OFFLOAD_POLICY_H
#define X1E_WIFI_OFFLOAD_POLICY_H

#include <stddef.h>
#include <stdint.h>

#ifndef X1E_WIFI_OFFLOAD_HOST_TEST
#include <sys/kpi_mbuf.h>
#include "X1EWifiEthernet.h"
#endif

namespace x1e_wifi_offload {

// Matches patches/drivers/Ath12kWifi-x1e-overlay.patch include/nw_abi.h enum NW_CSUM_*.
static constexpr uint32_t kNwCsumRxValid = 1u << 0;
static constexpr uint32_t kNwCsumTxTcp4  = 1u << 1;
static constexpr uint32_t kNwCsumTxUdp4  = 1u << 2;
static constexpr uint32_t kNwCsumTxTcp6  = 1u << 3;
static constexpr uint32_t kNwCsumTxUdp6  = 1u << 4;

// Matches IONetworkController TCP/IP checksum bits (verified by static_assert in X1EEthernet.cpp).
static constexpr uint32_t kIoCsumIp      = 0x0001u;
static constexpr uint32_t kIoCsumTcp     = 0x0002u;
static constexpr uint32_t kIoCsumUdp     = 0x0004u;
static constexpr uint32_t kIoCsumTcpIpv6 = 0x0020u;
static constexpr uint32_t kIoCsumUdpIpv6 = 0x0040u;

static constexpr uint64_t kDefaultLinkSpeedBps = 1000ULL * 1000000ULL;       // 1 Gbps fallback
static constexpr uint64_t kMinLinkSpeedBps     = 1ULL * 1000000ULL;          // 1 Mbps floor
static constexpr uint64_t kMaxLinkSpeedBps     = 10000ULL * 1000000ULL;      // 10 Gbps ceiling
static constexpr uint32_t kDefaultPciMrrs      = 2048u;                      // 2 KiB PCIe MRRS
static constexpr uint32_t kDefaultWifiIrqCpu   = 4u;                         // Cluster 1, core 0
static constexpr uint32_t kMaxLogicalCpu       = 15u;                        // ARMCPU_SMP_SLOTS - 1
static constexpr uint32_t kIdleMaxWaitMs       = 5000u;                      // 5 s completely idle wait
static constexpr uint32_t kBringupMaxWaitMs    = 1000u;                      // radio bringup wait
static constexpr uint32_t kPollMaxWaitMs       = 20u;                        // polling fallback wait
static constexpr uint32_t kStatsCacheTtlMs     = 250u;                       // on-demand stats coalescing TTL
static constexpr size_t   kRxHeaderInspectMax  = 128u;                       // Ethernet + IPv4/IPv6 + ext hdrs

static constexpr uint32_t kOpsMagic   = 0x58314F46u; // "X1OF"
static constexpr uint32_t kOpsVersion = 1u;

// Hardware checksum capability mask advertised via IOEthernetController::getChecksumSupport().
// Ath12kWifi overlay apply_tx_csum() implements L4 CHECKSUM_PARTIAL (TCP4/UDP4/TCP6/UDP6)
// only — never IPv4 header checksum insertion. Advertising kIoCsumIp on TX would leave IPv4 header
// checksums zeroed. On RX, NW_CSUM_RX_VALID (CHECKSUM_UNNECESSARY) certifies both IPv4 header and L4.
static inline uint32_t checksumSupportMask(bool hwCsumEnabled, bool isOutput)
{
    if (!hwCsumEnabled)
        return 0u;
    if (isOutput)
        return kIoCsumTcp | kIoCsumUdp | kIoCsumTcpIpv6 | kIoCsumUdpIpv6;
    return kIoCsumIp | kIoCsumTcp | kIoCsumUdp | kIoCsumTcpIpv6 | kIoCsumUdpIpv6;
}

// Map IONetworkController::getChecksumDemand() mask -> Ath12kWifi NW_CSUM_TX_* flags.
static inline uint32_t mapTxChecksumDemand(uint32_t ioDemandMask, bool hwCsumEnabled)
{
    if (!hwCsumEnabled || ioDemandMask == 0u)
        return 0u;
    uint32_t flags = 0u;
    if (ioDemandMask & kIoCsumTcp)
        flags |= kNwCsumTxTcp4;
    if (ioDemandMask & kIoCsumUdp)
        flags |= kNwCsumTxUdp4;
    if (ioDemandMask & kIoCsumTcpIpv6)
        flags |= kNwCsumTxTcp6;
    if (ioDemandMask & kIoCsumUdpIpv6)
        flags |= kNwCsumTxUdp6;
    return flags;
}

static inline uint16_t readBe16(const uint8_t *p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

// Given a received Ethernet frame header slice (`hdr[0..hdrLen)`) of a packet of total length
// `totalLen` with NW_CSUM_RX_VALID set, compute the IONetworkController::setChecksumResult() mask.
static inline uint32_t classifyRxChecksumValid(const uint8_t *hdr, size_t hdrLen, size_t totalLen,
                                               uint32_t nwCsumFlags, bool hwCsumEnabled)
{
    if (!hwCsumEnabled || !(nwCsumFlags & kNwCsumRxValid) || !hdr || hdrLen < 14u || totalLen < 14u)
        return 0u;
    const uint16_t ethType = readBe16(hdr + 12u);
    if (ethType == 0x0800u) { // IPv4
        if (hdrLen < 14u + 20u || totalLen < 14u + 20u)
            return 0u;
        const uint8_t *ip = hdr + 14u;
        if ((ip[0] >> 4) != 4u)
            return 0u;
        const size_t ihl = static_cast<size_t>(ip[0] & 0x0fu) * 4u;
        if (ihl < 20u || totalLen < 14u + ihl)
            return 0u;
        const size_t ipTotLen = static_cast<size_t>(readBe16(ip + 2u));
        if (ipTotLen < ihl || 14u + ipTotLen > totalLen)
            return 0u;
        const uint16_t frag = readBe16(ip + 6u);
        if ((frag & 0x3fffu) != 0u)
            return kIoCsumIp; // fragmented IPv4: header verified, L4 checksum incomplete
        const uint8_t proto = ip[9];
        if (proto == 6u && ipTotLen >= ihl + 20u)
            return kIoCsumIp | kIoCsumTcp;
        if (proto == 17u && ipTotLen >= ihl + 8u)
            return kIoCsumIp | kIoCsumUdp;
        return kIoCsumIp;
    }
    if (ethType == 0x86DDu) { // IPv6
        if (hdrLen < 14u + 40u || totalLen < 14u + 40u)
            return 0u;
        const uint8_t *ip6 = hdr + 14u;
        if ((ip6[0] >> 4) != 6u)
            return 0u;
        uint8_t nextHdr = ip6[6];
        size_t off = 14u + 40u;
        for (unsigned guard = 0; guard < 8u && (nextHdr == 0u || nextHdr == 43u || nextHdr == 60u); ++guard) {
            if (off + 8u > hdrLen || off + 8u > totalLen)
                return 0u;
            const size_t extLen = (static_cast<size_t>(hdr[off + 1u]) + 1u) * 8u;
            if (extLen < 8u || off + extLen > totalLen)
                return 0u;
            nextHdr = hdr[off];
            off += extLen;
        }
        if (nextHdr == 6u && totalLen >= off + 20u)
            return kIoCsumTcpIpv6;
        if (nextHdr == 17u && totalLen >= off + 8u)
            return kIoCsumUdpIpv6;
        return 0u;
    }
    return 0u;
}

// Sanitize PCIe Max Read Request Size boot-arg (x1e-wifi-mrrs):
//   0 -> 0 (overlay default 512 B)
//   128..4096 -> largest power-of-two <= raw in {128, 256, 512, 1024, 2048, 4096}
//   1..127 -> 128; >4096 -> 4096
static inline uint16_t sanitizePciMrrs(uint32_t raw)
{
    if (raw == 0u)
        return 0u;
    if (raw < 128u)
        return 128u;
    if (raw >= 4096u)
        return 4096u;
    uint16_t best = 128u;
    static constexpr uint16_t kValid[] = { 128u, 256u, 512u, 1024u, 2048u, 4096u };
    for (size_t i = 0; i < sizeof(kValid) / sizeof(kValid[0]); ++i) {
        if (raw >= kValid[i])
            best = kValid[i];
    }
    return best;
}

// Sanitize x1e-wifi-irq-cpu boot-arg (0..15; invalid values fall back to default Cluster 1 CPU 4).
static inline uint32_t sanitizeIrqCpu(uint32_t raw)
{
    return raw <= kMaxLogicalCpu ? raw : kDefaultWifiIrqCpu;
}

// Convert negotiated firmware tx_rate_100kbps into bits/sec for ifnet_set_baudrate / setLinkStatus.
static inline uint64_t computeLinkSpeedBps(bool linkUp, uint32_t txRate100Kbps)
{
    if (!linkUp)
        return 0ULL;
    if (txRate100Kbps == 0u)
        return kDefaultLinkSpeedBps;
    uint64_t bps = static_cast<uint64_t>(txRate100Kbps) * 100000ULL;
    if (bps < kMinLinkSpeedBps)
        bps = kMinLinkSpeedBps;
    if (bps > kMaxLinkSpeedBps)
        bps = kMaxLinkSpeedBps;
    return bps;
}

static inline uint64_t effectiveLinkSpeedBps(bool linkActive, uint64_t negotiatedBps)
{
    if (!linkActive)
        return 0ULL;
    return negotiatedBps != 0ULL ? negotiatedBps : kDefaultLinkSpeedBps;
}

// TX wake coalescing decision: only wake worker when queue transitions 0->1 (wakeNeeded != 0).
static inline bool shouldWakeWorkerOnTx(int txResult, int wakeNeeded)
{
    return txResult == 0 && wakeNeeded != 0;
}

// Idle worker maxWait policy: 10 ms in wake drain, 20 ms in polling mode, 1000 ms during bringup,
// 5000 ms when MSI IRQ is attached and radio is up (wakes instantaneously on IRQ/TX/control/sysctl).
static inline uint32_t computeWorkerMaxWaitMs(bool inWakeDrain, bool msiAttached, bool radioOn,
                                              uint32_t wakeDrainWaitMs)
{
    if (inWakeDrain)
        return wakeDrainWaitMs;
    if (!msiAttached)
        return kPollMaxWaitMs;
    if (!radioOn)
        return kBringupMaxWaitMs;
    return kIdleMaxWaitMs;
}

// On-demand lazy stats snapshot refresh gate for debug.x1e_wifi_stats reads.
static inline bool shouldRefreshLazyStats(bool driverReady, bool parkedOrSuspended,
                                          bool hasSnapshot, uint64_t nowMs, uint64_t lastRefreshMs)
{
    if (!driverReady || parkedOrSuspended)
        return false;
    if (!hasSnapshot)
        return true;
    return nowMs < lastRefreshMs || (nowMs - lastRefreshMs) >= kStatsCacheTtlMs;
}

#ifndef X1E_WIFI_OFFLOAD_HOST_TEST
struct X1EWifiOffloadOps {
    uint32_t magic;
    uint32_t version;
    // Filled by X1EWifi before callPlatformFunction(kX1EWifiAttachFunction, false, &gEth, &gEthOffload, ...):
    int (*outputEx)(mbuf_t packet, uint32_t nwCsumFlags);
    // Filled by X1EEthernet during callPlatformFunction:
    void (*inputPacketEx)(void *context, size_t length, x1e_wifi_packet_reader reader, uint32_t nwCsumFlags);
    void (*linkSpeed)(uint64_t bps);
};
#endif

} // namespace x1e_wifi_offload

#endif
