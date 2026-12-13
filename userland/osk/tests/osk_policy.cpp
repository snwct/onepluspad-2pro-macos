// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for erhai-osk automatic Accessibility Keyboard policy and HID keyboard classification.
#include "../OskPolicy.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static void testDeviceClassification() {
    // Non-keyboard HID devices and boundary usages are ignored.
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xc52b, "USB", 1u, 2u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 0u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 6u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 0u));
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 7u));   // Keypad (not Keyboard)
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 2u, 6u));   // Non-Generic-Desktop page
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 6u, 1u));   // Swapped page/usage

    // The tablet's own HID services (cover, buttons, USB debug HID, touch screen, stylus) publish Built-In.
    assert(!erhai_osk_is_external_keyboard(true, 0x22d9, 0x3869, "Serial", 1u, 6u));
    assert(!erhai_osk_is_external_keyboard(true, 0x1af4, 0x5055, "USB", 1u, 6u));
    assert(!erhai_osk_is_external_keyboard(true, 0x1234, 0x5678, "SPI", 1u, 6u));
    // Pogo cover over Serial is excluded even without Built-In.
    assert(!erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "Serial", 1u, 6u));
    // Built-In wins over transport and vendor.
    assert(!erhai_osk_is_external_keyboard(true, 0x05ac, 0x029c, "Bluetooth", 1u, 6u));
    // Software/virtual keyboards never suppress OSK.
    assert(!erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "Virtual", 1u, 6u));

    // Non-keyboard PrimaryUsage values (e.g. BLE styluses, mice, pointers, gamepads,
    // consumer remotes, and digitizers) are rejected by the primary-usage gate.
    assert(!erhai_osk_is_external_keyboard(false, 0x22d9, 0x386a, "Bluetooth Low Energy", 1u, 2u));  // OnePlus Pencil Pro
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 2u));  // BLE Mouse
    assert(!erhai_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 1u));  // Pointer
    assert(!erhai_osk_is_external_keyboard(false, 0x054c, 0x0ce6, "Bluetooth", 1u, 5u));             // Gamepad
    assert(!erhai_osk_is_external_keyboard(false, 0x0000, 0x0000, "Bluetooth Low Energy", 12u, 1u)); // Consumer Control
    assert(!erhai_osk_is_external_keyboard(false, 0x056a, 0x037a, "USB", 13u, 2u));                  // Digitizer / Pen

    // Real external USB and Bluetooth keyboards with primary usage (1, 6) count, whatever their vendor.
    assert(erhai_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x3434, 0x0404, "Bluetooth Low Energy", 1u, 6u));   // BLE keyboard
    assert(erhai_osk_is_external_keyboard(false, 0x046d, 0xb35b, "BluetoothLowEnergy", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x1af4, 0x0001, "USB", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x05ac, 0x029c, "Bluetooth", 1u, 6u));
    // Detached cover over Bluetooth counts when PrimaryUsage is (1, 6).
    assert(erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "Bluetooth", 1u, 6u));
    assert(erhai_osk_is_external_keyboard(false, 0x22d9, 0x3869, "BluetoothLowEnergy", 1u, 6u));
}

static void testStartupAndCoverTransitions() {
    // Boot with cover attached and seeded OSK enabled -> hides OSK immediately.
    ErhaiOskPolicy p;
    erhai_osk_init(&p);
    ErhaiOskDecision d = erhai_osk_evaluate(&p, true, 0, true, false);
    assert(d.action == ERHAI_OSK_HIDE && d.hasKeyboard);
    assert(std::strcmp(d.reason, "startup-keyboard-present") == 0);

    // Duplicate attached notification does not override manual user toggle (user opened OSK manually).
    d = erhai_osk_evaluate(&p, true, 0, true, false);
    assert(d.action == ERHAI_OSK_NONE && std::strcmp(d.reason, "unchanged") == 0);

    // Cover detaches while OSK is currently off -> shows OSK.
    d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_SHOW && !d.hasKeyboard);
    assert(std::strcmp(d.reason, "keyboard-removed") == 0);

    // Duplicate detached notification while user manually closed OSK -> respects user choice.
    d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_NONE && std::strcmp(d.reason, "unchanged") == 0);

    // Cover re-attaches while OSK is on -> hides OSK.
    d = erhai_osk_evaluate(&p, true, 0, true, false);
    assert(d.action == ERHAI_OSK_HIDE && d.hasKeyboard);
    assert(std::strcmp(d.reason, "keyboard-present") == 0);

    // Boot with no cover and OSK off -> shows OSK on startup.
    erhai_osk_init(&p);
    d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_SHOW && !d.hasKeyboard);
    assert(std::strcmp(d.reason, "startup-no-keyboard") == 0);

    // Boot with no cover and OSK already on -> leaves it alone.
    erhai_osk_init(&p);
    d = erhai_osk_evaluate(&p, false, 0, true, false);
    assert(d.action == ERHAI_OSK_NONE && !d.hasKeyboard);
    assert(std::strcmp(d.reason, "startup-already-shown") == 0);
}

static void testExternalKeyboardInteraction() {
    ErhaiOskPolicy p;
    erhai_osk_init(&p);

    // Start detached with no external keyboard -> OSK shown.
    ErhaiOskDecision d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_SHOW);

    // Plug in USB keyboard -> hides OSK.
    d = erhai_osk_evaluate(&p, false, 1, true, false);
    assert(d.action == ERHAI_OSK_HIDE && d.hasKeyboard);

    // Attach cover while USB keyboard is still plugged -> still has keyboard, no-op.
    d = erhai_osk_evaluate(&p, true, 1, false, false);
    assert(d.action == ERHAI_OSK_NONE && d.hasKeyboard);

    // Detach cover while USB keyboard remains plugged -> stays hidden!
    d = erhai_osk_evaluate(&p, false, 1, false, false);
    assert(d.action == ERHAI_OSK_NONE && d.hasKeyboard);

    // Unplug USB keyboard with cover detached -> shows OSK.
    d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_SHOW && !d.hasKeyboard);
}

static void testSwitchControl() {
    // Switch Control must never be clobbered on startup, attach, or detach.
    ErhaiOskPolicy p;
    erhai_osk_init(&p);
    ErhaiOskDecision d = erhai_osk_evaluate(&p, false, 0, false, true);
    assert(d.action == ERHAI_OSK_NONE && std::strcmp(d.reason, "switch-control-active") == 0);
    d = erhai_osk_evaluate(&p, true, 0, true, true);
    assert(d.action == ERHAI_OSK_NONE && std::strcmp(d.reason, "switch-control-active") == 0);

    // Once Switch Control is turned off, subsequent keyboard transitions resume normal OSK handling.
    d = erhai_osk_evaluate(&p, false, 0, false, false);
    assert(d.action == ERHAI_OSK_SHOW && std::strcmp(d.reason, "keyboard-removed") == 0);
}

int main() {
    testDeviceClassification();
    testStartupAndCoverTransitions();
    testExternalKeyboardInteraction();
    testSwitchControl();
    std::puts("osk policy PASS");
    return 0;
}
