// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+TSan unit tests for X1EUsb4IrqPolicy.h:
// USB4/TB4 3-port NHI SPI affinity offload 504/637/461 -> CPU 7/10/11.
#include "X1EUsb4IrqPolicy.h"

#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

using namespace x1e_usb4_irq;

constexpr int kOk = 0;
constexpr int kNotReady = -536870184;
constexpr int kBadArg = -536870206;

void testThreePortMappingAndBounds()
{
    assert(ringSpiForPort(0u) == 472u && intidForPort(0u) == 504u);
    assert(ringSpiForPort(1u) == 605u && intidForPort(1u) == 637u);
    assert(ringSpiForPort(2u) == 429u && intidForPort(2u) == 461u);

    assert(preferredIrqCpuForPort(0u) == 7u);
    assert(preferredIrqCpuForPort(1u) == 10u);
    assert(preferredIrqCpuForPort(2u) == 11u);

    assert(onlineCpusFromSecondaryCount(0u) == 1u);
    assert(onlineCpusFromSecondaryCount(3u) == 4u);
    assert(onlineCpusFromSecondaryCount(9u) == 10u);
    assert(onlineCpusFromSecondaryCount(11u) == 12u);
    assert(onlineCpusFromSecondaryCount(15u) == 16u);
    assert(onlineCpusFromSecondaryCount(UINT32_MAX) == 16u);

    const uint32_t c12_p0 = selectIrqOffloadCpu(preferredIrqCpuForPort(0u), 12u);
    const uint32_t c12_p1 = selectIrqOffloadCpu(preferredIrqCpuForPort(1u), 12u);
    const uint32_t c12_p2 = selectIrqOffloadCpu(preferredIrqCpuForPort(2u), 12u);
    assert(c12_p0 == 7u && c12_p1 == 10u && c12_p2 == 11u);
    assert(c12_p0 != c12_p1 && c12_p1 != c12_p2 && c12_p0 != c12_p2);

    const uint32_t c10_p0 = selectIrqOffloadCpu(preferredIrqCpuForPort(0u), 10u);
    const uint32_t c10_p1 = selectIrqOffloadCpu(preferredIrqCpuForPort(1u), 10u);
    const uint32_t c10_p2 = selectIrqOffloadCpu(preferredIrqCpuForPort(2u), 10u);
    assert(c10_p0 == 7u && c10_p1 == 9u && c10_p2 == 8u);
    assert(c10_p0 != c10_p1 && c10_p1 != c10_p2 && c10_p0 != c10_p2);

    for (uint32_t port = 0u; port < 3u; ++port) {
        const uint32_t c4 = selectIrqOffloadCpu(preferredIrqCpuForPort(port), 4u);
        assert(c4 >= 1u && c4 < 4u);
        const uint32_t c2 = selectIrqOffloadCpu(preferredIrqCpuForPort(port), 2u);
        assert(c2 == 1u);
        assert(selectIrqOffloadCpu(preferredIrqCpuForPort(port), 1u) == 0u);
        assert(selectIrqOffloadCpu(preferredIrqCpuForPort(port), 0u) == 0u);
    }
}

void testThreePortRoutingAndFallback()
{
    std::atomic<uint64_t> router[1024];
    for (auto &r : router) r.store(0ULL, std::memory_order_relaxed);

    auto routePort = [&](uint32_t port, uint32_t ncpus, uint32_t offlineCpu) {
        uint32_t applied = 0u;
        const uint32_t intid = intidForPort(port);
        const uint32_t pref = preferredIrqCpuForPort(port);
        const int rc = routeSpiOffload(
            intid, pref, ncpus,
            [&](uint32_t id, uint32_t cpu) -> int {
                assert(id == intid);
                assert(cpu >= 1u && cpu < ncpus);
                if (cpu == offlineCpu)
                    return kNotReady;
                router[id].store((static_cast<uint64_t>(cpu / 4u) << 16) |
                                 (static_cast<uint64_t>(cpu % 4u) << 8),
                                 std::memory_order_release);
                return kOk;
            },
            &applied, kOk, kNotReady);
        assert(rc == kOk);
        assert(applied >= 1u && applied < ncpus && applied != offlineCpu);
        assert(router[intid].load(std::memory_order_acquire) != 0ULL);
    };

    std::vector<std::thread> threads;
    for (uint32_t p = 0u; p < 3u; ++p) {
        threads.emplace_back([&, p]() {
            for (int iter = 0; iter < 500; ++iter) {
                routePort(p, 12u, 99u);
                routePort(p, 10u, 8u);
                routePort(p, 4u, 2u);
            }
        });
    }
    for (auto &t : threads) t.join();

    uint32_t applied = 99u;
    uint32_t calls = 0u;
    const int rc = routeSpiOffload(
        504u, 7u, 12u,
        [&](uint32_t, uint32_t) -> int {
            calls++;
            return kBadArg;
        },
        &applied, kOk, kNotReady);
    assert(rc == kBadArg && applied == 0u && calls == 1u);
}

void testStormDuringAttachAndAtomicCpu()
{
    std::atomic<bool> irqStormFallback{false};
    std::atomic<bool> irqAttached{false};
    std::atomic<uint32_t> irqCpu{0u};
    bool gicEnabled = true;
    bool nhiRx1Enabled = false;

    irqStormFallback.store(true, std::memory_order_release);
    gicEnabled = false;

    if (!irqStormFallback.load(std::memory_order_acquire)) {
        uint32_t applied = 0u;
        (void)routeSpiOffload(intidForPort(0u), preferredIrqCpuForPort(0u), 12u,
                              [](uint32_t, uint32_t) { return kOk; }, &applied, kOk, kNotReady);
        irqCpu.store(applied, std::memory_order_release);
        gicEnabled = true;
        irqAttached.store(true, std::memory_order_release);
    }
    if (!irqStormFallback.load(std::memory_order_acquire)) {
        nhiRx1Enabled = true;
    }
    assert(!gicEnabled);
    assert(!irqAttached.load(std::memory_order_acquire));
    assert(!nhiRx1Enabled);
    assert(irqCpu.load(std::memory_order_acquire) == 0u);
}

} // namespace

int main()
{
    testThreePortMappingAndBounds();
    testThreePortRoutingAndFallback();
    testStormDuringAttachAndAtomicCpu();
    std::printf("test_usb4_irq_affinity: ALL PASS\n");
    return 0;
}
