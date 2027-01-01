// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+TSan unit tests for X1ECdspIrqPolicy.h:
// CDSP IPCC SPI 261 -> preferred CPU 9 with 12/10/8/4/2/1-core bounds and disable-before-route.
#include "X1ECdspIrqPolicy.h"

#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {

constexpr int kOk = 0;
constexpr int kNotReady = -536870184;
constexpr int kBadArg = -536870206;

std::atomic<uint32_t> gMockOfflineCpu{99u};
std::atomic<uint32_t> gMockCalls{0u};
std::atomic<bool> gMockSpiEnabled{true};

int mockCdspSetAffinity(uint32_t intid, uint32_t cpu)
{
    assert(intid == 261u);
    assert(!gMockSpiEnabled.load(std::memory_order_acquire));
    gMockCalls.fetch_add(1u, std::memory_order_relaxed);
    if (cpu == gMockOfflineCpu.load(std::memory_order_acquire))
        return kNotReady;
    return kOk;
}

int mockCdspBadArg(uint32_t, uint32_t)
{
    gMockCalls.fetch_add(1u, std::memory_order_relaxed);
    return kBadArg;
}

void testCoreCountBounds()
{
    assert(X1E_CDSP_DEFAULT_IRQ_CPU == 9u);
    assert(x1e_cdsp_online_cpus(0u) == 1u);
    assert(x1e_cdsp_online_cpus(3u) == 4u);
    assert(x1e_cdsp_online_cpus(9u) == 10u);
    assert(x1e_cdsp_online_cpus(11u) == 12u);
    assert(x1e_cdsp_online_cpus(UINT32_MAX) == 16u);

    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 12u) == 9u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 10u) == 9u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 8u) == 6u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 4u) == 3u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 2u) == 1u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 1u) == 0u);
    assert(x1e_cdsp_select_irq_cpu(X1E_CDSP_DEFAULT_IRQ_CPU, 0u) == 0u);

    for (uint32_t n = 2u; n <= 20u; ++n) {
        const uint32_t cap = (n <= 16u) ? n : 16u;
        for (uint32_t pref = 1u; pref <= 32u; ++pref) {
            const uint32_t c = x1e_cdsp_select_irq_cpu(pref, n);
            assert(c >= 1u && c < cap);
        }
    }
}

void testRoutingAndConcurrency()
{
    uint32_t applied = 99u;
    gMockOfflineCpu.store(99u, std::memory_order_release);
    gMockCalls.store(0u, std::memory_order_relaxed);
    gMockSpiEnabled.store(false, std::memory_order_release);
    assert(x1e_cdsp_route_spi_offload(261u, X1E_CDSP_DEFAULT_IRQ_CPU, 12u,
                                      mockCdspSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 9u && gMockCalls.load() == 1u);

    gMockOfflineCpu.store(9u, std::memory_order_release);
    gMockCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_cdsp_route_spi_offload(261u, X1E_CDSP_DEFAULT_IRQ_CPU, 10u,
                                      mockCdspSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 8u && gMockCalls.load() == 2u);

    gMockCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_cdsp_route_spi_offload(261u, X1E_CDSP_DEFAULT_IRQ_CPU, 1u,
                                      mockCdspSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 0u && gMockCalls.load() == 0u);

    gMockCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_cdsp_route_spi_offload(261u, X1E_CDSP_DEFAULT_IRQ_CPU, 12u,
                                      mockCdspBadArg, &applied, kOk, kNotReady) == kBadArg);
    assert(applied == 0u && gMockCalls.load() == 1u);

    assert(x1e_cdsp_can_arm_spi(false));
    assert(!x1e_cdsp_can_arm_spi(true));

    // Serialized disable-before-route + storm-guard stress under TSan.
    std::mutex irqLock;
    bool spiEnabled = false;
    bool stormTripped = false;
    uint32_t routedCpu = 0u;

    auto worker = [&](bool triggerStorm) {
        for (int i = 0; i < 2000; ++i) {
            std::lock_guard<std::mutex> g(irqLock);
            spiEnabled = false;
            gMockSpiEnabled.store(false, std::memory_order_release);
            if (triggerStorm && (i % 7 == 0)) {
                stormTripped = true;
            } else if (!triggerStorm) {
                stormTripped = false;
            }
            if (x1e_cdsp_can_arm_spi(stormTripped)) {
                uint32_t out = 0u;
                gMockOfflineCpu.store(99u, std::memory_order_release);
                const int rc = x1e_cdsp_route_spi_offload(
                    261u, X1E_CDSP_DEFAULT_IRQ_CPU, 12u,
                    mockCdspSetAffinity, &out, kOk, kNotReady);
                assert(rc == kOk && out == 9u);
                routedCpu = out;
                spiEnabled = true;
            } else {
                assert(!spiEnabled);
            }
        }
    };

    std::thread t1(worker, false);
    std::thread t2(worker, true);
    t1.join();
    t2.join();
    assert(routedCpu == 9u || stormTripped);
}

} // namespace

int main()
{
    testCoreCountBounds();
    testRoutingAndConcurrency();
    std::printf("test_cdsp_irq_affinity: ALL PASS\n");
    return 0;
}
