// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit tests for X1ETlmmHidIrq.h SPI affinity offload
// (INTID 240 -> preferred CPU 11 with 12/10/4/2/1-core bounds & storm safety).
#include "X1ETlmmHidIrq.h"

#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

constexpr int kOk = 0;
constexpr int kNotReady = -536870184;
constexpr int kBadArg = -536870206;

void testCoreCountBounds()
{
    assert(kX1ETlmmSummaryIntid == 240u);
    assert(kX1ETlmmDefaultIrqCpu == 11u);

    assert(x1e_tlmm_online_cpus(0u) == 1u);
    assert(x1e_tlmm_online_cpus(3u) == 4u);
    assert(x1e_tlmm_online_cpus(9u) == 10u);
    assert(x1e_tlmm_online_cpus(11u) == 12u);
    assert(x1e_tlmm_online_cpus(15u) == 16u);
    assert(x1e_tlmm_online_cpus(16u) == 16u);
    assert(x1e_tlmm_online_cpus(UINT32_MAX) == 16u);

    assert(x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 12u) == 11u);
    const uint32_t cpu10 = x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 10u);
    assert(cpu10 >= 4u && cpu10 < 10u && cpu10 == 8u);
    const uint32_t cpu4 = x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 4u);
    assert(cpu4 >= 1u && cpu4 < 4u && cpu4 == 2u);
    assert(x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 2u) == 1u);
    assert(x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 1u) == 0u);
    assert(x1e_tlmm_select_irq_cpu(kX1ETlmmDefaultIrqCpu, 0u) == 0u);
    assert(x1e_tlmm_select_irq_cpu(0u, 12u) == 0u);

    for (uint32_t n = 2u; n <= 20u; ++n) {
        const uint32_t cap = (n <= 16u) ? n : 16u;
        for (uint32_t pref = 1u; pref <= 32u; ++pref) {
            const uint32_t c = x1e_tlmm_select_irq_cpu(pref, n);
            assert(c >= 1u && c < cap);
            if (cap > 4u && pref >= cap)
                assert(c >= 4u);
        }
    }
}

void testFallbackAndDisableBeforeRouteOrder()
{
    {
        std::vector<uint32_t> tried;
        bool spiEnabled = true;
        uint32_t applied = 99u;

        spiEnabled = false;
        const int rc = x1e_tlmm_route_spi_offload(
            kX1ETlmmSummaryIntid, kX1ETlmmDefaultIrqCpu, 10u,
            [&](uint32_t intid, uint32_t cpu) -> int {
                assert(intid == kX1ETlmmSummaryIntid);
                assert(!spiEnabled);
                assert(cpu >= 1u && cpu < 10u);
                tried.push_back(cpu);
                return (cpu == 8u) ? kNotReady : kOk;
            },
            &applied, kOk, kNotReady);
        spiEnabled = true;

        assert(rc == kOk);
        assert(applied == 9u);
        assert(tried.size() == 2u && tried[0] == 8u && tried[1] == 9u);
        assert(spiEnabled);
    }

    {
        uint32_t calls = 0u;
        uint32_t applied = 99u;
        const int rc = x1e_tlmm_route_spi_offload(
            kX1ETlmmSummaryIntid, kX1ETlmmDefaultIrqCpu, 4u,
            [&](uint32_t, uint32_t cpu) -> int {
                assert(cpu >= 1u && cpu < 4u);
                calls++;
                return kNotReady;
            },
            &applied, kOk, kNotReady);
        assert(rc == kNotReady);
        assert(applied == 0u);
        assert(calls == 3u);
    }

    {
        uint32_t calls = 0u;
        uint32_t applied = 99u;
        const int rc = x1e_tlmm_route_spi_offload(
            kX1ETlmmSummaryIntid, kX1ETlmmDefaultIrqCpu, 12u,
            [&](uint32_t, uint32_t) -> int {
                calls++;
                return kBadArg;
            },
            &applied, kOk, kNotReady);
        assert(rc == kBadArg);
        assert(applied == 0u);
        assert(calls == 1u);
    }

    {
        uint32_t calls = 0u;
        uint32_t applied = 99u;
        const int rc = x1e_tlmm_route_spi_offload(
            kX1ETlmmSummaryIntid, kX1ETlmmDefaultIrqCpu, 1u,
            [&](uint32_t, uint32_t) -> int {
                calls++;
                return kOk;
            },
            &applied, kOk, kNotReady);
        assert(rc == kOk);
        assert(applied == 0u);
        assert(calls == 0u);
    }
}

void testConcurrentRoutingTsan()
{
    std::atomic<uint32_t> readyMask{(1u << 12) - 1u};
    std::atomic<bool> stop{false};

    std::thread toggler([&]() {
        for (int i = 0; i < 2000; ++i) {
            readyMask.store((i & 1) ? ((1u << 10) - 1u) : ((1u << 12) - 1u), std::memory_order_release);
        }
        stop.store(true, std::memory_order_release);
    });

    std::thread router([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            uint32_t applied = 0u;
            const int rc = x1e_tlmm_route_spi_offload(
                kX1ETlmmSummaryIntid, kX1ETlmmDefaultIrqCpu, 12u,
                [&](uint32_t, uint32_t cpu) -> int {
                    const uint32_t mask = readyMask.load(std::memory_order_acquire);
                    return (mask & (1u << cpu)) ? kOk : kNotReady;
                },
                &applied, kOk, kNotReady);
            assert(rc == kOk);
            assert(applied >= 1u && applied < 12u);
        }
    });

    toggler.join();
    router.join();
}

void testStormDuringAttachNoLivelock()
{
    std::vector<uint32_t> mockGicd(kX1EGicdSize / 4u, 0u);
    const uint32_t icenablerWord = (kX1EGicdIcenablerOff + (kX1ETlmmSummaryIntid / 32u) * 4u) / 4u;
    const uint32_t icenablerBit  = (1u << (kX1ETlmmSummaryIntid % 32u));

    X1ETlmmIrqCore core;
    core.reset();
    core.gicdBase = mockGicd.data();

    bool gicdEnabled = true;
    uint32_t isrEntries = 0u;
    while (gicdEnabled && isrEntries < 1000u) {
        isrEntries++;
        (void)core.handleSummaryIrq(isrEntries * 10u);
        if ((mockGicd[icenablerWord] & icenablerBit) != 0u) {
            gicdEnabled = false;
            mockGicd[icenablerWord] = 0u;
        }
    }
    assert(isrEntries == X1ETlmmIrqCore::kConsecSpuriousLimit);
    assert(core.stormTripped);
    assert(!gicdEnabled);

    gicdEnabled = false;
    bool spiAttached = true;
    if (__atomic_load_n(&core.stormTripped, __ATOMIC_ACQUIRE)) {
        spiAttached = false;
    } else {
        gicdEnabled = true;
    }
    assert(!spiAttached);
    assert(!gicdEnabled);

    mockGicd[icenablerWord] = 0u;
    gicdEnabled = true;
    uint32_t postStormEntries = 0u;
    while (gicdEnabled && postStormEntries < 10u) {
        postStormEntries++;
        assert(core.handleSummaryIrq(500000u + postStormEntries) == 0u);
        if ((mockGicd[icenablerWord] & icenablerBit) != 0u) {
            gicdEnabled = false;
            mockGicd[icenablerWord] = 0u;
        }
    }
    assert(postStormEntries == 1u);
    assert(!gicdEnabled);
}

} // namespace

int main()
{
    testCoreCountBounds();
    testFallbackAndDisableBeforeRouteOrder();
    testConcurrentRoutingTsan();
    testStormDuringAttachNoLivelock();
    std::printf("test_hid_irq_affinity: ALL PASS\n");
    return 0;
}
