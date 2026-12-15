// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -Wall -Wextra -Werror -I.. user_control_host.cpp -o /tmp/user_control_host && /tmp/user_control_host
#include "WifiUserControl.h"
#include "WifiApple80211.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
using namespace sm8750wifi;
using namespace sm8750wifi::a80211;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void radioCycles()
{
  WifiUserControl owner;
  uint32_t previousOff = owner.read();
  for (unsigned cycle = 1; cycle <= 4; ++cycle) {
    const uint32_t off = owner.setPower(false);
    CHECK(owner.serial(off) == owner.serial(previousOff) + 1);
    CHECK(owner.setPower(false) == off && owner.radioStop() && !owner.join());
    CHECK(!owner.radioOffConfirmed(off));
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(!owner.radioOffConfirmed(previousOff) && !owner.radioOffConfirmed(off));
      CHECK(owner.pending(off) && owner.radioStop());
    }

    // The worker captures OFF before checking the physical pins. ON can
    // arrive before the readback completes without changing this serial.
    const bool quickOn = cycle % 2 != 0;
    if (quickOn) {
      const uint32_t on = owner.setPower(true);
      CHECK(owner.serial(on) == owner.serial(off) && owner.setPower(true) == on);
      CHECK(owner.radioStop() && !owner.allowed(on) && !owner.radioOffConfirmed(off));
    }
    owner.radioOff(off);
    CHECK(owner.radioOffConfirmed(off) && !owner.pending(owner.read()));
    CHECK(owner.power(owner.read()) == quickOn && owner.radioStop() == !quickOn);
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(owner.radioOffConfirmed(off) && !owner.radioOffConfirmed(previousOff));
    }
    CHECK(owner.serial(owner.setPower(true)) == owner.serial(off));
    CHECK(owner.allowed(owner.read()) && !owner.radioStop());
    previousOff = off;
  }
}

static void joinReceipt()
{
  WifiJoinRequest request;
  request.cancel();
  CHECK(!request.currentReceipt(1, 0, 0, false, false));
  request.accept(1, 2, 0);
  CHECK(request.currentReceipt(2, 0, 0, false, false) == 1); // airportd pending at boot
  request.consume(3);
  CHECK(request.currentReceipt(3, 0, 1, true, false) == 1);
  CHECK(!request.currentReceipt(3, 0, 1, false, false)); // loss before authorization
  CHECK(!request.currentReceipt(3 + WifiJoinRequest::kTimeoutMs, 0, 1, true, false));
  CHECK(request.finish(1, 1, 4, 0));
  CHECK(request.currentReceipt(4, 0, 1, true, true) == 1); // live duplicate, including PS-only change
  CHECK(!request.currentReceipt(5, 0, 0, true, true)); // another station's generation
  CHECK(!request.currentReceipt(5, 0, 1, false, false)); // link loss without a new radio pass
  request.cancel(); // SET19 OFF
  CHECK(request.generation == 1 && !request.currentReceipt(6, 0, 1, true, true));
  CHECK(!request.currentReceipt(7, 1, 0, false, false)); // radio ready after ON
  request.accept(2, 8, 1);
  request.consume(8);
  CHECK(request.finish(2, 1, 9, 1));
  CHECK(request.currentReceipt(10, 1, 2, true, true) == 2); // radio retained on sleep/wake
  CHECK(!request.currentReceipt(11, 2, 2, true, true)); // old receipt across parked sleep/wake
  request.accept(3, 12, 2);
  CHECK(!request.currentReceipt(13, 3, 0, false, false)); // pending receipt across a restart
  request.consume(13);
  CHECK(request.finish(3, 1, 14, 3)); // queued request establishes a live association on the new pass
  CHECK(request.currentReceipt(14, 3, 3, true, true) == 3);
  request.accept(4, 15, 3);
  request.consume(15);
  CHECK(request.finish(4, 2, 16, 3));
  CHECK(!request.currentReceipt(16, 3, 4, true, false));
  // A request the driver runs again on a later pass (a wake's restart, a rejoin) is current on that pass.
  request.accept(5, 17, 3);
  request.consume(18);
  CHECK(request.finish(5, 1, 19, 3) && request.currentReceipt(20, 3, 5, true, true) == 5);
  request.rearm(21, 4);
  CHECK(request.currentReceipt(21, 4, 5, false, false) == 5 && !request.currentReceipt(21, 3, 5, true, true));
  request.consume(22);
  CHECK(request.finish(5, 1, 23, 4) && request.currentReceipt(24, 4, 5, true, true) == 5);
}

int main()
{
  radioCycles();
  joinReceipt();
  WifiUserControl u;
  CHECK(u.allowed(u.read()));
  // Sleep preparation can disconnect without changing logical radio power.
  // Wake can reapply ON. It cannot bypass teardown or grant a native join.
  const uint32_t sleepLeave = u.disconnect();
  CHECK(WifiUserControl::power(u.read()) && !u.allowed(u.read()));
  u.setPower(true);
  CHECK(u.pending(sleepLeave) && !u.allowed(u.read()));
  u.stopped(sleepLeave);
  CHECK(u.allowed(u.read()));
  const uint32_t completedLeave = u.disconnect();
  u.stopped(completedLeave);
  CHECK(!u.allowed(u.read())); // ordinary leave stays idle until a command
  const uint32_t wakeOn = u.setPower(true);
  CHECK(WifiUserControl::serial(wakeOn) == WifiUserControl::serial(completedLeave));
  CHECK(u.allowed(wakeOn) && !u.radioStop());
  CHECK(u.setPower(true) == wakeOn); // repeated ON has no further effect
  for (unsigned cycle = 0; cycle < 3; ++cycle) {
    const uint32_t leave = u.disconnect();
    CHECK(!u.allowed(u.read()) && u.pending(leave) && WifiUserControl::power(leave));
    CHECK(u.disconnect() == leave); // repeat leave is idempotent
    CHECK(u.join());               // quick new join cannot skip the old teardown
    CHECK(!u.allowed(u.read()));
    u.stopped(leave);
    CHECK(u.allowed(u.read()));
    const uint32_t off = u.setPower(false);
    CHECK(!u.join() && !u.allowed(u.read()) && u.radioStop());
    CHECK(!u.radioOffConfirmed(off));
    CHECK(u.setPower(false) == off);
    u.setPower(true);              // quick off/on still physically cycles
    CHECK(u.radioStop() && !u.allowed(u.read()));
    u.stopped(off);                // station down alone is insufficient
    CHECK(u.radioStop() && !u.allowed(u.read()) && !u.radioOffConfirmed(off));
    u.radioOff(u.read());          // DMA quiesced and WLAN_EN low
    CHECK(!u.radioStop() && u.allowed(u.read()) && u.radioOffConfirmed(off));
  }
  // No-profile/failure park: there is no station left, so the idle worker
  // acknowledges the leave before using the queued SET20 as a restart cue.
  const uint32_t idleLeave = u.disconnect();
  CHECK(u.join() && !u.allowed(u.read()));
  u.stopped(idleLeave);
  CHECK(u.allowed(u.read()));
  // SET20 is one attempt per generation. Neither ON, retained profiles, nor
  // a canceled authorization can start or resurrect that attempt.
  WifiJoinRequest request;
  CHECK(request.canStart(100)); // RAM-only profile mode
  request.cancel();
  CHECK(request.nativeOwner && !request.canStart(100) && request.result(100) == 2);
  request.accept(10, 100, 0);
  CHECK(request.canStart(100) && request.result(100) == 0);
  request.consume(100);
  CHECK(!request.canStart(101) && request.result(9599) == 0);
  CHECK(request.result(9600) == 9 && request.finish(10, 1, 9600, 0));
  CHECK(request.result(9601) == 1 && !request.canStart(9601));
  request.accept(11, 9700, 0);
  CHECK(!request.finish(10, 1, 9700, 0) && request.result(9700) == 0);
  request.consume(9700);
  CHECK(request.finish(11, 1, 9701, 0) && request.result(9701) == 1);
  CHECK(!request.canStart(20000)); // wake/link loss cannot replay it
  request.cancel();             // SET22, or physical OFF
  CHECK(request.result(20001) == 2 && !request.canStart(20001));
  CHECK(!request.finish(11, 1, 20002, 0) && request.result(20002) == 2);
  request.accept(12, 20003, 0);
  CHECK(request.canStart(20003) && request.result(20003) == 0);
  request.consume(20003);
  CHECK(request.finish(12, 2, 20004, 0) && request.result(20004) == 2);
  // Enterprise EAP suspends the driver join timeout while eapolclient/airportd own interactive EAP
  // and certificate trust, restores the 9.5 s four-way budget once PMK arrives, and cancels on SET 22.
  request.accept(13, 30000, 0);
  request.consume(30000);
  request.enterEnterpriseEap(13);
  CHECK(request.enterpriseEap && request.result(30500 + WifiJoinRequest::kTimeoutMs + 1000) == 0);
  CHECK(request.result(300000) == 0);
  request.armFourWay(13, 45000);
  CHECK(!request.enterpriseEap && request.result(45000 + WifiJoinRequest::kTimeoutMs - 1) == 0);
  CHECK(request.result(45000 + WifiJoinRequest::kTimeoutMs) == 9);
  request.cancel();
  CHECK(!request.enterpriseEap && request.result(45001) == 2);
  const uint32_t first = u.disconnect();
  CHECK(u.join());
  const uint32_t later = u.disconnect();
  u.stopped(first);                // a late completion cannot consume a newer stop
  CHECK(u.pending(later));
  u.stopped(later);
  CHECK(!u.pending(later) && !u.allowed(u.read()));
  CHECK(u.join() && u.allowed(u.read()));
  const uint32_t off = u.setPower(false);
  u.setPower(true);
  u.setPower(false);               // new off between physical off and acknowledgement
  u.radioOff(off);
  CHECK(u.radioStop() && u.pending(u.read()));
  u.radioOff(u.read());
  CHECK(!WifiUserControl::power(u.read()) && !u.pending(u.read()));
  u.setPower(true);
  CHECK(u.allowed(u.read()));
  // Polling GET13/19/21 before the timer does not consume events. Exactly one
  // notification survives repeated polls, with coherent current reads.
  Association canceled = {}, newJoin = {}, failed = {};
  canceled.result = 2;
  CHECK(!associationLinkDownEvent(canceled, newJoin)); // canceled2 -> fresh pending0 must not abort auto-join
  failed.result = 2;
  CHECK(associationLinkDownEvent(newJoin, failed));
  Association oldLink = {}; oldLink.associated = oldLink.authorized = true; oldLink.result = 1;
  CHECK(associationLinkDownEvent(oldLink, newJoin));
  State st;
  Association connected = {};
  connected.associated = connected.authorized = true;
  observeAssociation(st, connected, true, true);
  for (unsigned i = 0; i < 4; ++i) {
    const Association old = observeAssociation(st, Association{}, false, false);
    CHECK(associationTransition(old, st.association).disconnected);
    CHECK(!st.power && st.eventPower);
  }
  Association old = observeAssociation(st, Association{}, false, true);
  CHECK(associationTransition(old, st.association).disconnected && !st.eventPower);
  old = observeAssociation(st, Association{}, false, true);
  CHECK(!associationTransition(old, st.association).disconnected);

  // WifiParkGate: zero idle polling while parked, immediate wake on signal,
  // zero lost wakeups when signal races ahead of wait(), timed backoff wake,
  // and bounded retry when wifiOffPins() transiently fails (!off, kCycle pending).
  {
    struct HostParkOps {
      std::mutex mu;
      std::condition_variable_any cv;
      std::atomic<unsigned> sleeps{0};
      std::atomic<unsigned> timedSleeps{0};
      void lock() { mu.lock(); }
      void unlock() { mu.unlock(); }
      void wakeAll() { cv.notify_all(); }
      void sleepForever() {
        ++sleeps;
        cv.wait(mu);
      }
      void sleepMs(uint64_t ms) {
        ++timedSleeps;
        cv.wait_for(mu, std::chrono::milliseconds(ms));
      }
    };

    HostParkOps ops;
    WifiParkGate gate;
    WifiUserControl ctrl;
    const uint32_t off = ctrl.setPower(false);
    ctrl.radioOff(off);

    // 1. Lost-wakeup immunity: signal() arrives after epoch() sample, before wait().
    const uint32_t preEpoch = gate.epoch();
    ctrl.setPower(true);
    gate.signal(ops);
    CHECK(!gate.wait(ops, preEpoch, false, 0));
    CHECK(ops.sleeps.load() == 0);

    // 2. Indefinite park while Wi-Fi is OFF and kCycle cleared: blocks cleanly with 1 sleep
    //    (0 periodic polls) and wakes immediately when power ON signals the gate.
    const uint32_t off2 = ctrl.setPower(false);
    ctrl.radioOff(off2);
    std::atomic<unsigned> loops{0};
    std::atomic<bool> exited{false};
    std::thread worker([&] {
      for (;;) {
        const uint32_t ep = gate.epoch();
        ++loops;
        const uint32_t w = ctrl.read();
        if (WifiUserControl::power(w) && !(w & WifiUserControl::kCycle)) break;
        gate.wait(ops, ep, false, 0);
      }
      exited.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(!exited.load());
    CHECK(loops.load() == 1 && ops.sleeps.load() == 1);
    const auto t0 = std::chrono::steady_clock::now();
    ctrl.setPower(true);
    gate.signal(ops);
    worker.join();
    const auto wakeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    CHECK(exited.load() && loops.load() == 2 && wakeMs < 500);

    // 3. Timed failure backoff expires once without busy polling, and wakes early on signal.
    const uint32_t epTimed = gate.epoch();
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(gate.wait(ops, epTimed, true, 30));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t1)
                             .count();
    CHECK(ops.timedSleeps.load() == 1 && elapsed >= 20);

    std::atomic<bool> earlyDone{false};
    std::thread earlyWorker([&] {
      const uint32_t ep = gate.epoch();
      gate.wait(ops, ep, true, 5000);
      earlyDone.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t2 = std::chrono::steady_clock::now();
    gate.signal(ops);
    earlyWorker.join();
    const auto earlyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t2)
                             .count();
    CHECK(earlyDone.load() && earlyMs < 500);

    // 4. Transient !off (kCycle still pending after wifiOffPins() readback failure):
    //    must use bounded timed wait so radioOff() retries and confirms without deadlocking
    //    ETIMEDOUT, then settle into indefinite park once kCycle clears.
    const unsigned sleepsBefore = ops.sleeps.load();
    const unsigned timedBefore = ops.timedSleeps.load();
    const uint32_t off3 = ctrl.setPower(false);
    CHECK((off3 & WifiUserControl::kCycle) != 0 && !ctrl.radioOffConfirmed(off3));
    std::atomic<unsigned> offAttempts{0};
    std::atomic<bool> retryExited{false};
    std::thread retryWorker([&] {
      bool userParked = false;
      for (;;) {
        const uint32_t ep = gate.epoch();
        const uint32_t idleUser = ctrl.read();
        if (ctrl.radioStop() && (!userParked || (idleUser & WifiUserControl::kCycle))) {
          const uint32_t user = ctrl.read();
          const bool offOk = (++offAttempts >= 3u);   // fail first two readbacks, succeed on 3rd
          if (offOk) ctrl.radioOff(user);
          userParked = true;
        }
        if (userParked && WifiUserControl::power(ctrl.read()) && !ctrl.radioStop()) break;
        const uint32_t parkUser = ctrl.read();
        if (userParked) {
          if (parkUser & WifiUserControl::kCycle) {
            gate.wait(ops, ep, true, 15);
            continue;
          }
          if (!WifiUserControl::power(parkUser)) {
            gate.wait(ops, ep, false, 0);
            continue;
          }
        }
      }
      retryExited.store(true);
    });
    const auto t3 = std::chrono::steady_clock::now();
    while (!ctrl.radioOffConfirmed(off3) &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - t3)
                   .count() < 1000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ctrl.radioOffConfirmed(off3));
    CHECK(offAttempts.load() == 3u);
    CHECK(ops.timedSleeps.load() == timedBefore + 2u);
    // Once kCycle cleared, worker enters indefinite park without further polling.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(!retryExited.load());
    CHECK(ops.sleeps.load() == sleepsBefore + 1u);
    CHECK(ops.timedSleeps.load() == timedBefore + 2u);
    ctrl.setPower(true);
    gate.signal(ops);
    retryWorker.join();
    CHECK(retryExited.load());

    // 5. Quick OFF -> ON while !off (kCycle still pending): bounded retry still runs until
    //    wifiOffPins() clears kCycle, then worker exits cleanly to restart with power ON.
    const uint32_t off4 = ctrl.setPower(false);
    CHECK((off4 & WifiUserControl::kCycle) != 0);
    const uint32_t on4 = ctrl.setPower(true);
    CHECK(WifiUserControl::power(on4) && (on4 & WifiUserControl::kCycle) != 0);
    std::atomic<unsigned> cycleAttempts{0};
    std::atomic<bool> cycleExited{false};
    std::thread cycleWorker([&] {
      bool userParked = false;
      for (;;) {
        const uint32_t ep = gate.epoch();
        const uint32_t idleUser = ctrl.read();
        if (ctrl.radioStop() && (!userParked || (idleUser & WifiUserControl::kCycle))) {
          const uint32_t user = ctrl.read();
          if (++cycleAttempts >= 3u) ctrl.radioOff(user);
          userParked = true;
        }
        if (userParked && WifiUserControl::power(ctrl.read()) && !ctrl.radioStop()) break;
        const uint32_t parkUser = ctrl.read();
        if (userParked) {
          if (parkUser & WifiUserControl::kCycle) {
            gate.wait(ops, ep, true, 15);
            continue;
          }
          if (!WifiUserControl::power(parkUser)) {
            gate.wait(ops, ep, false, 0);
            continue;
          }
        }
      }
      cycleExited.store(true);
    });
    cycleWorker.join();
    CHECK(cycleExited.load() && cycleAttempts.load() == 3u);
    CHECK(WifiUserControl::power(ctrl.read()) && !ctrl.radioStop());
  }

  std::printf("user_control_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
