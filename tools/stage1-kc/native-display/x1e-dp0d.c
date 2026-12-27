#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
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
/* A DP->HDMI dock can pulse HPD for ~1.5 s while its HDMI output changes mode.
 * Wait two 1 s polls before treating a missing orientation as a real unplug. */
static const int kDockGoneTicks = 2;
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

static int writeValueStatus(const char *name, int value)
{
    if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0) return 0;
    const int error = errno;
    fprintf(stderr, "%s=%d failed (%s)\n", name, value, strerror(error));
    return error;
}

static bool writeValue(const char *name, int value)
{
    return writeValueStatus(name, value) == 0;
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

struct DpAttempt {
    int rate;
    int mode;
};

/* Rate/mode order is deliberate: 144 Hz and 120 Hz are opt-in modes for sinks
 * that advertise them, while the generic desktop mode (16) is attempted at
 * HBR2 first, then HBR and RBR. ctrl=16 now chooses the EDID preferred timing
 * when the TUs fit the trained link (e.g. 3840x2160@60 on HBR2) and otherwise
 * falls back to 1920x1080@60 for letterboxed mirror output. */
static const struct DpAttempt kAttempts[] = {
    {4, 18}, /* HBR2, desktop 144 Hz */
    {4, 17}, /* HBR2, desktop 120 Hz */
    {4, 16}, /* HBR2, EDID preferred / fallback */
    {4, 16}, /* HBR2 retry before dropping to HBR (2-lane dock cold start) */
    {5, 16}, /* HBR,  EDID preferred / fallback */
    {6, 16}, /* RBR,  EDID preferred / fallback */
};

static bool connectDisplay(int orientation, int policy, int changes)
{
    if (!plugged(orientation, policy, changes) || !control(2)) return false;
    sleep(1);
    usleep(500000);
    const size_t first = policy == 3 ? 0u : policy == 2 ? 1u : 2u;
    for (size_t index = first; index < sizeof(kAttempts) / sizeof(kAttempts[0]); ++index) {
        if (!plugged(orientation, policy, changes) || !writeValue(heartbeatKey, 20)) break;
        if (control(3)) {
            usleep(250000);
            if (plugged(orientation, policy, changes) && control(kAttempts[index].rate) &&
                plugged(orientation, policy, changes) && control(kAttempts[index].mode) &&
                plugged(orientation, policy, changes) && control(13) &&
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

static bool guardedChange(int orientation, int policy, int changes, bool recoverUSB)
{
    if (readValue(heartbeatKey) != 0 || readValue(hardwareKey) != 0) return false;
    if (!writeValue(heartbeatKey, 20)) return false;
    const int hardwareStatus = writeValueStatus(hardwareKey, 1);
    const bool armed = hardwareStatus == 0;
    /* The deep-sleep post-wake escort keeps the same SBSA GWDT armed for up to
     * 180 s. EBUSY then means the hardware timer is already protecting this
     * window; the display transition must still run, but we must not disarm a
     * timer we do not own. */
    const bool borrowed = hardwareStatus == EBUSY;
    bool passed = false;
    if ((armed && readValue(hardwareKey) == 1) || borrowed) {
        if (recoverUSB) {
            passed = plugged(orientation, policy, changes) && writeValue(usbKey, 1);
            fprintf(stderr, "USB2 display port recovery %s\n", passed ? "requested" : "not completed");
        } else if (orientation && connectDisplay(orientation, policy, changes)) {
            passed = true;
        } else {
            bool released = control(14) && control(19);
            passed = !orientation && released;
        }
    }
    if (armed && (!writeValue(hardwareKey, 0) || readValue(hardwareKey) != 0)) {
        fprintf(stderr, "dp0 cannot disarm hardware timer, leaving heartbeat armed\n");
        return false;
    }
    if (!writeValue(heartbeatKey, 0)) return false;
    return passed;
}

int main(void)
{
    signal(SIGINT, stopService);
    signal(SIGTERM, stopService);
    int candidate = 0, connected = 0, failures = 0, delay = 0;
    int candidateChanges = -1, connectedChanges = -1;
    int pollCount = 0, recoveries = 0, lostTicks = 0;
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
        if (managed && connected && request == 0) {
            if (++lostTicks < kDockGoneTicks) continue;
            if (guardedChange(0, policy, changes, false)) {
                managed = false;
                connected = 0;
                candidate = 0;
                candidateChanges = connectedChanges = changes;
                pollCount = recoveries = 0;
            }
            lostTicks = 0;
            continue;
        }
        if (lostTicks) {
            lostTicks = 0;
            if (request == connected && changes == connectedChanges) {
                candidate = request;
                candidateChanges = changes;
                pollCount = recoveries = 0;
                continue;
            }
        }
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
                if (guardedChange(0, policy, changes, false)) {
                    managed = false;
                    connected = 0;
                }
            } else if (recoveries == 0 && policy == 3 && pollCount < 20) {
                ++pollCount;
                const int state = readValue(usbKey);
                if (pollCount >= 5 && state > 0 && (state & 0x1203fb) == 0x202e1 &&
                    readValue(heartbeatKey) == 0 && readValue(hardwareKey) == 0) {
                    ++recoveries;
                    guardedChange(orientation, policy, changes, true);
                }
            }
        } else if (request && failures < 3) {
            if (delay > 0) {
                --delay;
                continue;
            }
            if (readValue(heartbeatKey) != 0 || readValue(hardwareKey) != 0) continue;
            managed = guardedChange(orientation, policy, changes, false);
            connected = managed ? request : 0;
            connectedChanges = changes;
            if (managed) failures = 0;
            else delay = ++failures == 1 ? 10 : 30;
        }
    }
    return 0;
}
