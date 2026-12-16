// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
namespace erhaiwire {
// Bounded idle watchdog when TLMM SPI 208 interrupts are armed (matches
// Sm8750Irq.h wakeLogMs / ErhaiPenCharger.cpp kIdleWaitMs = 60 s).
constexpr unsigned kIdleWatchdogMs = 60000u;
// Linux oneplus-pogo-keyboard.c POGO_KB_GRACE_MS and POGO_KB_SILENCE_MS.
constexpr unsigned kPowerGraceMs = 2000u;
constexpr unsigned kSilenceTimeoutMs = 500u;
// Fallback poll cap while powered when TLMM hall_gpio IRQ is unavailable.
constexpr unsigned kAttachedPollMs = 50u;
// Caps Lock heartbeat mismatch retry period (ErhaiKeyboard.cpp).
constexpr unsigned kLedRetryMs = 1000u;

// Combines live pogo attach state with an optional development-only override (-1 hardware, 0 detached, 1 attached).
struct AttachState {
    bool hardware = false;
    int overrideState = -1;
    bool publishedKnown = false;
    bool published = false;

    bool effective() const { return overrideState >= 0 ? (overrideState != 0) : hardware; }

    bool setHardware(bool attached) {
        hardware = attached;
        return consumeChange();
    }

    bool setOverride(int sim) {
        if (sim < -1 || sim > 1) return false;
        overrideState = sim;
        return true;
    }

    bool consumeChange() {
        const bool now = effective();
        if (publishedKnown && now == published) return false;
        publishedKnown = true;
        published = now;
        return true;
    }
};

// Supply-off attach sensing on the line the cover pulls low, with the sample counts and periods of the Linux driver
// (oneplus-pogo-keyboard.c POGO_KB_DETECT_*, POGO_KB_RECHECK_*, after the vendor's pogo_keyboard).
// A connection that failed on our side waits for new evidence: the cover taken off, or a hall change.
struct AttachSense {
    enum Event { none, attach, detach };
    bool recheck = false, blocked = false;
    unsigned lows = 0, highs = 0;
    unsigned periodMs() const { return recheck ? 50 : 20; }
    // Steady-state detached or steady-state blocked: no debounce transition is in progress,
    // so an IRQ-armed driver can sleep on the long watchdog until a detect/hall edge fires.
    bool steadyIdle() const {
        return (!recheck && lows == 0 && highs >= 3u) || (blocked && lows >= 12u);
    }
    unsigned waitMs(bool irqLive) const {
        return (irqLive && steadyIdle()) ? kIdleWatchdogMs : periodMs();
    }
    Event sample(bool low) {
        if (low) {
            highs = 0;
            if (lows < 12) ++lows;
        } else {
            lows = 0;
            if (highs < 20) ++highs;
            if (highs >= (recheck ? 20u : 3u)) {
                recheck = blocked = false;
                return detach;
            }
        }
        return !blocked && lows >= (recheck ? 12u : 6u) ? attach : none;
    }
    void reset() { recheck = false; lows = highs = 0; }
    void poweredOff() { recheck = true; lows = highs = 0; }
    void failed() { poweredOff(); blocked = true; }
    void evidence() { blocked = false; }
};

// Compute the worker wait timeout (ms) while the cover supply is on.
// With TLMM hall IRQ live, sleep until the silence disconnect deadline (or pending
// Caps Lock retry); without IRQ, cap at kAttachedPollMs (50 ms) to poll hall_gpio.
inline unsigned attachedWaitMs(uint64_t now, uint64_t poweredAt, uint64_t lastRx,
                               bool ledRetryPending, uint64_t lastLed, bool irqLive)
{
    const uint64_t graceEnd = poweredAt + kPowerGraceMs;
    const uint64_t silenceEnd = lastRx + kSilenceTimeoutMs;
    uint64_t target = graceEnd > silenceEnd ? graceEnd : silenceEnd;
    if (ledRetryPending) {
        const uint64_t ledEnd = lastLed + kLedRetryMs;
        if (ledEnd < target) target = ledEnd;
    }
    if (target <= now) return 1u;
    const uint64_t diff = target - now;
    unsigned wait = diff > kIdleWatchdogMs ? kIdleWatchdogMs : unsigned(diff);
    if (!irqLive && wait > kAttachedPollMs) wait = kAttachedPollMs;
    return wait ? wait : 1u;
}

// Tracks arm/mask state for detect_pin (armed only while unpowered because it
// shares the 1-wire 921.6 kbaud pogo data line when powered) and hall_gpio
// (armed whenever awake; masked before s2idle so XNU PDC wake on hall_gpio
// never races TLMM SPI 208).
struct GpioIrqState {
    struct Events {
        bool detect = false;
        bool hall = false;
    };

    bool attached = false;
    bool powered = false;
    bool suspended = false;
    bool detectArmed = false;
    bool hallArmed = false;
    uint32_t detectSeen = 0;
    uint32_t hallSeen = 0;

    template <class Ops>
    void attach(Ops &ops, bool ok, bool currentlyPowered = false) {
        attached = ok;
        powered = powered || currentlyPowered;
        suspended = false;
        detectArmed = false;
        hallArmed = false;
        if (!attached) {
            ops.maskDetect();
            ops.maskHall();
            return;
        }
        detectSeen = ops.detectGen();
        if (powered) {
            ops.maskDetect();
            ops.clearDetect();
        } else {
            ops.clearDetect();
            ops.armDetect();
            detectArmed = true;
        }
        hallSeen = ops.hallGen();
        ops.clearHall();
        ops.armHall();
        hallArmed = true;
    }

    template <class Ops>
    bool live(const Ops &ops) const {
        return attached && !suspended && ops.isLive();
    }

    // Separate per-pin readiness so masking detect_pin (e.g. while powered or if erhaiuart::stop()
    // failed to confirm DMA quiescence) drops unpowered attach sensing back to polling instead of
    // sleeping 60 s blind, while keeping powered hall monitoring IRQ-driven independently.
    template <class Ops>
    bool detectLive(const Ops &ops) const {
        return attached && !suspended && detectArmed && ops.detectLive();
    }

    template <class Ops>
    bool hallLive(const Ops &ops) const {
        return attached && !suspended && hallArmed && ops.hallLive();
    }

    template <class Ops>
    void setPowered(Ops &ops, bool on) {
        powered = on;
        if (!attached || suspended) return;
        if (on) {
            if (detectArmed) {
                ops.maskDetect();
                ops.clearDetect();
                detectArmed = false;
            }
        } else if (!detectArmed) {
            detectSeen = ops.detectGen();
            ops.clearDetect();
            ops.armDetect();
            detectArmed = true;
        }
    }

    template <class Ops>
    void suspend(Ops &ops) {
        if (suspended) return;
        suspended = true;
        if (!attached) return;
        // Mask and clear both pins before s2idle arms PDC wake on hall_gpio / kbd_status.
        ops.maskDetect();
        ops.clearDetect();
        detectArmed = false;
        ops.maskHall();
        ops.clearHall();
        hallArmed = false;
    }

    template <class Ops>
    bool resume(Ops &ops) {
        if (!suspended) return false;
        suspended = false;
        if (!attached) return true;
        // Reprogram full INTR_CFG because XNU sm8750_pdc_disarm_s2idle() writes hall_gpio.
        hallSeen = ops.hallGen();
        ops.clearHall();
        ops.armHall();
        hallArmed = true;
        if (!powered) {
            detectSeen = ops.detectGen();
            ops.clearDetect();
            ops.armDetect();
            detectArmed = true;
        }
        return true;
    }

    // Only clear and re-arm a pin after summaryHandler() has masked it and published a
    // gen() increment (release/acquire ordered), avoiding any SMP mask-after-rearm race.
    template <class Ops>
    Events service(Ops &ops) {
        Events ev{};
        if (!attached || suspended) return ev;
        const uint32_t dGen = ops.detectGen();
        if (detectArmed && dGen != detectSeen) {
            detectSeen = dGen;
            ops.clearDetect();
            ops.armDetect();
            ev.detect = true;
        }
        const uint32_t hGen = ops.hallGen();
        if (hallArmed && hGen != hallSeen) {
            hallSeen = hGen;
            ops.clearHall();
            ops.armHall();
            ev.hall = true;
        }
        return ev;
    }
};

// Remembers an explicit user touchpad toggle-off (0x3b/0x0c) across cover sleep/wake cycles;
// cleared on physical disconnect so a newly attached cover defaults to enabled.
struct TouchpadPolicy {
    bool userDisabled = false;

    void onDisconnect() { userDisabled = false; }

    // 0x3b/0x0c reports come from the cover's physical touchpad toggle key (1 = disabled, 0 = enabled).
    void onUserToggle(int disabledState) {
        if (disabledState == 0 || disabledState == 1)
            userDisabled = (disabledState == 1);
    }

    bool shouldAutoEnable(bool knownAwake, bool alreadySent) const {
        return knownAwake && !alreadySent && !userDisabled;
    }
};
}
