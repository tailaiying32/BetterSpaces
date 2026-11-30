// BetterSpaces gesture engine
// Takes over the Space-switch slide when the fingers lift, so macOS has nothing left to
// animate and the new Space takes input as soon as it lands.
// Based in part on InstantSpaceSwitcher (MIT, see LICENSE-InstantSpaceSwitcher.txt).
//
// Simple, unified 3-state design (Idle / Tracking / Springing):
//   - Official Apple WWDC23 Spring.smooth(duration:bounce:0) + WWDC18 velocity handoff
//   - Native Coast Handoff on mid-slide interruption (FIFO release + replayed Began)
//   - Single cumulative strip coordinate (stripPos = anchorPos + touchPos) so chained
//     swipes and mid-slide reversals land at exact 100% with zero leftover distance.
//   - Our own posted events are recognised by their exact timestamp when they come back
//     through the tap, so a real touch can never be mistaken for one of them.
//   - Every event is posted while holding stateLock, so the Dock receives them in the
//     order the state machine decided, whichever thread sent them.

#include "GlideEngine.h"
#include "EventSerialize.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const CGEventField kCGSEventTypeField = (CGEventField)55;
static const CGEventField kCGEventGestureHIDType = (CGEventField)110;
static const CGEventField kCGEventGestureSwipeMotion = (CGEventField)123;
static const CGEventField kCGEventGestureSwipeProgress = (CGEventField)124;
static const CGEventField kCGEventGestureSwipePositionX = (CGEventField)125;
static const CGEventField kCGEventGestureSwipeVelocityX = (CGEventField)129;
static const CGEventField kCGEventGestureSwipeVelocityY = (CGEventField)130;
static const CGEventField kCGEventGesturePhase = (CGEventField)132;
static const CGEventField kCGEventGesturePhaseAlias = (CGEventField)134;
static const CGEventField kCGEventGestureProgressBits = (CGEventField)135;
static const CGEventField kCGEventGestureZoomDeltaY = (CGEventField)138;
static const CGEventField kCGEventSourceUnixProcessIDAlias = (CGEventField)169;

static const uint32_t kIOHIDEventTypeDockSwipe = 23;
static const uint16_t kCGGestureMotionHorizontal = 1;
static const double kSpringSettleFraction = 0.994;
// A new touch that lands with less than this share of a Space left closes the glide outright
static const double kNearlyDoneFraction = 0.05;

typedef uint32_t CGSEventType;
enum {
    kCGSEventGesture = 29,
    kCGSEventDockControl = 30,
};

typedef uint8_t CGSGesturePhase;
enum {
    kCGSGesturePhaseBegan = 1,
    kCGSGesturePhaseChanged = 2,
    kCGSGesturePhaseEnded = 4,
    kCGSGesturePhaseCancelled = 8,
    kCGSGesturePhaseMayBegin = 128,
};

typedef enum {
    SGStateIdle = 0,
    SGStateTracking = 1,  // Fingers down; macOS tracks natively
    SGStateSpringing = 2  // Fingers up; CVDisplayLink drives Apple Smooth spring
} SGState;

typedef int32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
extern CGSConnectionID CGSMainConnectionID(void) __attribute__((weak_import));
extern CGSSpaceID CGSGetActiveSpace(CGSConnectionID connection) __attribute__((weak_import));

typedef struct {
    unsigned int currentIndex;
    unsigned int spaceCount;
    CGDirectDisplayID cgDisplayID;
} SGSpaceInfo;

static os_unfair_lock stateLock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock logLock = OS_UNFAIR_LOCK_INIT;
static CFMachPortRef globalTap = NULL;
static CFRunLoopSourceRef globalSource = NULL;
static pthread_t tapThread;
static bool tapThreadRunning = false;
static CFRunLoopRef tapRunLoop = NULL;
static dispatch_semaphore_t tapReadySem = NULL;

static bool engineEnabled = true;
static bool loggingEnabled = false;
static double configuredSpringDuration = 0.38;
static double hostTickToSec = 0.0;

// Logging & timing
static FILE *logFile = NULL;
static char savedLogPath[512] = {0};
static uint64_t logStartNs = 0;
static uint64_t lastLiftNs = 0;

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void sg_log(const char *fmt, ...) {
    if (!__atomic_load_n(&loggingEnabled, __ATOMIC_RELAXED)) return;
    os_unfair_lock_lock(&logLock);
    if (!loggingEnabled || !logFile) {
        os_unfair_lock_unlock(&logLock);
        return;
    }
    uint64_t now = now_ns();
    if (logStartNs == 0) logStartNs = now;
    fprintf(logFile, "[%9.1fms] ", (double)(now - logStartNs) / 1e6);
    va_list args;
    va_start(args, fmt);
    vfprintf(logFile, fmt, args);
    va_end(args);
    fprintf(logFile, "\n");
    fflush(logFile);
    os_unfair_lock_unlock(&logLock);
}

// Natural scrolling preference
static int naturalScrolling = -1;

static void natural_scrolling_changed(CFNotificationCenterRef center, void *observer,
                                      CFNotificationName name, const void *object,
                                      CFDictionaryRef userInfo) {
    (void)center; (void)observer; (void)name; (void)object; (void)userInfo;
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    naturalScrolling = -1;
}

static double right_swipe_hid_sign(void) {
    if (naturalScrolling < 0) {
        Boolean valid = false;
        Boolean natural = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                          kCFPreferencesAnyApplication, &valid);
        naturalScrolling = (!valid || natural) ? 1 : 0;
    }
    return naturalScrolling ? -1.0 : 1.0;
}

// Recognising our own events. Everything we post comes back through our tap. Each post
// carries a timestamp we picked, so an exact match marks an event as ours. (A shared
// "expect N echoes" counter is not enough: a real touch arriving first uses up a slot,
// slips past the engine, and the Dock then runs two gestures at once.)
#define SG_OWN_TS_SLOTS 128
static os_unfair_lock ownTsLock = OS_UNFAIR_LOCK_INIT;
static uint64_t ownTimestamps[SG_OWN_TS_SLOTS];
static unsigned int ownTsNext = 0;
// Newest timestamp we have posted (guarded by stateLock, like posting itself)
static uint64_t lastPostedTs = 0;

static void remember_own_timestamp(uint64_t ts) {
    os_unfair_lock_lock(&ownTsLock);
    ownTimestamps[ownTsNext] = ts;
    ownTsNext = (ownTsNext + 1) % SG_OWN_TS_SLOTS;
    os_unfair_lock_unlock(&ownTsLock);
}

static bool is_own_timestamp(uint64_t ts) {
    if (ts == 0) return false;
    bool found = false;
    os_unfair_lock_lock(&ownTsLock);
    for (unsigned int i = 0; i < SG_OWN_TS_SLOTS; i++) {
        if (ownTimestamps[i] == ts) {
            found = true;
            break;
        }
    }
    os_unfair_lock_unlock(&ownTsLock);
    return found;
}

// Space inspection (CGS)
static bool extract_space_info(CFDictionaryRef displayDict, CGSSpaceID activeSpace, SGSpaceInfo *out) {
    const void *spacesVal = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesVal || CFGetTypeID(spacesVal) != CFArrayGetTypeID()) return false;

    CGSSpaceID targetSpace = activeSpace;
    const void *curVal = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (curVal && CFGetTypeID(curVal) == CFDictionaryGetTypeID()) {
        CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)curVal, CFSTR("id64"));
        if (idNum && CFGetTypeID(idNum) == CFNumberGetTypeID()) {
            CFNumberGetValue(idNum, kCFNumberSInt64Type, &targetSpace);
        }
    }

    CFArrayRef spaces = (CFArrayRef)spacesVal;
    CFIndex count = CFArrayGetCount(spaces);
    unsigned int total = 0, activeIdx = 0;
    bool found = false;

    for (CFIndex i = 0; i < count; i++) {
        const void *v = CFArrayGetValueAtIndex(spaces, i);
        if (!v || CFGetTypeID(v) != CFDictionaryGetTypeID()) continue;
        CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)v, CFSTR("id64"));
        if (!idNum || CFGetTypeID(idNum) != CFNumberGetTypeID()) continue;
        CGSSpaceID cand = 0;
        if (CFNumberGetValue(idNum, kCFNumberSInt64Type, &cand)) {
            if (!found && cand == targetSpace) {
                activeIdx = total;
                found = true;
            }
            total++;
        }
    }

    if (total == 0 || !found) return false;
    out->spaceCount = total;
    out->currentIndex = activeIdx;
    return true;
}

static bool get_cursor_space_info(SGSpaceInfo *info) {
    if (!info || !&CGSMainConnectionID || !&CGSGetActiveSpace || !&CGSCopyManagedDisplaySpaces) {
        return false;
    }
    memset(info, 0, sizeof(*info));

    CGSConnectionID conn = CGSMainConnectionID();
    if (conn == 0) return false;
    CGSSpaceID activeSpace = CGSGetActiveSpace(conn);
    if (activeSpace == 0) return false;

    CFStringRef displayUUIDStr = NULL;
    CGEventRef tmp = CGEventCreate(NULL);
    if (tmp) {
        CGPoint loc = CGEventGetLocation(tmp);
        CFRelease(tmp);
        CGDirectDisplayID disp = 0;
        uint32_t cnt = 0;
        if (CGGetDisplaysWithPoint(loc, 1, &disp, &cnt) == kCGErrorSuccess && cnt > 0) {
            info->cgDisplayID = disp;
            CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(disp);
            if (uuid) {
                displayUUIDStr = CFUUIDCreateString(NULL, uuid);
                CFRelease(uuid);
            }
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(conn, displayUUIDStr);
    if (!displays && displayUUIDStr) displays = CGSCopyManagedDisplaySpaces(conn, NULL);
    if (!displays) {
        if (displayUUIDStr) CFRelease(displayUUIDStr);
        return false;
    }

    CFDictionaryRef target = NULL, fallback = NULL;
    CFIndex n = CFArrayGetCount(displays);
    for (CFIndex i = 0; i < n; i++) {
        const void *val = CFArrayGetValueAtIndex(displays, i);
        if (!val || CFGetTypeID(val) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef d = (CFDictionaryRef)val;
        if (!fallback) fallback = d;
        if (displayUUIDStr && !target) {
            CFStringRef ident = (CFStringRef)CFDictionaryGetValue(d, CFSTR("Display Identifier"));
            if (ident && CFGetTypeID(ident) == CFStringGetTypeID() && CFEqual(ident, displayUUIDStr)) {
                target = d;
            }
        }
    }

    bool ok = extract_space_info(target ? target : fallback, activeSpace, info);
    if (displayUUIDStr) CFRelease(displayUUIDStr);
    CFRelease(displays);
    return ok;
}

static bool is_overlay_active(void) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!list) return false;
    int l18 = 0, l20 = 0;
    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(d, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("Dock"))) continue;
        int layer = 0;
        CFNumberRef num = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("kCGWindowLayer"));
        if (num) CFNumberGetValue(num, kCFNumberIntType, &layer);
        if (layer == 18) l18++;
        else if (layer == 20) l20++;
    }
    CFRelease(list);
    return l18 > 0 && l20 > 0;
}

static double step_size_for_spaces(unsigned int count) {
    return count <= 1 ? 2.0 : (1.0 + 1.0 / (double)(count - 1));
}

// Synthetic posting. Call with stateLock held: that is what keeps the display-link
// thread's frames and the tap thread's Began/Ended in one ordered stream.
static bool post_dock_swipe_ts(CGSGesturePhase phase,
                               double progress,
                               double velocity_x,
                               double delta_pos_x,
                               uint64_t sender_id,
                               uint16_t flavor,
                               uint32_t swipe_mask,
                               uint64_t ts) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return false;

    if (ts == 0) ts = now_ns();
    if (ts > lastPostedTs) lastPostedTs = ts;
    remember_own_timestamp(ts);
    CGEventSetTimestamp(ev, ts);
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, delta_pos_x);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias, (double)mach_absolute_time());

    float offset = (float)progress;
    uint32_t offsetBits = 0;
    memcpy(&offsetBits, &offset, sizeof(offsetBits));
    CGEventSetIntegerValueField(ev, kCGEventGestureProgressBits, (int64_t)offsetBits);

    if (phase == kCGSGesturePhaseEnded || velocity_x != 0.0) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, velocity_x);
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, 0.0);
    }

    if (sg_requires_event_augmentation()) {
        bool isEnded = (phase == kCGSGesturePhaseEnded);
        CGEventRef aug = sg_augment_dock_swipe_event(ev, sender_id, swipe_mask, flavor,
                                                     isEnded, !isEnded && velocity_x == 0.0);
        CFRelease(ev);
        if (!aug) return false;

        CGEventRef comp = CGEventCreate(NULL);
        if (!comp) {
            CFRelease(aug);
            return false;
        }
        CGEventSetTimestamp(comp, ts);
        CGEventSetIntegerValueField(comp, kCGSEventTypeField, kCGSEventGesture);

        CGEventPost(kCGSessionEventTap, aug);
        CGEventPost(kCGSessionEventTap, comp);
        CFRelease(aug);
        CFRelease(comp);
        return true;
    }

    CGEventPost(kCGSessionEventTap, ev);
    CFRelease(ev);
    return true;
}

static bool post_dock_swipe(CGSGesturePhase phase,
                            double progress,
                            double velocity_x,
                            double delta_pos_x,
                            uint64_t sender_id,
                            uint16_t flavor) {
    return post_dock_swipe_ts(phase, progress, velocity_x, delta_pos_x, sender_id, flavor, 0, 0);
}

// Apple WWDC23 Spring.smooth(duration: d, bounce: 0): critically damped spring
static double spring_pos(double t, double omega, double vNorm) {
    if (t <= 0.0) return 0.0;
    return 1.0 - exp(-omega * t) * (1.0 + (omega - vNorm) * t);
}

static double solve_cutoff(double omega, double vNorm) {
    double lo = 0.0, hi = 12.0 / omega;
    for (int i = 0; i < 24; i++) {
        double mid = 0.5 * (lo + hi);
        if (spring_pos(mid, omega, vNorm) < kSpringSettleFraction) lo = mid;
        else hi = mid;
    }
    return 0.5 * (lo + hi);
}

// Unified gesture + spring state
typedef struct {
    SGState state;
    bool haveSpaceInfo;
    int spaceCount;
    double stepSize;
    double rightSign;
    CGDirectDisplayID displayID;

    // Cumulative strip coordinates (stripPos = anchorPos + touchPos)
    int stripOrigin;        // Space index at stripPos == 0
    double anchorPos;       // Strip position where the current touch's 0.0 began
    double touchPos;        // Current touch's HID swipe_progress (relative to anchorPos)
    double lastCgProg;

    // Chain tracking
    bool afterCoast;
    int targetSpace;

    // Brief landed-Space cache (bridges the ~20ms before CGS updates after SPRING ENDED)
    bool hasLandedCache;
    int landedSpace;
    CFAbsoluteTime landedExpiry;

    // Hardware identity & companion suppression
    uint64_t senderId;
    uint16_t flavor;
    int suppressCompanionCount;
    CFAbsoluteTime suppressCompanionDeadline;

    // Spring parameters
    CVDisplayLinkRef displayLink;
    CGDirectDisplayID linkDisplayID;
    bool pauseQueued;
    bool destinationPosted;
    uint64_t startNs;
    uint64_t startHostTime;
    uint64_t firstOutputHostTime;
    double firstTickOffsetSec;
    double omega;
    double vNorm;
    double cutoffSec;
    double cutoffScale;
    double startTouchPos;
    double targetTouchPos;
    int tickCount;
} SGController;

static SGController ctrl = {0};

static int clamp_space(int idx, int count, bool haveInfo) {
    if (!haveInfo || count <= 0) return idx;
    if (idx < 0) return 0;
    if (idx >= count) return count - 1;
    return idx;
}

// Remembers where a glide landed until macOS reports it (its own answer lags by ~20ms,
// and by about a second after an edge bounce). Call with stateLock held.
static void mark_landed_locked(int space, double seconds) {
    ctrl.hasLandedCache = true;
    ctrl.landedSpace = space;
    ctrl.landedExpiry = CFAbsoluteTimeGetCurrent() + seconds;
}

// The display link runs from the moment fingers land until the engine is idle again.
// Link start, stop and release happen off stateLock: stopping waits for the link's own
// thread, which may itself be waiting on stateLock.
static void pause_display_link_when_idle(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        os_unfair_lock_lock(&stateLock);
        ctrl.pauseQueued = false;
        CVDisplayLinkRef link = (ctrl.state == SGStateIdle) ? ctrl.displayLink : NULL;
        os_unfair_lock_unlock(&stateLock);
        if (!link) return;
        CVDisplayLinkStop(link);

        // Fingers may have landed while it was stopping
        os_unfair_lock_lock(&stateLock);
        bool neededAgain = (ctrl.state != SGStateIdle) && (ctrl.displayLink == link);
        os_unfair_lock_unlock(&stateLock);
        if (neededAgain) CVDisplayLinkStart(link);
    });
}

static void release_display_link_async(CVDisplayLinkRef link) {
    if (!link) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (CVDisplayLinkIsRunning(link)) CVDisplayLinkStop(link);
        CVDisplayLinkRelease(link);
    });
}

static CVReturn display_link_callback(CVDisplayLinkRef link,
                                      const CVTimeStamp *inNow,
                                      const CVTimeStamp *inOutputTime,
                                      CVOptionFlags flagsIn,
                                      CVOptionFlags *flagsOut,
                                      void *context) {
    (void)link; (void)inNow; (void)inOutputTime; (void)flagsIn; (void)flagsOut; (void)context;

    os_unfair_lock_lock(&stateLock);
    if (ctrl.state != SGStateSpringing) {
        // Nothing to draw. Once fully idle, ask (once) for the link to be stopped.
        bool requestPause = (ctrl.state == SGStateIdle) && !ctrl.pauseQueued;
        if (requestPause) ctrl.pauseQueued = true;
        os_unfair_lock_unlock(&stateLock);
        if (requestPause) pause_display_link_when_idle();
        return kCVReturnSuccess;
    }

    if (ctrl.destinationPosted) {
        double targetTouch = ctrl.targetTouchPos;
        double finalStrip = ctrl.anchorPos + targetTouch;
        uint64_t senderId = ctrl.senderId;
        uint16_t flavor = ctrl.flavor;
        uint64_t startNs = ctrl.startNs;
        int ticks = ctrl.tickCount;
        int targetSp = ctrl.targetSpace;
        ctrl.state = SGStateIdle;
        ctrl.destinationPosted = false;
        ctrl.afterCoast = false;
        mark_landed_locked(targetSp, 1.0);
        post_dock_swipe(kCGSGesturePhaseEnded, targetTouch, 0.0, 0.0, senderId, flavor);
        os_unfair_lock_unlock(&stateLock);

        sg_log("SPRING ENDED: landed=space %d touchTgt=%+.4f stripPos=%+.4f ticks=%d elapsed=%.1fms",
               targetSp, targetTouch, finalStrip, ticks, (double)(now_ns() - startNs) / 1e6);
        return kCVReturnSuccess;
    }

    ctrl.tickCount++;
    // Lock spring sampling to the display's exact hardware output presentation timestamp
    // (eliminates OS thread-wakeup jitter between frames).
    double elapsedSec = 0.0;
    if (inOutputTime && inOutputTime->hostTime != 0 && hostTickToSec > 0.0) {
        if (ctrl.firstOutputHostTime == 0) {
            ctrl.firstOutputHostTime = inOutputTime->hostTime;
            uint64_t nowHost = mach_absolute_time();
            double waitSec = (nowHost > ctrl.startHostTime)
                ? (double)(nowHost - ctrl.startHostTime) * hostTickToSec
                : 0.004;
            ctrl.firstTickOffsetSec = fmax(0.002, fmin(0.012, waitSec));
        }
        elapsedSec = ctrl.firstTickOffsetSec +
            (inOutputTime->hostTime > ctrl.firstOutputHostTime
                ? (double)(inOutputTime->hostTime - ctrl.firstOutputHostTime) * hostTickToSec
                : 0.0);
    } else {
        elapsedSec = (double)(now_ns() - ctrl.startNs) / 1e9;
    }

    double targetTouch = ctrl.targetTouchPos;
    uint64_t senderId = ctrl.senderId;
    uint16_t flavor = ctrl.flavor;

    double pos = targetTouch;
    if (elapsedSec >= ctrl.cutoffSec) {
        ctrl.destinationPosted = true;
    } else {
        double u = fmin(1.0, spring_pos(elapsedSec, ctrl.omega, ctrl.vNorm) * ctrl.cutoffScale);
        pos = ctrl.startTouchPos + (targetTouch - ctrl.startTouchPos) * u;
    }

    double delta = pos - ctrl.touchPos;
    ctrl.touchPos = pos;
    post_dock_swipe(kCGSGesturePhaseChanged, pos, 0.0, delta, senderId, flavor);
    os_unfair_lock_unlock(&stateLock);
    return kCVReturnSuccess;
}

// Makes sure a display link for `disp` exists and is running. Only ever called on the tap
// thread. Called when fingers land, so the link is already ticking by the time they lift:
// starting it cold at lift could leave the desktop frozen for ~100ms.
static bool warm_display_link(CGDirectDisplayID disp) {
    uint64_t t0 = now_ns();

    os_unfair_lock_lock(&stateLock);
    CVDisplayLinkRef link = ctrl.displayLink;
    CVDisplayLinkRef stale = NULL;
    if (link && disp != 0 && ctrl.linkDisplayID != disp) {
        stale = link;
        link = NULL;
        ctrl.displayLink = NULL;
        ctrl.linkDisplayID = 0;
    }
    os_unfair_lock_unlock(&stateLock);
    release_display_link_async(stale);

    if (!link) {
        CVReturn err = disp != 0 ? CVDisplayLinkCreateWithCGDisplay(disp, &link) : kCVReturnError;
        if (err != kCVReturnSuccess || !link) err = CVDisplayLinkCreateWithActiveCGDisplays(&link);
        if (err != kCVReturnSuccess || !link) return false;
        CVDisplayLinkSetOutputCallback(link, display_link_callback, NULL);
        os_unfair_lock_lock(&stateLock);
        ctrl.displayLink = link;
        ctrl.linkDisplayID = disp;
        os_unfair_lock_unlock(&stateLock);
    }
    if (!CVDisplayLinkIsRunning(link)) CVDisplayLinkStart(link);

    double tookMs = (double)(now_ns() - t0) / 1e6;
    if (tookMs > 4.0) sg_log("WARN: display link warm-up took %.1fms", tookMs);
    return true;
}

static void start_spring(int targetSpace, double liftVelSigned) {
    os_unfair_lock_lock(&stateLock);

    targetSpace = clamp_space(targetSpace, ctrl.spaceCount, ctrl.haveSpaceInfo);

    // Exact target on macOS's strip, converted into this touch's coordinate frame
    double targetStripPos = ctrl.rightSign * (double)(targetSpace - ctrl.stripOrigin) * ctrl.stepSize;
    double targetTouchPos = targetStripPos - ctrl.anchorPos;
    double startTouchPos = ctrl.touchPos;
    double dist = targetTouchPos - startTouchPos;

    // Scale duration down gently when only a small fraction of a Space remains
    double remFrac = ctrl.stepSize > 0.0 ? fmin(1.0, fabs(dist) / ctrl.stepSize) : 1.0;
    double effDur = configuredSpringDuration;
    if (remFrac < 0.25) {
        effDur = configuredSpringDuration * fmax(0.20, sqrt(remFrac * 4.0));
    }

    double omega = (2.0 * M_PI) / effDur;
    double vNorm = (fabs(dist) > 0.01) ? (liftVelSigned / dist) : 0.0;
    if (vNorm < 0.0) vNorm = 0.0;
    if (vNorm > 0.95 * omega) vNorm = 0.95 * omega;

    double cutoffSec = solve_cutoff(omega, vNorm);
    double valAtCutoff = spring_pos(cutoffSec, omega, vNorm);
    double cutoffScale = valAtCutoff > 0.01 ? (1.0 / valAtCutoff) : 1.0;

    bool alreadyDone = fabs(dist) < 0.03 * ctrl.stepSize;

    ctrl.state = SGStateSpringing;
    ctrl.targetSpace = targetSpace;
    ctrl.destinationPosted = alreadyDone;
    ctrl.startNs = now_ns();
    ctrl.startHostTime = mach_absolute_time();
    ctrl.firstOutputHostTime = 0;
    ctrl.firstTickOffsetSec = 0.0;
    ctrl.omega = omega;
    ctrl.vNorm = vNorm;
    ctrl.cutoffSec = cutoffSec;
    ctrl.cutoffScale = cutoffScale;
    ctrl.startTouchPos = startTouchPos;
    ctrl.targetTouchPos = targetTouchPos;
    ctrl.tickCount = 0;
    uint64_t senderId = ctrl.senderId;
    uint16_t flavor = ctrl.flavor != 0 ? ctrl.flavor : 3;
    CGDirectDisplayID disp = ctrl.displayID;
    double anchorPos = ctrl.anchorPos;
    bool afterCoast = ctrl.afterCoast;
    if (alreadyDone) {
        post_dock_swipe(kCGSGesturePhaseChanged, targetTouchPos, 0.0, targetTouchPos - startTouchPos, senderId, flavor);
    }
    os_unfair_lock_unlock(&stateLock);

    sg_log("SPRING START%s: tgt=space %d anchor=%+.4f touch=%+.4f->%+.4f (stripTgt=%+.4f) dur=%.0fms vel=%+.2f",
           afterCoast ? " (coast)" : "",
           targetSpace, anchorPos, startTouchPos, targetTouchPos, targetStripPos,
           effDur * 1000.0, liftVelSigned);

    // Normally already running since fingers landed
    if (!warm_display_link(disp)) {
        os_unfair_lock_lock(&stateLock);
        ctrl.state = SGStateIdle;
        post_dock_swipe(kCGSGesturePhaseEnded, targetTouchPos, 0.0, 0.0, senderId, flavor);
        os_unfair_lock_unlock(&stateLock);
    }
}

static void abort_spring_if_active(void) {
    os_unfair_lock_lock(&stateLock);
    if (ctrl.state != SGStateSpringing) {
        ctrl.state = SGStateIdle;
        os_unfair_lock_unlock(&stateLock);
        return;
    }
    double target = ctrl.targetTouchPos;
    uint64_t senderId = ctrl.senderId;
    uint16_t flavor = ctrl.flavor != 0 ? ctrl.flavor : 3;
    ctrl.state = SGStateIdle;
    post_dock_swipe(kCGSGesturePhaseChanged, target, 0.0, 0.0, senderId, flavor);
    post_dock_swipe(kCGSGesturePhaseEnded, target, 0.0, 0.0, senderId, flavor);
    os_unfair_lock_unlock(&stateLock);
}

// True while a non-horizontal Dock gesture that began mid-glide is being dropped (tap thread only)
static bool droppingOtherGesture = false;

// Debug trace (tap thread only): what the trackpad reported for a touch it did not read as a
// horizontal swipe. One line when that touch ends, so a swipe that "did nothing" shows up.
static struct {
    uint64_t startNs;
    double sumX, sumY, progress;
    int events;
} otherTrace;

static void trace_other_gesture(CGEventRef event, CGSGesturePhase phase, uint16_t motion, bool dropped) {
    if (!__atomic_load_n(&loggingEnabled, __ATOMIC_RELAXED)) return;
    SGIOHIDSwipeInfo hid = {0};
    sg_parse_iohid_swipe_event(event, &hid);
    if (phase == kCGSGesturePhaseBegan) {
        memset(&otherTrace, 0, sizeof(otherTrace));
        otherTrace.startNs = now_ns();
    }
    otherTrace.sumX += hid.position_x;
    otherTrace.sumY += hid.position_y;
    otherTrace.events++;
    if (hid.swipe_progress != 0.0) otherTrace.progress = hid.swipe_progress;
    if (phase != kCGSGesturePhaseEnded && phase != kCGSGesturePhaseCancelled) return;
    sg_log("OTHER GESTURE %s: motion=%u, %s, lasted=%.0fms events=%d progress=%+.3f moved x=%+.3f y=%+.3f lift vel x=%+.2f y=%+.2f",
           phase == kCGSGesturePhaseEnded ? "ended" : "cancelled", (unsigned)motion,
           dropped ? "dropped" : "left to macOS",
           otherTrace.startNs ? (double)(now_ns() - otherTrace.startNs) / 1e6 : -1.0,
           otherTrace.events, otherTrace.progress, otherTrace.sumX, otherTrace.sumY,
           hid.velocity_x, hid.velocity_y);
}

static CGEventRef eventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)proxy; (void)refcon;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        sg_log("WARN: event tap disabled (%u), re-enabling", (unsigned)type);
        if (globalTap) CGEventTapEnable(globalTap, true);
        return event;
    }

    CGSEventType eventType = (CGSEventType)CGEventGetIntegerValueField(event, kCGSEventTypeField);
    if (eventType != kCGSEventDockControl && eventType != kCGSEventGesture) return event;

    // Our own events (exact timestamp match) and other apps' synthetic ones (non-zero source
    // pid) go straight through. Everything below handles only the user's fingers.
    if (is_own_timestamp(CGEventGetTimestamp(event))) return event;
    if (CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID) != 0) return event;

    os_unfair_lock_lock(&stateLock);
    SGState curState = ctrl.state;
    os_unfair_lock_unlock(&stateLock);

    if (eventType == kCGSEventGesture) {
        if (ctrl.suppressCompanionCount > 0) {
            if (CFAbsoluteTimeGetCurrent() <= ctrl.suppressCompanionDeadline) {
                ctrl.suppressCompanionCount--;
                return NULL;
            }
            ctrl.suppressCompanionCount = 0;
        }
        return event;
    }

    if ((uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType) != kIOHIDEventTypeDockSwipe) {
        return event;
    }

    CGSGesturePhase phase = (CGSGesturePhase)CGEventGetIntegerValueField(event, kCGEventGesturePhase);
    uint16_t motion = (uint16_t)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);

    bool enabled = __atomic_load_n(&engineEnabled, __ATOMIC_RELAXED);
    if (phase == kCGSGesturePhaseMayBegin) {
        if (!(enabled && curState == SGStateSpringing)) return event;
        sg_log("MAYBEGIN held back (touch landed during glide): motion=%u", (unsigned)motion);
        return NULL;
    }

    // Another Dock gesture (Mission Control, a pinch, a resting hand) that starts while a
    // glide is running is dropped whole, from its Began to its Ended. Cutting the glide short
    // for it made the next Space pop into view, and the Dock can't run both at once.
    if (motion != kCGGestureMotionHorizontal) {
        if (phase == kCGSGesturePhaseBegan) {
            droppingOtherGesture = enabled && curState == SGStateSpringing;
            if (droppingOtherGesture) sg_log("DROPPED other gesture during glide: motion=%u", (unsigned)motion);
        }
        trace_other_gesture(event, phase, motion, droppingOtherGesture);
        if (!droppingOtherGesture) return event;
        if (phase == kCGSGesturePhaseEnded || phase == kCGSGesturePhaseCancelled) droppingOtherGesture = false;
        ctrl.suppressCompanionCount = 1;
        ctrl.suppressCompanionDeadline = CFAbsoluteTimeGetCurrent() + 0.05;
        return NULL;
    }

    double cgProg = CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
    double cgVelX = CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);

    SGIOHIDSwipeInfo hid = {0};
    bool parsedHid = sg_parse_iohid_swipe_event(event, &hid);

    if (phase == kCGSGesturePhaseEnded) __atomic_store_n(&lastLiftNs, now_ns(), __ATOMIC_RELAXED);
    if (!enabled) return event;

    switch (phase) {
    case kCGSGesturePhaseBegan: {
        // Decided on the live state, under the lock: a glide can end between the moment this
        // event reached us and now.
        //
        // A new touch lands while the glide is still running. Touch 1 is released and
        // Touch 2's Began is replayed right behind it with a newer timestamp.
        //   - Glide all but done: close it at its exact target, so Touch 2 is an ordinary
        //     fresh swipe from that Space.
        //   - Caught earlier: release the strip where it sits, at zero velocity so macOS
        //     doesn't drift, and carry that offset forward in anchorPos.
        {
            os_unfair_lock_lock(&stateLock);
            if (ctrl.state == SGStateSpringing) {
                double liveTouchPos = ctrl.touchPos;
                uint64_t prevSender = ctrl.senderId;
                uint16_t prevFlavor = ctrl.flavor != 0 ? ctrl.flavor : 3;
                int prevTarget = ctrl.targetSpace;

                bool nearlyDone = fabs(ctrl.targetTouchPos - liveTouchPos) < kNearlyDoneFraction * ctrl.stepSize;
                double releasePos = nearlyDone ? ctrl.targetTouchPos : liveTouchPos;
                if (nearlyDone) {
                    ctrl.stripOrigin = prevTarget;
                    ctrl.anchorPos = 0.0;
                    mark_landed_locked(prevTarget, 1.0);
                } else {
                    ctrl.anchorPos += liveTouchPos;
                }
                double newAnchor = ctrl.anchorPos;

                uint64_t newSender = parsedHid ? hid.sender_id : prevSender;
                uint16_t newFlavor = (parsedHid && hid.gesture_flavor != 0) ? hid.gesture_flavor : prevFlavor;
                uint32_t newMask = parsedHid ? hid.swipe_mask : 0;
                double newTouchPos = parsedHid ? hid.swipe_progress : (ctrl.rightSign * cgProg);

                ctrl.state = SGStateTracking;
                ctrl.afterCoast = !nearlyDone;
                ctrl.senderId = newSender;
                ctrl.flavor = newFlavor;
                ctrl.touchPos = newTouchPos;
                ctrl.lastCgProg = cgProg;

                // Strictly rising timestamps: the Dock drops a Began stamped before the Ended ahead of it
                uint64_t ts = now_ns();
                if (nearlyDone) {
                    post_dock_swipe_ts(kCGSGesturePhaseChanged, releasePos, 0.0, releasePos - liveTouchPos,
                                       prevSender, prevFlavor, 0, ts);
                    ts += 1000;
                }
                post_dock_swipe_ts(kCGSGesturePhaseEnded, releasePos, 0.0, 0.0,
                                   prevSender, prevFlavor, 0, ts);
                post_dock_swipe_ts(kCGSGesturePhaseBegan, newTouchPos, 0.0, newTouchPos,
                                   newSender, newFlavor, newMask, ts + 1000);
                os_unfair_lock_unlock(&stateLock);

                ctrl.suppressCompanionCount = 1;
                ctrl.suppressCompanionDeadline = CFAbsoluteTimeGetCurrent() + 0.05;

                if (nearlyDone) {
                    sg_log("FINISH + NEW SWIPE: closed at space %d (touchPos was %+.4f of %+.4f)",
                           prevTarget, liveTouchPos, releasePos);
                } else {
                    sg_log("COAST HANDOFF: release touchPos=%+.4f vel=0.00 -> newAnchor=%+.4f (prevTgt=space %d)",
                           liveTouchPos, newAnchor, prevTarget);
                }
                return NULL;
            }
            os_unfair_lock_unlock(&stateLock);
        }

        // Fresh swipe from rest
        if (is_overlay_active()) {
            sg_log("PASS (Mission Control is open)");
            return event;
        }
        SGSpaceInfo info = {0};
        bool haveInfo = get_cursor_space_info(&info);

        os_unfair_lock_lock(&stateLock);
        int curIdx = haveInfo ? (int)info.currentIndex : 0;
        if (ctrl.hasLandedCache && CFAbsoluteTimeGetCurrent() < ctrl.landedExpiry) {
            curIdx = ctrl.landedSpace;
        }
        ctrl.state = SGStateTracking;
        ctrl.haveSpaceInfo = haveInfo;
        ctrl.spaceCount = haveInfo ? (int)info.spaceCount : 0;
        ctrl.stepSize = step_size_for_spaces(haveInfo ? info.spaceCount : 0);
        ctrl.rightSign = right_swipe_hid_sign();
        ctrl.displayID = haveInfo ? info.cgDisplayID : 0;
        ctrl.stripOrigin = curIdx;
        ctrl.anchorPos = 0.0;
        ctrl.afterCoast = false;
        ctrl.targetSpace = curIdx;
        ctrl.senderId = parsedHid ? hid.sender_id : 0;
        ctrl.flavor = (parsedHid && hid.gesture_flavor != 0) ? hid.gesture_flavor : 3;
        ctrl.touchPos = parsedHid ? hid.swipe_progress : (ctrl.rightSign * cgProg);
        ctrl.lastCgProg = cgProg;

        // This Began was already on its way when a glide posted its last event, so it carries
        // an older timestamp than that event and the Dock would drop it. Send our own copy
        // with a newer one instead.
        // (An event in flight is at most a few ms old; a bigger gap is not this case.)
        uint64_t eventTs = CGEventGetTimestamp(event);
        double lateByMs = eventTs <= lastPostedTs ? (double)(lastPostedTs - eventTs) / 1e6 : -1.0;
        bool late = lateByMs >= 0.0 && lateByMs < 100.0;
        if (late) {
            post_dock_swipe_ts(kCGSGesturePhaseBegan, ctrl.touchPos, 0.0, ctrl.touchPos,
                               ctrl.senderId, ctrl.flavor, parsedHid ? hid.swipe_mask : 0, 0);
        }
        os_unfair_lock_unlock(&stateLock);

        warm_display_link(haveInfo ? info.cgDisplayID : 0);

        static bool clockChecked = false;
        if (!clockChecked && __atomic_load_n(&loggingEnabled, __ATOMIC_RELAXED)) {
            clockChecked = true;
            sg_log("CLOCK CHECK: a real event's stamp is %.2fms behind our clock",
                   ((double)now_ns() - (double)eventTs) / 1e6);
        }
        if (!late) return event;

        sg_log("LATE BEGAN replayed: stamped %.1fms before our last event", lateByMs);
        ctrl.suppressCompanionCount = 1;
        ctrl.suppressCompanionDeadline = CFAbsoluteTimeGetCurrent() + 0.05;
        return NULL;
    }

    case kCGSGesturePhaseChanged: {
        if (curState == SGStateTracking) {
            os_unfair_lock_lock(&stateLock);
            ctrl.lastCgProg = cgProg;
            if (parsedHid) {
                ctrl.touchPos = hid.swipe_progress;
                if (hid.sender_id != 0) ctrl.senderId = hid.sender_id;
                if (hid.gesture_flavor != 0) ctrl.flavor = hid.gesture_flavor;
            } else {
                ctrl.touchPos = ctrl.rightSign * cgProg;
            }
            os_unfair_lock_unlock(&stateLock);
        }
        return event;
    }

    case kCGSGesturePhaseEnded: {
        if (curState != SGStateTracking) {
            sg_log("PASS (lift of a swipe the engine was not tracking): state=%d cgProg=%+.3f cgVelX=%+.3f",
                   (int)curState, cgProg, cgVelX);
            return event;
        }

        os_unfair_lock_lock(&stateLock);
        double finalCgProg = (cgProg != 0.0) ? cgProg : ctrl.lastCgProg;
        if (parsedHid && hid.swipe_progress != 0.0) ctrl.touchPos = hid.swipe_progress;

        double touchPos = ctrl.touchPos;
        double anchorPos = ctrl.anchorPos;
        double liftVel = parsedHid ? hid.velocity_x : (ctrl.rightSign * cgVelX);
        double stepSize = ctrl.stepSize;
        double rightSign = ctrl.rightSign;
        int stripOrigin = ctrl.stripOrigin;
        int prevTarget = ctrl.targetSpace;
        int spaceCount = ctrl.spaceCount;
        bool haveInfo = ctrl.haveSpaceInfo;
        bool afterCoast = ctrl.afterCoast;
        os_unfair_lock_unlock(&stateLock);

        int targetSpace = stripOrigin;

        if (!afterCoast) {
            double dirSignal = (fabs(cgVelX) > 0.15) ? cgVelX : finalCgProg;
            bool opposing = (finalCgProg * cgVelX < 0.0) && (fabs(cgVelX) > 0.25);
            bool tooWeak = (fabs(finalCgProg) < 0.25) && (fabs(cgVelX) < 0.35);

            if (dirSignal == 0.0 || opposing || tooWeak) {
                sg_log("PASS (cancel): cgProg=%+.3f cgVelX=%+.3f", finalCgProg, cgVelX);
                os_unfair_lock_lock(&stateLock);
                ctrl.state = SGStateIdle;
                os_unfair_lock_unlock(&stateLock);
                return event;
            }

            int stepDir = (dirSignal > 0.0) ? 1 : -1;
            targetSpace = stripOrigin + stepDir;
            if (haveInfo && (targetSpace < 0 || targetSpace >= spaceCount)) {
                sg_log("PASS (edge): space=%d/%d step=%+d", stripOrigin, spaceCount, stepDir);
                os_unfair_lock_lock(&stateLock);
                ctrl.state = SGStateIdle;
                if (ctrl.hasLandedCache) ctrl.landedExpiry = CFAbsoluteTimeGetCurrent() + 1.5;
                os_unfair_lock_unlock(&stateLock);
                return event;
            }
        } else {
            // Unified continuous-strip target calculation after Coast Handoff
            double curStripPos = anchorPos + touchPos;
            double curSpace = (double)stripOrigin + curStripPos / (rightSign * stepSize);
            double velSpaces = liftVel / (rightSign * stepSize);
            double prevStripDir = (double)prevTarget - ((double)stripOrigin + anchorPos / (rightSign * stepSize));
            int prevDir = prevStripDir > 0.01 ? 1 : (prevStripDir < -0.01 ? -1 : 0);

            if (fabs(velSpaces) > 0.35) {
                int flickDir = (velSpaces > 0.0) ? 1 : -1;
                if (flickDir == prevDir) {
                    // Flicked again in the same direction: advance 1 Space past the previous target
                    targetSpace = prevTarget + flickDir;
                } else {
                    // Reversed direction: pick the Space in the new flick direction from curSpace
                    targetSpace = (flickDir > 0)
                        ? ((int)floor(curSpace) + 1)
                        : ((int)ceil(curSpace) - 1);
                }
            } else {
                targetSpace = (int)llround(curSpace);
            }
            targetSpace = clamp_space(targetSpace, spaceCount, haveInfo);

            // If swiping into the outer wall (past Space 0 or last Space), let macOS bounce natively
            bool hittingLeftEdge = haveInfo && targetSpace == 0 && curSpace < 0.0 && velSpaces <= 0.0;
            bool hittingRightEdge = haveInfo && spaceCount > 0 &&
                targetSpace == spaceCount - 1 && curSpace > (double)(spaceCount - 1) && velSpaces >= 0.0;
            if (hittingLeftEdge || hittingRightEdge) {
                sg_log("PASS (coast edge): curSpace=%.2f velSp=%+.2f target=%d", curSpace, velSpaces, targetSpace);
                os_unfair_lock_lock(&stateLock);
                ctrl.state = SGStateIdle;
                ctrl.afterCoast = false;
                mark_landed_locked(targetSpace, 1.5);
                os_unfair_lock_unlock(&stateLock);
                return event;
            }

            sg_log("ENDED (coast): curSpace=%.2f velSp=%+.2f prevTgt=%d -> target=%d",
                   curSpace, velSpaces, prevTarget, targetSpace);
        }

        ctrl.suppressCompanionCount = 1;
        ctrl.suppressCompanionDeadline = CFAbsoluteTimeGetCurrent() + 0.05;
        start_spring(targetSpace, liftVel);
        return NULL;
    }

    case kCGSGesturePhaseCancelled: {
        sg_log("CANCELLED by the trackpad: state=%d cgProg=%+.3f", (int)curState, cgProg);
        if (curState == SGStateTracking) {
            os_unfair_lock_lock(&stateLock);
            ctrl.state = SGStateIdle;
            ctrl.afterCoast = false;
            os_unfair_lock_unlock(&stateLock);
        }
        return event;
    }

    default:
        return event;
    }
}

static void *tap_thread_main(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    CFRunLoopRef rl = CFRunLoopGetCurrent();
    CFRunLoopAddSource(rl, globalSource, kCFRunLoopCommonModes);
    CGEventTapEnable(globalTap, true);

    os_unfair_lock_lock(&stateLock);
    tapRunLoop = rl;
    os_unfair_lock_unlock(&stateLock);

    dispatch_semaphore_signal(tapReadySem);
    CFRunLoopRun();

    CFRunLoopRemoveSource(rl, globalSource, kCFRunLoopCommonModes);
    return NULL;
}

bool sg_init(const char *log_path) {
    if (globalTap) return true;

    if (hostTickToSec == 0.0) {
        mach_timebase_info_data_t tb = {0};
        mach_timebase_info(&tb);
        if (tb.denom > 0) {
            hostTickToSec = (double)tb.numer / ((double)tb.denom * 1e9);
        }
    }

    if (log_path && savedLogPath[0] == '\0') {
        snprintf(savedLogPath, sizeof(savedLogPath), "%s", log_path);
    }

    CGEventMask mask = (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl);
    globalTap = CGEventTapCreate(kCGSessionEventTap,
                                 kCGHeadInsertEventTap,
                                 kCGEventTapOptionDefault,
                                 mask,
                                 eventTapCallback,
                                 NULL);
    if (!globalTap) {
        return false;
    }

    globalSource = CFMachPortCreateRunLoopSource(NULL, globalTap, 0);
    if (!globalSource) {
        CFRelease(globalTap);
        globalTap = NULL;
        return false;
    }

    tapReadySem = dispatch_semaphore_create(0);
    if (pthread_create(&tapThread, NULL, tap_thread_main, NULL) != 0) {
        dispatch_release(tapReadySem);
        tapReadySem = NULL;
        CFRelease(globalSource);
        globalSource = NULL;
        CFRelease(globalTap);
        globalTap = NULL;
        return false;
    }
    tapThreadRunning = true;
    dispatch_semaphore_wait(tapReadySem, DISPATCH_TIME_FOREVER);
    dispatch_release(tapReadySem);
    tapReadySem = NULL;

    naturalScrolling = -1;
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                    &naturalScrolling,
                                    natural_scrolling_changed,
                                    CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                    NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);

    sg_log("INIT OK (BetterSpaces 1.0)");
    return true;
}

void sg_destroy(void) {
    abort_spring_if_active();

    os_unfair_lock_lock(&stateLock);
    CVDisplayLinkRef linkToRelease = ctrl.displayLink;
    ctrl.displayLink = NULL;
    ctrl.linkDisplayID = 0;
    CFRunLoopRef rl = tapRunLoop;
    tapRunLoop = NULL;
    os_unfair_lock_unlock(&stateLock);

    if (linkToRelease) {
        if (CVDisplayLinkIsRunning(linkToRelease)) CVDisplayLinkStop(linkToRelease);
        CVDisplayLinkRelease(linkToRelease);
    }

    if (globalTap) {
        CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                           &naturalScrolling,
                                           CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                           NULL);
        CGEventTapEnable(globalTap, false);
        if (rl) CFRunLoopStop(rl);
        if (tapThreadRunning) {
            pthread_join(tapThread, NULL);
            tapThreadRunning = false;
        }
        if (globalSource) {
            CFRelease(globalSource);
            globalSource = NULL;
        }
        CFRelease(globalTap);
        globalTap = NULL;
    }

    os_unfair_lock_lock(&logLock);
    if (logFile) {
        uint64_t now = now_ns();
        if (logStartNs == 0) logStartNs = now;
        fprintf(logFile, "[%9.1fms] DESTROY: clean shutdown\n", (double)(now - logStartNs) / 1e6);
        fflush(logFile);
        fclose(logFile);
        logFile = NULL;
    }
    os_unfair_lock_unlock(&logLock);
}

bool sg_is_running(void) { return globalTap != NULL; }

void sg_set_enabled(bool enabled) {
    if (!enabled) abort_spring_if_active();
    __atomic_store_n(&engineEnabled, enabled, __ATOMIC_RELAXED);
    sg_log("CONFIG: enabled=%d", enabled ? 1 : 0);
}
bool sg_get_enabled(void) { return __atomic_load_n(&engineEnabled, __ATOMIC_RELAXED); }

void sg_set_spring_duration(double seconds) {
    if (isfinite(seconds) && seconds >= 0.12 && seconds <= 0.80) {
        configuredSpringDuration = seconds;
        sg_log("CONFIG: springDuration=%.0fms", configuredSpringDuration * 1000.0);
    }
}
double sg_get_spring_duration(void) { return configuredSpringDuration; }

void sg_set_logging_enabled(bool enabled) {
    os_unfair_lock_lock(&logLock);
    __atomic_store_n(&loggingEnabled, enabled, __ATOMIC_RELAXED);
    if (enabled && !logFile && savedLogPath[0] != '\0') {
        logFile = fopen(savedLogPath, "w");
        logStartNs = now_ns();
        if (logFile) {
            fprintf(logFile, "[%9.1fms] LOGGING ENABLED (BetterSpaces 1.0, springDur=%.0fms)\n",
                    0.0, configuredSpringDuration * 1000.0);
            fflush(logFile);
        }
    } else if (!enabled && logFile) {
        fclose(logFile);
        logFile = NULL;
    }
    os_unfair_lock_unlock(&logLock);
}
bool sg_get_logging_enabled(void) { return __atomic_load_n(&loggingEnabled, __ATOMIC_RELAXED); }

void sg_notify_active_space_changed(void) {
    os_unfair_lock_lock(&stateLock);
    ctrl.hasLandedCache = false;
    os_unfair_lock_unlock(&stateLock);

    if (!__atomic_load_n(&loggingEnabled, __ATOMIC_RELAXED)) return;

    uint64_t lift = __atomic_load_n(&lastLiftNs, __ATOMIC_RELAXED);
    double sinceLiftMs = lift > 0 ? (double)(now_ns() - lift) / 1e6 : -1.0;
    SGSpaceInfo info = {0};
    if (get_cursor_space_info(&info)) {
        sg_log("NOTIFY: activeSpaceDidChange -> idx=%u/%u (sinceLift=%.1fms)",
               info.currentIndex, info.spaceCount, sinceLiftMs);
    } else {
        sg_log("NOTIFY: activeSpaceDidChange (sinceLift=%.1fms)", sinceLiftMs);
    }
}
