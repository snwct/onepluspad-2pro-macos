// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// User intent shared by the Apple80211 request threads and the radio's one
// worker. A stop survives a quick off/on or disconnect/join until the worker
// finishes the old station's teardown. Only the worker acknowledges stops.
#pragma once
#include <stdint.h>

namespace sm8750wifi {
// Serialized with the profile store. Native control is sticky across radio
// restarts, while every accepted SET20 grants exactly one station attempt.
struct WifiJoinRequest {
  // Join/four-way timeout (Sm8750Wifi80211::kAssociateWaitMs + 1.5 s margin) and cold startup budget
  // from Sm8750Wifi.cpp / WifiUserControl.h.
  static constexpr uint64_t kTimeoutMs = 9500;
  static constexpr uint64_t kAcceptTimeoutMs = 22000;
  bool nativeOwner = false;
  uint32_t generation = 0;
  uint32_t radioRestart = 0;
  uint64_t deadline = 0;
  bool consumed = false;
  bool enterpriseEap = false;
  uint32_t terminal = 2;

  void accept(uint32_t gen, uint64_t now, uint32_t restart) {
    nativeOwner = true;
    generation = gen;
    radioRestart = restart;
    deadline = now + kAcceptTimeoutMs;
    consumed = false;
    enterpriseEap = false;
    terminal = 0;
  }
  void cancel() { nativeOwner = true; enterpriseEap = false; terminal = 2; }
  // The same request again on the pass that runs it (a wake's restart, a rejoin after the access point
  // ended the association): its receipt belongs to that pass.
  void rearm(uint64_t now, uint32_t restart) {
    if (!nativeOwner || !generation) return;
    radioRestart = restart;
    deadline = now + kAcceptTimeoutMs;
    consumed = false;
    enterpriseEap = false;
    terminal = 0;
  }
  uint32_t result(uint64_t now) const { return (!terminal && !enterpriseEap && now >= deadline) ? 9u : terminal; }
  bool canStart(uint64_t now) const { return !nativeOwner || (!consumed && !result(now)); }
  void consume(uint64_t now) {
    if (nativeOwner) { consumed = true; enterpriseEap = false; deadline = now + kTimeoutMs; }
  }
  // Once an enterprise 802.11 association is live, native eapolclient and airportd own EAP and any
  // interactive certificate-trust dialog (canceling via SET 22 on abort/failure, matching stock
  // IO80211Family). Suspend the driver-side join timeout until PMK arrival arms the four-way budget.
  void enterEnterpriseEap(uint32_t gen) {
    if (!nativeOwner || !consumed || terminal || gen != generation) return;
    enterpriseEap = true;
  }
  // Once eapolclient delivers a PMK, restore the four-way handshake budget.
  void armFourWay(uint32_t gen, uint64_t now) {
    if (!nativeOwner || !consumed || terminal || gen != generation) return;
    enterpriseEap = false;
    deadline = now + kTimeoutMs;
  }
  bool finish(uint32_t gen, uint32_t status, uint64_t now, uint32_t restart) {
    if (!gen || gen != generation || terminal) return false;
    terminal = (status == 1u) ? 1u : (!enterpriseEap && now >= deadline ? 9u : status);
    // A request queued during a restart belongs to the new pass once it authorizes there.
    if (terminal == 1) radioRestart = restart;
    return terminal != 0;
  }
  uint32_t currentReceipt(uint64_t now, uint32_t restart, uint32_t stationGeneration,
                          bool stationActive, bool stationAuthorized) const {
    if (!nativeOwner || radioRestart != restart) return 0;
    const uint32_t status = result(now);
    const bool sameStation = consumed && stationGeneration == generation;
    if (status == 0 && (!consumed || (sameStation && stationActive))) return generation;
    if (status == 1 && sameStation && stationAuthorized) return generation;
    return 0;
  }
};

struct WifiUserControl;
// SET19 and SET20 carry no user-origin bit. Keep boot safety until a root-
// controlled arm explicitly enables physical OFF. Neither startup ON nor
// automatic joins can establish that the user requested a power change.
struct WifiBootPower {
  uint32_t armed = 0;
  bool enabled = true; // configured once, before publishing the driver
  void arm() { __atomic_store_n(&armed, 1u, __ATOMIC_RELEASE); }
  bool isArmed() const { return __atomic_load_n(&armed, __ATOMIC_ACQUIRE) != 0; }
  bool suppressOff() const { return enabled && !isArmed(); }
  bool setPower(WifiUserControl &owner, bool on) const;
};

struct WifiUserControl {
  enum : uint32_t { kPower = 1, kJoin = 2, kCycle = 4, kSerial = 8 };
  uint32_t word = kPower | kJoin;
  uint32_t applied = 0;

  uint32_t read() const { return __atomic_load_n(&word, __ATOMIC_ACQUIRE); }
  static bool power(uint32_t w) { return (w & kPower) != 0; }
  static uint32_t serial(uint32_t w) { return w >> 3; }
  bool pending(uint32_t w) const { return serial(w) != __atomic_load_n(&applied, __ATOMIC_ACQUIRE); }
  bool allowed(uint32_t w) const { return (w & (kPower | kJoin | kCycle)) == (kPower | kJoin) && !pending(w); }
  bool radioStop() const { const uint32_t w = read(); return !power(w) || (w & kCycle); }
  bool radioOffConfirmed(uint32_t request) const {
    const uint32_t current = read();
    return serial(current) == serial(request) && !(current & kCycle) && !pending(request);
  }

  uint32_t setPower(bool on) {
    uint32_t old = read(), next;
    do {
      // ON can reopen the station gate after a sleep-preparation SET22.
      // Native callers still need a fresh association request.
      if (power(old) == on && (!on || (old & kJoin))) return old;
      next = on ? (old | kPower | kJoin) : ((old + kSerial) & ~(kPower | kJoin)) | kCycle;
    } while (!__atomic_compare_exchange_n(&word, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return next;
  }
  uint32_t disconnect() {
    uint32_t old = read(), next;
    do {
      if (!(old & kJoin)) return old;
      next = (old + kSerial) & ~kJoin;
    } while (!__atomic_compare_exchange_n(&word, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return next;
  }
  bool join() {
    uint32_t old = read();
    do {
      if (!power(old)) return false;
    } while (!__atomic_compare_exchange_n(&word, &old, old | kJoin, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
  }
  void stopped(uint32_t w) { __atomic_store_n(&applied, serial(w), __ATOMIC_RELEASE); }
  // Called after WLAN_EN is low and DMA is disabled. A concurrent new off
  // remains pending. ON can change the flags of the same cycle.
  void radioOff(uint32_t w) {
    uint32_t current = read();
    do {
      if (serial(current) != serial(w)) return;
    } while (!__atomic_compare_exchange_n(&word, &current, current & ~kCycle, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    stopped(w);
  }
};
inline bool WifiBootPower::setPower(WifiUserControl &owner, bool on) const
{
  if (!on && suppressOff()) return false;
  owner.setPower(on);
  return true;
}

// Race-free generation-counter gate replacing periodic IOSleep() loops when the
// radio worker is parked (user OFF, system sleep, or restart backoff). The
// waiter samples epoch() before evaluating shared state; any concurrent writer
// calling signal() after mutating state bumps gen under the lock so wait()
// never misses a wakeup and performs zero idle wakeups while parked.
struct WifiParkGate {
  uint32_t gen = 0;

  uint32_t epoch() const { return __atomic_load_n(&gen, __ATOMIC_ACQUIRE); }

  template <class Ops>
  void signal(Ops &ops) {
    ops.lock();
    __atomic_store_n(&gen, gen + 1u, __ATOMIC_RELEASE);
    ops.wakeAll();
    ops.unlock();
  }

  template <class Ops>
  bool wait(Ops &ops, uint32_t seenEpoch, bool hasDeadline, uint64_t waitMs) {
    ops.lock();
    bool slept = false;
    if (__atomic_load_n(&gen, __ATOMIC_ACQUIRE) == seenEpoch) {
      slept = true;
      if (hasDeadline) ops.sleepMs(waitMs);
      else ops.sleepForever();
    }
    ops.unlock();
    return slept;
  }
};
}
