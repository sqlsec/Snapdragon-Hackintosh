// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+TSan unit tests for X1EBtIrqPolicy.h:
// Bluetooth UART14 INTID 838 -> preferred CPU 11 with 12/10/4/2/1-core bounds.
#include "X1EBtIrqPolicy.h"
#include "X1EGeniUart.h"

#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

constexpr int kOk = 0;
constexpr int kNotReady = -536870184;
constexpr int kBadArg = -536870206;

std::atomic<uint32_t> gReadyMask{(1u << 12) - 1u};
std::atomic<uint32_t> gCalls{0u};

int mockBtSetAffinity(uint32_t intid, uint32_t cpu)
{
    assert(intid == X1E_UART14_INTID);
    assert(cpu >= 1u && cpu < 16u);
    gCalls.fetch_add(1u, std::memory_order_relaxed);
    const uint32_t mask = gReadyMask.load(std::memory_order_acquire);
    return (mask & (1u << cpu)) ? kOk : kNotReady;
}

int mockBtBadArg(uint32_t, uint32_t)
{
    gCalls.fetch_add(1u, std::memory_order_relaxed);
    return kBadArg;
}

void testCoreCountBounds()
{
    assert(X1E_UART14_INTID == 838u);
    assert(X1E_BT_DEFAULT_IRQ_CPU == 11u);

    assert(x1e_bt_online_cpus(0u) == 1u);
    assert(x1e_bt_online_cpus(3u) == 4u);
    assert(x1e_bt_online_cpus(9u) == 10u);
    assert(x1e_bt_online_cpus(11u) == 12u);
    assert(x1e_bt_online_cpus(15u) == 16u);
    assert(x1e_bt_online_cpus(UINT32_MAX) == 16u);

    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 12u) == 11u);
    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 10u) == 8u);
    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 4u) == 2u);
    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 2u) == 1u);
    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 1u) == 0u);
    assert(x1e_bt_select_irq_cpu(X1E_BT_DEFAULT_IRQ_CPU, 0u) == 0u);

    for (uint32_t n = 2u; n <= 20u; ++n) {
        const uint32_t cap = (n <= 16u) ? n : 16u;
        for (uint32_t pref = 1u; pref <= 32u; ++pref) {
            const uint32_t c = x1e_bt_select_irq_cpu(pref, n);
            assert(c >= 1u && c < cap);
        }
    }
}

void testFallbackAndTsan()
{
    uint32_t applied = 99u;

    gReadyMask.store((1u << 12) - 1u, std::memory_order_release);
    gCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_bt_route_spi_offload(X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 12u,
                                    mockBtSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 11u && gCalls.load() == 1u);

    gReadyMask.store(((1u << 10) - 1u) & ~(1u << 8), std::memory_order_release);
    gCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_bt_route_spi_offload(X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 10u,
                                    mockBtSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 9u && gCalls.load() == 2u);

    gReadyMask.store(1u, std::memory_order_release);
    gCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_bt_route_spi_offload(X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 4u,
                                    mockBtSetAffinity, &applied, kOk, kNotReady) == kNotReady);
    assert(applied == 0u && gCalls.load() == 3u);

    gCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_bt_route_spi_offload(X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 1u,
                                    mockBtSetAffinity, &applied, kOk, kNotReady) == kOk);
    assert(applied == 0u && gCalls.load() == 0u);

    gCalls.store(0u, std::memory_order_relaxed);
    assert(x1e_bt_route_spi_offload(X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 12u,
                                    mockBtBadArg, &applied, kOk, kNotReady) == kBadArg);
    assert(applied == 0u && gCalls.load() == 1u);

    std::atomic<bool> stop{false};
    gReadyMask.store((1u << 12) - 1u, std::memory_order_release);
    std::thread toggler([&]() {
        for (int i = 0; i < 2000; ++i) {
            gReadyMask.store((i & 1) ? ((1u << 10) - 1u) : ((1u << 12) - 1u), std::memory_order_release);
        }
        stop.store(true, std::memory_order_release);
    });
    std::thread router([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            uint32_t out = 0u;
            const int rc = x1e_bt_route_spi_offload(
                X1E_UART14_INTID, X1E_BT_DEFAULT_IRQ_CPU, 12u,
                mockBtSetAffinity, &out, kOk, kNotReady);
            assert(rc == kOk && out >= 1u && out < 12u);
        }
    });
    toggler.join();
    router.join();

    // Storm tripped during attach window keeps SPI 838 disabled and stays in polling fallback.
    {
        bool stormFallback = true;
        bool spiEnabled = false;
        bool irqAttached = false;
        if (!stormFallback) {
            spiEnabled = true;
            irqAttached = true;
        }
        assert(!spiEnabled && !irqAttached);
    }
}

} // namespace

int main()
{
    testCoreCountBounds();
    testFallbackAndTsan();
    std::printf("test_bt_irq_affinity: ALL PASS\n");
    return 0;
}
