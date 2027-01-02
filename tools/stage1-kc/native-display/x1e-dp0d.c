#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef sysctlbyname
#include <sys/sysctl.h>
#endif
#include <sys/types.h>
#include <unistd.h>

static const char autoKey[] = "debug.x1e_dp0_auto";
static const char portKey[] = "debug.x1e_dp0_port";
static const char changesKey[] = "debug.x1e_dp0_changes";
static const char heartbeatKey[] = "debug.x1e_hb_wdog";
static const char hardwareKey[] = "debug.x1e_hw_wdog";
static const char usbKey[] = "debug.x1e_dp_usb";
static const char adspKey[] = "debug.x1e_adsp_pas";
static const char touchKey[] = "debug.x1e_dp_touch";
enum { portActive = 1 << 8, portRateFailed = 1 << 9 };
static volatile sig_atomic_t stopping;

static void stopService(int reason)
{
    (void)reason;
    stopping = 1;
}

static int readValue(const char *name)
{
    int value = -1;
    size_t length = sizeof(value);
    if (sysctlbyname(name, &value, &length, NULL, 0) || length != sizeof(value)) return -1;
    return value;
}

static bool writeValue(const char *name, int value)
{
    if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0) return true;
    fprintf(stderr, "%s=%d failed (%s)\n", name, value, strerror(errno));
    return false;
}

static bool control(int command)
{
    bool passed = writeValue("debug.x1e_dp0_ctrl", command);
    char status[512] = {0};
    size_t length = sizeof(status);
    if (!sysctlbyname("debug.x1e_dp0_status", status, &length, NULL, 0))
        fprintf(stderr, "dp0 ctrl=%d %.*s\n", command, (int)sizeof(status), status);
    return passed;
}

static bool plugged(int orientation, int policy, int changes)
{
    return !stopping && readValue(autoKey) == policy && (readValue(portKey) & 255) == orientation &&
           readValue(changesKey) == changes;
}

static bool watchdogDelegated(void)
{
    const char *v = getenv("X1E_DP0D_NO_WDOG");
    return v != NULL && strcmp(v, "1") == 0;
}

static bool connectDisplay(int orientation, int policy, int changes, bool noWdog)
{
    if (!plugged(orientation, policy, changes) || !control(2)) return false;
    sleep(1);
    usleep(500000);
    const int rates[] = {4, 4, 4, 5, 4, 5};
    const int modes[] = {18, 17, 17, 16, 16, 16};
    for (size_t index = policy == 3 ? 0 : policy == 2 ? 1 : 3; index < sizeof(rates) / sizeof(rates[0]); ++index) {
        if (!plugged(orientation, policy, changes) || (!noWdog && !writeValue(heartbeatKey, 20))) break;
        if (control(3)) {
            usleep(250000);
            if (plugged(orientation, policy, changes) && control(rates[index]) && plugged(orientation, policy, changes) &&
                control(modes[index]) && plugged(orientation, policy, changes) && control(13) &&
                plugged(orientation, policy, changes))
                return true;
            if (!control(14)) break;
        } else {
            sleep(1);
        }
        usleep(600000);
    }
    return false;
}

static bool guardedChange(int orientation, int policy, int changes, bool recoverUSB, bool noWdog)
{
    bool armed = false;
    if (!noWdog) {
        if (readValue(heartbeatKey) != 0 || readValue(hardwareKey) != 0) return false;
        if (!writeValue(heartbeatKey, 20)) return false;
        armed = writeValue(hardwareKey, 1);
    }
    bool passed = false;
    if (noWdog || (armed && readValue(hardwareKey) == 1)) {
        if (recoverUSB) {
            passed = plugged(orientation, policy, changes) && writeValue(usbKey, 1);
            fprintf(stderr, "USB2 display port recovery %s\n", passed ? "requested" : "not completed");
        } else if (orientation && connectDisplay(orientation, policy, changes, noWdog)) {
            passed = true;
        } else {
            bool released = control(14) && control(19);
            passed = !orientation && released;
        }
    }
    if (!noWdog) {
        if (armed && (!writeValue(hardwareKey, 0) || readValue(hardwareKey) != 0)) {
            fprintf(stderr, "dp0 cannot disarm hardware timer, leaving heartbeat armed\n");
            return false;
        }
        if (!writeValue(heartbeatKey, 0)) return false;
    }
    return passed;
}

int main(void)
{
    signal(SIGINT, stopService);
    signal(SIGTERM, stopService);
    int candidate = 0, connected = 0, failures = 0, delay = 0;
    int candidateChanges = -1, connectedChanges = -1;
    int pollCount = 0, recoveries = 0;
    const bool noWdog = watchdogDelegated();
    bool managed = false;
    int bootWait = 0;
    bool waitForADSP = readValue(touchKey) == 2 && readValue("debug.x1e_boot_wdog") == 1;
    while (!stopping) {
        sleep(1);
        int policy = readValue(autoKey);
        if (policy < 0) continue;
        int changes = readValue(changesKey);
        int port = readValue(portKey);
        if (port < 0) continue;
        if (waitForADSP) {
            const int stage = readValue(adspKey);
            if (!(port & portActive) && stage >= 0 && stage < 12 && ++bootWait <= 16) continue;
            waitForADSP = false;
            if (bootWait && !(port & portActive)) continue;
        }
        int orientation = policy ? port & 255 : 0;
        int request = orientation ? (policy << 8) | orientation : 0;
        if (request != candidate || changes != candidateChanges) {
            candidate = request;
            candidateChanges = changes;
            failures = delay = 0;
            pollCount = recoveries = 0;
            continue;
        }
        if (port & portActive) {
            const bool failedRate = (port & portRateFailed) != 0;
            if (!managed && !failedRate) {
                connected = request;
                connectedChanges = changes;
                managed = true;
            }
            if (failedRate || !request || request != connected || changes != connectedChanges) {
                if (guardedChange(0, policy, changes, false, noWdog)) {
                    managed = false;
                    connected = 0;
                }
            } else if (recoveries == 0 && policy == 3 && pollCount < 20) {
                ++pollCount;
                const int state = readValue(usbKey);
                if (pollCount >= 5 && state > 0 && (state & 0x1203fb) == 0x202e1 &&
                    (noWdog || (readValue(heartbeatKey) == 0 && readValue(hardwareKey) == 0))) {
                    ++recoveries;
                    guardedChange(orientation, policy, changes, true, noWdog);
                }
            }
        } else if (request && failures < 3) {
            if (delay > 0) {
                --delay;
                continue;
            }
            if (!noWdog && (readValue(heartbeatKey) != 0 || readValue(hardwareKey) != 0)) continue;
            managed = guardedChange(orientation, policy, changes, false, noWdog);
            connected = managed ? request : 0;
            connectedChanges = changes;
            if (managed) failures = 0;
            else delay = ++failures == 1 ? 10 : 30;
        }
    }
    return 0;
}
