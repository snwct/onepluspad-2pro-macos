// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for WifiIdlePoll.h and WifiAwdlBridge timer/busy queries.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "WifiAwdlBridge.h"
#include "WifiIdlePoll.h"

using namespace sm8750wifi;

namespace {

void testBackoffTiersAndActivitySnap()
{
  WifiIdlePoll p;
  uint64_t t = 1000;
  uint64_t seq = 10;

  // Initial observation marks active and stays at 2 ms.
  assert(p.observe(t, seq, false));
  assert(p.sleepMs(t, false) == kWifiPollActiveMs);

  // Quiet up to 49 ms stays at 2 ms.
  assert(!p.observe(t + 49, seq, false));
  assert(p.sleepMs(t + 49, false) == kWifiPollActiveMs);

  // Tier 1: [50, 250) ms quiet -> 10 ms (> SM8750 Cluster 0 cl5 9.144 ms min residency).
  assert(!p.observe(t + 50, seq, false));
  assert(p.sleepMs(t + 50, false) == kWifiPollTier1Ms);
  assert(p.sleepMs(t + 249, false) == kWifiPollTier1Ms);

  // Tier 2: [250, 1000) ms quiet -> 20 ms; without STA PS active, stays capped at 20 ms forever.
  assert(p.sleepMs(t + 250, false) == kWifiPollTier2Ms);
  assert(p.sleepMs(t + 999, false) == kWifiPollTier2Ms);
  assert(p.sleepMs(t + 1000, false, kWifiNoDeadlineMs, false) == kWifiPollTier2Ms);
  assert(p.sleepMs(t + 60000, false, kWifiNoDeadlineMs, false) == kWifiPollTier2Ms);

  // Tier 3: >= 1000 ms quiet reaches 40 ms ONLY while 802.11 STA Power Save is active.
  assert(p.sleepMs(t + 999, false, kWifiNoDeadlineMs, true) == kWifiPollTier2Ms);
  assert(p.sleepMs(t + 1000, false, kWifiNoDeadlineMs, true) == kWifiPollTier3Ms);
  assert(p.sleepMs(t + 60000, false, kWifiNoDeadlineMs, true) == kWifiPollTier3Ms);
  // Disabling STA PS (e.g. AWDL active) immediately caps backoff back to 20 ms.
  assert(p.sleepMs(t + 60000, false, kWifiNoDeadlineMs, false) == kWifiPollTier2Ms);

  // Any RX/TX/control activity snaps immediately back to 2 ms and restarts the ramp.
  ++seq;
  const uint64_t wakeAt = t + 60000;
  assert(p.observe(wakeAt, seq, false));
  assert(p.sleepMs(wakeAt, false) == kWifiPollActiveMs);
  assert(p.sleepMs(wakeAt + 49, false) == kWifiPollActiveMs);
  assert(p.sleepMs(wakeAt + 50, false) == kWifiPollTier1Ms);

  // Explicit activeWork forces 2 ms and refreshes lastActiveMs.
  assert(p.sleepMs(wakeAt + 2000, true) == kWifiPollActiveMs);
  assert(p.sleepMs(wakeAt + 2049, false) == kWifiPollActiveMs);
  assert(p.sleepMs(wakeAt + 2050, false) == kWifiPollTier1Ms);

  // noteActive() (used on immediate TX/control wake) refreshes lastActiveMs.
  p.noteActive(wakeAt + 5000);
  assert(p.sleepMs(wakeAt + 5010, false) == kWifiPollActiveMs);
  assert(p.sleepMs(wakeAt + 5050, false) == kWifiPollTier1Ms);

  // Reset returns to uninitialized state without stale timestamps.
  p.reset(0);
  assert(!p.initialized);
  assert(p.sleepMs(500, false) == kWifiPollActiveMs);

  // Backward timestamp never underflows quiet duration.
  assert(p.sleepMs(400, false) == kWifiPollActiveMs);
}

void testDeadlineClamping()
{
  WifiIdlePoll p;
  p.observe(1000, 1, false);
  // Deep quiet without STA PS caps at 20 ms; with STA PS caps at 40 ms.
  assert(p.sleepMs(3000, false, kWifiNoDeadlineMs, false) == kWifiPollTier2Ms);
  assert(p.sleepMs(3000, false, kWifiNoDeadlineMs, true) == kWifiPollTier3Ms);
  // Deadline further than backoff -> keep backoff (20 ms or 40 ms).
  assert(p.sleepMs(3000, false, 110u, false) == kWifiPollTier2Ms);
  assert(p.sleepMs(3000, false, 110u, true) == kWifiPollTier3Ms);
  // Deadline sooner than backoff -> clamp cleanly.
  assert(p.sleepMs(3000, false, 17u, true) == 17u);
  assert(p.sleepMs(3000, false, 17u, false) == 17u);
  assert(p.sleepMs(3000, false, 1u, true) == 1u);
  // Already-due timer (0 ms remaining) retries at 2 ms without 0 ms busy-spin.
  assert(p.sleepMs(3000, false, 0u, true) == kWifiPollActiveMs);
}

void testAwdlBridgeTimersAndBusy()
{
  static WifiAwdlBridge b;
  b.resetRadioPass();
  assert(!b.isBusy(1000));
  assert(b.nextTimerWaitMs(1000) == kWifiNoDeadlineMs);

  // Transitional bringup state is busy.
  b.state = AwdlState::CreatingVdev;
  assert(b.isBusy(1000));

  // Steady-state Running with all RX filters applied and nothing queued is not busy.
  b.state = AwdlState::Running;
  b.rxFilterMask = kAwdlRxFilterAllRadios;
  b.desiredSyncEnabled = 1;
  b.syncTemplateLen = 64;
  b.mifTemplateLen = 64;
  b.nextSyncTxMs = 2055;
  b.nextMifTxMs = 2110;
  assert(!b.isBusy(2000));
  assert(b.nextTimerWaitMs(2000) == 55u);
  assert(b.nextTimerWaitMs(2043) == 12u);
  assert(b.nextTimerWaitMs(2055) == 0u);

  // Retry-wait slot with an earlier retryAtMs dominates the PSF/MIF deadline.
  b.mgmtSlots[kAwdlActionSlotCount].busy = true;
  b.mgmtSlots[kAwdlActionSlotCount].retryWait = true;
  b.mgmtSlots[kAwdlActionSlotCount].retryAtMs = 2020;
  assert(b.nextTimerWaitMs(2000) == 20u);
  b.mgmtSlots[kAwdlActionSlotCount].busy = false;
  b.mgmtSlots[kAwdlActionSlotCount].retryWait = false;

  // In-flight management or data frame marks AWDL busy.
  b.dataWmiInFlight = 1;
  assert(b.isBusy(2000));
  b.dataWmiInFlight = 0;
  assert(!b.isBusy(2000));

  // Missing RX filter on Running marks AWDL busy until applied.
  b.rxFilterMask = 0;
  assert(b.isBusy(2000));
  b.rxFilterMask = kAwdlRxFilterAllRadios;

  // Off with desiredEnabled + non-zero MAC and future bringup backoff exposes exact backoff timer.
  b.state = AwdlState::Off;
  b.desiredEnabled = true;
  b.radioReady = true;
  b.dmaReady = true;
  b.rxFilterMask = 0;
  b.bringupFailures = 0;
  const uint8_t validMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  memcpy(b.desiredSelfMac, validMac, sizeof validMac);
  b.bringupBackoffUntilMs = 2500;
  assert(!b.isBusy(2400));
  assert(b.nextTimerWaitMs(2400) == 100u);
  assert(b.isBusy(2500));

  // Off with residual rxFilterMask != 0u MUST stay busy so HTT RX filter restore runs immediately.
  b.desiredEnabled = false;
  b.rxFilterMask = 1u;
  assert(b.isBusy(2400));
  b.rxFilterMask = 0u;
  assert(!b.isBusy(2400));

  // Off with configDirty while disabled must NOT spin at 2 ms.
  b.configDirty = true;
  assert(!b.isBusy(2400));
  b.configDirty = false;

  // Off after kAwdlMaxBringupFailures (3) halts bringup: must NOT report busy or a due timer (prevents 500 Hz spin).
  b.desiredEnabled = true;
  b.bringupFailures = kAwdlMaxBringupFailures;
  b.bringupBackoffUntilMs = 2500;
  assert(!b.isBusy(2600));
  assert(b.nextTimerWaitMs(2400) == kWifiNoDeadlineMs);
  b.bringupFailures = 0;

  // Off with all-zero desiredSelfMac: step() refuses bringup, so isBusy/nextTimerWaitMs must stay idle.
  memset(b.desiredSelfMac, 0, sizeof b.desiredSelfMac);
  assert(!b.isBusy(2600));
  assert(b.nextTimerWaitMs(2400) == kWifiNoDeadlineMs);
  // Queued action/data/peer commands while Off and !canAttemptBringup() must NOT spin at 2 ms,
  // whereas in-flight mgmt/data slots stay busy so step() times them out promptly.
  b.actionCount = 1;
  b.dataCount = 1;
  b.peerCmdCount = 1;
  assert(!b.isBusy(2600));
  b.mgmtInFlight = 1;
  assert(b.isBusy(2600));
  b.mgmtInFlight = 0;
  b.actionCount = b.dataCount = b.peerCmdCount = 0;
  memcpy(b.desiredSelfMac, validMac, sizeof validMac);

  // Verify integrated clamp with WifiIdlePoll.
  WifiIdlePoll p;
  p.observe(1000, 1, false);
  b.state = AwdlState::Running;
  b.rxFilterMask = kAwdlRxFilterAllRadios;
  b.nextSyncTxMs = 3015;
  b.nextMifTxMs = 3100;
  assert(p.sleepMs(3000, b.isBusy(3000), b.nextTimerWaitMs(3000)) == 15u);
}

void testStaPsAwdlGating()
{
  assert(wifiEffectiveStaPs(true, false) == true);
  assert(wifiEffectiveStaPs(true, true) == false);
  assert(wifiEffectiveStaPs(false, false) == false);
  assert(wifiEffectiveStaPs(false, true) == false);
}

}  // namespace

int main()
{
  testBackoffTiersAndActivitySnap();
  testDeadlineClamping();
  testAwdlBridgeTimersAndBusy();
  testStaPsAwdlGating();
  printf("idle_poll_host: PASS\n");
  return 0;
}
