// SPDX-License-Identifier: MIT
// X1E80100 PLD (Power-Limits Daemon) shared-memory power telemetry.
// Public protocol facts: arch/arm64/boot/dts/qcom/x1e80100.dtsi reserves
// pld-pep@81f30000 (0x6000 bytes) with no-map; ItsLucas/surface-laptop-7-ubuntu-kernel
// drivers/qcom-pld-power/PROTOCOL.md documents the two producer rings and fields.
// This is a clean-room encoder/decoder; no GPL source is copied.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace x1e_pld {

static constexpr uint64_t kPhys = 0x81F30000ULL;
static constexpr uint32_t kSize = 0x6000u;
static constexpr uint32_t kRecordSize = 40u;
static constexpr uint32_t kChannels = 7u;

// 1000 ms and 100 ms rings; each record is 40 bytes, head is a u32 producer
// counter whose latest valid slot is (head - 1) % capacity.
struct Ring {
    uint32_t headOffset;
    uint32_t recordsOffset;
    uint32_t capacity;
};
static constexpr Ring kRing1000 = {0x2938u, 0x2940u, 128u};
static constexpr Ring kRing100  = {0x130u,  0x138u,  256u};

// Channel order in the record: CPU_CLUSTER_0/1/2, GPU, USB_IN, USB_OUT, SYS.
// Raw values are u16 in 10 mW units (10000 uW); 0xffff is invalid.
enum Channel : uint32_t {
    Cpu0 = 0,
    Cpu1 = 1,
    Cpu2 = 2,
    Gpu = 3,
    UsbIn = 4,
    UsbOut = 5,
    System = 6,
};
static constexpr uint32_t kChannelOffset[kChannels] = {8u, 10u, 12u, 14u, 26u, 28u, 24u};

struct Sample {
    bool valid = false;
    uint32_t head = 0;
    uint64_t stamp = 0;
    uint32_t powerMw[kChannels] = {};
};

struct Io {
    void *ctx = nullptr;
    uint32_t (*read32)(void *, uint32_t) = nullptr;
    uint16_t (*read16)(void *, uint32_t) = nullptr;
};

// 0 = valid sample, -1 = sentinel/zero stamp/no data, -2 = torn read persisted.
static inline int readSample(const Io &io, const Ring &ring, Sample &out)
{
    out = Sample{};
    if (!io.read32 || !io.read16 || ring.capacity == 0u) return -2;
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        const uint32_t h1 = io.read32(io.ctx, ring.headOffset);
        const uint32_t slot = (h1 - 1u) % ring.capacity;
        const uint32_t offset = ring.recordsOffset + slot * kRecordSize;
        const uint64_t s1 = static_cast<uint64_t>(io.read32(io.ctx, offset)) |
                            (static_cast<uint64_t>(io.read32(io.ctx, offset + 4u)) << 32);
        uint16_t raw1[kChannels];
        for (uint32_t ch = 0; ch < kChannels; ++ch)
            raw1[ch] = io.read16(io.ctx, offset + kChannelOffset[ch]);

        const uint32_t h2 = io.read32(io.ctx, ring.headOffset);
        const uint64_t s2 = static_cast<uint64_t>(io.read32(io.ctx, offset)) |
                            (static_cast<uint64_t>(io.read32(io.ctx, offset + 4u)) << 32);
        uint16_t raw2[kChannels];
        for (uint32_t ch = 0; ch < kChannels; ++ch)
            raw2[ch] = io.read16(io.ctx, offset + kChannelOffset[ch]);
        const uint32_t h3 = io.read32(io.ctx, ring.headOffset);

        bool stable = h1 == h2 && h2 == h3 && s1 == s2;
        for (uint32_t ch = 0; ch < kChannels; ++ch)
            if (raw1[ch] != raw2[ch]) stable = false;
        if (!stable) continue;

        if (s1 == 0u) return -1;
        for (uint32_t ch = 0; ch < kChannels; ++ch)
            if (raw1[ch] == 0xffffu) return -1;

        out.valid = true;
        out.head = h1;
        out.stamp = s1;
        for (uint32_t ch = 0; ch < kChannels; ++ch)
            out.powerMw[ch] = static_cast<uint32_t>(raw1[ch]) * 10u;
        return 0;
    }
    return -2;
}

} // namespace x1e_pld
