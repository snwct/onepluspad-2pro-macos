// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB thread's wait between passes (docs/power-irq.md). The loop used to sleep 1 ms after every pass without events, forever:
// about 1000 wake-ups a second with no cable at all. Now the wait follows the link: 1 ms only while something moves (and 25 ms
// after), 20 ms in polled mode while a serial debug port or CDC-NCM network link is up (> 2x SM8750 Cluster 0 cl5 9.144 ms min
// residency while keeping host->device NCM RX responsive), 50 ms within 3 s of recent events, and 250 ms when quiet without an
// active host session, with no host, or in link suspend. With the core's interrupt (sm8750-usb-irq=1: SPI 133) and the producers'
// kicks ending a wait early, even idle CDC-NCM without an open serial port drops to idle once quiet (10/50/200/1000 ms).
// Portable (tests/usb_idle_host.cpp).
#pragma once
#include <stdint.h>

namespace sm8750usb {

enum class UsbTier : uint8_t { busy, open, attached, idle };
constexpr const char *tierName(UsbTier t)
{
  return t == UsbTier::busy ? "busy" : t == UsbTier::open ? "open" : t == UsbTier::attached ? "attached" : "idle";
}

// One pass's view of the link.
struct UsbActivity {
  bool configured;            // SET_CONFIGURATION 1
  bool portOpen;              // a port's DTR set (console, pipe, input port)
  bool netUp;                 // the NCM data interface selected
  bool ep0Active;             // a control transfer in its data or status stage
  bool txPending;             // bytes waiting for an open port whose IN endpoint is free
  uint32_t linkState;         // DSTS.USBLNKST
  uint64_t sinceActivityMs;   // since the last pass that saw an event, moved log bytes or was kicked
  uint64_t sinceEventMs;      // since the last pass that saw an event (or the thread's start)
};

struct UsbPeriods {
  uint32_t busy, open, attached, idle;
};
// Polled periods (ms): 1 ms active bursts, 20 ms active console/NCM (> 2x SM8750 Cluster 0 cl5
// 9.144 ms min residency in osfmk/arm64/sm8750_pm_policy.h:23), 50 ms post-event grace, 250 ms idle.
constexpr UsbPeriods kPolledPeriods{1, 20, 50, 250};
// IRQ-mode periods (ms; deliberate deviation from 20 ms baseline in docs/power-irq.md): SPI 133 wakes
// immediately on USB events, so open console logPump() relaxes to 50 ms (10/50/200/1000 ms).
constexpr UsbPeriods kIrqPeriods{10, 50, 200, 1000};
// Deliberate deviation from Sm8750Dwc3 200 ms hold (docs/power-irq.md, commit 50d5355e): hold 1 kHz
// busy polling for 25 ms so bursts/log drains stay at 1 ms without 200 ms spin after isolated kicks;
// keep the 3 s quiet threshold (docs/power-irq.md) before stepping down to idle.
constexpr uint32_t kBusyHoldMs = 25, kQuietMs = 3000;

// High/full-speed link states (DSTS.USBLNKST): 3 suspend (L2), 4 disconnected, 5 early suspend. No host traffic until a resume or a
// reset, and those arrive as events.
constexpr bool linkAsleep(uint32_t state) { return state == 3 || state == 4 || state == 5; }

constexpr UsbTier usbTier(const UsbActivity &a, bool irqMode = false)
{
  if (a.ep0Active || a.txPending || a.sinceActivityMs < kBusyHoldMs) return UsbTier::busy;
  if (linkAsleep(a.linkState)) return UsbTier::idle;
  // In polled mode, keep active CDC-NCM (netUp) at `open` (20 ms) so host->device RX never pays
  // 250 ms latency; in IRQ mode, SPI 133 wakes immediately so idle NCM can drop to `idle` (1000 ms).
  if (a.configured && (a.portOpen || (!irqMode && a.netUp))) return UsbTier::open;
  if (a.sinceEventMs >= kQuietMs && a.sinceActivityMs >= kQuietMs) return UsbTier::idle;
  return UsbTier::attached;
}

constexpr uint32_t periodMs(UsbTier t, const UsbPeriods &p)
{
  return t == UsbTier::busy ? p.busy : t == UsbTier::open ? p.open : t == UsbTier::attached ? p.attached : p.idle;
}

// The core interrupt's primary handler (sm8750-usb-irq=1): events pending (GEVNTCOUNT) with the interrupt unmasked -> mask it
// (GEVNTSIZ bit 31: the level line drops) and wake the thread, which unmasks after it has taken the events; anything else is an
// entry with nothing to deassert, for the storm guard.
enum class IrqAction : uint8_t { mask, stray };
constexpr IrqAction dwc3IrqAction(uint32_t gevntcount, uint32_t gevntsiz)
{
  return (gevntcount & 0xffffu) && !(gevntsiz & (1u << 31)) ? IrqAction::mask : IrqAction::stray;
}

}  // namespace sm8750usb
