#include <assert.h>
#include "X1EWifiRootPort.h"

struct RootPort {
    uint32_t id = 0x011117cb;
    uint32_t cap = 0x00420010;
    uint32_t commandStatus = 0x80100003;
    unsigned writes = 0;
    bool writable = true;

    uint32_t r32(uint32_t offset) const
    {
        if (offset == 0) return id;
        if (offset == 0x70) return cap;
        assert(offset == 4);
        return commandStatus;
    }

    void w16(uint32_t offset, uint16_t value)
    {
        assert(offset == 4);
        ++writes;
        if (writable) commandStatus = (commandStatus & 0xffff0000u) | value;
    }
};

int main()
{
    RootPort dell;
    assert(wifiEnableRootBme(dell) && dell.commandStatus == 0x80100007);
    assert(wifiEnableRootBme(dell) && dell.writes == 1);
    dell.commandStatus = 0x0412;
    assert(wifiEnableRootBme(dell) && dell.commandStatus == 0x0416);

    RootPort blocked;
    blocked.writable = false;
    assert(!wifiEnableRootBme(blocked) && blocked.writes == 1);

    RootPort invalid;
    invalid.id = 0xffffffff;
    assert(!wifiEnableRootBme(invalid) && !invalid.writes);
    invalid.id = dell.id;
    invalid.cap = 0x10;
    assert(!wifiEnableRootBme(invalid) && !invalid.writes);
    invalid.cap = dell.cap;
    invalid.commandStatus = 0xffffffff;
    assert(!wifiEnableRootBme(invalid) && !invalid.writes);
}
