// SPDX-License-Identifier: MIT
// Host regression test for issue #21: SnapI2CHIDBus::flushPendingReports() can be
// entered concurrently by the work loop (step) and the power thread (gatedPostWake).
// The fixed model below matches the kernel implementation: one atomic deliverer,
// reports detached under the leaf bus lock and delivered outside it.
//
// Build: c++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=thread -pthread \
//        test_hid_flush_race.cpp -o test_hid_flush_race
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

constexpr uint32_t kPendingReportCap = 32;
constexpr uint32_t kMaxInput = 64;
constexpr uint64_t kWakes = 200000;
constexpr uint32_t kAwakeSteps = 20;

struct PendingReport {
    uint16_t len;
    uint8_t data[kMaxInput];
};

struct Bus {
    std::recursive_mutex geni; // gGeniBusLock (leaf)
    std::mutex gate;           // command gate for power actions
    PendingReport pending[kPendingReportCap] = {};
    uint32_t pendingCount = 0;
    uint32_t pendingDrops = 0;
    uint32_t flushing = 0;
    std::atomic<bool> stopping{false};
    std::atomic<bool> suspended{false};

    std::mutex check;
    uint64_t seen[2] = {0, 0};
    uint64_t delivered = 0;
    uint64_t replayed = 0;
    uint64_t torn = 0;
    uint64_t lost = 0;

    static void encode(uint8_t *report, uint64_t who, uint64_t seq)
    {
        std::memcpy(report, &who, 8);
        std::memcpy(report + 8, &seq, 8);
    }

    // i2c_hid_step() callback, called with gGeniBusLock held.
    void deliver(const uint8_t *report, uint32_t len)
    {
        if (!report || !len || len > kMaxInput)
            return;
        if (pendingCount < kPendingReportCap) {
            PendingReport &slot = pending[pendingCount++];
            slot.len = static_cast<uint16_t>(len);
            std::memcpy(slot.data, report, len);
        } else {
            pendingDrops++;
        }
    }

    void handle(const uint8_t *report, uint32_t len)
    {
        std::lock_guard<std::mutex> g(check);
        delivered++;
        uint64_t who = 0;
        uint64_t seq = 0;
        std::memcpy(&who, report, 8);
        std::memcpy(&seq, report + 8, 8);
        if (len != 16 || who > 1) {
            torn++;
        } else if (seq <= seen[who]) {
            replayed++;
        } else {
            if (seq != seen[who] + 1)
                lost++;
            seen[who] = seq;
        }
    }

    void flushPendingReports()
    {
        if (__atomic_exchange_n(&flushing, 1u, __ATOMIC_ACQ_REL))
            return;
        uint8_t report[kMaxInput];
        for (;;) {
            uint32_t len;
            {
                std::lock_guard<std::recursive_mutex> busGuard(geni);
                if (stopping.load(std::memory_order_acquire) || !pendingCount)
                    break;
                len = pending[0].len;
                if (len > kMaxInput)
                    len = kMaxInput;
                std::memcpy(report, pending[0].data, len);
                pendingCount--;
                if (pendingCount)
                    std::memmove(&pending[0], &pending[1], pendingCount * sizeof(pending[0]));
            }
            handle(report, len);
        }
        __atomic_store_n(&flushing, 0u, __ATOMIC_RELEASE);
    }

    void step(uint64_t seq)
    {
        if (stopping.load(std::memory_order_acquire) ||
            suspended.load(std::memory_order_acquire))
            return;
        {
            std::lock_guard<std::recursive_mutex> busGuard(geni);
            uint8_t report[16];
            encode(report, 0, seq);
            deliver(report, sizeof(report));
        }
        flushPendingReports();
    }

    void gatedPreSleep()
    {
        std::lock_guard<std::mutex> gateGuard(gate);
        suspended.store(true, std::memory_order_release);
        std::lock_guard<std::recursive_mutex> busGuard(geni);
        pendingCount = 0;
    }

    void gatedPostWake(uint64_t seq)
    {
        std::lock_guard<std::mutex> gateGuard(gate);
        suspended.store(false, std::memory_order_release);
        {
            std::lock_guard<std::recursive_mutex> busGuard(geni);
            uint8_t report[16];
            encode(report, 1, seq);
            deliver(report, sizeof(report));
        }
        flushPendingReports();
    }
};

} // namespace

int main()
{
    Bus bus;
    std::thread power([&] {
        for (uint64_t i = 1; i <= kWakes; i++) {
            bus.gatedPreSleep();
            bus.gatedPostWake(i);
            for (uint32_t n = 0; n < kAwakeSteps; n++)
                std::this_thread::yield();
        }
        bus.stopping.store(true, std::memory_order_release);
    });
    std::thread workLoop([&] {
        uint64_t seq = 0;
        while (!bus.stopping.load(std::memory_order_acquire)) {
            bus.step(++seq);
            std::this_thread::yield();
        }
    });
    power.join();
    workLoop.join();
    std::lock_guard<std::mutex> g(bus.check);
    std::printf("test_hid_flush_race: %llu wakes, %llu delivered, %llu replayed, %llu torn, %llu lost\n",
                (unsigned long long)kWakes, (unsigned long long)bus.delivered,
                (unsigned long long)bus.replayed, (unsigned long long)bus.torn,
                (unsigned long long)bus.lost);
    return bus.replayed || bus.torn ? 1 : 0;
}
