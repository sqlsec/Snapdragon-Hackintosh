// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sound of an external screen (HDMI or USB-C) as an output of its own. Included by X1EAudioEngine.h inside namespace x1e_audio.
// The display driver says which connector carries a screen with loudspeakers (screenLink), the plug-in in macOS shows a device for it,
// and the worker thread sends blocks of 10 ms to the sound processor, which hands them to the DisplayPort controller.

// Follows the smallest delay seen in 64 blocks: answers may be late, never early. A step in it means that the other side paused.
struct ScreenClock {
    int64_t low = 0, ref = 0;
    uint32_t n = 0;
    bool settled = false;
    bool step(int64_t delay, int64_t limit, int64_t &by)
    {
        if (!n || delay < low) low = delay;
        if (++n < 64u) return false;
        n = 0;
        by = low - ref;
        return by > limit || by < -limit;
    }
};
struct ScreenPath { uint32_t running, sent, done, errors; uint64_t next; AudioPeriods<kSlots> periods; ScreenClock anchor; };
struct ScreenCtx {
    volatile uint32_t link, linkSeq, active;         // link: 0 nothing, else connector + 1; active: the sound processor uses it
    char name[20];
    uint32_t seen, open, fails, dry, stalls, late, status;
    uint64_t retryMs, doneMs, outPos;
    ScreenPath out;
};
static ScreenCtx gScreen;
static uint32_t gScreenEvent = 0u;                // the plug-in waits here
static IOBufferMemoryDescriptor *gScreenDesc = nullptr;
static int16_t *gScreenOut = nullptr;
static X1EAudioScreen *gScreenShared = nullptr;
static constexpr uint32_t kScreenOffset = 48u * 1024u, kScreenDepth = 3u, kScreenDistance = 2400u;   // 50 ms, macOS moves pictures to match
static_assert(kSlots * kDspOutPeriodBytes <= kScreenOffset && kScreenOffset + kSlots * kOutPeriodBytes <= kCapOffset, "DMA");
static_assert(X1E_AUDIO_DIAG_OFFSET + sizeof(X1EAudioDiag) <= X1E_AUDIO_SCREEN_OFFSET && X1E_AUDIO_SCREEN_OFFSET + sizeof(X1EAudioScreen) <= 4096u, "shared page");

static bool screenBusy() { return gScreen.out.running != 0u; }

static void screenShare()
{
    if (gScreenShared || !gEng.ctl) return;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gScreenDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kRingFrames * kOutCh * 2u, 4096u);
    if (!gScreenDesc) return;
    gScreenOut = static_cast<int16_t *>(gScreenDesc->getBytesNoCopy());
    memset(gScreenOut, 0, kRingFrames * kOutCh * 2u);
    gScreenShared = reinterpret_cast<X1EAudioScreen *>(reinterpret_cast<uint8_t *>(gEng.ctl) + X1E_AUDIO_SCREEN_OFFSET);
    gScreenShared->version = X1E_AUDIO_SCREEN_VERSION;
    gScreenShared->out_offset = kScreenDistance;
    __atomic_store_n(&gScreenShared->magic, X1E_AUDIO_SCREEN_MAGIC, __ATOMIC_RELEASE);
}

static void screenWake()
{
    if (!gEng.lock) return;
    IOLockLock(gEng.lock);
    IOLockWakeup(gEng.lock, &gEng.rxHead, false);
    IOLockUnlock(gEng.lock);
}

// From the display driver. Before a link goes away its sound has to stop; that takes some milliseconds, at most a second.
static void screenLink(uint32_t link, const char *name)
{
    if (link) strlcpy(gScreen.name, name, sizeof(gScreen.name));
    __atomic_store_n(&gScreen.link, link, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gScreen.linkSeq, 1u, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&gScreen.active, __ATOMIC_ACQUIRE)) return;
    screenWake();
    uint32_t ms = 0u;
    for (; ms < 1000u && __atomic_load_n(&gScreen.active, __ATOMIC_ACQUIRE); ms += 5u) IOSleep(5);
    if (ms >= 1000u) IOLog("[x1e-screen] the sound did not stop in time\n");
}

// 1 done, 0 refused, -1 no answer at all: then the sound processor is busy or gone, and nobody should wait for it again
static int screenCmd(uint32_t op, uint32_t graph)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    uint32_t status = 0xFFFFFFFFu;
    if (sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, graph), op, &status)) return 1;
    return status == 0xFFFFFFFFu ? -1 : 0;
}
static bool screenBoth(uint32_t op) { return screenCmd(op, X1E_AR_SG_SCREEN) == 1 && screenCmd(op, X1E_AR_SG_SCREEN_STREAM) == 1; }

static void screenStop()
{
    if (!gScreen.active) return;
    gScreen.out.running = 0u;
    gScreen.out.periods = {};
    int answer = 1;
    if (gScreen.open & 4u) {
        answer = screenCmd(X1E_AR_OP_GRAPH_STOP, X1E_AR_SG_SCREEN_STREAM);
        if (answer >= 0) answer = screenCmd(X1E_AR_OP_GRAPH_STOP, X1E_AR_SG_SCREEN);
    }
    if (answer >= 0 && (gScreen.open & 2u)) answer = screenCmd(X1E_AR_OP_GRAPH_CLOSE, X1E_AR_SG_SCREEN_STREAM);
    if (answer >= 0 && (gScreen.open & 1u)) answer = screenCmd(X1E_AR_OP_GRAPH_CLOSE, X1E_AR_SG_SCREEN);
    if (answer < 0) IOLog("[x1e-screen] the sound processor did not answer\n");
    gScreen.open = 0u;
    if (gScreenOut) memset(gScreenOut, 0, kRingFrames * kOutCh * 2u);
    (void)dpSoundSwitch(gScreen.seen, false);           // refused while the display takes the link down, which does it itself
    __atomic_store_n(&gScreen.active, 0u, __ATOMIC_RELEASE);
    if (gScreen.out.errors) IOLog("[x1e-screen] sound off: blocks %u/%u, errors %u, pauses %u, late %u\n", gScreen.out.done, gScreen.out.sent, gScreen.out.errors, gScreen.dry, gScreen.late);
}

static bool screenStart(uint32_t link)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const X1EArFormat f = { kRate, 16u, (uint16_t)kOutCh };
    gScreen.seen = link;
    __atomic_store_n(&gScreen.active, 1u, __ATOMIC_RELEASE);      // from here on the display waits for screenStop()
    uint32_t step = 0u;
    bool ok = __atomic_load_n(&gScreen.link, __ATOMIC_ACQUIRE) == link && dpSoundSwitch(link, true);
    auto run = [&](uint32_t len, uint32_t op) { if (ok) { ++step; ok = sendCmdWait(pkt, len, op, &gScreen.status); } };
    if (ok) gScreen.open |= 1u;                                   // before sending: a late answer must not leave it open
    run(ok ? x1e_ar_open_screen_device(pkt, sizeof(pkt), kGprPort, ++gEng.token) : 0u, X1E_AR_OP_GRAPH_OPEN);
    run(ok ? x1e_ar_config_screen_device(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f, link - 1u) : 0u, X1E_AR_OP_SET_CFG);
    if (ok) gScreen.open |= 2u;
    run(ok ? x1e_ar_open_screen_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token) : 0u, X1E_AR_OP_GRAPH_OPEN);
    run(ok ? x1e_ar_config_screen_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f) : 0u, X1E_AR_OP_SET_CFG);
    run(ok ? x1e_ar_config_screen_shmem(pkt, sizeof(pkt), kGprPort, ++gEng.token, &f) : 0u, X1E_AR_OP_SET_CFG);
    if (ok) { ++step; ok = screenBoth(X1E_AR_OP_GRAPH_PREPARE); }
    if (ok) { ++step; gScreen.open |= 4u; ok = screenBoth(X1E_AR_OP_GRAPH_START); }
    if (!ok) {
        IOLog("[x1e-screen] sound refused at step %u of 7, status %#x\n", step, gEng.lastGprSt);
        screenStop();
        return false;
    }
    gScreen.out.sent = gScreen.out.done = gScreen.out.errors = gScreen.dry = gScreen.late = 0u;
    gScreen.out.periods = {};
    gScreen.out.anchor = {};
    gScreen.outPos = framesNow();
    gScreen.doneMs = nowMs();
    gScreen.out.running = 1u;
    fillPeriods();
    IOLog("[x1e-screen] sound on: %s, connector %u\n", gScreen.name, link - 1u);
    return true;
}

static void screenFill()
{
    if (!gScreen.out.running || !gScreenOut || !gEng.dmaVa) return;
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    for (ScreenPath &o = gScreen.out; o.periods.count < kScreenDepth && o.periods.available((uint32_t)o.next); o.next++, gScreen.outPos += kPeriodFrames) {
        const uint32_t slot = (uint32_t)(o.next % kSlots), at = (uint32_t)(gScreen.outPos % kRingFrames);
        int16_t *dst = reinterpret_cast<int16_t *>(gEng.dmaVa + kScreenOffset + slot * kOutPeriodBytes);
        const uint64_t have = __atomic_load_n(&gScreenShared->out_written, __ATOMIC_ACQUIRE), end = gScreen.outPos + kPeriodFrames;
        if (have < end && have + kPeriodFrames > framesNow()) gScreen.late++;
        for (uint32_t i = 0; i < kPeriodFrames; i++) {
            const int16_t *src = gScreenOut + 2u * ((at + i) % kRingFrames);
            dst[2u * i] = src[0];
            dst[2u * i + 1u] = src[1];
        }
        cacheClean(dst, kOutPeriodBytes);
        const uint32_t len = x1e_ar_write_screen(pkt, sizeof(pkt), kGprPort, (uint32_t)o.next, kDspDmaAddr + kScreenOffset + slot * kOutPeriodBytes, gEng.memHandle, kOutPeriodBytes);
        if (!len || !x1eAudioGlinkSend(pkt, len)) return;
        for (uint32_t i = 0; i < kPeriodFrames; i++) {
            int16_t *used = gScreenOut + 2u * ((at + i) % kRingFrames);
            used[0] = used[1] = 0;
        }
        o.sent++;
        o.periods.submit((uint32_t)o.next);
    }
}

// The buffer address tells whose answer it is. False: not ours
static bool screenAnswer(const X1EArAnswer &a)
{
    const uint64_t base = kDspDmaAddr + kScreenOffset;
    if (a.opcode != X1E_AR_OP_WRITE_DONE || a.address < base || a.address >= base + kSlots * kOutPeriodBytes) return false;
    ScreenPath &o = gScreen.out;
    if (!o.running || !o.periods.finish(a.token)) return true;
    gScreen.doneMs = nowMs();
    int64_t by = 0;
    // if the answers stay later than before, the sound processor paused. Skip that much, or the delay would stay
    if (o.anchor.step((int64_t)(framesNow() - gScreen.outPos), o.anchor.settled ? kPeriodFrames / 4u : INT32_MAX, by)) {
        if (by > 0) gScreen.dry++;
        for (int64_t i = 0; i < by && i < (int64_t)kRingFrames; i++) {
            int16_t *skip = gScreenOut + 2u * ((gScreen.outPos + (uint64_t)i) % kRingFrames);
            skip[0] = skip[1] = 0;
        }
        gScreen.outPos += (uint64_t)by;
    } else if (!o.anchor.n && !o.anchor.settled) { o.anchor.ref = o.anchor.low; o.anchor.settled = true; }
    if (a.status || a.address != base + (a.token % kSlots) * kOutPeriodBytes) o.errors++;
    else if (++o.done >= 1000u) gScreen.stalls = 0u;            // 10 s without trouble
    return true;
}

static void screenService() // from the worker loop
{
    if (!gScreenShared || gEng.stage != 70) return;
    const uint64_t now = nowMs();
    uint32_t seq, link;
    do { seq = __atomic_load_n(&gScreen.linkSeq, __ATOMIC_ACQUIRE); link = __atomic_load_n(&gScreen.link, __ATOMIC_ACQUIRE); } while (seq != __atomic_load_n(&gScreen.linkSeq, __ATOMIC_ACQUIRE));
    static uint32_t shownSeq = 0u;
    if (gScreen.active && (seq != shownSeq || link != gScreen.seen)) screenStop();
    if (seq != shownSeq) {
        shownSeq = seq;
        gScreen.fails = gScreen.stalls = 0u;
        gScreen.retryMs = 0u;
        if (link || gScreenShared->plug) {                        // every screen is a new device for macOS
            for (uint32_t i = 0; i < sizeof(gScreen.name); i++) gScreenShared->name[i] = gScreen.name[i];
            __atomic_store_n(&gScreenShared->plug, link, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gScreenShared->plug_seq, 1u, __ATOMIC_ACQ_REL);
            thread_wakeup(reinterpret_cast<event_t>(&gScreenEvent));
        }
    }
    const bool want = link && (__atomic_load_n(&gEng.halWant, __ATOMIC_ACQUIRE) & 16u);
    if (gScreen.active && !want) screenStop();
    if (gScreen.active && now > gScreen.doneMs + 1500u) {         // the screen was switched off or changes its mode
        gScreen.stalls++;
        IOLog("[x1e-screen] no progress, starting again (%u)\n", gScreen.stalls);
        screenStop();
        gScreen.retryMs = now + 1000u;
    }
    if (want && !gScreen.active && now >= gScreen.retryMs && gScreen.fails < 8u && gScreen.stalls < 20u) {
        if (screenStart(link)) gScreen.fails = 0u;
        else { gScreen.fails++; gScreen.retryMs = nowMs() + 500u * gScreen.fails; }
    }
}

static void screenText(char *t, size_t cap)          // debug.x1e_dp_audio
{
    snprintf(t, cap, "active=%u running=%u name=%s plug=%u loads=%u blocks=%u/%u err=%u pauses=%u late=%u stalls=%u fails=%u status=%#x", gScreen.active, gScreen.out.running,
             gScreen.name, gScreenShared ? gScreenShared->plug : 0u, gScreenShared ? gScreenShared->loads : 0u, gScreen.out.done, gScreen.out.sent, gScreen.out.errors, gScreen.dry,
             gScreen.late, gScreen.stalls, gScreen.fails, gScreen.status);
}

// For the plug-in: returns when the number of changes differs from "seen", after a minute at the latest
static IOReturn screenWait(uint32_t seen)
{
    uint64_t end = 0;
    clock_interval_to_deadline(60u, kSecondScale, &end);
    for (;;) {
        assert_wait_deadline(reinterpret_cast<event_t>(&gScreenEvent), THREAD_ABORTSAFE, end);
        if ((gScreenShared && __atomic_load_n(&gScreenShared->plug_seq, __ATOMIC_ACQUIRE) != seen) || mach_absolute_time() >= end) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return kIOReturnSuccess;
        }
        const wait_result_t r = thread_block(THREAD_CONTINUE_NULL);
        if (r == THREAD_INTERRUPTED || r == THREAD_RESTART) return kIOReturnAborted;
    }
}
