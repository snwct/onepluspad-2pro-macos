// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// sm8750-rotated: automatic display rotation on native macOS for piano (docs/drivers/sensors.md section 5a). A launchd agent
// (org.erhai.sm8750-rotated.plist: the login window's session and each user's, so it acts at the login window too) that
//   reads    Sm8750Sensors' "sm8750-sensors-edge" (its level 4: "top", "left", "bottom", "right", "none"; a number 0..3 is taken
//            too) whenever its "sm8750-sensors-seq" moves, polled every 250 ms only while that can matter (Sm8750Sensors at level 4,
//            the cover not attached; every 5 s while the display sleeps): Sm8750Sensors sets its properties without a notification
//            (sensors.md section 5) and is found by IOKit matching; ErhaiKeyboard's "erhai-keyboard-attached" (0/1) on each
//            kIOMessageServicePropertyChange it sends;
//   decides  AutoRotate.c over SensorsPolicy's ps_rotation_step, the functions the host tests run;
//   rotates  WindowServer's own rotation of the panel's display, the one System Settings > Displays > Rotation sets. No public API
//            sets it (CoreGraphics only reads it: CGDisplayRotation); the setter used is MonitorPanel's (a private framework):
//            +[MPDisplayMgr sharedMgr], -displayWithID:, -[MPDisplay canChangeOrientation], -orientation, -setOrientation:, found by
//            their runtime names and checked against the type encodings they had on macOS 26.6 before any call; if anything differs
//            the agent rotates nothing and says why. Every rotation is read back with the public CGDisplayRotation;
//   tells    ErhaiTouch the rotation shown (its "erhai-touch-rotation" property, TouchRotation.h), never one only asked for.
// Nothing runs unless the kernel boot argument sm8750-rotate is 1 or more (sysctl kern.bootargs):
//   sm8750-rotate=1   observe: inputs and decisions logged, nothing changed
//   sm8750-rotate=2   + WindowServer's rotation
//   sm8750-rotate=3   + ErhaiTouch told
//   sm8750-rotate-map=T,L,B,R   degrees for the top/left/bottom/right edge up (default 0,90,180,270: CGDisplayRotation's sense, 90 = the
//                              panel's left edge up)
//   sm8750-rotate-settle=MS (600), -interval=MS (1000), -detach=MS (1500)   the policy's times (AutoRotate.h)
//   sm8750-rotate-cover=N       2 (default) held at 0 while the cover is attached, 1 turned to 0 at attach only, 0 the cover ignored
//   sm8750-rotate-test=1        the edge from the preference TestEdge instead of Sm8750Sensors (a test of everything but the sensor)
// The user's rotation lock (ErhaiStatus's Lock Rotation sets it the same way): `defaults write org.erhai.sm8750-rotated Locked
// -bool true`, then `notifyutil -p org.erhai.sm8750-rotated.prefs` (or SIGHUP). Command line, for the USB root shell: --probe
// (what it sees; changes nothing), --set DEGREES [--touch] (one rotation, read back), --level N (instead of the boot argument),
// --stderr (the log on stderr too).
// Log: os_log subsystem org.erhai.sm8750-rotated (`log show --last 5m --predicate 'subsystem == "org.erhai.sm8750-rotated"'`).
// Build: tooling/k27/build-sm8750-rotated.sh (the host tests, then arm64, ad-hoc signed by the linker).
#import <Foundation/Foundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "AutoRotate.h"
#include "TouchRotation.h"

#define APP "org.erhai.sm8750-rotated"
#define PREFS_NOTIFICATION APP ".prefs"
#define EDGE_PROPERTY "sm8750-sensors-edge"
#define SEQ_PROPERTY "sm8750-sensors-seq"
#define SENSORS_LEVEL_PROPERTY "sm8750-sensors"
#define COVER_PROPERTY "erhai-keyboard-attached"
#define DISPLAY_POWER_PROPERTY "sm8750-display-power"
#define DISPLAY_MESSAGES_PROPERTY "sm8750-display-power-messages"
#define UA_DOMAIN CFSTR("com.apple.universalaccess")
#define LOGINWINDOW_DOMAIN CFSTR("com.apple.loginwindow")
#define SCREEN_LOCKED_NOTIFICATION CFSTR("com.apple.screenIsLocked")
#define SCREEN_UNLOCKED_NOTIFICATION CFSTR("com.apple.screenIsUnlocked")
#define UA_CHANGED_NOTIFICATION CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")

static os_log_t gLog;
static int gStderr, gLevel, gTestEdges, gRunning;   // gRunning: the agent's loop (not --probe / --set)
static ParAgent gAgent;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    os_log(gLog, "%{public}s", line);
    if (gStderr) fprintf(stderr, "sm8750-rotated: %s\n", line);
}

static uint64_t nowMs(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
}

// ------------------------------------------------------------------------------------------------------------- boot arguments
static char gBootArgs[2048];

static void readBootArgs(void)
{
    size_t n = sizeof gBootArgs - 1;
    if (sysctlbyname("kern.bootargs", gBootArgs, &n, NULL, 0) != 0) n = 0;
    gBootArgs[n < sizeof gBootArgs ? n : sizeof gBootArgs - 1] = 0;
}

// NAME=VALUE (or a bare NAME, "1") from the boot arguments, or NULL.
static const char *bootArg(const char *name, char *out, size_t cap)
{
    const size_t len = strlen(name);
    for (const char *p = gBootArgs; *p;) {
        while (*p == ' ') ++p;
        const char *word = p;
        while (*p && *p != ' ') ++p;
        const size_t n = (size_t)(p - word);
        if (n == len && !strncmp(word, name, len)) {
            snprintf(out, cap, "1");
            return out;
        }
        if (n > len && !strncmp(word, name, len) && word[len] == '=') {
            size_t v = n - len - 1;
            if (v >= cap) v = cap - 1;
            memcpy(out, word + len + 1, v);
            out[v] = 0;
            return out;
        }
    }
    return NULL;
}

static long bootNumber(const char *name, long fallback, long lo, long hi)
{
    char value[64];
    if (!bootArg(name, value, sizeof value)) return fallback;
    char *end = NULL;
    const long n = strtol(value, &end, 0);
    if (end == value) return fallback;
    return n < lo ? lo : n > hi ? hi : n;
}

static void configure(ParConfig *c)
{
    par_defaults(c);
    char map[64];
    if (bootArg("sm8750-rotate-map", map, sizeof map)) {
        int d[4], k = 0;
        for (char *p = map, *end; k < 4; ++k, p = end + 1) {
            d[k] = (int)strtol(p, &end, 10);
            if (end == p || !par_valid_degrees(d[k]) || (k < 3 && *end != ',')) break;
        }
        if (k == 4)
            for (int e = 0; e < 4; ++e) c->rot.degrees[e] = (uint16_t)d[e];
        else
            note("sm8750-rotate-map=%s is not four of 0/90/180/270: the default map", map);
    }
    c->rot.settle_ms = (uint32_t)bootNumber("sm8750-rotate-settle", c->rot.settle_ms, 0, 10000);
    c->rot.min_interval_ms = (uint32_t)bootNumber("sm8750-rotate-interval", c->rot.min_interval_ms, 0, 60000);
    c->detach_hold_ms = (uint32_t)bootNumber("sm8750-rotate-detach", c->detach_hold_ms, 0, 60000);
    c->cover_lock = (int)bootNumber("sm8750-rotate-cover", PAR_LOCK_HOLD, PAR_LOCK_IGNORE, PAR_LOCK_HOLD);
    gTestEdges = gTestEdges || bootNumber("sm8750-rotate-test", 0, 0, 1);
}

// ------------------------------------------------------------------------------------------------------------- the display
static CGDirectDisplayID gDisplayOverride;

static CGDirectDisplayID panelDisplay(void)
{
    if (gDisplayOverride) return gDisplayOverride;
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    if (CGGetOnlineDisplayList(8, ids, &n) != kCGErrorSuccess) n = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (CGDisplayIsBuiltin(ids[i])) return ids[i];
    static int told;
    if (!told++) note("no built-in display among %u online displays: nothing is rotated", n);
    return kCGNullDirectDisplay;
}

static int degreesShown(CGDirectDisplayID d)
{
    if (!d) return -1;
    const int deg = ((int)(CGDisplayRotation(d) + 0.5) % 360 + 360) % 360;
    return par_valid_degrees(deg) ? deg : -1;
}

static int cfBoolOrNumber(CFTypeRef value, int *out)
{
    long n = 0;
    if (!value) return 0;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) { *out = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0; return 1; }
    if (CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)value, kCFNumberLongType, &n)) {
        *out = n != 0 ? 1 : 0;
        return 1;
    }
    return 0;
}

static int sessionBool(CFDictionaryRef s, CFStringRef key)
{
    int v = 0;
    return s && cfBoolOrNumber(CFDictionaryGetValue(s, key), &v) ? v : 0;
}

static int onConsole(void)
{
    CFDictionaryRef s = CGSessionCopyCurrentDictionary();
    static int told;
    if (!s) {
        if (!told++) note("no session dictionary (the login window?): acting as the console's session");
        return 1;
    }
    const int on = sessionBool(s, kCGSessionOnConsoleKey);
    CFRelease(s);
    return on;
}

static void querySession(int *loginWindow, int *screenLocked)
{
    CFDictionaryRef s = CGSessionCopyCurrentDictionary();
    if (!s) {
        *loginWindow = geteuid() == 0 ? 1 : 0;
        *screenLocked = 0;
        return;
    }
    *loginWindow = !sessionBool(s, kCGSessionLoginDoneKey);
    *screenLocked = sessionBool(s, CFSTR("CGSSessionScreenIsLocked"));
    CFRelease(s);
}

// Stock macOS Accessibility Keyboard (Assistive Control.app) reads virtualKeyboardOnOff from com.apple.universalaccess
// (UniversalAccessCore UAVirtualKeyboardIsEnabled). At the login window before erhai-osk has written that domain,
// loginwindow itself reads accessibilitySettings.virtualKeyboardOnOff from /Library/Preferences/com.apple.loginwindow.plist
// (image/seed_settings.py).
static int stockVirtualKeyboardEnabled(int loginWindow)
{
    CFPreferencesAppSynchronize(UA_DOMAIN);
    CFTypeRef v = CFPreferencesCopyAppValue(CFSTR("virtualKeyboardOnOff"), UA_DOMAIN);
    int enabled = 0;
    const int found = cfBoolOrNumber(v, &enabled);
    if (v) CFRelease(v);
    if (found) return enabled;
    if (!loginWindow) return 0;
    CFPreferencesSynchronize(LOGINWINDOW_DOMAIN, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    CFTypeRef settings = CFPreferencesCopyValue(CFSTR("accessibilitySettings"), LOGINWINDOW_DOMAIN,
                                                kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    if (settings) {
        if (CFGetTypeID(settings) == CFDictionaryGetTypeID())
            cfBoolOrNumber(CFDictionaryGetValue((CFDictionaryRef)settings, CFSTR("virtualKeyboardOnOff")), &enabled);
        CFRelease(settings);
    }
    return enabled;
}

// ------------------------------------------------------------------------------------------------------------- WindowServer's rotation
// MonitorPanel (System Settings' display code), by its runtime names; the type encodings are compared without their offsets.
static struct {
    int ready;
    char why[200];
    Class mgr, display;
    SEL shared, withID, can, get, set, sensor;
} gMp;

static int typesAre(Method m, const char *want)
{
    if (!m) return 0;
    const char *t = method_getTypeEncoding(m);
    char s[64];
    size_t k = 0;
    for (; t && *t && k + 1 < sizeof s; ++t)
        if (*t < '0' || *t > '9') s[k++] = *t;
    s[k] = 0;
    return !strcmp(s, want);
}

static void backendInit(void)
{
    if (!dlopen("/System/Library/PrivateFrameworks/MonitorPanel.framework/MonitorPanel", RTLD_LAZY)) {
        snprintf(gMp.why, sizeof gMp.why, "MonitorPanel does not load (%s)", dlerror());
        return;
    }
    gMp.mgr = objc_getClass("MPDisplayMgr");
    gMp.display = objc_getClass("MPDisplay");
    gMp.shared = sel_registerName("sharedMgr");
    gMp.withID = sel_registerName("displayWithID:");
    gMp.can = sel_registerName("canChangeOrientation");
    gMp.get = sel_registerName("orientation");
    gMp.set = sel_registerName("setOrientation:");
    gMp.sensor = sel_registerName("hasRotationSensor");
    const char *missing = !gMp.mgr ? "class MPDisplayMgr" : !gMp.display ? "class MPDisplay"
                        : !typesAre(class_getClassMethod(gMp.mgr, gMp.shared), "@@:") ? "+[MPDisplayMgr sharedMgr] as @@:"
                        : !typesAre(class_getInstanceMethod(gMp.mgr, gMp.withID), "@@:i") ? "-[MPDisplayMgr displayWithID:] as @@:i"
                        : !typesAre(class_getInstanceMethod(gMp.display, gMp.can), "B@:") ? "-[MPDisplay canChangeOrientation] as B@:"
                        : !typesAre(class_getInstanceMethod(gMp.display, gMp.get), "i@:") ? "-[MPDisplay orientation] as i@:"
                        : !typesAre(class_getInstanceMethod(gMp.display, gMp.set), "v@:i") ? "-[MPDisplay setOrientation:] as v@:i"
                        : NULL;
    if (missing) {
        snprintf(gMp.why, sizeof gMp.why, "MonitorPanel has no %s (another macOS build?): no rotation", missing);
        return;
    }
    gMp.ready = 1;
    snprintf(gMp.why, sizeof gMp.why, "MonitorPanel MPDisplay -setOrientation:");
}

static id mpDisplay(CGDirectDisplayID d)
{
    if (!gMp.ready) return nil;
    id mgr = ((id (*)(Class, SEL))objc_msgSend)(gMp.mgr, gMp.shared);
    return mgr ? ((id (*)(id, SEL, int))objc_msgSend)(mgr, gMp.withID, (int)d) : nil;
}

static int mpBool(id display, SEL sel, int fallback)
{
    if (!display || !class_getInstanceMethod(object_getClass(display), sel) ||
        !typesAre(class_getInstanceMethod(object_getClass(display), sel), "B@:"))
        return fallback;
    return ((BOOL (*)(id, SEL))objc_msgSend)(display, sel) ? 1 : 0;
}

static int applyRotation(CGDirectDisplayID d, int degrees, char *why, size_t cap)
{
    if (!gMp.ready) {
        snprintf(why, cap, "%s", gMp.why);
        return 0;
    }
    id display = mpDisplay(d);
    if (!display) {
        snprintf(why, cap, "MonitorPanel has no display %#x", d);
        return 0;
    }
    if (!mpBool(display, gMp.can, 0)) {
        snprintf(why, cap, "WindowServer offers no rotation for display %#x (canChangeOrientation NO)", d);
        return 0;
    }
    ((void (*)(id, SEL, int))objc_msgSend)(display, gMp.set, degrees);
    snprintf(why, cap, "asked");
    return 1;
}

// ------------------------------------------------------------------------------------------------------------- the drivers
typedef struct {
    const char *cls;
    io_service_t service;
    io_object_t interest;
    io_iterator_t matching;
} Watched;
static Watched gSensors = {"Sm8750Sensors", 0, 0, 0}, gKeyboard = {"ErhaiKeyboard", 0, 0, 0},
               gTouch = {"ErhaiTouchHID", 0, 0, 0}, gDisplay = {"NativeGopDisplay", 0, 0, 0};
static IONotificationPortRef gPort;

static int readNumber(io_service_t s, const char *key, long *out)
{
    if (!s) return 0;
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0) : NULL;
    int ok = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) ok = CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, out);
    else if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) *out = CFBooleanGetValue((CFBooleanRef)v), ok = 1;
    if (v) CFRelease(v);
    if (k) CFRelease(k);
    return ok;
}

// ErhaiTouch told the rotation shown. Three failures in a row (no ErhaiTouch, or one without the property: kIOReturnUnsupported) end
// the retries until the rotation changes again, so a missing driver costs no wake-ups.
// Sm8750Sensors' edge: its name (ps_edge_name) or, from an earlier draft, the number; anything else is none.
static int readEdge(io_service_t s)
{
    if (!s) return PS_EDGE_NONE;
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR(EDGE_PROPERTY), kCFAllocatorDefault, 0);
    int edge = PS_EDGE_NONE;
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
        char name[16];
        if (CFStringGetCString((CFStringRef)v, name, sizeof name, kCFStringEncodingUTF8))
            for (int e = PS_EDGE_TOP; e <= PS_EDGE_RIGHT; ++e)
                if (!strcmp(name, ps_edge_name(e))) edge = e;
    } else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        long n = -1;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n) && n >= PS_EDGE_TOP && n <= PS_EDGE_RIGHT) edge = (int)n;
    }
    if (v) CFRelease(v);
    return edge;
}

static int pushTouch(int degrees)
{
    static int failures, failedDegrees = -1;
    if (degrees != failedDegrees) failures = 0;
    kern_return_t kr = KERN_FAILURE;
    if (gTouch.service) {
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &degrees);
        kr = IORegistryEntrySetCFProperty(gTouch.service, CFSTR(PAT_PROPERTY), n);
        CFRelease(n);
    }
    if (kr == KERN_SUCCESS) {
        note("ErhaiTouch told %d degrees: taken", degrees);
        failures = 0;
        return 1;
    }
    failedDegrees = degrees;
    if (++failures < 3) {
        note("ErhaiTouch told %d degrees: %s (%#x)", degrees, gTouch.service ? "REFUSED" : "not found", kr);
        return 0;
    }
    if (failures == 3) note("ErhaiTouch did not take %d degrees three times: not told again until the rotation changes", degrees);
    return 1;
}

// ------------------------------------------------------------------------------------------------------------- the policy
static CFRunLoopTimerRef gTimer, gSensorsTimer;
static long gSensorsSeq = -1;
static int gInPolicy, gAgain, gNeedPrefs, gNeedInputs, gNeedSensors;
static int gLastShown = -2, gLastWant = -2, gLastEdge = -2, gLastCover = -2, gLastHold = -2;
static const char *gLastWhy;

static void reloadPrefs(void);
static void readInputs(void);
static void sensorsTick(void);

// Single display-awake source: on tablets with NativeGopDisplay publishing sm8750-display-power, read the exact property
// whose kIOMessageServicePropertyChange wakes interest() (so the notification can never precede the predicate); fall back
// to CoreGraphics' CGDisplayIsAsleep when NativeGopDisplay or its property is absent.
static int displayAwake(CGDirectDisplayID d)
{
    if (!d) return 0;
    long pwr = 0;
    if (gDisplay.service && readNumber(gDisplay.service, DISPLAY_POWER_PROPERTY, &pwr)) return pwr != 0;
    return !CGDisplayIsAsleep(d);
}

static const char *coverName(int c)
{
    return c == PAR_COVER_ATTACHED ? "attached" : c == PAR_COVER_DETACHED ? "detached" : "unknown (no ErhaiKeyboard)";
}

static void schedule(uint64_t deadline)
{
    if (!gTimer) return;
    const uint64_t now = nowMs();
    const double in = !deadline ? 1e9 : deadline <= now ? 0.001 : (double)(deadline - now) / 1000.0;
    CFRunLoopTimerSetNextFireDate(gTimer, CFAbsoluteTimeGetCurrent() + in);
}

static void runPolicy(void)
{
    if (gInPolicy) {
        gAgain = 1;
        return;
    }
    gInPolicy = 1;
    uint64_t lastNow = nowMs();
    int lastCan = 0;
    for (int pass = 0; pass < 6; ++pass) {
        gAgain = 0;
        if (gNeedPrefs) {
            gNeedPrefs = 0;
            reloadPrefs();
        }
        if (gNeedInputs) {
            gNeedInputs = 0;
            readInputs();
        }
        const CGDirectDisplayID display = panelDisplay();
        const int shown = degreesShown(display);
        const uint64_t now = nowMs();
        lastNow = now;
        if (shown != gLastShown) {
            note("display %#x shows %d degrees", display, shown);
            gLastShown = shown;
        }
        if (shown >= 0) par_observed(&gAgent, shown, now);
        const int can = gLevel >= 2 && gMp.ready && displayAwake(display) && onConsole();
        lastCan = can;
        const ParDecision d = par_step(&gAgent, now, can);
        if (d.want != gLastWant || d.why != gLastWhy) {
            if (d.want >= 0) note("wants %d degrees: %s%s", d.want, d.why, d.apply < 0 && gLevel < 2 ? " (observing only)" : "");
            else note("%s", d.why);
            gLastWant = d.want;
            gLastWhy = d.why;
        }
        if (d.apply >= 0) {
            char why[240];
            const int ok = applyRotation(display, d.apply, why, sizeof why);
            note("rotate %d -> %d degrees: %s", shown, d.apply, why);
            lastNow = nowMs();
            par_applied(&gAgent, d.apply, ok, lastNow);
            continue;
        }
        if (d.touch >= 0) {
            const int ok = gLevel >= 3 ? pushTouch(d.touch) : 1;
            lastNow = nowMs();
            par_touch_done(&gAgent, d.touch, ok, lastNow);
            continue;
        }
        if (!gAgain) break;
    }
    gInPolicy = 0;
    schedule(par_next_deadline(&gAgent, lastNow, lastCan));
    if (gNeedSensors) {
        gNeedSensors = 0;
        sensorsTick();
    }
}

static void refreshPolicy(int prefs, int inputs, int sensors)
{
    if (prefs) gNeedPrefs = 1;
    if (inputs) gNeedInputs = 1;
    if (sensors) gNeedSensors = 1;
    runPolicy();
}

static void readInputs(void)
{
    const uint64_t now = nowMs();
    long v = -1;
    int edge = PS_EDGE_NONE;
    if (gTestEdges) {
        CFPreferencesAppSynchronize(CFSTR(APP));
        Boolean valid = false;
        const CFIndex e = CFPreferencesGetAppIntegerValue(CFSTR("TestEdge"), CFSTR(APP), &valid);
        edge = valid && e >= PS_EDGE_TOP && e <= PS_EDGE_RIGHT ? (int)e : PS_EDGE_NONE;
    } else if (gSensors.service && readNumber(gSensors.service, SENSORS_LEVEL_PROPERTY, &v) && v >= 4) {
        edge = readEdge(gSensors.service);
    }
    int cover = PAR_COVER_UNKNOWN;
    if (readNumber(gKeyboard.service, COVER_PROPERTY, &v)) cover = v ? PAR_COVER_ATTACHED : PAR_COVER_DETACHED;
    if (edge != gLastEdge) {
        note("edge up: %s%s", ps_edge_name(edge), gTestEdges ? " (test preference)" : gSensors.service ? "" : " (no Sm8750Sensors)");
        gLastEdge = edge;
    }
    if (cover != gLastCover) {
        note("keyboard cover %s", coverName(cover));
        gLastCover = cover;
        if (gSensorsTimer) CFRunLoopTimerSetNextFireDate(gSensorsTimer, CFAbsoluteTimeGetCurrent());   // polling starts or stops
    }
    int loginWindow = 0, screenLocked = 0;
    querySession(&loginWindow, &screenLocked);
    const int stockOsk = (loginWindow || screenLocked) ? stockVirtualKeyboardEnabled(loginWindow) : 0;
    const int hold = (loginWindow || screenLocked) && stockOsk;
    if (hold != gLastHold) {
        note("landscape hold %s (loginWindow=%d screenLocked=%d stockOsk=%d)",
             hold ? "on" : "off", loginWindow, screenLocked, stockOsk);
        gLastHold = hold;
        if (gSensorsTimer) CFRunLoopTimerSetNextFireDate(gSensorsTimer, CFAbsoluteTimeGetCurrent());
    }
    par_cover(&gAgent, cover, now);
    par_edge(&gAgent, edge, now);
    par_landscape_hold(&gAgent, hold);
}

// Sm8750Sensors' properties come without a notification: its sequence every 250 ms while an edge can matter (level 4, the cover not
// attached, not held at 0 for stock OSK, the display awake; every 5 s while it sleeps), never otherwise. Sm8750Sensors itself is found
// by its matching notification.
static void sensorsTick(void)
{
    double next = 0;
    long level = 0, seq = -1;
    const int wanted = gRunning && !gTestEdges && gSensors.service && readNumber(gSensors.service, SENSORS_LEVEL_PROPERTY, &level) &&
                       level >= 4 && gLastCover != PAR_COVER_ATTACHED && !gLastHold;
    if (wanted) {
        const CGDirectDisplayID d = panelDisplay();
        next = d && !displayAwake(d) ? 5 : 0.25;
        if (readNumber(gSensors.service, SEQ_PROPERTY, &seq) && seq != gSensorsSeq) {
            gSensorsSeq = seq;
            refreshPolicy(0, 1, 0);
        }
    }
    if (gSensorsTimer) CFRunLoopTimerSetNextFireDate(gSensorsTimer, CFAbsoluteTimeGetCurrent() + (next > 0 ? next : 1e9));
}

static void reloadPrefs(void)
{
    CFPreferencesAppSynchronize(CFSTR(APP));
    Boolean valid = false;
    const int locked = CFPreferencesGetAppBooleanValue(CFSTR("Locked"), CFSTR(APP), &valid) && valid;
    if (locked != gAgent.locked) note("rotation lock %s", locked ? "on" : "off");
    par_lock(&gAgent, locked);
}

static void interest(void *ctx, io_service_t service, natural_t type, void *argument)
{
    (void)argument;
    Watched *w = ctx;
    if (!w->service || !IOObjectIsEqualTo(service, w->service)) return;
    if (type == kIOMessageServiceIsTerminated) {
        note("%s went away", w->cls);
        if (w->interest) IOObjectRelease(w->interest);
        IOObjectRelease(w->service);
        w->interest = w->service = 0;
    }
    if (gRunning && (type == kIOMessageServicePropertyChange || type == kIOMessageServiceIsTerminated))
        refreshPolicy(0, 1, (w == &gSensors && type == kIOMessageServiceIsTerminated) || w == &gDisplay);
}

static void adoptService(Watched *w, io_service_t s)
{
    if (w->service) {
        long cur = 0, cand = 0;
        const int replace = w == &gDisplay &&
                            !(readNumber(w->service, DISPLAY_MESSAGES_PROPERTY, &cur) && cur) &&
                            (readNumber(s, DISPLAY_MESSAGES_PROPERTY, &cand) && cand);
        if (!replace) {
            IOObjectRelease(s);
            return;
        }
        if (w->interest) IOObjectRelease(w->interest);
        IOObjectRelease(w->service);
        w->interest = w->service = 0;
    }
    w->service = s;
    if (w != &gTouch) IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, interest, w, &w->interest);
    note("found %s", w->cls);
}

static void matched(void *ctx, io_iterator_t iterator)
{
    Watched *w = ctx;
    for (io_service_t s; (s = IOIteratorNext(iterator));) adoptService(w, s);
    if (gRunning) refreshPolicy(0, 1, w == &gSensors || w == &gDisplay);
}

static void watch(Watched *w)
{
    if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, IOServiceMatching(w->cls), matched, w, &w->matching) ==
        KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(w->matching));) adoptService(w, s);   // arms the notification and takes what is there now
    }
}

static void reconfigured(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *ctx)
{
    (void)display;
    (void)ctx;
    if (!(flags & kCGDisplayBeginConfigurationFlag)) refreshPolicy(0, 1, 1);
}

static void distributedChanged(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                               const void *object, CFDictionaryRef userInfo)
{
    (void)center; (void)observer; (void)name; (void)object; (void)userInfo;
    if (gRunning) refreshPolicy(0, 1, 0);
}

// ------------------------------------------------------------------------------------------------------------- one-shot modes
static void probe(void)
{
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    if (CGGetOnlineDisplayList(8, ids, &n) != kCGErrorSuccess) n = 0;
    printf("sm8750-rotated --probe: level %d (boot arguments: sm8750-rotate=%ld), test edges %d\n", gLevel, bootNumber("sm8750-rotate", 0, 0, 3),
           gTestEdges);
    for (uint32_t i = 0; i < n; ++i) {
        const CGRect b = CGDisplayBounds(ids[i]);
        printf("  display %#x: vendor %#x model %#x%s, %.0fx%.0f points, rotation %.0f degrees, %s%s\n", ids[i], CGDisplayVendorNumber(ids[i]),
               CGDisplayModelNumber(ids[i]),
               CGDisplayIsBuiltin(ids[i]) ? " (built in)" : "",
               b.size.width, b.size.height, CGDisplayRotation(ids[i]), CGDisplayIsAsleep(ids[i]) ? "asleep" : "awake",
               ids[i] == CGMainDisplayID() ? ", main" : "");
    }
    const CGDirectDisplayID d = panelDisplay();
    printf("  panel display: %#x\n  backend: %s\n", d, gMp.why);
    if (gMp.ready) {
        id display = mpDisplay(d);
        printf("  MPDisplay for %#x: %s; canChangeOrientation %d, orientation %d, hasRotationSensor %d\n", d, display ? "found" : "NONE",
               mpBool(display, gMp.can, -1),
               display ? ((int (*)(id, SEL))objc_msgSend)(display, gMp.get) : -1, mpBool(display, gMp.sensor, -1));
    }
    long v = -1;
    long level = 0, seq = -1;
    printf("  Sm8750Sensors: %s, level %ld, %s %s, %s %ld\n", gSensors.service ? "found" : "not found",
           readNumber(gSensors.service, SENSORS_LEVEL_PROPERTY, &level) ? level : 0L, EDGE_PROPERTY,
           ps_edge_name(readEdge(gSensors.service)), SEQ_PROPERTY, readNumber(gSensors.service, SEQ_PROPERTY, &seq) ? seq : -1L);
    printf("  ErhaiKeyboard: %s, %s %s\n", gKeyboard.service ? "found" : "not found", COVER_PROPERTY,
           readNumber(gKeyboard.service, COVER_PROPERTY, &v) ? (v ? "1 (attached)" : "0 (detached)") : "absent");
    printf("  ErhaiTouch: %s, %s %s\n", gTouch.service ? "found" : "not found", PAT_PROPERTY,
           readNumber(gTouch.service, PAT_PROPERTY, &v) ? (v == 0 ? "0" : v == 90 ? "90" : v == 180 ? "180" : v == 270 ? "270" : "?") : "absent");
    printf("  NativeGopDisplay: %s, %s %s\n", gDisplay.service ? "found" : "not found", DISPLAY_POWER_PROPERTY,
           readNumber(gDisplay.service, DISPLAY_POWER_PROPERTY, &v) ? (v ? "1 (on)" : "0 (off)") : "absent");
    int loginWindow = 0, screenLocked = 0;
    querySession(&loginWindow, &screenLocked);
    const int stockOsk = stockVirtualKeyboardEnabled(loginWindow);
    const int hold = (loginWindow || screenLocked) && stockOsk;
    printf("  session on the console: %d; login window: %d; screen locked: %d; stock OSK: %d; landscape hold: %d; "
           "rotation lock (preference Locked): %d\n",
           onConsole(), loginWindow, screenLocked, stockOsk, hold, gAgent.locked);
}

static int setOnce(int degrees, int touch)
{
    const CGDirectDisplayID d = panelDisplay();
    char why[240];
    const int before = degreesShown(d);
    if (!applyRotation(d, degrees, why, sizeof why)) {
        printf("sm8750-rotated --set %d: display %#x at %d degrees: NOT asked: %s\n", degrees, d, before, why);
        return 1;
    }
    int shown = before;
    for (int i = 0; i < 30 && shown != degrees; ++i) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
        shown = degreesShown(d);
    }
    printf("sm8750-rotated --set %d: display %#x %d -> %d degrees: %s\n", degrees, d, before, shown, shown == degrees ? "shown" : "NOT shown in 3 s");
    if (touch) pushTouch(shown);
    return shown == degrees ? 0 : 1;
}

// ------------------------------------------------------------------------------------------------------------- main
int main(int argc, char **argv)
{
    @autoreleasepool {
        gLog = os_log_create(APP, "agent");
        int doProbe = 0, set = -1, touch = 0, level = -1;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--probe")) doProbe = 1;
            else if (!strcmp(argv[i], "--set") && i + 1 < argc) set = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--touch")) touch = 1;
            else if (!strcmp(argv[i], "--level") && i + 1 < argc) level = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--display") && i + 1 < argc) gDisplayOverride = (CGDirectDisplayID)strtoul(argv[++i], NULL, 0);
            else if (!strcmp(argv[i], "--test-edges")) gTestEdges = 1;
            else if (!strcmp(argv[i], "--stderr")) gStderr = 1;
            else {
                fprintf(stderr, "usage: sm8750-rotated [--probe | --set DEGREES [--touch]] [--level N] [--display ID] [--test-edges] [--stderr]\n");
                return 2;
            }
        }
        readBootArgs();
        gLevel = level >= 0 ? (level > 3 ? 3 : level) : (int)bootNumber("sm8750-rotate", 0, 0, 3);
        ParConfig config;
        configure(&config);
        par_init(&gAgent, &config);
        backendInit();
        gPort = IONotificationPortCreate(kIOMainPortDefault);
        CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(gPort), kCFRunLoopDefaultMode);
        watch(&gSensors);
        watch(&gKeyboard);
        watch(&gTouch);
        watch(&gDisplay);
        reloadPrefs();
        if (doProbe) {
            probe();
            return 0;
        }
        if (set >= 0) {
            if (!par_valid_degrees(set)) {
                fprintf(stderr, "sm8750-rotated: --set takes 0, 90, 180 or 270\n");
                return 2;
            }
            return setOnce(set, touch);
        }
        if (!gLevel) {
            note("sm8750-rotate is 0 or absent: not running");
            return 0;
        }
        const CGDirectDisplayID d = panelDisplay();
        id display = mpDisplay(d);
        note("start: level %d (%s), map %u/%u/%u/%u, settle %u ms, interval %u ms, detach hold %u ms, cover %s; display %#x (vendor %#x "
             "model %#x) at %d degrees; backend %s (canChangeOrientation %d, hasRotationSensor %d)%s",
             gLevel, gLevel == 1 ? "observe" : gLevel == 2 ? "rotate" : "rotate + touch", (unsigned)config.rot.degrees[0],
             (unsigned)config.rot.degrees[1], (unsigned)config.rot.degrees[2], (unsigned)config.rot.degrees[3], config.rot.settle_ms, config.rot.min_interval_ms, config.detach_hold_ms,
             config.cover_lock == PAR_LOCK_HOLD ? "held at 0 while attached" : config.cover_lock == PAR_LOCK_AT_ATTACH ? "0 at attach" : "ignored",
             d, CGDisplayVendorNumber(d), CGDisplayModelNumber(d), degreesShown(d), gMp.why, mpBool(display, gMp.can, -1),
             mpBool(display, gMp.sensor, -1), gTestEdges ? "; edges from the test preference TestEdge" : "");
        gTimer = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, ^(CFRunLoopTimerRef t) {
            (void)t;
            runPolicy();
        });
        CFRunLoopAddTimer(CFRunLoopGetMain(), gTimer, kCFRunLoopDefaultMode);
        gSensorsTimer = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, ^(CFRunLoopTimerRef t) {
            (void)t;
            sensorsTick();
        });
        CFRunLoopAddTimer(CFRunLoopGetMain(), gSensorsTimer, kCFRunLoopDefaultMode);
        CGDisplayRegisterReconfigurationCallback(reconfigured, NULL);
        signal(SIGHUP, SIG_IGN);
        dispatch_source_t hup = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGHUP, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(hup, ^{
            refreshPolicy(1, 1, 0);
        });
        dispatch_resume(hup);
        int token = 0, sessionTokens[2] = {0};
        notify_register_dispatch(PREFS_NOTIFICATION, &token, dispatch_get_main_queue(), ^(int t) {
            (void)t;
            refreshPolicy(1, 1, 0);
        });
        static const char *const sessionNotifs[2] = {kCGNotifyGUIConsoleSessionChanged, kCGNotifyGUISessionUserChanged};
        for (size_t i = 0; i < 2; ++i)
            notify_register_dispatch(sessionNotifs[i], &sessionTokens[i], dispatch_get_main_queue(), ^(int t) {
                (void)t;
                refreshPolicy(0, 1, 1);
            });
        CFNotificationCenterRef dist = CFNotificationCenterGetDistributedCenter();
        CFStringRef const distNotifs[3] = {SCREEN_LOCKED_NOTIFICATION, SCREEN_UNLOCKED_NOTIFICATION, UA_CHANGED_NOTIFICATION};
        for (size_t i = 0; dist && i < 3; ++i)
            CFNotificationCenterAddObserver(dist, NULL, distributedChanged, distNotifs[i],
                                            NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        gRunning = 1;
        readInputs();
        runPolicy();
        sensorsTick();
        CFRunLoopRun();
    }
    return 0;
}
