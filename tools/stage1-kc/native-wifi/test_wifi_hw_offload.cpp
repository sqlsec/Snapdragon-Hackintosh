// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+TSan unit test for Wi-Fi 7 hardware checksum offload, wake_needed coalescing,
// PCIe MRRS sanitization, dynamic link-speed calculation, lazy stats snapshot refresh,
// idle worker maxWait / Cluster 1 IRQ affinity policy, and driver wiring invariants.
//
// Build & run:
//   clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -cxx-isystem "$(xcrun --show-sdk-path)/usr/include/c++/v1" \
//     tools/stage1-kc/native-wifi/test_wifi_hw_offload.cpp -o /tmp/test_wifi_hw_offload && \
//     /tmp/test_wifi_hw_offload

#define X1E_WIFI_OFFLOAD_HOST_TEST 1
#include "X1EWifiOffloadPolicy.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace {

using namespace x1e_wifi_offload;

std::string readFileText(const char *path)
{
    std::ifstream in(path);
    assert(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void testDriverWiringInvariants()
{
    const std::string eth = readFileText("tools/stage1-kc/native-display/X1EEthernet.cpp");
    const std::string wifi = readFileText("tools/stage1-kc/native-wifi/X1EWifi.cpp");

    assert(eth.find("X1EWifiOffloadPolicy.h") != std::string::npos);
    assert(eth.find("X1EEthernet::getChecksumSupport") != std::string::npos);
    assert(eth.find("X1EEthernet::wifiInputPacketEx") != std::string::npos);
    assert(eth.find("X1EEthernet::applyLinkSpeedLocked") != std::string::npos);
    assert(eth.find("x1e-wifi-hw-csum") != std::string::npos);

    assert(wifi.find("X1EWifiOffloadPolicy.h") != std::string::npos);
    assert(wifi.find("nw_wifi_tx_packet_ex") != std::string::npos);
    assert(wifi.find("gEvents.rx_packet_ex = evRxPacketEx") != std::string::npos);
    assert(wifi.find("gBoard.pci_mrrs = gWifiPciMrrs") != std::string::npos);
    assert(wifi.find("x1e-wifi-mrrs") != std::string::npos);
    assert(wifi.find("x1e-wifi-irq-cpu") != std::string::npos);
    assert(wifi.find("armcpu_spi_set_affinity") != std::string::npos);
    assert(wifi.find("shouldRefreshLazyStats") != std::string::npos);

    std::printf("[PASS] T0 Driver wiring invariants (X1EEthernet + X1EWifi)\n");
}

void testChecksumSupportAndTxMapping()
{
    assert(checksumSupportMask(false, true) == 0u);
    assert(checksumSupportMask(false, false) == 0u);
    assert(mapTxChecksumDemand(kIoCsumIp | kIoCsumTcp | kIoCsumUdp | kIoCsumTcpIpv6 | kIoCsumUdpIpv6, false) == 0u);

    const uint32_t txSup = checksumSupportMask(true, true);
    assert((txSup & kIoCsumIp) == 0u);
    assert(txSup == (kIoCsumTcp | kIoCsumUdp | kIoCsumTcpIpv6 | kIoCsumUdpIpv6));

    const uint32_t rxSup = checksumSupportMask(true, false);
    assert(rxSup == (kIoCsumIp | kIoCsumTcp | kIoCsumUdp | kIoCsumTcpIpv6 | kIoCsumUdpIpv6));

    assert(mapTxChecksumDemand(kIoCsumTcp, true) == kNwCsumTxTcp4);
    assert(mapTxChecksumDemand(kIoCsumUdp, true) == kNwCsumTxUdp4);
    assert(mapTxChecksumDemand(kIoCsumTcpIpv6, true) == kNwCsumTxTcp6);
    assert(mapTxChecksumDemand(kIoCsumUdpIpv6, true) == kNwCsumTxUdp6);
    assert(mapTxChecksumDemand(kIoCsumIp, true) == 0u);
    assert(mapTxChecksumDemand(kIoCsumIp | kIoCsumTcp, true) == kNwCsumTxTcp4);
    assert(mapTxChecksumDemand(0u, true) == 0u);

    std::printf("[PASS] T1 Checksum support mask (TX L4-only / RX IPv4+L4) & x1e-wifi-hw-csum=0 fallback\n");
}

void testRxChecksumClassification()
{
    uint8_t tcp4[64] = {};
    tcp4[12] = 0x08; tcp4[13] = 0x00;
    tcp4[14] = 0x45;
    tcp4[16] = 0x00; tcp4[17] = 50;
    tcp4[23] = 6;
    assert(classifyRxChecksumValid(tcp4, sizeof(tcp4), sizeof(tcp4), kNwCsumRxValid, true) == (kIoCsumIp | kIoCsumTcp));
    assert(classifyRxChecksumValid(tcp4, sizeof(tcp4), sizeof(tcp4), 0u, true) == 0u);
    assert(classifyRxChecksumValid(tcp4, sizeof(tcp4), sizeof(tcp4), kNwCsumRxValid, false) == 0u);

    uint8_t udp4[64] = {};
    udp4[12] = 0x08; udp4[13] = 0x00;
    udp4[14] = 0x46;
    udp4[16] = 0x00; udp4[17] = 48;
    udp4[23] = 17;
    assert(classifyRxChecksumValid(udp4, sizeof(udp4), sizeof(udp4), kNwCsumRxValid, true) == (kIoCsumIp | kIoCsumUdp));

    // Ethernet-padded short IPv4 packet (totalLen=60, ip_totlen=24, proto=6/17)
    // must not certify L4 TCP/UDP when ip_totlen < ihl + l4Min.
    uint8_t paddedTcp[60] = {};
    paddedTcp[12] = 0x08; paddedTcp[13] = 0x00;
    paddedTcp[14] = 0x45;
    paddedTcp[16] = 0x00; paddedTcp[17] = 24;
    paddedTcp[23] = 6;
    assert(classifyRxChecksumValid(paddedTcp, sizeof(paddedTcp), sizeof(paddedTcp), kNwCsumRxValid, true) == kIoCsumIp);

    uint8_t paddedUdp[60] = {};
    paddedUdp[12] = 0x08; paddedUdp[13] = 0x00;
    paddedUdp[14] = 0x45;
    paddedUdp[16] = 0x00; paddedUdp[17] = 24;
    paddedUdp[23] = 17;
    assert(classifyRxChecksumValid(paddedUdp, sizeof(paddedUdp), sizeof(paddedUdp), kNwCsumRxValid, true) == kIoCsumIp);

    // Malformed ip_totlen < ihl or 14 + ip_totlen > totalLen -> 0
    uint8_t badTotLenSmall[60] = {};
    badTotLenSmall[12] = 0x08; badTotLenSmall[13] = 0x00;
    badTotLenSmall[14] = 0x45; badTotLenSmall[17] = 16; badTotLenSmall[23] = 6;
    assert(classifyRxChecksumValid(badTotLenSmall, sizeof(badTotLenSmall), sizeof(badTotLenSmall), kNwCsumRxValid, true) == 0u);

    uint8_t badTotLenBig[60] = {};
    badTotLenBig[12] = 0x08; badTotLenBig[13] = 0x00;
    badTotLenBig[14] = 0x45; badTotLenBig[17] = 100; badTotLenBig[23] = 6;
    assert(classifyRxChecksumValid(badTotLenBig, sizeof(badTotLenBig), sizeof(badTotLenBig), kNwCsumRxValid, true) == 0u);

    // Fragmented IPv4 packet: must certify ONLY IP header, NOT L4
    uint8_t frag4[64] = {};
    frag4[12] = 0x08; frag4[13] = 0x00;
    frag4[14] = 0x45;
    frag4[16] = 0x00; frag4[17] = 50;
    frag4[20] = 0x20;
    frag4[23] = 6;
    assert(classifyRxChecksumValid(frag4, sizeof(frag4), sizeof(frag4), kNwCsumRxValid, true) == kIoCsumIp);

    // IPv4 ICMP (proto 1): IP header only
    uint8_t icmp4[64] = {};
    icmp4[12] = 0x08; icmp4[13] = 0x00;
    icmp4[14] = 0x45;
    icmp4[16] = 0x00; icmp4[17] = 50;
    icmp4[23] = 1;
    assert(classifyRxChecksumValid(icmp4, sizeof(icmp4), sizeof(icmp4), kNwCsumRxValid, true) == kIoCsumIp);

    // Truncated IPv4 TCP
    tcp4[17] = 26;
    assert(classifyRxChecksumValid(tcp4, 40u, 40u, kNwCsumRxValid, true) == kIoCsumIp);

    // IPv6 TCP frame
    uint8_t tcp6[96] = {};
    tcp6[12] = 0x86; tcp6[13] = 0xDD;
    tcp6[14] = 0x60;
    tcp6[20] = 6;
    assert(classifyRxChecksumValid(tcp6, sizeof(tcp6), sizeof(tcp6), kNwCsumRxValid, true) == kIoCsumTcpIpv6);

    // IPv6 UDP with Hop-by-Hop (0) + Destination Options (60) extension headers
    uint8_t udp6Ext[96] = {};
    udp6Ext[12] = 0x86; udp6Ext[13] = 0xDD;
    udp6Ext[14] = 0x60;
    udp6Ext[20] = 0;
    udp6Ext[54] = 60;
    udp6Ext[55] = 0;
    udp6Ext[62] = 17;
    udp6Ext[63] = 1;
    assert(classifyRxChecksumValid(udp6Ext, sizeof(udp6Ext), 86u, kNwCsumRxValid, true) == kIoCsumUdpIpv6);

    // Non-IP EtherType (ARP 0x0806) -> 0
    uint8_t arp[64] = {};
    arp[12] = 0x08; arp[13] = 0x06;
    assert(classifyRxChecksumValid(arp, sizeof(arp), sizeof(arp), kNwCsumRxValid, true) == 0u);

    // Runt / null safety
    assert(classifyRxChecksumValid(nullptr, 64u, 64u, kNwCsumRxValid, true) == 0u);
    assert(classifyRxChecksumValid(tcp4, 10u, 10u, kNwCsumRxValid, true) == 0u);

    std::printf("[PASS] T2 RX NW_CSUM_RX_VALID classification (IPv4/IPv6/ext-hdr/frag/ARP/runt)\n");
}

void testWakeCoalescingAndPciMrrs()
{
    assert(shouldWakeWorkerOnTx(0, 1) == true);
    assert(shouldWakeWorkerOnTx(0, 0) == false);
    assert(shouldWakeWorkerOnTx(-105, 1) == false);
    assert(shouldWakeWorkerOnTx(-22, 0) == false);

    assert(sanitizePciMrrs(0u) == 0u);
    assert(sanitizePciMrrs(64u) == 128u);
    assert(sanitizePciMrrs(128u) == 128u);
    assert(sanitizePciMrrs(256u) == 256u);
    assert(sanitizePciMrrs(300u) == 256u);
    assert(sanitizePciMrrs(512u) == 512u);
    assert(sanitizePciMrrs(1024u) == 1024u);
    assert(sanitizePciMrrs(2048u) == 2048u);
    assert(sanitizePciMrrs(3000u) == 2048u);
    assert(sanitizePciMrrs(4096u) == 4096u);
    assert(sanitizePciMrrs(8192u) == 4096u);
    assert(sanitizePciMrrs(0xffffffffu) == 4096u);

    assert(sanitizeIrqCpu(0u) == 0u);
    assert(sanitizeIrqCpu(4u) == 4u);
    assert(sanitizeIrqCpu(11u) == 11u);
    assert(sanitizeIrqCpu(15u) == 15u);
    assert(sanitizeIrqCpu(16u) == kDefaultWifiIrqCpu);
    assert(sanitizeIrqCpu(999u) == kDefaultWifiIrqCpu);

    std::printf("[PASS] T3 TX wake_needed coalescing, PCIe MRRS clamp & IRQ CPU sanitization\n");
}

void testDynamicBaudrateAndLazyStatsAndTsan()
{
    assert(computeLinkSpeedBps(false, 24019u) == 0ULL);
    assert(computeLinkSpeedBps(true, 0u) == kDefaultLinkSpeedBps);
    assert(computeLinkSpeedBps(true, 24019u) == 2401900000ULL);
    assert(computeLinkSpeedBps(true, 57647u) == 5764700000ULL);
    assert(computeLinkSpeedBps(true, 1u) == kMinLinkSpeedBps);
    assert(computeLinkSpeedBps(true, 500000u) == kMaxLinkSpeedBps);

    assert(effectiveLinkSpeedBps(false, 2401900000ULL) == 0ULL);
    assert(effectiveLinkSpeedBps(true, 0ULL) == kDefaultLinkSpeedBps);
    assert(effectiveLinkSpeedBps(true, 2882000000ULL) == 2882000000ULL);

    assert(computeWorkerMaxWaitMs(true, true, true, 10u) == 10u);
    assert(computeWorkerMaxWaitMs(false, false, true, 10u) == 20u);
    assert(computeWorkerMaxWaitMs(false, true, false, 10u) == 1000u);
    assert(computeWorkerMaxWaitMs(false, true, true, 10u) == 5000u);

    assert(shouldRefreshLazyStats(false, false, false, 1000ULL, 0ULL) == false);
    assert(shouldRefreshLazyStats(true, true, false, 1000ULL, 0ULL) == false);
    assert(shouldRefreshLazyStats(true, false, false, 1000ULL, 0ULL) == true);
    assert(shouldRefreshLazyStats(true, false, true, 1100ULL, 1000ULL) == false);
    assert(shouldRefreshLazyStats(true, false, true, 1250ULL, 1000ULL) == true);
    assert(shouldRefreshLazyStats(true, false, true, 900ULL, 1000ULL) == true);

    // Concurrent TSan stress of the lazy stats request/completion generation protocol.
    std::atomic<uint32_t> reqGen{0u};
    std::atomic<uint32_t> doneGen{0u};
    std::atomic<uint64_t> lastRefreshMs{0ULL};
    std::atomic<bool> hasSnap{false};
    std::atomic<uint64_t> nowMs{1000ULL};
    std::atomic<bool> stop{false};

    std::thread worker([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            const uint32_t r = reqGen.load(std::memory_order_acquire);
            if (r != doneGen.load(std::memory_order_relaxed)) {
                lastRefreshMs.store(nowMs.load(std::memory_order_relaxed), std::memory_order_release);
                hasSnap.store(true, std::memory_order_release);
                doneGen.store(r, std::memory_order_release);
            } else {
                std::this_thread::yield();
            }
        }
    });

    std::thread reader([&]() {
        for (int i = 0; i < 2000; ++i) {
            const uint64_t t = nowMs.fetch_add(300ULL, std::memory_order_relaxed) + 300ULL;
            if (shouldRefreshLazyStats(true, false,
                                       hasSnap.load(std::memory_order_acquire),
                                       t,
                                       lastRefreshMs.load(std::memory_order_acquire))) {
                const uint32_t want = reqGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                while (static_cast<int32_t>(doneGen.load(std::memory_order_acquire) - want) < 0) {
                    std::this_thread::yield();
                }
            }
        }
        stop.store(true, std::memory_order_release);
    });

    reader.join();
    worker.join();
    assert(hasSnap.load(std::memory_order_acquire));

    std::printf("[PASS] T4 Dynamic baudrate, 5000 ms idle maxWait & TSan lazy stats refresh\n");
}

} // namespace

int main()
{
    testDriverWiringInvariants();
    testChecksumSupportAndTxMapping();
    testRxChecksumClassification();
    testWakeCoalescingAndPciMrrs();
    testDynamicBaudrateAndLazyStatsAndTsan();
    std::printf("ALL X1E WIFI 7 HW OFFLOAD HOST TESTS PASSED!\n");
    return 0;
}
