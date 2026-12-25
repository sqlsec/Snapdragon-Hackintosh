#pragma once

#include <stdint.h>

namespace x1e_batt {

struct UcsiConnSnap {
    bool connected;
    uint8_t partnerFlags;
    uint8_t partnerType;
    uint8_t powerMode;      /* UCSI GET_CONNECTOR_STATUS PWR_OPMODE (bits 18:16) */
    bool provider;          /* power direction: 1 = we source VBUS, 0 = we sink */
    uint32_t rdo;           /* request data object from the partner */
    uint8_t battery;        /* battery charging status (bits 65:64) */
    uint16_t altSvid[2];
    uint32_t altMid[2];
};

struct UcsiSession {
    enum Stage : uint8_t {
        Start, Version, Reset, Enable, EnableAck, Capability, StatusAck,
        Status, ModesAck, Modes, Idle, Failed, Change, ChangeAck
    };
    static constexpr uint32_t kBusy = 1u << 28;
    static constexpr uint32_t kAck = 1u << 29;
    static constexpr uint32_t kDone = 1u << 31;
    static constexpr uint32_t kFailure = (1u << 30) | (1u << 25);
    static constexpr uint64_t kCommandAck = 0x20004;
    static constexpr uint64_t kChangeAck = 0x30004;

    Stage step;
    uint8_t index;
    uint8_t numConn;
    uint16_t version;
    uint32_t cci;
    uint32_t rxLen;
    uint32_t notifies;
    uint32_t capAttr;
    uint32_t changes;
    UcsiConnSnap conn[3];
    bool reading;
    bool writing;
    bool notified;
    uint64_t deadline;

    bool active() const { return step != Idle && step != Failed && step != Start; }
    uint32_t connector() const { return (cci >> 1) & 127u; }
    bool indicated() const { return connector() && connector() <= numConn; }
    bool timedOut(bool enabled, uint64_t now) const {
        return deadline && now >= deadline && (reading || writing || (enabled && active()));
    }

    uint64_t next(bool enabled, Stage &target) const {
        target = step;
        if (!enabled || reading || writing || step == Start || step == Failed || (cci & kBusy))
            return 0;
        const bool done = (cci & kDone) != 0;
        const bool ack = (cci & kAck) != 0;
        switch (step) {
        case Version:
            if (version != 0x120) return 0;
            target = Reset;
            return 0x01;
        case Reset:
            if (!(cci & (1u << 27))) return 0;
            target = Enable;
            return 0xdbe70005u;
        case Enable:
            if (!done) return 0;
            target = EnableAck;
            return kCommandAck;
        case EnableAck:
            if (!ack) return 0;
            target = Capability;
            return 0x06;
        case Capability:
            if (!done) return 0;
            target = numConn ? StatusAck : Failed;
            return kCommandAck;
        case StatusAck:
            if (!ack) return 0;
            target = Status;
            return 0x12u | ((index + 1u) << 16);
        case Status:
        case Change:
            if (!done) return 0;
            target = step == Change ? ChangeAck : (index + 1u < numConn ? StatusAck : ModesAck);
            return connector() == index + 1u ? kChangeAck : kCommandAck;
        case ModesAck:
            if (!ack) return 0;
            target = Modes;
            return 0x1000cu | ((index / 2u + 1u) << 24) | (uint64_t(index % 2u) << 32);
        case Modes:
            if (!done) return 0;
            target = ModesAck;
            return kCommandAck;
        case Idle:
            if (!indicated()) return 0;
            target = Change;
            return 0x12u | (connector() << 16);
        default:
            return 0;
        }
    }

    void sent(Stage target) {
        if (target == Change) index = static_cast<uint8_t>(connector() - 1u);
        if (step == Status) index = target == ModesAck ? 0u : index + 1u;
        if (step == Modes) ++index;
        if (step == Change) ++changes;
        step = target;
        cci = 0;
        writing = true;
    }

    void received(const uint8_t *buf, uint32_t length) {
        if (!reading || step == Failed) return;
        reading = false;
        rxLen = length + 12u;
        if (!buf || length != 52u || buf[48] || buf[49] || buf[50] || buf[51]) {
            step = Failed;
            return;
        }
        version = uint16_t(buf[0]) | (uint16_t(buf[1]) << 8);
        cci = uint32_t(buf[4]) | (uint32_t(buf[5]) << 8) | (uint32_t(buf[6]) << 16) | (uint32_t(buf[7]) << 24);
        if (cci & kBusy) {
            if (step == Idle) notified = true;
            return;
        }
        if (step == ModesAck && (cci & kAck)) {
            while (index < 2u * numConn && !conn[index / 2u].connected) index += 2u;
            if (index >= 2u * numConn) step = Idle;
        }
        if (step == ChangeAck && (cci & kAck)) step = Idle;
        if (!(cci & kDone) || (cci & kFailure)) return;
        const uint8_t *msg = buf + 16;
        const uint32_t size = (cci >> 8) & 255u;
        if (size > 16u || ((step == Status || step == Change) && size < 4u)) {
            step = Failed;
            return;
        }
        if (step == Capability && size >= 5) {
            capAttr = uint32_t(msg[0]) | (uint32_t(msg[1]) << 8) | (uint32_t(msg[2]) << 16) | (uint32_t(msg[3]) << 24);
            numConn = msg[4] <= 3u ? msg[4] : 0u;
        } else if ((step == Status || step == Change) && index < numConn && size >= 4) {
            auto &port = conn[index];
            port.powerMode = msg[2] & 7u;
            port.connected = (msg[2] & 8u) != 0;
            port.provider = (msg[2] & 0x10u) != 0;
            port.partnerFlags = static_cast<uint8_t>((msg[2] >> 5) | (msg[3] << 3));
            port.partnerType = msg[3] >> 5;
            port.rdo = size >= 8u ? uint32_t(msg[4]) | (uint32_t(msg[5]) << 8) |
                                     (uint32_t(msg[6]) << 16) | (uint32_t(msg[7]) << 24) : 0u;
            port.battery = size >= 9u ? static_cast<uint8_t>(msg[8] & 3u) : 0u;
            if (!port.connected) port = {};
        } else if (step == Modes && index < 2u * numConn && size >= 6) {
            auto &port = conn[index / 2u];
            port.altSvid[index % 2u] = uint16_t(msg[0]) | (uint16_t(msg[1]) << 8);
            port.altMid[index % 2u] = uint32_t(msg[2]) | (uint32_t(msg[3]) << 8) | (uint32_t(msg[4]) << 16) | (uint32_t(msg[5]) << 24);
        }
    }
};

}
