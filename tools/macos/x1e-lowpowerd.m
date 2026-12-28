// SPDX-License-Identifier: MIT
// x1e-lowpowerd: event-driven root LaunchDaemon mirroring macOS Low Power Mode
// (NSProcessInfo.lowPowerModeEnabled) into kernel sysctl debug.x1e_lowpower.
// The kernel applies CPU/GPU ceilings below its TSENS thermal caps; default is off.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static const char kLowPowerSysctl[] = "debug.x1e_lowpower";
static int gLastApplied = -1;

static void syncLowPower(NSProcessInfo *info, const char *why)
{
    int mode = info.lowPowerModeEnabled ? 1 : 0;
    if (mode == gLastApplied)
        return;
    if (sysctlbyname(kLowPowerSysctl, NULL, NULL, &mode, sizeof(mode)) != 0) {
        fprintf(stderr, "x1e-lowpowerd: %s LowPowerMode=%d: %s write failed (errno %d)\n",
                why, mode, kLowPowerSysctl, errno);
        return;
    }
    int readback = -1;
    size_t size = sizeof(readback);
    (void)sysctlbyname(kLowPowerSysctl, &readback, &size, NULL, 0);
    gLastApplied = mode;
    fprintf(stderr, "x1e-lowpowerd: %s LowPowerMode=%d -> %s=%d (readback=%d)\n",
            why, mode, kLowPowerSysctl, mode, readback);
}

int main(void)
{
    @autoreleasepool {
        NSProcessInfo *info = [NSProcessInfo processInfo];
        syncLowPower(info, "startup");
        [[NSNotificationCenter defaultCenter]
            addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                        object:nil
                         queue:nil
                    usingBlock:^(__unused NSNotification *note) {
                        syncLowPower(info, "change");
                    }];
        [[NSRunLoop mainRunLoop] run];
    }
    return 0;
}
