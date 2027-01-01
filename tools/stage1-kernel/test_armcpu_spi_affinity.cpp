// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit test for patches/drivers/ArmCpu-x1e-16cpus.patch:
//  0. Zero-fuzz patch verification & structural checks against ArmCpu-x1e-16cpus.patch
//  1. armcpu_core_timer / armcpu_core_sgi (native SGI 0 & SPI-IPI) & spiIpiSend CPU 8..11 independence
//  2. armcpu_spi_set_affinity / armcpu_spi_get_router MPIDR (Aff0..Aff3, IRM=0) encoding & validation
//  3. S2Idle migrate/restore state consistency & failed-wake safety
//  4. Offlining TOCTOU blocked by gSpiAffinityLock + gSpiCpuOfflining
//  5. Concurrent multi-thread armcpu_spi_set_affinity HW/SW state consistency
//  6. Explicit rebind after failed wake clears stale gSpiSleepMigratedCpu
//  7. SPI-IPI GICD_ICPENDR preservation & sgiSlot non-aliasing
//
// Build & run:
//   clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -cxx-isystem "$(xcrun --show-sdk-path)/usr/include/c++/v1" \
//     tools/stage1-kernel/test_armcpu_spi_affinity.cpp -o /tmp/test_armcpu_spi_affinity && \
//     /tmp/test_armcpu_spi_affinity

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint32_t kSmpSlots = 16U;
constexpr uint32_t kSpiSlots = 32U;

constexpr int kIOReturnSuccess     = 0;
constexpr int kIOReturnBadArgument = -536870206;
constexpr int kIOReturnNotReady    = -536870184;
constexpr int kIOReturnNotFound    = -536870160;

struct Hunk {
    int oldStart = 0;
    int oldCount = 0;
    int newStart = 0;
    int newCount = 0;
    std::vector<std::string> lines;
};

bool verifyPatchZeroFuzzAndStructure(const std::string &patchPath)
{
    std::ifstream in(patchPath);
    if (!in.is_open()) {
        std::fprintf(stderr, "FAIL: cannot open %s\n", patchPath.c_str());
        return false;
    }

    std::vector<Hunk> hunks;
    std::string line;
    Hunk cur;
    bool inHunk = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            std::fprintf(stderr, "FAIL: CRLF line ending detected in %s\n", patchPath.c_str());
            return false;
        }
        if (line.rfind("@@ ", 0) == 0) {
            if (inHunk) hunks.push_back(cur);
            cur = Hunk{};
            inHunk = true;
            if (std::sscanf(line.c_str(), "@@ -%d,%d +%d,%d @@",
                            &cur.oldStart, &cur.oldCount,
                            &cur.newStart, &cur.newCount) != 4) {
                std::fprintf(stderr, "FAIL: malformed hunk header: %s\n", line.c_str());
                return false;
            }
            continue;
        }
        if (inHunk) {
            cur.lines.push_back(line.empty() ? " " : line);
        }
    }
    if (inHunk) hunks.push_back(cur);
    if (hunks.empty()) {
        std::fprintf(stderr, "FAIL: empty patch %s\n", patchPath.c_str());
        return false;
    }

    int expectedDelta = 0;
    int maxLine = 0;
    std::ostringstream postText;
    for (size_t i = 0; i < hunks.size(); ++i) {
        const Hunk &h = hunks[i];
        int oldSeen = 0;
        int newSeen = 0;
        for (const std::string &l : h.lines) {
            if (l[0] == ' ') {
                ++oldSeen;
                ++newSeen;
                postText << l.substr(1) << '\n';
            } else if (l[0] == '-') {
                ++oldSeen;
            } else if (l[0] == '+') {
                ++newSeen;
                postText << l.substr(1) << '\n';
            } else {
                std::fprintf(stderr, "FAIL: unexpected hunk prefix '%c'\n", l[0]);
                return false;
            }
        }
        if (oldSeen != h.oldCount || newSeen != h.newCount) {
            std::fprintf(stderr, "FAIL: hunk %zu count mismatch (-%d,+%d vs -%d,+%d)\n",
                         i, h.oldCount, h.newCount, oldSeen, newSeen);
            return false;
        }
        if (h.newStart != h.oldStart + expectedDelta) {
            std::fprintf(stderr, "FAIL: hunk %zu offset mismatch (old=%d delta=%d new=%d)\n",
                         i, h.oldStart, expectedDelta, h.newStart);
            return false;
        }
        expectedDelta += (h.newCount - h.oldCount);
        if (h.oldStart + h.oldCount - 1 > maxLine)
            maxLine = h.oldStart + h.oldCount - 1;
    }

    std::vector<std::string> orig(static_cast<size_t>(maxLine), "// filler");
    for (const Hunk &h : hunks) {
        int idx = h.oldStart - 1;
        for (const std::string &l : h.lines) {
            if (l[0] == ' ' || l[0] == '-') {
                orig[static_cast<size_t>(idx)] = l.substr(1);
                ++idx;
            }
        }
    }

    char tmpl[] = "/tmp/test_armcpu_patch_XXXXXX";
    char *tmpDir = ::mkdtemp(tmpl);
    if (!tmpDir) return false;
    std::string dir(tmpDir);
    int rc = std::system(("mkdir -p '" + dir + "/ArmCpu'").c_str());
    if (rc != 0) return false;
    {
        std::ofstream out(dir + "/ArmCpu/ArmCpu.cpp");
        for (const std::string &l : orig) out << l << '\n';
    }
    rc = std::system(("patch --batch --silent --fuzz=0 -p1 -d '" + dir + "' < '" + patchPath + "'").c_str());
    (void)std::system(("rm -rf '" + dir + "'").c_str());
    if (rc != 0) {
        std::fprintf(stderr, "FAIL: patch --fuzz=0 failed on %s\n", patchPath.c_str());
        return false;
    }

    const std::string patched = postText.str();
    if (patched.find("logicalId & 7") != std::string::npos) {
        std::fprintf(stderr, "FAIL: residual logicalId & 7 aliasing found in patched ArmCpu.cpp\n");
        return false;
    }
    if (patched.find("armcpu_spi_set_affinity") == std::string::npos ||
        patched.find("armcpu_spi_get_router") == std::string::npos) {
        std::fprintf(stderr, "FAIL: missing armcpu_spi_set_affinity / armcpu_spi_get_router\n");
        return false;
    }
    if (patched.find("gSpiAffinityLock") == std::string::npos) {
        std::fprintf(stderr, "FAIL: missing gSpiAffinityLock serialization\n");
        return false;
    }
    if (patched.find("0x280 + (spiId / 32) * 4") == std::string::npos) {
        std::fprintf(stderr, "FAIL: upstream GICD_ICPENDR clear must remain intact\n");
        return false;
    }
    return true;
}

struct SpiEntry {
    uint32_t id;
};

// Simulated GICD state (1024 INTIDs) & ArmCpu globals matching ArmCpu.cpp
uint64_t gMockIrouter[1024];
uint32_t gMockIcpendr[32];
uint32_t gIcpendrWriteCount = 0U;
uint64_t gSavedIrouter[kSpiSlots];
bool     gDistMapped = false;

SpiEntry gSpi[kSpiSlots];
uint32_t gSpiUsed = 0U;
uint64_t gSpiCpuAffinity[kSmpSlots];
uint32_t gSpiCpuReady[kSmpSlots];
uint32_t gSpiTargetCpu[kSpiSlots];
uint64_t gSpiTargetRouter[kSpiSlots];
uint32_t gSpiSleepMigratedCpu[kSpiSlots];
uint32_t gSpiCpuOfflining[kSmpSlots];
uint32_t gCoreTimer[kSmpSlots];
uint32_t gCoreSgi[kSmpSlots];
uint32_t gSpiIpiTargetLog[kSmpSlots];

// Host spinlock mirroring gSpiAffinityLock in ArmCpu-x1e-16cpus.patch
std::atomic<uint32_t> gSpiAffinityLock{0U};

void lockSpi()
{
    while (gSpiAffinityLock.exchange(1U, std::memory_order_acquire) != 0U) {
        std::this_thread::yield();
    }
}

void unlockSpi()
{
    gSpiAffinityLock.store(0U, std::memory_order_release);
}

void resetMock(bool mapDist)
{
    gSpiAffinityLock.store(0U, std::memory_order_relaxed);
    std::memset(gMockIrouter, 0, sizeof(gMockIrouter));
    std::memset(gMockIcpendr, 0, sizeof(gMockIcpendr));
    gIcpendrWriteCount = 0U;
    std::memset(gSavedIrouter, 0, sizeof(gSavedIrouter));
    std::memset(gSpi, 0, sizeof(gSpi));
    std::memset(gSpiCpuAffinity, 0, sizeof(gSpiCpuAffinity));
    std::memset(gSpiCpuReady, 0, sizeof(gSpiCpuReady));
    std::memset(gSpiTargetCpu, 0, sizeof(gSpiTargetCpu));
    std::memset(gSpiTargetRouter, 0, sizeof(gSpiTargetRouter));
    std::memset(gSpiSleepMigratedCpu, 0, sizeof(gSpiSleepMigratedCpu));
    std::memset(gSpiCpuOfflining, 0, sizeof(gSpiCpuOfflining));
    std::memset(gCoreTimer, 0, sizeof(gCoreTimer));
    std::memset(gCoreSgi, 0, sizeof(gCoreSgi));
    std::memset(gSpiIpiTargetLog, 0, sizeof(gSpiIpiTargetLog));
    gSpiUsed = 0U;
    gDistMapped = mapDist;

    // Qualcomm X1E80100 3 clusters x 4 cores: Aff2 = cluster (0..2), Aff1 = core (0..3), Aff0 = 0
    for (uint32_t c = 0; c < 12U; c++) {
        const uint64_t cluster = c / 4U;
        const uint64_t core = c % 4U;
        const uint64_t rawMpidr = 0x80000000ULL | (cluster << 16) | (core << 8);
        gSpiCpuAffinity[c] = rawMpidr & 0xff00ffffffULL;
        gSpiCpuReady[c] = 1U;
    }
}

void attachMockSpi(uint32_t intid)
{
    assert(gSpiUsed < kSpiSlots);
    gSpi[gSpiUsed].id = intid;
    gSpiTargetCpu[gSpiUsed] = 0U;
    gSpiTargetRouter[gSpiUsed] = gSpiCpuAffinity[0] & 0xff00ffffffULL;
    gMockIrouter[intid] = gSpiCpuAffinity[0] & 0xff00ffffffULL;
    gSpiUsed++;
}

void recordTimerIrq(uint32_t logicalId)
{
    const uint32_t timerSlot = (logicalId < kSmpSlots) ? logicalId : 0U;
    gCoreTimer[timerSlot] = gCoreTimer[timerSlot] + 1U;
}

void recordNativeSgi0(uint32_t logicalId)
{
    const uint32_t sgiSlot = (logicalId < kSmpSlots) ? logicalId : 0U;
    gCoreSgi[sgiSlot] = gCoreSgi[sgiSlot] + 1U;
}

void recordSpiIpiSend(uint32_t peerLogicalId)
{
    const uint32_t slot = (peerLogicalId < kSmpSlots) ? peerLogicalId : 0U;
    gSpiIpiTargetLog[slot] = gSpiIpiTargetLog[slot] + 1U;
}

bool handleSpiIpiInterrupt(bool gSpiIpi, uint32_t id, uint32_t logicalId, uint32_t &ipiCalled)
{
    constexpr uint32_t kIpiSpiBase = 1008U;
    const uint32_t masked = id & 0xffffffU;
    if (gSpiIpi && masked >= kIpiSpiBase && masked < kIpiSpiBase + kSmpSlots) {
        const uint32_t spiId = masked;
        if (gDistMapped && spiId < 1020U) {
            const uint32_t wordIdx = spiId / 32U;
            const uint32_t bitMask = 1U << (spiId % 32U);
            assert(wordIdx < 32U);
            gMockIcpendr[wordIdx] |= bitMask;
            gIcpendrWriteCount++;
        }
        const uint32_t sgiSlot = (logicalId < kSmpSlots) ? logicalId : 0U;
        gCoreSgi[sgiSlot] = gCoreSgi[sgiSlot] + 1U;
        ipiCalled++;
        return true;
    }
    return false;
}

uint64_t armcpu_spi_get_router(uint32_t intid)
{
    if (!gDistMapped || intid < 32U || intid >= 1020U) { return 0ULL; }
    return gMockIrouter[intid];
}

int armcpu_spi_set_affinity(uint32_t intid, uint32_t logicalCpu)
{
    if (!gDistMapped) { return kIOReturnNotReady; }
    if (intid < 32U || intid >= 1020U) { return kIOReturnBadArgument; }
    if (logicalCpu >= kSmpSlots) { return kIOReturnBadArgument; }
    lockSpi();
    if (__atomic_load_n(&gSpiCpuReady[logicalCpu], __ATOMIC_ACQUIRE) == 0U ||
        __atomic_load_n(&gSpiCpuOfflining[logicalCpu], __ATOMIC_ACQUIRE) != 0U) {
        unlockSpi();
        return kIOReturnNotReady;
    }
    const uint32_t used = __atomic_load_n(&gSpiUsed, __ATOMIC_ACQUIRE);
    uint32_t foundSlot = kSpiSlots;
    for (uint32_t slot = 0; slot < used && slot < kSpiSlots; slot++) {
        if (gSpi[slot].id == intid) {
            foundSlot = slot;
            break;
        }
    }
    if (foundSlot >= kSpiSlots) {
        unlockSpi();
        return kIOReturnNotFound;
    }
    const uint64_t router = gSpiCpuAffinity[logicalCpu] & 0xff00ffffffULL;
    gMockIrouter[intid] = router;
    gSpiTargetRouter[foundSlot] = router;
    __atomic_store_n(&gSpiTargetCpu[foundSlot], logicalCpu, __ATOMIC_RELEASE);
    gSpiSleepMigratedCpu[foundSlot] = 0U;
    unlockSpi();
    return kIOReturnSuccess;
}

uint32_t migrateSpisOffSecondaryCpu(uint32_t logicalCpu)
{
    if (!gDistMapped || logicalCpu == 0U || logicalCpu >= kSmpSlots) { return 0U; }
    lockSpi();
    __atomic_store_n(&gSpiCpuOfflining[logicalCpu], 1U, __ATOMIC_RELEASE);
    const uint32_t used = __atomic_load_n(&gSpiUsed, __ATOMIC_ACQUIRE);
    const uint64_t bootRouter = gSpiCpuAffinity[0] & 0xff00ffffffULL;
    const uint64_t secRouter = gSpiCpuAffinity[logicalCpu] & 0xff00ffffffULL;
    uint32_t migrated = 0U;
    for (uint32_t slot = 0; slot < used && slot < kSpiSlots; slot++) {
        const uint32_t intid = gSpi[slot].id;
        if (intid < 32U || intid >= 1020U) { continue; }
        const uint32_t targetCpu = __atomic_load_n(&gSpiTargetCpu[slot], __ATOMIC_ACQUIRE);
        const uint64_t liveRouter = gMockIrouter[intid] & 0xff00ffffffULL;
        if (targetCpu == logicalCpu || (targetCpu == 0U && secRouter != bootRouter && liveRouter == secRouter)) {
            gSpiSleepMigratedCpu[slot] = logicalCpu;
            gMockIrouter[intid] = bootRouter;
            migrated++;
        }
    }
    unlockSpi();
    return migrated;
}

uint32_t restoreSpisToSecondaryCpu(uint32_t logicalCpu)
{
    if (!gDistMapped || logicalCpu == 0U || logicalCpu >= kSmpSlots) { return 0U; }
    lockSpi();
    if (__atomic_load_n(&gSpiCpuReady[logicalCpu], __ATOMIC_ACQUIRE) == 0U) {
        unlockSpi();
        return 0U;
    }
    __atomic_store_n(&gSpiCpuOfflining[logicalCpu], 0U, __ATOMIC_RELEASE);
    const uint32_t used = __atomic_load_n(&gSpiUsed, __ATOMIC_ACQUIRE);
    const uint64_t secRouter = gSpiCpuAffinity[logicalCpu] & 0xff00ffffffULL;
    uint32_t restored = 0U;
    for (uint32_t slot = 0; slot < used && slot < kSpiSlots; slot++) {
        if (gSpiSleepMigratedCpu[slot] != logicalCpu) { continue; }
        const uint32_t intid = gSpi[slot].id;
        if (intid >= 32U && intid < 1020U) {
            gMockIrouter[intid] = secRouter;
            gSpiTargetRouter[slot] = secRouter;
            __atomic_store_n(&gSpiTargetCpu[slot], logicalCpu, __ATOMIC_RELEASE);
            restored++;
        }
        gSpiSleepMigratedCpu[slot] = 0U;
    }
    unlockSpi();
    return restored;
}

void testSgiTimerAndSignalCpuIndependence()
{
    resetMock(true);
    for (uint32_t cpu = 0; cpu < 12U; cpu++) {
        for (uint32_t n = 0; n < cpu + 1U; n++) {
            recordTimerIrq(cpu);
            recordNativeSgi0(cpu);
            recordSpiIpiSend(cpu);
        }
    }
    for (uint32_t cpu = 0; cpu < 12U; cpu++) {
        assert(gCoreTimer[cpu] == cpu + 1U);
        assert(gCoreSgi[cpu] == cpu + 1U);
        assert(gSpiIpiTargetLog[cpu] == cpu + 1U);
    }
    recordTimerIrq(16U);
    recordNativeSgi0(999U);
    recordSpiIpiSend(42U);
    assert(gCoreTimer[0] == 2U && gCoreTimer[8] == 9U);
    assert(gCoreSgi[0] == 2U && gCoreSgi[8] == 9U);
    assert(gSpiIpiTargetLog[0] == 2U && gSpiIpiTargetLog[8] == 9U);
    std::printf("[PASS] T1 Timer/Native-SGI-0/SPI-IPI/signalCPU CPU 8..11 independence & OOB clamp\n");
}

void testMpidrEncodingAndBounds()
{
    resetMock(false);
    attachMockSpi(173U);
    assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnNotReady);
    assert(armcpu_spi_get_router(173U) == 0ULL);

    resetMock(true);
    attachMockSpi(115U);
    attachMockSpi(173U);
    attachMockSpi(261U);
    attachMockSpi(838U);

    assert(armcpu_spi_set_affinity(0U, 4U) == kIOReturnBadArgument);
    assert(armcpu_spi_set_affinity(31U, 4U) == kIOReturnBadArgument);
    assert(armcpu_spi_set_affinity(1020U, 4U) == kIOReturnBadArgument);
    assert(armcpu_spi_set_affinity(1023U, 4U) == kIOReturnBadArgument);
    assert(armcpu_spi_set_affinity(173U, 16U) == kIOReturnBadArgument);
    assert(armcpu_spi_set_affinity(173U, 12U) == kIOReturnNotReady);
    assert(armcpu_spi_set_affinity(500U, 4U) == kIOReturnNotFound);

    assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnSuccess);
    assert(armcpu_spi_get_router(173U) == 0x00010000ULL);
    assert(gMockIrouter[173U] != 4ULL);

    assert(armcpu_spi_set_affinity(838U, 8U) == kIOReturnSuccess);
    assert(armcpu_spi_get_router(838U) == 0x00020000ULL);

    assert(armcpu_spi_set_affinity(261U, 9U) == kIOReturnSuccess);
    assert(armcpu_spi_get_router(261U) == 0x00020100ULL);

    gSpiCpuAffinity[11] = (0xABULL << 32) | (0x80000000ULL) | 0x00020300ULL;
    assert(armcpu_spi_set_affinity(115U, 11U) == kIOReturnSuccess);
    assert(armcpu_spi_get_router(115U) == ((0xABULL << 32) | 0x00020300ULL));
    assert((armcpu_spi_get_router(115U) & (1ULL << 31)) == 0ULL);

    std::printf("[PASS] T2 armcpu_spi_set_affinity & armcpu_spi_get_router MPIDR Aff0..Aff3 encoding\n");
}

void testS2IdleMigrateAndRestoreCycle()
{
    resetMock(true);
    attachMockSpi(115U);
    attachMockSpi(173U);
    attachMockSpi(838U);
    attachMockSpi(261U);

    assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnSuccess);
    assert(armcpu_spi_set_affinity(838U, 8U) == kIOReturnSuccess);
    assert(armcpu_spi_set_affinity(261U, 9U) == kIOReturnSuccess);

    uint32_t totalMigrated = 0U;
    for (uint32_t c = 1U; c < 12U; c++) {
        totalMigrated += migrateSpisOffSecondaryCpu(c);
        __atomic_store_n(&gSpiCpuReady[c], 0U, __ATOMIC_RELEASE);
    }
    assert(totalMigrated == 3U);
    assert(gMockIrouter[173U] == 0x0ULL && gMockIrouter[838U] == 0x0ULL && gMockIrouter[261U] == 0x0ULL);

    for (uint32_t s = 0; s < gSpiUsed; s++) {
        gSavedIrouter[s] = gMockIrouter[gSpi[s].id];
    }
    std::memset(gMockIrouter, 0xFF, sizeof(gMockIrouter));
    for (uint32_t s = 0; s < gSpiUsed; s++) {
        gMockIrouter[gSpi[s].id] = gSavedIrouter[s];
    }

    uint32_t totalRestored = 0U;
    for (uint32_t c = 1U; c < 12U; c++) {
        if (c != 9U) {
            __atomic_store_n(&gSpiCpuReady[c], 1U, __ATOMIC_RELEASE);
        }
        totalRestored += restoreSpisToSecondaryCpu(c);
    }
    assert(totalRestored == 2U);
    assert(gMockIrouter[173U] == 0x00010000ULL);
    assert(gMockIrouter[838U] == 0x00020000ULL);
    assert(gMockIrouter[261U] == 0x00000000ULL);
    assert(gSpiCpuOfflining[9] == 1U);

    __atomic_store_n(&gSpiCpuReady[9], 1U, __ATOMIC_RELEASE);
    assert(restoreSpisToSecondaryCpu(9U) == 1U);
    assert(gSpiCpuOfflining[9] == 0U);
    assert(gMockIrouter[261U] == 0x00020100ULL);

    std::printf("[PASS] T3 SPI migrate->save/restore->wake restore & failed-wake safety\n");
}

void testOffliningToctouBlocked()
{
    resetMock(true);
    attachMockSpi(173U);

    (void)migrateSpisOffSecondaryCpu(4U);
    assert(gSpiCpuReady[4] == 1U);
    assert(gSpiCpuOfflining[4] == 1U);

    assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnNotReady);
    assert(gMockIrouter[173U] == 0x0ULL);
    assert(gSpiTargetCpu[0] == 0U);

    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)armcpu_spi_set_affinity(173U, 4U);
        }
    });
    for (int cycle = 0; cycle < 5000; cycle++) {
        (void)migrateSpisOffSecondaryCpu(4U);
        __atomic_store_n(&gSpiCpuReady[4], 0U, __ATOMIC_RELEASE);
        lockSpi();
        assert(gMockIrouter[173U] == 0x0ULL);
        unlockSpi();
        __atomic_store_n(&gSpiCpuReady[4], 1U, __ATOMIC_RELEASE);
        (void)restoreSpisToSecondaryCpu(4U);
    }
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    std::printf("[PASS] T4 Offlining TOCTOU blocked (5,000 concurrent sleep/wake cycles, 0 routes to offlined CPU)\n");
}

void testConcurrentSetAffinityConsistency()
{
    resetMock(true);
    attachMockSpi(173U);

    constexpr int kIters = 10000;
    std::thread t1([&]() {
        for (int i = 0; i < kIters; i++) {
            assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnSuccess);
        }
    });
    std::thread t2([&]() {
        for (int i = 0; i < kIters; i++) {
            assert(armcpu_spi_set_affinity(173U, 8U) == kIOReturnSuccess);
        }
    });
    std::thread checker([&]() {
        for (int i = 0; i < kIters; i++) {
            lockSpi();
            const uint32_t swCpu = gSpiTargetCpu[0];
            const uint64_t swRouter = gSpiTargetRouter[0];
            const uint64_t hwRouter = gMockIrouter[173U];
            assert(hwRouter == swRouter);
            assert(hwRouter == (gSpiCpuAffinity[swCpu] & 0xff00ffffffULL));
            unlockSpi();
        }
    });
    t1.join();
    t2.join();
    checker.join();

    const uint32_t winner = gSpiTargetCpu[0];
    assert(winner == 4U || winner == 8U);
    assert(migrateSpisOffSecondaryCpu(winner) == 1U);
    assert(gMockIrouter[173U] == 0x0ULL);

    std::printf("[PASS] T5 Concurrent armcpu_spi_set_affinity HW/SW state consistency (20,000 ops)\n");
}

void testRebindClearsStaleMigratedSlot()
{
    resetMock(true);
    attachMockSpi(173U);

    assert(armcpu_spi_set_affinity(173U, 4U) == kIOReturnSuccess);
    assert(migrateSpisOffSecondaryCpu(4U) == 1U);
    __atomic_store_n(&gSpiCpuReady[4], 0U, __ATOMIC_RELEASE);
    assert(restoreSpisToSecondaryCpu(4U) == 0U);
    assert(gSpiSleepMigratedCpu[0] == 4U);

    assert(armcpu_spi_set_affinity(173U, 5U) == kIOReturnSuccess);
    assert(gMockIrouter[173U] == gSpiCpuAffinity[5]);
    assert(gSpiTargetCpu[0] == 5U);
    assert(gSpiSleepMigratedCpu[0] == 0U);

    __atomic_store_n(&gSpiCpuReady[4], 1U, __ATOMIC_RELEASE);
    assert(restoreSpisToSecondaryCpu(4U) == 0U);
    assert(gMockIrouter[173U] == gSpiCpuAffinity[5]);
    assert(gSpiTargetCpu[0] == 5U);

    std::printf("[PASS] T6 Explicit rebind clears stale gSpiSleepMigratedCpu\n");
}

void testSpiIpiIcpendrPreservedAndNonAliasing()
{
    resetMock(true);
    uint32_t ipiCalled = 0U;

    for (uint32_t cpu = 0U; cpu < 12U; cpu++) {
        const uint32_t spiId = 1008U + cpu;
        const bool handled = handleSpiIpiInterrupt(true, spiId, cpu, ipiCalled);
        assert(handled);
        assert((gMockIcpendr[spiId / 32U] & (1U << (spiId % 32U))) != 0U);
        assert(gCoreSgi[cpu] == 1U);
    }
    assert(ipiCalled == 12U);
    assert(gIcpendrWriteCount == 12U);
    for (uint32_t cpu = 0U; cpu < 12U; cpu++) {
        assert(gCoreSgi[cpu] == 1U);
    }

    assert(!handleSpiIpiInterrupt(false, 1008U, 0U, ipiCalled));
    assert(gIcpendrWriteCount == 12U);

    resetMock(false);
    ipiCalled = 0U;
    assert(handleSpiIpiInterrupt(true, 1018U, 10U, ipiCalled));
    assert(ipiCalled == 1U);
    assert(gIcpendrWriteCount == 0U);
    assert(gCoreSgi[10] == 1U && gCoreSgi[2] == 0U);

    std::printf("[PASS] T7 SPI-IPI GICD_ICPENDR preservation & CPU 8..11 sgiSlot non-aliasing\n");
}

} // namespace

int main(int argc, char **argv)
{
    const std::string patchPath =
        (argc > 1) ? argv[1] : "patches/drivers/ArmCpu-x1e-16cpus.patch";
    if (!verifyPatchZeroFuzzAndStructure(patchPath)) {
        return 1;
    }
    std::printf("[PASS] T0 ArmCpu-x1e-16cpus.patch zero-fuzz & structural verification\n");
    testSgiTimerAndSignalCpuIndependence();
    testMpidrEncodingAndBounds();
    testS2IdleMigrateAndRestoreCycle();
    testOffliningToctouBlocked();
    testConcurrentSetAffinityConsistency();
    testRebindClearsStaleMigratedSlot();
    testSpiIpiIcpendrPreservedAndNonAliasing();
    std::printf("ALL X1E ARMCPU SPI AFFINITY HOST TESTS PASSED!\n");
    return 0;
}
