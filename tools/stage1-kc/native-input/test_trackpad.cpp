#include <assert.h>
#include <initializer_list>
#include <stdio.h>

#define X1E_TRACKPAD_TEST 1
#include "X1EClickpad.h"
#include "X1ETrackpad.h"
#include "hid-mt2.h"

static void testSchedule()
{
    X1ETrackpadSchedule schedule;
    assert(!schedule.observe(0, false, false, false, false));
    assert(schedule.nextCheckUs == 250000);
    assert(schedule.observe(250000, true, false, false, false));
    assert(!schedule.observe(500000, true, false, false, false));
    assert(!schedule.observe(750000, true, true, true, false));
    assert(schedule.nextCheckUs == 1750000);
    assert(!schedule.observe(1750000, true, true, false, true));
    assert(schedule.nextCheckUs == 2000000);
    assert(!schedule.observe(2000000, true, false, false, true));
    assert(schedule.kicks == 1);
    for (uint32_t step = 0; step < 9; ++step)
        assert(schedule.observe(2250000 + 1000000 * step, true, false, false, false));
    assert(!schedule.observe(12000000, true, false, false, false));
    assert(!schedule.observe(5000000000ull, true, true, true, false));
    assert(schedule.nextCheckUs == 5001000000ull);
}

// Issue #23. A synthetic vendor collection followed by a minimal one-finger PTP.
static void testVendorFeature(uint8_t usage, uint16_t count)
{
    const uint8_t descriptor[] = {
        0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01, // Vendor application
        0x85, 0x0c, 0x09, usage, 0x75, 8,
        0x96, uint8_t(count), uint8_t(count >> 8), 0xb1, 2, 0xc0,

        0x05, 0x0d, 0x09, 0x05, 0xa1, 1, 0x85, 0x54, // Touch Pad
        0x09, 0x22, 0xa1, 2, 0x95, 1,               // Finger
        0x09, 0x42, 0x25, 1, 0x81, 2,               // Tip Switch
        0x05, 1, 0x75, 16, 0x26, 0xff, 0x0f,        // Desktop, 0..4095
        0x65, 0x11, 0x55, 0x0f,                     // SI linear, 0.1 cm
        0x09, 0x30, 0x46, 132, 0, 0x81, 2,          // X, 132 mm
        0x09, 0x31, 0x45, 77, 0x81, 2, 0xc0,        // Y, 77 mm
        0x06, 0x00, 0xff, 0x09, 0xc5, 0x85, 6,      // Certification blob
        0x75, 8, 0x96, 0, 1, 0xb1, 2, 0xc0,

        0x05, 0x0d, 0x09, 0x0e, 0xa1, 1,            // Device Configuration
        0x09, 0x52, 0x85, 3, 0x75, 16, 0x95, 1, 0xb1, 2, 0xc0, // Input Mode
    };
    struct hid_ptp_layout layout = {};
    assert(hid_ptp_layout(descriptor, sizeof(descriptor), &layout) == HID_PTP_OK);
    assert(layout.report_id == 0x54 && layout.fingers == 1);
    assert(layout.blob.report_id == 6 && layout.blob.report_bytes == 257);
    assert(layout.input_mode.report_id == 3 && layout.input_mode.report_bytes == 3);

    uint8_t mode = 0;
    const hid_ptp_io io = {
        &mode,
        [](void *ctx, uint8_t id, uint8_t *buf, uint32_t cap, uint32_t *got) {
            assert(id == 6 || id == 3); // Never request the vendor report.
            *got = id == 6 ? 257 : 3;
            assert(*got <= cap);
            buf[0] = id;
            buf[1] = *static_cast<uint8_t *>(ctx);
            buf[2] = 0;
            return 0;
        },
        [](void *ctx, const uint8_t *report, uint32_t len) {
            assert(len == 3 && report[0] == 3 && report[2] == 0);
            *static_cast<uint8_t *>(ctx) = report[1];
            return 0;
        },
    };
    uint8_t scratch[264] = {};
    hid_ptp_setup setup = {};
    assert(hid_ptp_enable(&layout, &io, scratch, sizeof(scratch), &setup) == HID_PTP_ENABLED);
    assert(setup.blob_read && setup.blob_bytes == 257 && setup.requests == 4);
    assert(setup.mode_before_read && !setup.mode_before && setup.mode_after == HID_PTP_MODE_TOUCHPAD);
}

static struct hid_ptp_layout makeLayout()
{
    struct hid_ptp_layout layout = {};
    layout.report_id = 1;
    layout.report_bytes = 20;
    layout.width_um = 133000;
    layout.height_um = 78000;
    layout.x_max = 13300;
    layout.y_max = 7800;
    layout.fingers = 3;
    layout.has_confidence = 1;
    layout.buttons = 1;
    for (uint16_t slot = 0; slot < layout.fingers; ++slot) {
        const uint16_t start = 40 * slot;
        auto &fields = layout.finger[slot];
        fields.tip = {start, 1, 0, 0, 1};
        fields.confidence = {uint16_t(start + 1), 1, 0, 0, 1};
        fields.id = {uint16_t(start + 2), 6, 0, 0, 63};
        fields.x = {uint16_t(start + 8), 16, 0, 0, layout.x_max};
        fields.y = {uint16_t(start + 24), 16, 0, 0, layout.y_max};
    }
    layout.contact_count = {120, 8, 0, 0, 5};
    layout.scan_time = {128, 16, 0, 0, 65535};
    layout.button[0] = {144, 1, 0, 0, 1};
    return layout;
}

struct TestTrackpad {
    struct hid_mt2 sensor = {};
    uint8_t report[HID_MT2_MAX_REPORT] = {};
    uint64_t nowUs = 1000000u;
    uint32_t frames = 0;
    int32_t lastY = 7800;

    void checkStage(uint32_t expected) const
    {
        assert(report[0] == HID_MT2_REPORT_ID);
        assert(report[8] == HID_MT2_FRAME_ID);
        assert(!(report[9] & HID_MT2_FLAG_BUTTON));
        for (unsigned finger = 0; finger < 4; ++finger) {
            const auto *contact = report + 12 + HID_MT2_CONTACT_BYTES * finger;
            assert(contact[3] >> 5 == expected);
            assert((contact[8] & 15u) == finger + 1);
        }
    }

    static void decoded(void *context, const struct hid_ptp_contact *contacts, uint32_t count,
                        uint32_t buttons, uint32_t scan, int hasScan)
    {
        auto &pad = *static_cast<TestTrackpad *>(context);
        assert(count == 4 && !buttons && hasScan);
        for (uint32_t finger = 0; finger < count; ++finger) {
            assert(contacts[finger].id == finger);
            assert(contacts[finger].tip == (pad.frames < X1ETrackpadSwipe::kLift));
            assert(contacts[finger].confident && contacts[finger].y <= pad.lastY);
        }
        pad.lastY = contacts[0].y;
        assert(hid_mt2_frame(&pad.sensor, contacts, count, buttons, scan, hasScan, pad.nowUs,
                             pad.report, sizeof(pad.report)) == 48);
        pad.checkStage(!pad.frames ? HID_MT2_STAGE_MAKE :
                       pad.frames == X1ETrackpadSwipe::kLift ? HID_MT2_STAGE_BREAK : HID_MT2_STAGE_TOUCH);
        ++pad.frames;
    }
};

static void testFourFingerSwipe(bool interrupt)
{
    TestTrackpad pad;
    struct hid_ptp_engine engine = {};
    struct hid_ptp_sink sink = {
        &pad,
        [](void *, int32_t, int32_t, uint32_t) { assert(false); },
        [](void *, int32_t, int32_t, uint32_t) { assert(false); },
        TestTrackpad::decoded
    };
    auto layout = makeLayout();
    assert(X1ETrackpadSwipe::compatible(layout));
    hid_ptp_engine_init(&engine, &layout);
    assert(hid_mt2_init(&pad.sensor, &layout) == HID_MT2_OK);
    X1ETrackpadSwipe swipe;
    swipe.startedUs = pad.nowUs;
    while (swipe.index <= X1ETrackpadSwipe::kLift) {
        assert(pad.nowUs >= swipe.nextFrameUs);
        swipe.issue(layout, pad.nowUs, [&](const uint8_t *packet, uint32_t length) {
            assert(hid_ptp_engine_report(&engine, packet, length, pad.nowUs, 0, &sink) == HID_PTP_FRAME);
        });
        assert(!engine.pending_want && pad.frames == swipe.index);
        if (interrupt && swipe.index == 10) {
            hid_mt2_reset(&pad.sensor);
            hid_ptp_engine_reset(&engine, pad.nowUs, &sink);
            pad.nowUs += 8000;
            assert(hid_mt2_tick(&pad.sensor, pad.nowUs, pad.report, sizeof(pad.report)) == 48);
            pad.checkStage(HID_MT2_STAGE_BREAK);
            break;
        }
        pad.nowUs += 8000;
    }
    if (!interrupt) {
        assert(pad.lastY == 1950);
        assert(engine.stats.reports == 68 && engine.stats.frames == 34);
        assert(engine.stats.hybrid_partial == 34 && !engine.stats.hybrid_dropped);
        assert(engine.stats.max_fingers == 4 && !engine.stats.bad_length);
        assert(!pad.sensor.stats.dropped && !pad.sensor.stats.jumps);
        assert(!pad.sensor.stats.duplicate_ids && !pad.sensor.stats.vanished && pad.sensor.stats.lifts == 4);
    } else {
        pad.nowUs += 8000;
    }
    assert(hid_mt2_tick(&pad.sensor, pad.nowUs, pad.report, sizeof(pad.report)) == 48);
    pad.checkStage(HID_MT2_STAGE_OUT);
    assert(hid_mt2_tick(&pad.sensor, pad.nowUs + 8000, pad.report, sizeof(pad.report)) == 12);
    assert(!hid_mt2_busy(&pad.sensor));
    layout.fingers = 2;
    assert(!X1ETrackpadSwipe::compatible(layout));
}

static uint32_t frameMs(const uint8_t *report)
{
    const uint8_t *frame = report + HID_MT2_HEADER_BYTES;
    return (frame[1] >> 3) | uint32_t(frame[2]) << 5 | uint32_t(frame[3]) << 13;
}

// One finger touches for 5 reports, lifts, and touches again after pauseUs: the frames' clock must
// show that pause, or the gesture engine takes unrelated touches for a double tap.
static void testPause(uint64_t pauseUs, uint32_t minMs, uint32_t maxMs, bool hasScan)
{
    struct hid_mt2 sensor = {};
    auto layout = makeLayout();
    assert(hid_mt2_init(&sensor, &layout) == HID_MT2_OK);
    uint8_t report[HID_MT2_MAX_REPORT] = {};
    uint64_t nowUs = 5000000u;
    struct hid_ptp_contact contact = {};
    contact.x = contact.y = 1000;
    contact.confident = 1;
    auto send = [&](bool tip) {
        contact.tip = tip;
        assert(hid_mt2_frame(&sensor, &contact, 1, 0, uint32_t(nowUs / 100u) & 0xffffu, hasScan, nowUs,
                             report, sizeof(report)));
        return frameMs(report);
    };
    uint32_t last = 0;
    for (int touch = 0; touch < 2; ++touch) {
        for (int i = 0; i < 5; ++i, nowUs += 7000u) {
            const uint32_t ms = send(true);
            if (i)
                assert(ms - last == 7);
            else if (touch)
                assert(ms - last >= minMs && ms - last <= maxMs);
            last = ms;
        }
        last = send(false);
        const uint64_t liftUs = nowUs;
        for (int i = 0; i < 4; ++i) {
            nowUs += 8000u;
            (void)hid_mt2_tick(&sensor, nowUs, report, sizeof(report));
        }
        assert(!hid_mt2_busy(&sensor));
        nowUs = liftUs + pauseUs;
    }
}

static struct hid_ptp_contact makeContact(uint32_t id, uint8_t tip, uint8_t confident, int32_t x, int32_t y)
{
    struct hid_ptp_contact c = {};
    c.id = id;
    c.tip = tip;
    c.confident = confident;
    c.x = x;
    c.y = y;
    return c;
}

static void testBottomZone()
{
    auto layout = makeLayout(); // 133 x 78 mm, x: 0..13300, y: 0..7800 (100 counts/mm)
    // bottomPct = 20 -> zoneStartY = 7800 - 1560 = 6240
    struct hid_ptp_contact out[HID_PTP_MAX_CONTACTS] = {};
    uint32_t conf = 99;

    // 1. Disabled (bottomPct = 0): passes bottom-edge tap unchanged.
    {
        X1EBottomZone zone;
        auto thumb = makeContact(1, 1, 1, 6000, 7000);
        assert(zone.filter(layout, &thumb, 1, 0, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1);
        assert(conf == 1 && out[0].id == 1 && out[0].tip == 1);
    }

    // 2. Bottom-edge tap (stationary, then lift): zero MT2 touches and zero frames leaked.
    {
        X1EBottomZone zone;
        struct hid_mt2 mt = {};
        assert(hid_mt2_init(&mt, &layout) == HID_MT2_OK);
        uint8_t report[HID_MT2_MAX_REPORT] = {};
        uint64_t nowUs = 1000000u;
        for (int i = 0; i < 5; ++i, nowUs += 8000u) {
            auto thumb = makeContact(2, 1, 1, 6000, 7000);
            uint32_t m = zone.filter(layout, &thumb, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
            assert(m == 0 && conf == 0);
            if (m > 0 || hid_mt2_busy(&mt))
                assert(hid_mt2_frame(&mt, out, m, 0, uint32_t(nowUs / 100u), 1, nowUs, report, sizeof(report)));
        }
        auto lift = makeContact(2, 0, 1, 6000, 7000);
        assert(zone.filter(layout, &lift, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        assert(conf == 0 && mt.stats.touches == 0 && mt.stats.frames == 0 && !hid_mt2_busy(&mt));
    }

    // 3. Main-zone landing stays tracked even after sliding into bottom zone; lifts cleanly.
    {
        X1EBottomZone zone;
        auto c = makeContact(3, 1, 1, 5000, 3000);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        c = makeContact(3, 1, 1, 5000, 7200);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        c = makeContact(3, 0, 1, 5000, 7200);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && out[0].tip == 0);
        assert(conf == 0);
    }

    // 4. Bottom-zone landing promotes once travel >= moveUm (2.5 mm = 250 counts here), then tracks & lifts.
    {
        X1EBottomZone zone;
        auto c = makeContact(4, 1, 1, 6000, 7000);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0 && conf == 0);
        c = makeContact(4, 1, 1, 6249, 7000); // 2.49 mm
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0 && conf == 0);
        c = makeContact(4, 1, 1, 6250, 7000); // 2.50 mm -> promote
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        c = makeContact(4, 1, 1, 6250, 7100); // stays promoted even back inside bottom zone
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        c = makeContact(4, 0, 1, 6250, 7100);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && out[0].tip == 0);
    }

    // 5. Strict zone (moveUm = 0): holds large travel inside bottom band, promotes upon leaving band.
    {
        X1EBottomZone zone;
        auto c = makeContact(5, 1, 1, 2000, 7000);
        assert(zone.filter(layout, &c, 1, 20, 0, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        c = makeContact(5, 1, 1, 12000, 7000); // 100 mm horizontal inside bottom band
        assert(zone.filter(layout, &c, 1, 20, 0, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        c = makeContact(5, 1, 1, 12000, 6239); // crossed above zoneStartY (6240)
        assert(zone.filter(layout, &c, 1, 20, 0, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        c = makeContact(5, 1, 1, 12000, 7200); // back inside bottom band stays promoted
        assert(zone.filter(layout, &c, 1, 20, 0, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
    }

    // 6. Jump > 20 mm under same ID inside bottom zone re-anchors instead of false-promoting.
    {
        X1EBottomZone zone;
        auto c = makeContact(6, 1, 1, 1000, 7000);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        c = makeContact(6, 1, 1, 5000, 7000); // 40 mm jump inside bottom zone
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        c = makeContact(6, 1, 1, 5100, 7000); // only 1 mm from new anchor
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        c = makeContact(6, 1, 1, 5260, 7000); // 2.6 mm from new anchor -> promote
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
    }

    // 7. X1EClickpad: resting thumb in bottom + index in main -> left click (1), not right click (2).
    {
        X1EBottomZone zone;
        X1EClickpad clickpad;
        uint32_t dispatched = 0, calls = 0;
        auto dispatch = [&](uint32_t mask) {
            dispatched = mask;
            ++calls;
        };
        struct hid_ptp_contact pair[2] = {
            makeContact(1, 1, 1, 6000, 7000), // resting thumb in bottom zone
            makeContact(2, 1, 1, 6000, 3000), // index finger in main zone
        };
        uint32_t m = zone.filter(layout, pair, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(m == 1 && conf == 1 && out[0].id == 2);
        assert(clickpad.frame(1, conf, true, dispatch) == 0);
        assert(calls == 1 && dispatched == 1); // LEFT click, not secondary (2)

        // Thumb wobbles > 2.5 mm during drag while button stays held: latched left click remains 1.
        pair[0] = makeContact(1, 1, 1, 6400, 7000);
        m = zone.filter(layout, pair, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(m == 2 && conf == 2);
        assert(clickpad.frame(1, conf, true, dispatch) == 0);
        assert(calls == 1 && dispatched == 1);
        assert(clickpad.frame(0, conf, true, dispatch) == 0);
        assert(calls == 2 && dispatched == 0);

        // Two fingers in main zone + physical click -> right click (2).
        pair[0] = makeContact(3, 1, 1, 5000, 3500);
        pair[1] = makeContact(4, 1, 1, 7000, 3500);
        m = zone.filter(layout, pair, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(m == 2 && conf == 2);
        assert(clickpad.frame(1, conf, true, dispatch) == 0);
        assert(calls == 3 && dispatched == 2);
        assert(clickpad.frame(0, conf, true, dispatch) == 0);
        assert(calls == 4 && dispatched == 0);

        // Single thumb physical click in bottom zone -> left click (1).
        auto onlyThumb = makeContact(5, 1, 1, 6000, 7200);
        m = zone.filter(layout, &onlyThumb, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(m == 0 && conf == 0);
        assert(clickpad.frame(1, conf, true, dispatch) == 0);
        assert(calls == 5 && dispatched == 1);
        assert(clickpad.frame(0, conf, true, dispatch) == 0);
        assert(calls == 6 && dispatched == 0);

        // Two resting contacts in the band still allow a physical left click.
        pair[0] = onlyThumb;
        pair[1] = makeContact(6, 1, 1, 7000, 7100);
        m = zone.filter(layout, pair, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(m == 0 && conf == 0);
        assert(clickpad.frame(1, conf, true, dispatch) == 0);
        assert(calls == 7 && dispatched == 1);
        assert(clickpad.frame(0, conf, true, dispatch) == 0);
        assert(calls == 8 && dispatched == 0);
    }

    // Repeated ID in the main area must not turn a single click into a right-click.
    {
        X1EBottomZone zone;
        X1EClickpad click;
        const auto c = makeContact(42, 1, 1, 6000, 1000);
        const struct hid_ptp_contact same[2] = { c, c };
        zone.filter(layout, same, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf);
        assert(conf == 1);
        uint32_t button = 0;
        click.frame(1, conf, true, [&](uint32_t v) { button = v; });
        assert(button == 1);
        click.reset([&](uint32_t v) { button = v; });
        assert(button == 0);
    }

    // 8. Vanished contact cleanup, duplicate IDs, negative y_min, disabling mid-touch, invalid layout, >10 fail-open.
    {
        X1EBottomZone zone;
        auto c = makeContact(7, 1, 1, 6000, 7000);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        // Vanishes (empty frame), then lands at same spot: still tracked cleanly as a fresh bottom touch.
        assert(zone.filter(layout, nullptr, 0, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        assert(zone.filter(layout, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        // Duplicate suppressed ID does not leak.
        struct hid_ptp_contact dup[2] = { c, makeContact(7, 1, 1, 6000, 2000) };
        assert(zone.filter(layout, dup, 2, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        // Disabling mid-touch resets and emits immediately.
        assert(zone.filter(layout, &c, 1, 0, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        // Negative y_min layout: -4000..4000, bottom 25% -> zoneStartY = 2000.
        auto neg = layout;
        neg.y_min = -4000;
        neg.y_max = 4000;
        auto below = makeContact(8, 1, 1, 6000, 2000);
        auto above = makeContact(9, 1, 1, 6000, 1999);
        assert(zone.filter(neg, &below, 1, 25, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        assert(zone.filter(neg, &above, 1, 25, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 1);
        // Duplicate lift + tip in same frame for a promoted contact stays clean.
        struct hid_ptp_contact liftDup[2] = {
            makeContact(9, 0, 1, 6000, 1999),
            makeContact(9, 1, 1, 6000, 1999),
        };
        assert(zone.filter(neg, liftDup, 2, 25, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 2 && conf == 0);
        // After sweep, slot 9 is freed; landing in bottom zone now suppresses again.
        auto reland = makeContact(9, 1, 1, 6000, 2500);
        assert(zone.filter(neg, &reland, 1, 25, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        // Invalid layout fails open.
        auto bad = layout;
        bad.height_um = 0;
        assert(zone.filter(bad, &c, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1);
        // 11 bottom-zone contacts: first 10 suppressed, 11th fails open.
        zone.reset();
        struct hid_ptp_contact many[11] = {};
        struct hid_ptp_contact out11[11] = {};
        for (uint32_t i = 0; i < 11; ++i)
            many[i] = makeContact(100 + i, 1, 1, 1000 + int32_t(i) * 500, 7000);
        assert(zone.filter(layout, many, 11, 20, 2500, out11, 11, &conf) == 1 && out11[0].id == 110);
        // All previous IDs vanished. A fresh bottom contact must not leak for one frame.
        zone.reset();
        assert(zone.filter(layout, many, 10, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        assert(zone.filter(layout, &many[10], 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0);
        assert(conf == 0);
        // Non-confident (palm) contact promoted after crossing above stays non-confident.
        zone.reset();
        auto palm = makeContact(12, 1, 0, 6000, 7000);
        assert(zone.filter(layout, &palm, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 0 && conf == 0);
        palm.y = 5000;
        assert(zone.filter(layout, &palm, 1, 20, 2500, out, HID_PTP_MAX_CONTACTS, &conf) == 1 && conf == 0 &&
               !out[0].confident);
    }
}

int main()
{
    for (bool hasScan : { true, false }) { // 6.6 s: Scan Time has wrapped to a short delta
        for (uint64_t pauseUs : { 60000u, 150000u, 400000u, 2000000u, 6553600u, 6600000u })
            testPause(pauseUs, uint32_t(pauseUs / 1000u) - 2, uint32_t(pauseUs / 1000u) + 2, hasScan);
        // The cap counts from the trailing frames after the lift, up to 32 ms later.
        testPause(3600000000u, HID_MT2_PAUSE_MAX_US / 1000u, HID_MT2_PAUSE_MAX_US / 1000u + 34, hasScan);
    }
    testSchedule();
    testVendorFeature(0xc6, 1280); // Unrelated oversized feature
    testVendorFeature(0xc5, 4);    // Same usage as the blob, outside Touch Pad
    testFourFingerSwipe(false);
    testFourFingerSwipe(true);
    testBottomZone();
    puts("trackpad PASS: pauses between touches, idle handover, bounded kicks, PTP features, four-finger PTP merge, MT stages, interrupted release, bottom-zone clickpad");
}
