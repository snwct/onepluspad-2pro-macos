// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Policy for automatically showing macOS's Accessibility Keyboard when neither
// the magnetic cover nor an external physical keyboard is attached.
enum ErhaiOskAction {
    ERHAI_OSK_NONE = 0,
    ERHAI_OSK_SHOW = 1,
    ERHAI_OSK_HIDE = 2,
};

typedef struct {
    bool initialized;
    bool coverAttached;
    unsigned externalCount;
    bool lastHasKeyboard;
} ErhaiOskPolicy;

typedef struct {
    enum ErhaiOskAction action;
    bool hasKeyboard;
    const char *reason;
} ErhaiOskDecision;

static inline void erhai_osk_init(ErhaiOskPolicy *p) {
    memset(p, 0, sizeof(*p));
}

static inline bool erhai_osk_streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06).
#define ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define ERHAI_OSK_HID_USAGE_GD_KEYBOARD 0x06u

// Classify an IOHIDDevice as an external physical keyboard. The tablet's own HID services publish Built-In
// (the pogo cover's keyboard is tracked through ErhaiKeyboard's piano-keyboard-attached instead), software
// keyboards must not hide the on-screen keyboard, and composite non-keyboard HID devices (such as BLE
// styluses, mice, gamepads, or consumer remotes whose PrimaryUsage is not Generic Desktop / Keyboard) must
// not suppress OSK merely because they expose a secondary keyboard shortcut collection in DeviceUsagePairs.
static inline bool erhai_osk_is_external_keyboard(bool builtIn,
                                                  uint32_t vendorId,
                                                  uint32_t productId,
                                                  const char *transport,
                                                  uint32_t primaryUsagePage,
                                                  uint32_t primaryUsage) {
    if (builtIn) return false;
    if (primaryUsagePage != ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primaryUsage != ERHAI_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    // The same cover paired over Bluetooth uses a non-Serial transport and counts.
    if (vendorId == 0x22d9u && productId == 0x3869u && erhai_osk_streq(transport, "Serial")) return false;
    return !erhai_osk_streq(transport, "Virtual");
}

static inline ErhaiOskDecision erhai_osk_evaluate(ErhaiOskPolicy *p,
                                                  bool coverAttached,
                                                  unsigned externalCount,
                                                  bool oskEnabled,
                                                  bool switchControlActive) {
    p->coverAttached = coverAttached;
    p->externalCount = externalCount;
    const bool hasKeyboard = coverAttached || externalCount > 0;
    ErhaiOskDecision out = {ERHAI_OSK_NONE, hasKeyboard, "unchanged"};
    const bool wasInit = p->initialized;
    const bool changed = !wasInit || (hasKeyboard != p->lastHasKeyboard);
    p->initialized = true;
    p->lastHasKeyboard = hasKeyboard;
    if (!changed) return out;

    // Never interfere when Switch Control is active.
    if (switchControlActive) {
        out.reason = "switch-control-active";
        return out;
    }

    if (!hasKeyboard) {
        if (oskEnabled) {
            out.reason = wasInit ? "already-shown" : "startup-already-shown";
            return out;
        }
        out.action = ERHAI_OSK_SHOW;
        out.reason = wasInit ? "keyboard-removed" : "startup-no-keyboard";
        return out;
    }

    if (!oskEnabled) {
        out.reason = wasInit ? "already-hidden" : "startup-already-hidden";
        return out;
    }
    out.action = ERHAI_OSK_HIDE;
    out.reason = wasInit ? "keyboard-present" : "startup-keyboard-present";
    return out;
}

#ifdef __cplusplus
}
#endif
