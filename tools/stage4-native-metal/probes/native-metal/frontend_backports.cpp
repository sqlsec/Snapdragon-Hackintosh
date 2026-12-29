// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fixtures for test_frontend_backports.py. Includes are generated in a temporary directory.
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

using namespace std::chrono_literals;
using BOOL = bool;
using NSUInteger = size_t;
constexpr bool YES = true, NO = false;

struct Condition {
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> entered{false};
    void lock() { m.lock(); }
    void unlock() { m.unlock(); }
    void broadcast() { cv.notify_all(); }
    bool wait(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock<std::mutex> l(m, std::adopt_lock);
        entered = true;
        bool woke = cv.wait_until(l, deadline) == std::cv_status::no_timeout;
        l.release();
        return woke;
    }
};

struct Encoder {
    Condition *_waitCond;
    std::atomic<uint32_t> _activeEncoderTotalAtomic{0};
    uint32_t _activeRenderEncCount = 0, _activeParallelEncCount = 0;
    bool _activeEncoderOwnerValid = false;
    std::thread::id _activeEncoderOwnerThread{};
#include "encoder.inc"
};

template <class Predicate> void until(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
}

static void endRender(Encoder *_cmdBuf) {
#include "RenderTail.inc"
    assert(_cmdBuf->_activeRenderEncCount == 1);
    return;
}
static void endParallel(Encoder *cb) {
#include "ParallelEnc.inc"
    assert(cb->_activeParallelEncCount == 1);
    return;
}
static void checkEncoders() {
    Condition cond;
    Encoder e{&cond};
    e._beginActiveRenderEncoder();
    e._waitForActiveEncodersBeforeCommit(); // Owner must not wait on its own render pass.
    assert(!cond.entered && e._activeRenderEncCount == 1);
    e._beginActiveParallelEncoder();
    std::atomic<bool> finished{false};
    std::thread commit([&] {
        e._waitForActiveEncodersBeforeCommit();
        finished = true;
    });
    until([&] { return cond.entered.load(); });
    endRender(&e);
    assert(!finished && e._activeEncoderTotalAtomic == 1);
    endParallel(&e);
    until([&] { return finished.load(); });
    commit.join();
    assert(e._activeEncoderTotalAtomic == 0);
    e._waitCond = nullptr;
    e._beginActiveParallelEncoder();
    e._endActiveParallelEncoder();
    assert(e._activeEncoderTotalAtomic == 0);
}

enum NmAirStatus { NM_AIR_OK, NM_AIR_ERR_IR3_COMPILE_FAILED, NM_AIR_ERR_BACKEND_UNAVAILABLE };
static std::atomic<unsigned> created{0}, destroyed{0};
struct NmAirCompiler {};
constexpr uint32_t NM_AIR_CHIP_ADRENO_740 = 0x43050c01;
static NmAirStatus nm_air_compiler_create(uint32_t, NmAirCompiler **out) {
    ++created;
    *out = new NmAirCompiler;
    return NM_AIR_OK;
}
static void nm_air_compiler_destroy(NmAirCompiler *c) {
    ++destroyed;
    delete c;
}
static uint64_t now = 1;
static uint64_t nm_v2_uptime_ns() { return now; }
static uint64_t nm_v2_air_compiler_idle_teardown_ns() { return 10; }
struct NmAirCompiledShader {
    std::unique_ptr<int> value;
    char *error_detail_utf8 = nullptr;
};
static void nm_air_shader_free(NmAirCompiledShader *s) { free(s->error_detail_utf8); }
static NmAirStatus nm_air_shader_clone(const NmAirCompiledShader *a, NmAirCompiledShader *b) {
    b->value = std::make_unique<int>(*a->value);
    return NM_AIR_OK;
}
static std::atomic<unsigned> calls{0}, stores{0}, failureNotes{0};
template <typename Key>
static void nm_v2_air_note_failure(const Key &) { ++failureNotes; }
static std::atomic<bool> proceed{false};
static NmAirStatus nm_air_compile(NmAirCompiler *comp, bool *fail, NmAirCompiledShader *out) {
    assert(comp);
    ++calls;
    until([] { return proceed.load(); });
    if (*fail) {
        out->error_detail_utf8 = strdup("expected");
        return NM_AIR_ERR_IR3_COMPILE_FAILED;
    }
    out->value = std::make_unique<int>(123);
    return NM_AIR_OK;
}
#include "state.inc"
struct State {
    std::mutex mu;
    unsigned timers = 0;
    struct {
        uint32_t chip_id;
    } _devInfo{};
#define NMV2_AIR_COMPILER_LOCK(obj) if (std::lock_guard<std::mutex> lock(mu); true)
#include "lifetime.inc"
#include "map.inc"
    uint64_t retire() {
        auto strongSelf = this;
#include "retire.inc"
        return rearmDelayNs;
    }
#undef NMV2_AIR_COMPILER_LOCK
};
static NmAirStatus one(State *st, bool haveKey, uint8_t key, bool req, NmAirCompiledShader &compiled) {
    NmAirStatus ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
    struct {
        uint8_t bytes[32];
    } cacheKey{{key}};
#include "compile.inc"
    return ast;
}
static void checkFlights(unsigned keys, bool fail) {
    State st{};
    created = destroyed = 0;
    now = 1;
    NmAirCompiledShader results[8]{};
    std::thread jobs[8];
    proceed = false;
    calls = stores = failureNotes = 0;
    unsigned expected = keys ? keys : 8;
    for (unsigned i = 0; i < 8; ++i)
        jobs[i] = std::thread([&, i] {
            auto s = one(&st, keys != 0, keys ? i % keys : 0, fail, results[i]);
            assert(s == (fail ? NM_AIR_ERR_IR3_COMPILE_FAILED : NM_AIR_OK));
        });
    until([&] {
        std::lock_guard<std::mutex> l(st._airInFlightMu);
        unsigned joined = 0;
        for (auto &f : st._airInFlight)
            joined += 1 + f.second->waiters;
        return joined == (keys ? 8u : 0u) && calls == expected;
    });
    assert(created == 1 && st.retire() == 10 && !destroyed);
    proceed = true;
    for (auto &t : jobs)
        t.join();
    assert(st.timers == 1 && st._airCompilerActiveCompiles == 0);
    now = 4;
    assert(st.retire() == 7 && !destroyed);
    now = 11;
    assert(st.retire() == 0 && destroyed == 1);
    assert(failureNotes == (fail ? keys : 0u));
    assert(st._airInFlight.empty() && calls == expected && stores == (fail ? 0 : keys));
    for (auto &out : results) {
        if (fail) {
            assert(out.error_detail_utf8 && !strcmp(out.error_detail_utf8, "expected"));
            *out.error_detail_utf8 = 'x';
        } else {
            assert(out.value && *out.value == 123);
            *out.value = 0;
        }
        nm_air_shader_free(&out);
    }
}

static bool ws = false;
static bool nm_v2_is_window_server_proc() { return ws; }
#include "bytes.inc"
#include "entries.inc"
static unsigned nm_v2_device_status_flags(unsigned f) { return f; }
static bool early(unsigned flags) {
    struct Device {
        unsigned _dev;
    } state{flags};
    Device *st = &state;
    return
#include "allow_early.inc"
        ;
}
#include "rotation.inc"

static void checkRotation() {
    unsigned count = 0;
    for (unsigned w : {1, 2, 3, 4, 5, 7, 19, 31, 32, 33, 65})
        for (unsigned h : {1, 2, 3, 4, 5, 8, 16, 31, 32, 33, 68})
            for (unsigned r : {1, 2, 3})
                for (unsigned bpp : {1, 2, 4, 8, 16})
                    for (unsigned offset : {0, 1}) {
                        const size_t pw = r == 2 ? w : h, ph = r == 2 ? h : w;
                        assert(nm_v2_resolve_iosurface_rot_mode(r, w, h, pw, ph) == r);
                        assert(nm_v2_resolve_iosurface_rot_mode(r * 90, w, h, pw, ph) == r);
                        const size_t stride = pw * bpp + 4 + offset, pitch = (w * bpp + 63u) & ~63u;
                        std::vector<uint8_t> input((ph - 1) * stride + pw * bpp + offset, 0x55);
                        std::vector<uint8_t> output(input.size(), 0x55), logical(pitch * h, 0x77);
                        for (size_t i = 0; i < input.size(); ++i)
                            input[i] = uint8_t(7 * i + 13);
                        output = input;
                        for (unsigned y = 0; y < ph; ++y)
                            memset(output.data() + offset + y * stride, 0, pw * bpp);
                        nm_v2_rotate_upload_plane(logical.data(), pitch, w, h, input.data() + offset,
                                                  stride, pw, ph, bpp, r);
                        for (unsigned y = 0; y < h; ++y) {
                            for (unsigned x = 0; x < w; ++x) {
                                size_t px = (r == 1) ? pw - 1 - y : (r == 3) ? y : pw - 1 - x;
                                size_t py = (r == 1) ? x : (r == 3) ? ph - 1 - x : ph - 1 - y;
                                assert(!memcmp(logical.data() + pitch * y + bpp * x,
                                               input.data() + offset + stride * py + bpp * px, bpp));
                            }
                            for (size_t i = w * bpp; i < pitch; ++i)
                                assert(!logical[y * pitch + i]);
                        }
                        nm_v2_rotate_writeback_plane(output.data() + offset, stride, pw, ph,
                                                     logical.data(), pitch, w, h, bpp, r);
                        assert(input == output);
                        ++count;
                    }
    printf("PASS %u rotation fixtures including unaligned and short tails\n", count);
}

int main() {
    for (bool app : {false, true}) {
        ws = app;
        assert(nm_v2_owned_tex_pool_max_bytes() == (ws ? 192 : 64) * 1024u * 1024u);
        assert(nm_v2_owned_tex_pool_max_count() == (ws ? 128 : 64));
    }
    for (unsigned i = 0; i < 32; ++i)
        assert(early(i) == ((i & 4u) == 0));
    checkEncoders();
    for (bool error : {false, true})
        for (unsigned n : {0, 1, 2, 8})
            checkFlights(n, error);
    puts("PASS pool, status flag, owner and cross-thread commits, render/parallel cleanup, compiler "
         "lifetime and shared/error/no-key flights");
    checkRotation();
}
