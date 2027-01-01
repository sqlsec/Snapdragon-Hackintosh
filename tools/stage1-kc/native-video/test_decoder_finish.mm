// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS, no VPU or running daemon required. In this directory:
// clang++ -O1 -std=c++20 -fobjc-arc -framework Foundation -framework IOKit
//   -framework CoreMedia -framework CoreVideo -framework VideoToolbox
//   test_decoder_finish.mm -o /tmp/test-decoder && /tmp/test-decoder
#ifdef NDEBUG
#error This test requires assertions
#endif
#include <cassert>
#define main x1e_daemon_main
#include "daemon/x1e_vt_encoderd.mm"
#undef main
#include "X1EVpu33DecFixture.h"


struct FinishTest : x1e_vt_dec::IDecBridge {
    uint8_t uuid[16]{};
    x1e_vt_dec::DecoderSession session{7, 1, uuid, cc("avc1"), *this};
    std::atomic<bool> ready{false}, done{false};
    unsigned outputs = 0, drains = 0, emptyPolls = 0;
    uint64_t queued = 0;
    bool stalled = false;

    void send(WireBuilder w) {
        WireHeader h{};
        assert(parseHeader(w.buf.data(), w.buf.size(), h));
        session.handleMessage(h, w.buf.data(), w.buf.size());
    }

    bool sendToGuest(uint32_t cid, const uint8_t *data, uint32_t n) override {
        WireHeader h{};
        assert(cid == 7 && parseHeader(data, n, h));
        WireParam p{};
        if (h.type == cc("dfin")) {
            assert(findParam(data, n, cc(",err"), p) && !be32(p.value));
            done = true;
        } else if (h.type == cc("Demt")) {
            assert(findParam(data, n, cc(",err"), p) && !be32(p.value));
            ++outputs;
            WireBuilder ack(h.type, kFlagReply, uuid, h.request);
            ack.s32(cc(",err"), 0);
            ack.uuid(cc(",uui"), uuid);
            uint32_t sid = 8;
            session.onGuestReply(h, ack.buf.data(), ack.buf.size(), &sid, 1);
        }
        return true;
    }

    bool decOpen(const X1EVtVpuDecOpenReq &, uint32_t &slot) override { slot = 1; return true; }
    void decClose(uint32_t) override {}
    int decSubmit(uint32_t, const uint8_t *, uint32_t, uint64_t token) override {
        if (!ready) return 0;
        queued = token;
        return 1;
    }
    int decPoll(uint32_t, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (!queued || (stalled && !drains) || emptyPolls++ < 3) return 0;
        ev.token = queued;
        queued = 0;
        ev.raw_idx = 1;
        return 1;
    }
    bool decEmit(uint32_t, uint32_t, uint32_t, uint32_t) override { return true; }
    bool decDrain(uint32_t, bool) override { ++drains; return true; }
    void run(bool stall) {
        stalled = stall;
        // Convert the existing Annex-B fixture to a format description and sample.
        const uint8_t *au = kX1EDecAvcAu;
        // The 320x240 fixture has SPS[4..26), PPS[30..35) and IDR[38..end).
        assert(au[4] == 0x67 && au[30] == 0x68 && au[38] == 0x65);
        std::vector<uint8_t> avc{1, au[5], au[6], au[7], 255, 225, 0, 22};
        avc.insert(avc.end(), au + 4, au + 26);
        avc.insert(avc.end(), {1, 0, 5});
        avc.insert(avc.end(), au + 30, au + 35);
        AtomVec fmt;
        fmt.begin(cc("avc1"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (X1E_DEC_FIX_WIDTH << 16) | X1E_DEC_FIX_HEIGHT);
        fmt.atom(cc("avcC"), avc.data(), avc.size());
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        auto wait = [](const std::atomic<bool> &flag) {
            for (int i = 0; i < 2000 && !flag; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(flag);
        };
        std::vector<uint8_t> slice(4);
        slice.insert(slice.end(), au + 38, au + sizeof(kX1EDecAvcAu));
        put32(slice.data(), slice.size() - 4);
        AtomVec sample;
        sample.begin(cc("sbuf"));
        sample.atom(cc("sdat"), slice.data(), slice.size());
        sample.end(0);
        // Queue finish before allowing submit. DoNotOutput avoids needing a guest IOSurface.
        WireBuilder frame(cc("dfrm"), 0, uuid, 1);
        frame.s64(cc(",frm"), 1);
        frame.u32(cc(",dfl"), 3);
        frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
        send(frame);
        send(WireBuilder(cc("dfin"), 0, uuid, 11));
        ready = true;
        wait(done);
        session.stopSession();
        assert(outputs == 1);
        assert(drains == (stall ? 1u : 0u));
    }
};

int main() {
    @autoreleasepool {
        FinishTest{}.run(false);
        FinishTest{}.run(true);
    }
}
