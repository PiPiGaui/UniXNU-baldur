// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur)
// Zero-polling event-driven Power & Display Refresh Daemon (`baldur-powerd`):
//   1. Blocks in kernel `hw.baldur_sleep_wait` (0.0% idle CPU) for Apple Menu
//      "Sleep" (!CONFIG_SLEEP demand sleep hook) and short Power Button taps,
//      triggering `pmset displaysleepnow` cleanly via WindowServer/powerd.
//   2. Listens for macOS Low Power Mode (`com.apple.system.lowpowermode`) and
//      auto-switches the built-in panel 165 Hz <-> 60 Hz (saving >50% active
//      GPU/DPU/WindowServer wattage in Low Power Mode, restoring exact user Hz
//      immediately on exit).
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static volatile sig_atomic_t gStop = 0;

static void onSignal(int) {
    gStop = 1;
}

static CGDirectDisplayID findBuiltinDisplay(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, displays, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
            if (CGDisplayIsBuiltin(displays[i])) return displays[i];
        }
    }
    return CGMainDisplayID();
}

static int cmdGetHz(void) {
    CGDirectDisplayID disp = findBuiltinDisplay();
    if (CGDisplayIsAsleep(disp)) return 3;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(disp);
    if (!cur) return 1;
    double hz = CGDisplayModeGetRefreshRate(cur);
    CFRelease(cur);
    if (hz < 1.0) hz = 165.0;
    printf("%d\n", (int)llround(hz));
    return 0;
}

static int cmdSetHz(int targetHz) {
    if (targetHz < 30 || targetHz > 240) return 2;
    CGDirectDisplayID disp = findBuiltinDisplay();
    if (CGDisplayIsAsleep(disp)) return 3;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(disp);
    if (!cur) return 1;
    const size_t curW = CGDisplayModeGetWidth(cur);
    const size_t curH = CGDisplayModeGetHeight(cur);
    const size_t curPW = CGDisplayModeGetPixelWidth(cur);
    const size_t curPH = CGDisplayModeGetPixelHeight(cur);
    const double curHz = CGDisplayModeGetRefreshRate(cur);
    if (fabs(curHz - (double)targetHz) < 1.5) {
        CFRelease(cur);
        return 0;
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(disp, (__bridge CFDictionaryRef)opts);
    if (!modes) {
        CFRelease(cur);
        return 1;
    }

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    const CFIndex n = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < n; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (CGDisplayModeGetWidth(m) != curW || CGDisplayModeGetHeight(m) != curH) continue;
        if (CGDisplayModeGetPixelWidth(m) != curPW || CGDisplayModeGetPixelHeight(m) != curPH) continue;
        const double hz = CGDisplayModeGetRefreshRate(m);
        if (hz < 20.0) continue;
        const double diff = fabs(hz - (double)targetHz);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }

    int rc = 1;
    if (best && bestDiff <= 5.0) {
        CGError err = CGDisplaySetDisplayMode(disp, best, NULL);
        rc = (err == kCGErrorSuccess) ? 0 : (int)err;
    }
    CFRelease(modes);
    CFRelease(cur);
    return rc;
}

static int runSpawn(const char *path, char *const argv[]) {
    pid_t pid = 0;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) return rc;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static void triggerDisplaySleepNow(void) {
    char *argv[] = { (char *)"/usr/bin/pmset", (char *)"displaysleepnow", NULL };
    int rc = runSpawn("/usr/bin/pmset", argv);
    if (rc != 0) {
        fprintf(stderr, "baldur-powerd: pmset displaysleepnow rc=%d\n", rc);
    }
}

static bool getConsoleUid(uid_t *uidOut) {
    uid_t uid = 0;
    gid_t gid = 0;
    CFStringRef user = SCDynamicStoreCopyConsoleUser(NULL, &uid, &gid);
    if (!user) return false;
    bool ok = !CFEqual(user, CFSTR("loginwindow")) && uid >= 500;
    CFRelease(user);
    if (ok && uidOut) *uidOut = uid;
    return ok;
}

static int queryUserDisplayHz(uid_t uid, const char *selfPath) {
    char uidStr[32];
    snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)uid);
    int pfd[2];
    if (pipe(pfd) != 0) return 0;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);

    char *argv[] = {
        (char *)"/bin/launchctl", (char *)"asuser", uidStr,
        (char *)selfPath, (char *)"--get-hz", NULL
    };
    pid_t pid = 0;
    int rc = posix_spawn(&pid, "/bin/launchctl", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);

    int hz = 0;
    if (rc == 0) {
        char buf[64] = {};
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        if (n > 0) hz = atoi(buf);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    close(pfd[0]);
    return (hz >= 30 && hz <= 240) ? hz : 0;
}

static int readKernelDpuHz(void) {
    int hz = 0;
    size_t len = sizeof(hz);
    if (sysctlbyname("hw.baldur_dpu_refresh_hz", &hz, &len, NULL, 0) == 0 && hz >= 30 && hz <= 240) {
        return hz;
    }
    return 0;
}

static void writeKernelDpuHz(int targetHz) {
    int cur = readKernelDpuHz();
    if (cur == targetHz) return;
    int val = targetHz;
    (void)sysctlbyname("hw.baldur_dpu_refresh_hz", NULL, NULL, &val, sizeof(val));
}

static void setUserDisplayHz(uid_t uid, const char *selfPath, int targetHz) {
    if (uid >= 500) {
        char uidStr[32], hzStr[16];
        snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)uid);
        snprintf(hzStr, sizeof(hzStr), "%d", targetHz);
        char *argv[] = {
            (char *)"/bin/launchctl", (char *)"asuser", uidStr,
            (char *)selfPath, (char *)"--set-hz", hzStr, NULL
        };
        (void)runSpawn("/bin/launchctl", argv);
    }
    /* Always ensure kernel DPU13 + IOMFB pacing match targetHz (works on Lock Screen too). */
    writeKernelDpuHz(targetHz);
}

static void *sleepWaitThread(void *) {
    uint64_t seen = 0;
    size_t len = sizeof(seen);
    (void)sysctlbyname("hw.baldur_sleep_req", &seen, &len, NULL, 0);

    while (!gStop) {
        uint64_t next = seen;
        len = sizeof(next);
        int rc = sysctlbyname("hw.baldur_sleep_wait", &next, &len, &seen, sizeof(seen));
        if (gStop) break;
        if (rc != 0) {
            if (errno == EINTR) continue;
            if (errno == ENOENT) {
                /* Older kernel without hw.baldur_sleep_wait; stay quiet until exit. */
                sleep(30);
                continue;
            }
            sleep(1);
            continue;
        }
        if (next != seen) {
            seen = next;
            if ((next & 1ULL) != 0ULL) {
                /* Power button short press: give loginwindow 180ms to process Ctrl+Cmd+Q lock
                 * before blanking the display so the screen never wakes back up on lock-UI draw. */
                usleep(180000);
            }
            triggerDisplaySleepNow();
        }
    }
    return NULL;
}

static int readLowPowerState(int notifyToken) {
    uint64_t st = 0;
    if (notifyToken >= 0 && notify_get_state(notifyToken, &st) == NOTIFY_STATUS_OK && st <= 1) {
        return (int)st;
    }
    int pm = 0;
    size_t len = sizeof(pm);
    if (sysctlbyname("kern.unixnu_power_mode", &pm, &len, NULL, 0) == 0 && pm == 1) {
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--get-hz") == 0) {
            return cmdGetHz();
        }
        if (argc >= 3 && strcmp(argv[1], "--set-hz") == 0) {
            return cmdSetHz(atoi(argv[2]));
        }

        signal(SIGTERM, onSignal);
        signal(SIGINT, onSignal);

        const char *selfPath = (argc > 0 && argv[0] && argv[0][0] == '/')
            ? argv[0] : "/Library/UniXNU/baldur-powerd";

        pthread_t tid;
        if (pthread_create(&tid, NULL, sleepWaitThread, NULL) == 0) {
            pthread_detach(tid);
        }

        __block int savedHz = 165;
        __block int lastLpm = -1;
        __block int lpmToken = -1;

        dispatch_queue_t q = dispatch_queue_create("org.unixnu.baldur-powerd.lpm", DISPATCH_QUEUE_SERIAL);
        void (^applyLpm)(void) = ^{
            if (access("/etc/baldur-no-lpm-hz", F_OK) == 0) return;
            const int lpm = readLowPowerState(lpmToken);
            if (lpm == lastLpm) return;
            uid_t uid = 0;
            bool hasUser = getConsoleUid(&uid);
            if (lpm == 1) {
                int cur = hasUser ? queryUserDisplayHz(uid, selfPath) : 0;
                if (cur <= 0) cur = readKernelDpuHz();
                if (cur > 60) savedHz = cur;
                setUserDisplayHz(hasUser ? uid : 0, selfPath, 60);
            } else if (lastLpm == 1) {
                setUserDisplayHz(hasUser ? uid : 0, selfPath, savedHz > 60 ? savedHz : 165);
            }
            lastLpm = lpm;
        };

        (void)notify_register_dispatch("com.apple.system.lowpowermode", &lpmToken, q, ^(int) {
            /* Give unixnu-power-bridge 150ms to sync kern.unixnu_power_mode. */
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), q, applyLpm);
        });
        int pwrSrcToken = -1;
        (void)notify_register_dispatch("com.apple.system.powersources.source", &pwrSrcToken, q, ^(int) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), q, applyLpm);
        });

        /* Apply initial state shortly after WindowServer/ConsoleUser is ready. */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), q, applyLpm);

        dispatch_main();
    }
    return 0;
}
