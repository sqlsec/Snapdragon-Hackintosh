// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in (X1E_WCD9385=1): headphone jack behind a WCD9385 codec, next to the speakers and the built-in microphones.
// Community-maintained, tested on the MEDION 14 S1 Elite only. Included once by X1EAudioEngine.h, inside x1e_audio.
// The codec starts after the sound engine serves macOS and stays on; the socket is asked four times a second.
// debug.x1e_jack shows the state. debug.x1e_audio_ctrl: 70 refresh it, 71 automatic (again), 72 codec off, 73 pretend
// headset, 74 pretend headphones, 78..83 delay (X1EJackDelay.h).
#pragma once

struct JackHw {
    MmioMap map[x1e_jack::kBlocks];
    SwrMaster bus[2];
    bool quiet;
    bool ready() {
        return gEng.stage == 70 && (gEng.prmMask & 7u) == 7u && (gEng.railMask & 1u) && gEng.vaMap.va && x1eAudioGlinkIsUp();
    }
    bool vote(uint32_t id) {
        uint8_t pkt[X1E_GPR_MAX_PACKET];
        uint32_t st = 0xFFu;
        const bool ok = sendCmdWait(pkt, x1e_ar_prm_clock(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token, id, 19200000u, 1u),
                                    X1E_AR_OP_PRM_REQUEST, &st);
        IOLog("[x1e-jack] clock %#x: %s (status %#x)\n", id, ok ? "on" : "refused", st);
        return ok;
    }
    bool open(x1e_jack::Block b) {
        if (b == x1e_jack::kRxBus || b == x1e_jack::kTxBus) return bus[b - x1e_jack::kRxBus].mmio.open(x1e_jack::kPhys[b], x1e_jack::kSize[b]);
        return map[b].open(x1e_jack::kPhys[b], x1e_jack::kSize[b]);
    }
    uintptr_t va(x1e_jack::Block b) { return b >= x1e_jack::kRxBus ? bus[b - x1e_jack::kRxBus].mmio.va : map[b].va; }
    uint32_t rd(x1e_jack::Block b, uint32_t off) { return rd32(va(b), off); }
    void wr(x1e_jack::Block b, uint32_t off, uint32_t v) { wr32(va(b), off, v); }
    bool busUp(x1e_jack::Block b) { return bus[b - x1e_jack::kRxBus].bringUp(x1e_jack::kPhys[b]); }
    bool busRead(x1e_jack::Block b, uint8_t dev, uint16_t reg, uint8_t *v) { return bus[b - x1e_jack::kRxBus].readReg(dev, reg, v); }
    bool busWrite(x1e_jack::Block b, uint8_t dev, uint16_t reg, uint8_t v) { return bus[b - x1e_jack::kRxBus].writeReg(dev, reg, v); }
    bool bankSwitch(x1e_jack::Block b) { return bus[b - x1e_jack::kRxBus].bankSwitch(); }
    uint32_t codecVersion() { return ((rd32(gEng.vaMap.va, 0xC0u) & 0xFFu) << 8) | ((rd32(gEng.vaMap.va, 0xC8u) >> 4) & 0xFu); }
    void us(uint32_t n) { IODelay(n); }
    void ms(uint32_t n) { // keeps the sound processor fed while waiting
        if (!gEng.spkRunning && !gEng.micRunning && !jackBusy()) { IOSleep(n); return; }
        for (const uint64_t end = nowMs() + n + 1u; nowMs() < end;) {
            X1EArAnswer a;
            if (popAnswer(a, 5u)) handlePeriodAnswer(a);
            else fillPeriods();
        }
    }
    void say(const char *t) { if (!quiet) IOLog("[x1e-jack] %s\n", t); } // the first start is logged step by step
};

enum JackState : uint32_t { kJackOff = 0, kJackReady = 1, kJackParked = 2 };
struct JackPath { uint32_t running, sent, done, errors; uint64_t next; AudioPeriods<kSlots> periods; x1e_jack::Anchor anchor; };
struct JackCtx {
    JackHw hw;
    x1e_jack::Result res;
    x1e_jack::Amp amp;
    x1e_jack::PlugState plug;
    uint32_t state, tries, graphs, forced;     // graphs: bit0 output open, bit1 microphone open, bit2 tried
    uint64_t startMs, pollMs;
    JackPath out, in;
    uint64_t capPos;
    uint32_t logged;
    uint32_t outNonzero;
    int32_t inPeak;
    uint32_t inCount, inNonzero;               // since the last look
    uint32_t mode;                             // delay in use, see X1EJackDelay.h
    int32_t lead, age;                         // largest seen since the last look: read ahead, arrived behind (frames)
    uint32_t late, dry, slips, gapUs;          // blocks macOS had not finished; pauses of headphones and microphone; longest time without a look
    uint64_t outPos, lookAt, steadyMs;         // steadyMs: counting starts again then, the first moments are never even
    char text[1400];
};
static JackCtx *gJack = nullptr;
static IOBufferMemoryDescriptor *gJackOutDesc = nullptr, *gJackInDesc = nullptr;
static int16_t *gJackOut = nullptr, *gJackIn = nullptr;
static X1EAudioJack *gJackShared = nullptr;
static constexpr uint32_t kJackOutOffset = 32u * 1024u;              // speakers use the first 30720 bytes
static constexpr uint32_t kJackInOffset  = kCapOffset + 32u * 1024u; // built-in microphones use the first 15360 bytes there
static constexpr uint32_t kJackInBytes   = kPeriodFrames * 2u;       // one channel
static_assert(kSlots * kDspOutPeriodBytes <= kJackOutOffset && kJackOutOffset + kSlots * kOutPeriodBytes <= kCapOffset, "DMA");
static_assert(kSlots * kInPeriodBytes <= 32u * 1024u && kJackInOffset + kSlots * kJackInBytes <= kDspDmaBytes, "DMA");
static_assert(sizeof(X1EAudioControl) <= X1E_AUDIO_DIAG_OFFSET && X1E_AUDIO_DIAG_OFFSET + sizeof(X1EAudioDiag) <= X1E_AUDIO_JACK_OFFSET &&
              X1E_AUDIO_JACK_OFFSET + sizeof(X1EAudioJack) <= 4096u, "shared page");
typedef x1e_jack::Phones<JackHw> JackPhones;
typedef x1e_jack::Plug<JackHw> JackPlug;
typedef x1e_jack::Mic<JackHw> JackMic;

static void jackForget() { JackCtx &c = *gJack; c.lead = c.age = 0; c.late = c.dry = c.slips = c.gapUs = 0u; c.lookAt = 0; }
static bool jackFast(uint32_t &us)
{
    if (!gJack || !(gJack->out.running || gJack->in.running)) return false;
    us = x1e_jack::pollUs(x1e_jack::kDelay[gJack->mode]);
    return us < 3000u;
}
static void jackDelay(uint32_t mode)
{
    gJack->mode = mode;
    jackForget();
    gJackShared->out_offset = x1e_jack::kDelay[mode].out;
    gJackShared->in_offset = x1e_jack::kDelay[mode].in;
}

static void jackShare() // next to the other shared rings; without memory there simply is no jack
{
    if (gJack || !gEng.ctl) return;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gJackOutDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kRingFrames * kOutCh * 2u, 4096u);
    gJackInDesc  = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kRingFrames * 2u, 4096u);
    JackCtx *c = static_cast<JackCtx *>(IOMallocZeroData(sizeof(JackCtx)));
    if (!gJackOutDesc || !gJackInDesc || !c) { if (c) IOFreeData(c, sizeof(JackCtx)); return; }
    gJackOut = static_cast<int16_t *>(gJackOutDesc->getBytesNoCopy());
    gJackIn  = static_cast<int16_t *>(gJackInDesc->getBytesNoCopy());
    memset(gJackOut, 0, kRingFrames * kOutCh * 2u);
    memset(gJackIn, 0, kRingFrames * 2u);
    gJackShared = reinterpret_cast<X1EAudioJack *>(reinterpret_cast<uint8_t *>(gEng.ctl) + X1E_AUDIO_JACK_OFFSET);
    gJackShared->version = X1E_AUDIO_JACK_VERSION;
    gJack = c;
    jackDelay(5u);                                   // tested with ticks, tones and a low-latency call app; 78..83 selects another one
    __atomic_store_n(&gJackShared->magic, X1E_AUDIO_JACK_MAGIC, __ATOMIC_RELEASE);
}

static void jackStopAll();
static bool jackBusy() { return gJack && (gJack->out.running || gJack->in.running); }

static void jackText(const char *what)
{
    JackCtx &c = *gJack;
    static const uint16_t kReg[] = { 0x3014u, 0x3015u, 0x3017u, 0x3018u, 0x3019u, 0x3023u, 0x305Bu, 0x3120u, 0x3121u, 0x3122u, 0x3125u, 0x3126u, // socket
                                     0x346Eu, 0x346Fu, 0x3470u, 0x300Fu, 0x3408u, 0x3409u, 0x3410u, 0x3457u, 0x3008u, 0x3009u, 0x30D3u, 0x30D6u };
    static const char *const kPlug[] = { "nothing", "headphones", "headset" };
    char t[sizeof(c.text)];
    size_t n = (size_t)snprintf(t, sizeof(t), "%s plug=%s mic=%dmV raw=%u tries=%u events=%u state=%u graphs=%u bad=%u gain=%u starts=%u "
                                "out(run=%u wr=%u/%u err=%u nz=%u) in(run=%u rd=%u/%u err=%u peak=%d)", what, kPlug[c.plug.type % 3u], c.plug.mv, c.plug.raw,
                                c.plug.tries, c.plug.events, c.state, c.graphs, c.amp.bad, c.amp.gain, c.tries, c.out.running, c.out.sent, c.out.done,
                                c.out.errors, c.outNonzero, c.in.running, c.in.sent, c.in.done, c.in.errors, c.inPeak);
    if (n < sizeof(t))
        n += (size_t)snprintf(t + n, sizeof(t) - n, " delay(mode=%u out=%u in=%u lead=%d age=%d late=%u dry=%u slips=%u gap=%uus)", c.mode, gJackShared->out_offset, gJackShared->in_offset,
                              c.lead, c.age, c.late, c.dry, c.slips, c.gapUs);
    if (c.state == kJackReady) {
        for (uint32_t i = 0; i < sizeof(kReg) / sizeof(kReg[0]) && n < sizeof(t); i++) {
            uint8_t v = 0;
            const bool ok = c.hw.busRead(x1e_jack::kTxBus, c.amp.tx, kReg[i], &v);
            n += (size_t)snprintf(t + n, sizeof(t) - n, ok ? " %x=%02x" : " %x=?%02x", kReg[i], v);
        }
        if (n < sizeof(t))
            n += (size_t)snprintf(t + n, sizeof(t) - n, " rx=%x/%x tx=%x/%x/%x/%x/%x rxbus=%x/%x/%x txbus=%x/%x/%x st=%x sw=%u/%u to=%u/%u",
                c.hw.rd(x1e_jack::kRxMacro, 0x400u), c.hw.rd(x1e_jack::kRxMacro, 0x400u + c.amp.stride),
                c.hw.rd(x1e_jack::kTxMacro, 0x100u), c.hw.rd(x1e_jack::kTxMacro, 0x104u), c.hw.rd(x1e_jack::kTxMacro, 0x400u),
                c.hw.rd(x1e_jack::kTxMacro, 0x404u), c.hw.rd(x1e_jack::kTxMacro, 0x40Cu),
                c.hw.rd(x1e_jack::kRxBus, 0x104Cu), c.hw.rd(x1e_jack::kRxBus, 0x1124u), c.hw.rd(x1e_jack::kRxBus, 0x1164u),
                c.hw.rd(x1e_jack::kTxBus, 0x104Cu), c.hw.rd(x1e_jack::kTxBus, 0x1224u), c.hw.rd(x1e_jack::kTxBus, 0x1264u),
                c.hw.rd(x1e_jack::kTxBus, 0x1090u), c.hw.bus[0].bankSwitches, c.hw.bus[1].bankSwitches,
                c.hw.bus[0].rdTimeouts, c.hw.bus[1].rdTimeouts);
    }
    memcpy(c.text, t, sizeof(t));
    IOLog("[x1e-jack] %s\n", t);
}

// What macOS sees: every change gets a new number, the plug-in makes devices appear and disappear from it
static void jackPublish()
{
    uint32_t type = gJack->state == kJackReady ? gJack->plug.type : 0u;
    if (type == x1e_jack::kHeadset && !(gJack->graphs & 2u)) type = x1e_jack::kHeadphones;
    if (gJackShared->plug == type) return;
    __atomic_store_n(&gJackShared->plug, type, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gJackShared->plug_seq, 1u, __ATOMIC_ACQ_REL);
}

static bool jackGraphCmd(uint32_t op, bool mic)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const uint32_t stream = mic ? X1E_AR_SG_HSMIC_STREAM : X1E_AR_SG_PHONES_STREAM, device = mic ? X1E_AR_SG_HSMIC : X1E_AR_SG_PHONES;
    const uint32_t first = op == X1E_AR_OP_GRAPH_STOP ? stream : device, second = first == stream ? device : stream;
    return sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, first), op) &&
           sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, second), op);
}

static void jackGraphs()
{
    if (gJack->graphs) return;
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const X1EArFormat f = { kRate, 16u, 2u }, mono = { kRate, 16u, 1u };
    const bool out =
        sendCmdWait(pkt, x1e_ar_open_phones_device(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN) &&
        sendCmdWait(pkt, x1e_ar_config_phones_device(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f, 0x3u), X1E_AR_OP_SET_CFG) &&
        sendCmdWait(pkt, x1e_ar_open_phones_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN) &&
        sendCmdWait(pkt, x1e_ar_config_phones_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f), X1E_AR_OP_SET_CFG) &&
        sendCmdWait(pkt, x1e_ar_config_phones_shmem(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f), X1E_AR_OP_SET_CFG);
    IOLog("[x1e-jack] sound processor, headphones: %s (last status %#x)\n", out ? "ready" : "refused", gEng.lastGprSt);
    const bool in =
        sendCmdWait(pkt, x1e_ar_open_hsmic_device(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN) &&
        sendCmdWait(pkt, x1e_ar_config_hsmic_device(pkt, sizeof(pkt), kGprPort, ++gEng.token, &mono, 0x1u), X1E_AR_OP_SET_CFG) &&
        sendCmdWait(pkt, x1e_ar_open_hsmic_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN) &&
        sendCmdWait(pkt, x1e_ar_config_hsmic_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token, &mono), X1E_AR_OP_SET_CFG);
    IOLog("[x1e-jack] sound processor, headset microphone: %s (last status %#x)\n", in ? "ready" : "refused", gEng.lastGprSt);
    gJack->graphs = 4u | (out ? 1u : 0u) | (in ? 2u : 0u);
}

// ---- data: called from fillPeriods() and handlePeriodAnswer() ----
static void jackFill()
{
    if (!gJack || !gEng.dmaVa) return;
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    JackCtx &c = *gJack;
    const x1e_jack::Delay &d = x1e_jack::kDelay[c.mode];
    const uint32_t P = d.period;
    if (c.out.running || c.in.running) {
        const uint64_t t = mach_absolute_time();
        if (c.lookAt) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(t - c.lookAt, &ns);
            if (ns / 1000u > c.gapUs) c.gapUs = (uint32_t)(ns / 1000u);
        }
        c.lookAt = t;
    } else c.lookAt = 0;
    for (JackPath &o = c.out; o.running && o.periods.count < d.depth && o.periods.available((uint32_t)o.next); o.next++, c.outPos += P) {
        const uint32_t slot = (uint32_t)(o.next % kSlots), at = (uint32_t)(c.outPos % kRingFrames), bytes = P * kOutCh * 2u;
        int16_t *dst = reinterpret_cast<int16_t *>(gEng.dmaVa + kJackOutOffset + slot * kOutPeriodBytes);
        const uint64_t end = c.outPos + P, have = __atomic_load_n(&gJackShared->out_written, __ATOMIC_ACQUIRE), at0 = framesNow();
        if ((int64_t)(end - at0) > c.lead) c.lead = (int32_t)(end - at0);
        if (have < end && have + P > at0) c.late++; // macOS is playing but this block was not finished
        uint32_t any = 0;
        for (uint32_t i = 0; i < P; i++) {
            const int16_t *src = gJackOut + 2u * ((at + i) % kRingFrames);
            dst[2u * i] = src[0]; dst[2u * i + 1u] = src[1];
            any |= (uint32_t)(uint16_t)(src[0] | src[1]);
        }
        cacheClean(dst, bytes);
        const uint32_t len = x1e_ar_write_phones(pkt, sizeof(pkt), kGprPort, (uint32_t)o.next,
                                                 kDspDmaAddr + kJackOutOffset + slot * kOutPeriodBytes, gEng.memHandle, bytes);
        if (!len || !x1eAudioGlinkSend(pkt, len)) break;
        for (uint32_t i = 0; i < P; i++) {
            int16_t *used = gJackOut + 2u * ((at + i) % kRingFrames);
            used[0] = used[1] = 0;
        }
        if (any) c.outNonzero++;
        o.sent++;
        o.periods.submit((uint32_t)o.next);
    }
    for (JackPath &n = c.in; n.running && n.periods.count < kInFlight && n.periods.available((uint32_t)n.next); n.next++) {
        const uint32_t slot = (uint32_t)(n.next % kSlots);
        const uint32_t len = x1e_ar_read_hsmic(pkt, sizeof(pkt), kGprPort, (uint32_t)n.next,
                                               kDspDmaAddr + kJackInOffset + slot * kJackInBytes, gEng.memHandle, P * 2u);
        if (!len || !x1eAudioGlinkSend(pkt, len)) break;
        n.sent++;
        n.periods.submit((uint32_t)n.next);
    }
}

// The buffer address tells whose answer it is. False: not ours
static bool jackAnswer(const X1EArAnswer &a)
{
    if (!gJack) return false;
    const uint32_t slot = a.token % kSlots;
    const uint64_t outAt = kDspDmaAddr + kJackOutOffset, inAt = kDspDmaAddr + kJackInOffset;
    if (a.opcode == X1E_AR_OP_WRITE_DONE && a.address >= outAt && a.address < outAt + kSlots * kOutPeriodBytes) {
        JackPath &o = gJack->out;
        if (!o.running || !o.periods.finish(a.token)) return true;
        JackCtx &c = *gJack;
        const uint32_t P = x1e_jack::kDelay[c.mode].period;
        int64_t by = 0;
        // answers that stay later than before: the sound processor had nothing to play for that long. Skip it, or the delay would stay
        if (o.anchor.step((int64_t)(framesNow() - c.outPos), o.anchor.settled ? P / 4u : INT32_MAX, by)) {
            if (by > 0) c.dry++;
            for (int64_t i = 0; i < by && i < (int64_t)kRingFrames; i++) {
                int16_t *skip = gJackOut + 2u * ((c.outPos + (uint64_t)i) % kRingFrames);
                skip[0] = skip[1] = 0;
            }
            c.outPos += (uint64_t)by;
        } else if (!o.anchor.n && !o.anchor.settled) { o.anchor.ref = o.anchor.low; o.anchor.settled = true; }
        if (a.status || a.address != outAt + slot * kOutPeriodBytes) o.errors++;
        else o.done++;
        return true;
    }
    if (a.opcode == X1E_AR_OP_READ_DONE && a.address >= inAt && a.address < inAt + kSlots * kJackInBytes) {
        JackPath &n = gJack->in;
        if (!n.running || !n.periods.finish(a.token)) return true;
        if (a.status || a.address != inAt + slot * kJackInBytes || !a.data_bytes || a.data_bytes > kJackInBytes || (a.data_bytes & 1u)) {
            n.errors++;
            return true;
        }
        n.done++;
        const int16_t *src = reinterpret_cast<const int16_t *>(gEng.dmaVa + kJackInOffset + slot * kJackInBytes);
        const int64_t age = (int64_t)(framesNow() - gJack->capPos);
        if (n.anchor.settled && age > gJack->age) gJack->age = (int32_t)age;
        cacheInvalidate(src, kJackInBytes);
        for (uint32_t i = 0; i < a.data_bytes / 2u; i++) {
            const int32_t v = src[i] < 0 ? -src[i] : src[i];
            if (v > gJack->inPeak) gJack->inPeak = v;
            gJack->inCount++;
            if (v) gJack->inNonzero++;
            gJackIn[gJack->capPos++ % kRingFrames] = src[i];
        }
        // the newest sample is "now" at the quickest of 64 deliveries; later again: recordings were lost
        int64_t by = 0;
        const bool was = n.anchor.settled;
        if (n.anchor.step((int64_t)(framesNow() - gJack->capPos), was ? x1e_jack::kDelay[gJack->mode].period / 2u : 6, by)) {
            if (was) gJack->slips++;
            for (int64_t i = 0; i < by && i < (int64_t)kRingFrames; i++) gJackIn[(gJack->capPos + (uint64_t)i) % kRingFrames] = 0;
            gJack->capPos += (uint64_t)by;
        }
        if (!n.anchor.n) n.anchor.settled = true;
        __atomic_store_n(&gJackShared->in_written, gJack->capPos, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

// ---- start, stop, trouble ----
static void jackDown(const char *why, uint32_t next) // chip into reset, speakers and built-in microphones carry on
{
    JackCtx &c = *gJack;
    JackPhones p{ c.hw, c.amp };
    if (next == kJackOff) c.hw.quiet = false;
    if (c.state == kJackReady) jackText(why);
    else IOLog("[x1e-jack] %s (step %d, bad %u)\n", why, c.res.step, c.amp.bad);
    if (c.res.step > 1) p.kill();
    c.amp.ready = false;
    c.state = next;
    c.plug.type = 0u;
    jackPublish();
    const bool out = c.out.running, in = c.in.running;
    c.out.running = c.in.running = 0u;
    if (out) (void)jackGraphCmd(X1E_AR_OP_GRAPH_STOP, false);
    if (in) (void)jackGraphCmd(X1E_AR_OP_GRAPH_STOP, true);
    memset(gJackOut, 0, kRingFrames * kOutCh * 2u);
    c.startMs = nowMs() + 10000u;
    jackText(why);
}

static void jackUp()
{
    JackCtx &c = *gJack;
    c.tries++;
    c.amp = {};
    c.amp.gain = x1e_jack::kGainQuietest;
    JackPhones p{ c.hw, c.amp };
    JackPlug d{ p, c.plug };
    JackMic m{ p, d };
    if (!x1e_jack::powerUp(c.hw, c.res)) { jackDown("FAILED chip did not answer", kJackOff); return; }
    if (!p.init(c.res) || !m.init()) { jackDown("FAILED chip setup", kJackOff); return; }
    p.louder(100);                                   // fixed at the limit, the volume control of macOS works below it
    if (!p.gainIsSafe() || c.amp.gain != x1e_jack::kGainLoudest) { jackDown("FAILED volume not confirmed", kJackOff); return; }
    jackGraphs();
    if (!(c.graphs & 1u)) { jackDown("FAILED sound processor path", kJackParked); return; }
    if (!d.init()) { jackDown("FAILED plug detection setup", kJackOff); return; }
    c.state = kJackReady;
    c.hw.quiet = true;
    c.pollMs = 0;
    jackText("READY");
}

static void jackStart(bool mic)
{
    JackCtx &c = *gJack;
    JackPath &w = mic ? c.in : c.out;
    JackPhones p{ c.hw, c.amp };
    JackPlug d{ p, c.plug };
    JackMic m{ p, d };
    if (!jackGraphCmd(X1E_AR_OP_GRAPH_PREPARE, mic) || !jackGraphCmd(X1E_AR_OP_GRAPH_START, mic)) {
        (void)jackGraphCmd(X1E_AR_OP_GRAPH_STOP, mic);
        jackDown(mic ? "FAILED microphone, sound processor start" : "FAILED headphones, sound processor start", kJackOff);
        return;
    }
    w.periods = {};
    w.anchor = {};
    if (mic) c.capPos = framesNow();
    else c.outPos = framesNow();                     // w.next only numbers the blocks and never goes back
    w.running = 1u;
    c.steadyMs = nowMs() + 1500u;
    fillPeriods();
    if (mic ? !m.start() : !p.start()) { jackDown(mic ? "FAILED microphone start" : "FAILED headphone start", kJackOff); return; }
    __atomic_or_fetch(&gJackShared->state, mic ? 2u : 1u, __ATOMIC_ACQ_REL);
    if (mic) { c.inPeak = 0; c.inCount = c.inNonzero = 0u; }
    if (c.logged++ < 12u) jackText(mic ? "MIC-ON" : "SOUND-ON"); // later ones would only push the interesting lines out of the log
}

static void jackStop(bool mic)
{
    JackCtx &c = *gJack;
    JackPath &w = mic ? c.in : c.out;
    JackPhones p{ c.hw, c.amp };
    JackPlug d{ p, c.plug };
    JackMic m{ p, d };
    if (c.logged++ < 12u) jackText(mic ? "MIC-OFF" : "SOUND-OFF"); // numbers of the time that ends here
    __atomic_and_fetch(&gJackShared->state, mic ? ~2u : ~1u, __ATOMIC_ACQ_REL);
    if (mic ? !m.stop() : !p.stop()) { jackDown(mic ? "FAILED microphone stop" : "FAILED headphone stop", kJackOff); return; }
    w.running = 0u;
    w.periods = {};
    if (!mic) memset(gJackOut, 0, kRingFrames * kOutCh * 2u);
    (void)jackGraphCmd(X1E_AR_OP_GRAPH_STOP, mic);
}

static void jackStopAll()
{
    if (!gJack || gJack->state != kJackReady) return;
    if (gJack->out.running) jackStop(false);
    if (gJack->in.running) jackStop(true);
}

static void jackRequest(uint32_t req) // debug.x1e_audio_ctrl
{
    if (!gJack) return;
    JackCtx &c = *gJack;
    if (req == 70u) {
        jackText("STATUS");
    } else if (req == 71u) { // automatic (again)
        if (c.forced && c.state == kJackReady) jackDown("RESTART", kJackOff);
        c.forced = 0u;
        c.tries = 0u;
        if (c.state != kJackReady) { c.state = kJackOff; c.startMs = 1u; }
    } else if (req == 72u) {
        jackDown("OFF", kJackParked);
    } else if (req == 73u || req == 74u) { // pretend that something is plugged in
        if (c.state != kJackReady) return;
        c.forced = 1u;
        c.plug.type = req == 73u ? x1e_jack::kHeadset : x1e_jack::kHeadphones;
        jackPublish();
        jackText("PRETEND");
    } else if (req >= 78u && req < 78u + x1e_jack::kDelays) { // other delay: macOS has to see the devices as new ones
        jackStopAll();
        jackDelay(req - 78u);
        if (gJackShared->plug) __atomic_add_fetch(&gJackShared->plug_seq, 1u, __ATOMIC_ACQ_REL);
        jackText("DELAY");
    }
}

static void jackService() // from the worker loop
{
    if (!gJack || gEng.stage != 70) return;
    JackCtx &c = *gJack;
    const uint64_t now = nowMs();
    if (c.state == kJackOff && c.tries < 4u) {
        if (!c.startMs) c.startMs = now + 2000u;
        // starting takes a moment, so prefer silence, but do not wait for ever
        if (now >= c.startMs && ((!gEng.spkRunning && !gEng.micRunning) || now >= c.startMs + 20000u)) jackUp();
    }
    if (c.state == kJackReady && !c.forced && now >= c.pollMs) {
        c.pollMs = now + 250u;
        JackPhones p{ c.hw, c.amp };
        JackPlug d{ p, c.plug };
        if (d.poll()) {
            jackPublish();
            jackText(c.plug.type ? "PLUGGED" : "UNPLUGGED");
        } else if (c.plug.failed >= 8u) {
            jackDown("FAILED chip stopped answering", kJackOff);
        }
    }
    if (c.steadyMs && now >= c.steadyMs) { c.steadyMs = 0; jackForget(); }
    if (c.state != kJackReady) return;
    const uint32_t hal = __atomic_load_n(&gEng.halWant, __ATOMIC_ACQUIRE);
    const bool out = (hal & 4u) && gJackShared->plug, in = (hal & 8u) && gJackShared->plug == x1e_jack::kHeadset;
    if (out != (c.out.running != 0u)) { if (out) jackStart(false); else jackStop(false); }
    if (c.state == kJackReady && in != (c.in.running != 0u)) { if (in) jackStart(true); else jackStop(true); }
}
