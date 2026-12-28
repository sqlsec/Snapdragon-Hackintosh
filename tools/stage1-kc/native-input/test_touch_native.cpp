// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the Goodix 27C6:0123 touch-native slot router (issue #39).
#include "touch-native.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace x1etouch;

struct Finger {
    bool tip;
    uint8_t id;
    uint16_t x, y;
};

static void fill_frame(uint8_t frame[kGoodixMinBytes + 1], const Finger *fingers, unsigned n)
{
    memset(frame, 0, kGoodixMinBytes + 1);
    frame[0] = kGoodixReportId;
    for (unsigned i = 0; i < n && i < kGoodixFingers; ++i) {
        uint8_t *p = frame + 1 + i * kGoodixFingerBytes;
        p[0] = fingers[i].tip ? 0x01u : 0u;
        p[1] = fingers[i].id;
        p[2] = uint8_t(fingers[i].x);
        p[3] = uint8_t(fingers[i].x >> 8);
        p[4] = uint8_t(fingers[i].y);
        p[5] = uint8_t(fingers[i].y >> 8);
    }
}

static Slot get_slot(const Out &o, unsigned report, unsigned slot)
{
    assert(report < o.count && slot < kSlots);
    const uint8_t *p = o.report[report] + 1 + slot * kSlotBytes;
    return Slot{p[0], p[1],
                uint16_t(uint16_t(p[2]) | (uint16_t(p[3]) << 8)),
                uint16_t(uint16_t(p[4]) | (uint16_t(p[5]) << 8))};
}

int main(void)
{
    static_assert(kReportBytes == 61, "slot report size");
    const Descriptor &d = kDescriptor;
    assert(d.length > 20 && d.length < sizeof d.bytes);
    // Application collection is Digitizer / Touch Screen, report ID 1, and each
    // slot advertises Tip/In Range/Touch Valid/Untouch + Contact Identifier.
    assert(d.bytes[0] == 0x05 && d.bytes[1] == kPageDigitizer);
    bool hasTouchScreen = false, hasContactId = false, hasUntouch = false;
    for (unsigned i = 0; i + 1 < d.length; ++i) {
        if (d.bytes[i] == 0x09 && d.bytes[i + 1] == kUsageTouchScreen) hasTouchScreen = true;
        if (d.bytes[i] == 0x09 && d.bytes[i + 1] == kUsageContactId) hasContactId = true;
        if (d.bytes[i] == 0x09 && d.bytes[i + 1] == kUsageUntouch) hasUntouch = true;
    }
    assert(hasTouchScreen && hasContactId && hasUntouch);

    Router r{};
    Out out{};
    uint8_t frame[kGoodixMinBytes + 1];
    const Finger one[1] = {{true, 7, 15000, 9000}};
    fill_frame(frame, one, 1);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    {
        const Slot s0 = get_slot(out, 0, 0);
        assert(out.report[0][0] == kReportId);
        assert(s0.flags == (kSlotTip | kSlotInRange | kSlotValid));
        assert(s0.contact == 1 && s0.x == 15000 && s0.y == 9000);
        for (unsigned i = 1; i < kSlots; ++i) assert(get_slot(out, 0, i).flags == 0);
    }
    assert(r.downs == 1 && r.ups == 0 && r.reports == 1);

    // Same contact id moving keeps its slot; duplicate contact ids in one frame are ignored.
    const Finger moved[2] = {{true, 7, 15100, 9100}, {true, 7, 1000, 1000}};
    fill_frame(frame, moved, 2);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    {
        const Slot s0 = get_slot(out, 0, 0);
        assert(s0.contact == 1 && s0.x == 15100 && s0.y == 9100);
        assert(r.downs == 1 && r.ups == 0);
    }

    // A second finger gets slot 2; lifting it emits one Valid-only report.
    const Finger two[2] = {{true, 7, 15200, 9200}, {true, 9, 20000, 12000}};
    fill_frame(frame, two, 2);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    {
        const Slot s1 = get_slot(out, 0, 1);
        assert(s1.flags == (kSlotTip | kSlotInRange | kSlotValid) && s1.contact == 2 &&
               s1.x == 20000 && s1.y == 12000);
    }
    assert(r.downs == 2 && r.ups == 0);
    fill_frame(frame, one, 1);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    {
        const Slot s1 = get_slot(out, 0, 1);
        assert(s1.flags == kSlotValid && s1.contact == 2 && s1.x == 20000 && s1.y == 12000);
    }
    assert(r.ups == 1);

    // Lift the first finger, then an empty frame produces no report.
    fill_frame(frame, NULL, 0);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    {
        const Slot s0 = get_slot(out, 0, 0);
        assert(s0.flags == kSlotValid && s0.contact == 1 && r.ups == 2);
    }
    assert(update(r, frame, sizeof frame, out) && out.count == 0);

    // Lost frame / cancel path emits Untouch then release for active contacts.
    const Finger three[1] = {{true, 11, 5000, 6000}};
    fill_frame(frame, three, 1);
    assert(update(r, frame, sizeof frame, out) && out.count == 1);
    Out cancelled{};
    cancelAll(r, cancelled);
    assert(cancelled.count == 2 && r.cancels == 1);
    {
        const Slot u = get_slot(cancelled, 0, 0);
        const Slot v = get_slot(cancelled, 1, 0);
        assert(u.flags == (kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch));
        assert(v.flags == kSlotValid && v.contact == 1);
    }
    assert(!anyTouching(r));

    // Bad report lengths/ids are counted and do not produce output.
    uint8_t bad[4] = {kGoodixReportId, 0, 0, 0};
    assert(!update(r, bad, sizeof bad, out) && out.count == 0 && r.badFrames == 1);
    printf("PASS: test_touch_native (descriptor + slot router)\n");
    return 0;
}
