// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for Auto-Hibern8 default 150 ms and UHES/UHXS error recovery:
//   1. Default kAhitDefaultMs (150 ms -> AHIT 0xc96), opt-out (0), and CAP/readback refusal
//   2. UfsAsyncEngine treats IS.UHES / IS.UHXS as fatal and schedules recovery when AH8 is active
//      (including when idle with zero in-flight commands), preserving IS evidence and masking IE
//   3. UHES / UHXS are ignored when AH8 is off or during a manual DME_HIBERNATE_ENTER/EXIT UIC command
//   4. TransferPoll (pollUfsTransfer) treats UHES / UHXS as Fatal iff AH8 is active and no manual Hibern8 runs
//   5. RootPower suspend/resume/abort transitions mask/restore UHES/UHXS monitoring around manual Hibern8
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "UfsAsyncQueue.h"
#include "UfsReset.h"

namespace {

using IOReturn = int;
using IOLock = int;
constexpr IOReturn kIOReturnSuccess = 0;

struct FakeHc {
  uint32_t cap = 1U << 23;  // CAP.AUTOH8 supported
  uint32_t ahit = 0;
  uint32_t is = 0;
  uint32_t ie = 0;
  uint32_t db = 0;
  uint32_t tmdb = 0;
  uint32_t hce = 1;
  uint32_t utrlba = 0x1000;
  uint32_t utrlbau = 0;
  uint32_t utrlrsr = 1;
  uint32_t ucmdarg3 = 0;
  bool ahitRejectWrite = false;
  bool ahitRejectRestore = false;

  uint32_t read32 (unsigned off) const
  {
    switch (off) {
      case 0x00: return cap;
      case 0x18: return ahit;
      case 0x20: return is;
      case 0x24: return ie;
      case 0x30: return 0x10fU;
      case 0x34: return hce;
      case 0x50: return utrlba;
      case 0x54: return utrlbau;
      case 0x58: return db;
      case 0x60: return utrlrsr;
      case 0x78: return tmdb;
      case 0x9c: return ucmdarg3;
      default: return 0;
    }
  }
  void write32 (unsigned off, uint32_t v)
  {
    switch (off) {
      case 0x18:
        if (ahitRejectWrite) break;
        if (ahitRejectRestore && v != 0) { ahit = 0x123U; break; }
        ahit = v;
        break;
      case 0x20: is &= ~v; break;  // W1C
      case 0x24: ie = v; break;
      case 0x58: db |= v; break;
      default: break;
    }
  }
};

struct FakeAsyncPort {
  uint64_t nowTick = 100;
  uint32_t ocs[kUfsMaxSlots] = {};
  unsigned recoveries = 0;
  unsigned deliveries = 0;
  unsigned prepared[kUfsMaxSlots] = {};
  bool woken[kUfsMaxSlots] = {};
  int wakeStatus[kUfsMaxSlots] = {};

  void lockIrq () {}
  void unlockIrq () {}
  uint64_t now () const { return nowTick; }
  uint32_t readOcs (unsigned s) const { return ocs[s]; }
  void wakeDirect (unsigned s, int status, uint32_t, bool) { woken[s] = true; wakeStatus[s] = status; }
  void scheduleDelivery (unsigned) { ++deliveries; }
  void armTimeout (uint64_t) {}
  void cancelTimeout () {}
  void lockTimeout () {}
  void unlockTimeout () {}
  void scheduleRecovery () { ++recoveries; }
  void prepareRequeue (unsigned s) { ++prepared[s]; }
};

FakeHc gHc;
FakeAsyncPort gAsyncPort;
UfsSdbQueue<FakeHc> gQueue { gHc };
UfsAsyncEngine<UfsSdbQueue<FakeHc>, FakeAsyncPort> gEngine (gQueue, gAsyncPort);
bool gIrqMode = true;

struct FakeHost {
  uintptr_t hc = 1;
  bool ready = true;
  bool down = false;
  IOLock *lock = nullptr;
} gHost;

IOLock *gSlotLock = nullptr;
bool gHostHeld = false;
uint64_t gHoldWaits = 0;
UfsSlotPool gSlotPool;
void *gSlotWaitHead = nullptr;
uint64_t gStoreRegionBlocks = 0;
uint32_t gTxLaneState = 0;  // 0 = active, 1 = HIBERN8
bool gFailTxRead = false;
bool gManualCmdSawAh8Disabled = false;
bool gManualCmdSawIeUnmonitored = false;
unsigned gPowerPanics = 0;
unsigned gRecoverFaultCalls = 0;

uint32_t read32 (uintptr_t, unsigned off) { return gHc.read32 (off); }
void hostWrite (unsigned off, uint32_t v) { gHc.write32 (off, v); }
void hostPowerLog (const char *, ...) {}
void hostPowerPanic (const char *) { ++gPowerPanics; }
void IOLockLock (IOLock *) {}
void IOLockUnlock (IOLock *) {}
void IOLockWakeup (IOLock *, void *, bool) {}
void IOSleep (unsigned) {}
uint64_t mach_absolute_time () { return gAsyncPort.nowTick; }
uint64_t hostMicros (uint64_t ticks) { return ticks; }
uint32_t hostOutstandingMask () { return gEngine.outstandingMask (); }
bool hostAsyncDown () { return gEngine.isDown (); }
bool hostAsyncRecovering () { return gEngine.isRecovering (); }
bool hostRecoverRun (const char *) { return true; }
bool hostRecoverFault (const char *) { ++gRecoverFaultCalls; return true; }
unsigned storeMode () { return 0; }
int ufsSlot (unsigned i) { return static_cast<int> (i); }
IOReturn hostSyncOn (int) { return kIOReturnSuccess; }
IOReturn hostNop () { return kIOReturnSuccess; }
void hostCpuQosQuiesce () {}
void hostCpuQosResume () {}
void hostAsyncDisarmTimeout () {}
bool hostPowerGateClocks (const char **, uint32_t *gated) { *gated = 9; return true; }
bool hostPowerRestoreClocks (const char **) { return true; }
bool hostPowerClocksUp () { return true; }

uint32_t hostFatalStatusMask ()
{
  return ufsFatalStatusMask (gEngine.isAutoHibern8 (), gEngine.isManualHibern8 ());
}
void hostAutoHibern8Notify (bool on) { gEngine.setAutoHibern8 (on, gIrqMode); }
void hostManualHibern8Notify (bool on) { gEngine.setManualHibern8 (on, gIrqMode); }

bool hostLinkCommand (uint32_t cmd, uint32_t arg, const char **why)
{
  if (cmd == 0x01 && arg == 0x00410000U) {
    if (gFailTxRead) { *why = "DME_GET failed"; return false; }
    gHc.ucmdarg3 = gTxLaneState;
    return true;
  }
  if (cmd == 0x17 || cmd == 0x18) {
    gManualCmdSawAh8Disabled = (gHc.ahit == 0 && !gEngine.isAutoHibern8 ());
    gManualCmdSawIeUnmonitored = ((gHc.ie & kUfsIrqHibern8) == 0);
    hostManualHibern8Notify (true);
    const uint32_t bit = cmd == 0x17 ? 0x40U : 0x20U;
    gHc.is |= bit;
    // Interrupt handler firing during manual Hibern8 must NOT treat UHES/UHXS as fatal.
    assert (gEngine.handleInterrupt () == 0);
    assert (!gEngine.isRecovering ());
    gHc.is &= ~bit;
    gTxLaneState = (cmd == 0x17) ? 1U : 0U;
    hostManualHibern8Notify (false);
    return true;
  }
  *why = "unexpected UIC command";
  return false;
}

#include "RootPower.h"

void resetFixture ()
{
  gHc = {};
  gAsyncPort = {};
  gEngine.reset (32);
  gQueue.enableInterrupts ();
  gIrqMode = true;
  gHost = {};
  gSlotPool.init (32);
  gHostHeld = false;
  gHoldWaits = 0;
  gPower = {};
  gPowerVeto = nullptr;
  gTxLaneState = 0;
  gFailTxRead = false;
  gManualCmdSawAh8Disabled = false;
  gManualCmdSawIeUnmonitored = false;
  gPowerPanics = 0;
  gRecoverFaultCalls = 0;
}

void testDefaultEncodingAndStartup ()
{
  // Linux ufshcd.c default: 150 ms -> AHIT 0xc96 (1 ms scale, timer 150).
  assert (kAhitDefaultMs == 150U);
  assert (ufsAhitEncode (kAhitDefaultMs) == 0xc96U);
  assert (ufsAhitMicros (0xc96U) == 150000ULL);
  assert (ufsAhitEncode (0) == 0U);
  assert (ufsAhitEncode (9) == 0U);
  assert (ufsAhitEncode (10) == 0xc0aU);

  // Default startup clears stale UHES/UHXS, programs AHIT=0xc96, enables UHES/UHXS in IE.
  resetFixture ();
  gHc.is = kUfsHibern8Status;
  hostAutoHibernateStart (kAhitDefaultMs);
  assert (gHc.ahit == 0xc96U && gPower.ahitRuntime == 0xc96U);
  assert ((gHc.is & kUfsHibern8Status) == 0);
  assert (gEngine.isAutoHibern8 ());
  assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));

  // Explicit opt-out (native-ufs-ahit=0) leaves AHIT=0 and UHES/UHXS unmonitored.
  resetFixture ();
  hostAutoHibernateStart (0);
  assert (gHc.ahit == 0 && gPower.ahitRuntime == 0 && !gEngine.isAutoHibern8 ());
  assert (gHc.ie == kUfsIrqEnableMask);

  // Missing CAP.AUTOH8 leaves AHIT=0 and UHES/UHXS unmonitored.
  resetFixture ();
  gHc.cap = 0;
  hostAutoHibernateStart (kAhitDefaultMs);
  assert (gHc.ahit == 0 && gPower.ahitRuntime == 0 && !gEngine.isAutoHibern8 ());
  assert (gHc.ie == kUfsIrqEnableMask);

  // AHIT readback mismatch leaves AHIT=0 and UHES/UHXS unmonitored.
  resetFixture ();
  gHc.ahitRejectWrite = true;
  hostAutoHibernateStart (kAhitDefaultMs);
  assert (gHc.ahit == 0 && gPower.ahitRuntime == 0 && !gEngine.isAutoHibern8 ());
  assert (gHc.ie == kUfsIrqEnableMask);
}

void testAsyncIrqUhesUhxsRecovery ()
{
  // Case 1: AH8 active, UHES (bit 6) and UHXS (bit 5) each trigger recovery, preserve IS, mask IE, and restore IE after reset.
  for (uint32_t errBit : { 0x40U, 0x20U }) {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));

    assert (gEngine.submitDirect (0, 0, 1000));
    assert (gEngine.submitDirect (1, 1, 1000));
    gAsyncPort.ocs[0] = 0;
    gHc.db &= ~1U;       // slot 0 finished before the AH8 error
    gHc.is |= errBit;    // unexpected UHES or UHXS

    assert (gEngine.handleInterrupt () == 0);
    assert (gEngine.isRecovering () && gEngine.fatalCount == 1 && gAsyncPort.recoveries == 1);
    assert (gHc.ie == 0);
    assert ((gHc.is & errBit) == errBit);  // evidence preserved for error handler
    assert (gAsyncPort.woken[0] && gAsyncPort.wakeStatus[0] == kUfsAsyncOk);
    assert (!gAsyncPort.woken[1]);

    // After host reset restores AHIT, finishRecovery re-enables IE including UHES/UHXS and re-rings slot 1.
    gHc.db = 0;
    gHc.is = 0;
    assert (gEngine.finishRecovery (true, true) == 1);
    assert (!gEngine.isRecovering ());
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
    assert (gHc.db == (1U << 1));
    assert (gAsyncPort.prepared[1] == 1);
  }

  // Case 2: Idle link (zero commands in flight) Auto-Hibern8 enter failure (UHES) still triggers recovery.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    gHc.is |= 0x40U;
    assert (gEngine.handleInterrupt () == 0);
    assert (gEngine.isRecovering () && gEngine.fatalCount == 1 && gAsyncPort.recoveries == 1 && gHc.ie == 0);
    gHc.is = 0;
    assert (gEngine.finishRecovery (true, true) == 0);
    assert (!gEngine.isRecovering () && gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
  }

  // Case 3: AH8 disabled -> UHES/UHXS are NOT Auto-Hibern8 errors.
  {
    resetFixture ();
    assert (!gEngine.isAutoHibern8 ());
    assert (!ufsAsyncAutoHibern8Error (0x60U, false, false));
    gHc.is |= 0x60U;
    assert (gEngine.handleInterrupt () == 0);
    assert (!gEngine.isRecovering () && gEngine.fatalCount == 0 && gAsyncPort.recoveries == 0);
    assert (gHc.ie == kUfsIrqEnableMask);
  }

  // Case 4: Manual Hibern8 UIC command active -> IE masks UHES/UHXS and IRQ ignores them.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
    gEngine.setManualHibern8 (true, true);
    assert (gHc.ie == kUfsIrqEnableMask);
    assert (!ufsAsyncAutoHibern8Error (0x60U, true, true));
    gHc.is |= 0x60U;
    assert (gEngine.handleInterrupt () == 0);
    assert (!gEngine.isRecovering () && gEngine.fatalCount == 0 && gAsyncPort.recoveries == 0);
    gHc.is = 0;
    gEngine.setManualHibern8 (false, true);
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
  }
}

struct PollPort {
  uint32_t dbVal = 0;
  uint32_t isVal = 0;
  uint32_t ocsVal = 0;
  unsigned steps = 0;
  uint32_t doorbell () const { return dbVal; }
  uint32_t interrupt () const { return isVal; }
  uint32_t completedOcs () const { return ocsVal; }
  bool expired () { return ++steps > 4; }
  void delay () {}
};

void testTransferPollUhesUhxs ()
{
  // AH8 active, no manual Hibern8: UHES and UHXS terminate poll as Fatal.
  for (uint32_t bit : { 0x40U, 0x20U }) {
    PollPort p { 1U, bit, 15U };
    UfsTransferPoll st;
    assert (pollUfsTransfer (p, st, ufsFatalStatusMask (true, false)) == UfsTransferEnd::Fatal);
    assert ((st.interruptSeen & bit) == bit);
  }

  // AH8 off or manual Hibern8 active: UHES/UHXS do not fail the poll.
  for (uint32_t mask : { ufsFatalStatusMask (false, false), ufsFatalStatusMask (true, true) }) {
    PollPort p { 0U, 0x60U, 0U };
    UfsTransferPoll st;
    assert (pollUfsTransfer (p, st, mask) == UfsTransferEnd::Completed);
    assert (st.ocs == 0U);
  }
}

void testSuspendResumeAndAbortTransitions ()
{
  // Pending UHES while AH8 is active aborts suspend before touching the link.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    gHc.is = 0x40U;
    assert (!hostSuspend ());
    assert (gPower.abortKind == UfsAbort::Link && gPower.state == UfsPower::On);
    assert (gHc.ahit == 0xc96U && gEngine.isAutoHibern8 ());
  }

  // Clean suspend masks UHES/UHXS before manual Hibern8 enter; resume restores AHIT and UHES/UHXS monitoring.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    assert (hostSuspend ());
    assert (gPower.state == UfsPower::Suspended && gHc.ahit == 0 && !gEngine.isAutoHibern8 ());
    assert (gManualCmdSawAh8Disabled && gManualCmdSawIeUnmonitored);
    assert (gHc.ie == kUfsIrqEnableMask);

    gManualCmdSawAh8Disabled = false;
    gManualCmdSawIeUnmonitored = false;
    gHc.is = 0x60U;  // stale UHES/UHXS must be cleared before restoring AHIT
    assert (hostResume ());
    assert (gPower.state == UfsPower::On && gHc.ahit == 0xc96U && gEngine.isAutoHibern8 ());
    assert (gManualCmdSawAh8Disabled && gManualCmdSawIeUnmonitored);
    assert ((gHc.is & kUfsHibern8Status) == 0);
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
    assert (gPowerPanics == 0);
  }

  // Aborted suspend after AHIT=0 restores AHIT and re-enables UHES/UHXS monitoring.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    gFailTxRead = true;
    assert (!hostSuspend ());
    assert (gPower.state == UfsPower::On && gHc.ahit == 0xc96U && gEngine.isAutoHibern8 ());
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
  }

  // Aborted suspend where restoreAhit fails readback clears AHIT=0 and keeps UHES/UHXS monitoring off.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    gFailTxRead = true;
    gHc.ahitRejectRestore = true;
    assert (!hostSuspend ());
    assert (gPower.state == UfsPower::On && gHc.ahit == 0 && !gEngine.isAutoHibern8 ());
    assert (gHc.ie == kUfsIrqEnableMask);
  }

  // Recovery window clears autoHibern8 before resetAndRestore so polled NOP/Query/SSU/TUR commands
  // during reset do not treat transient UHES/UHXS as fatal while AHIT == 0.
  {
    resetFixture ();
    hostAutoHibernateStart (kAhitDefaultMs);
    gHc.is |= 0x40U;
    assert (gEngine.handleInterrupt () == 0);
    assert (gEngine.isRecovering () && gEngine.isAutoHibern8 ());

    // Mirrors hostRecoverRun(): clear autoHibern8 before resetAndRestore().
    gEngine.setAutoHibern8 (false, false);
    assert (!gEngine.isAutoHibern8 ());
    PollPort polledDuringReset { 0U, 0x60U, 0U };
    UfsTransferPoll st;
    assert (pollUfsTransfer (polledDuringReset, st, hostFatalStatusMask ()) == UfsTransferEnd::Completed);

    // Restore AHIT after reset, then finishRecovery re-enables IE including UHES/UHXS.
    gHc.is = 0;
    gEngine.setAutoHibern8 (true, false);
    assert (gEngine.finishRecovery (true, true) == 0);
    assert (!gEngine.isRecovering () && gEngine.isAutoHibern8 ());
    assert (gHc.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
  }
}

namespace rq_test {
using IOReturn = int;
constexpr IOReturn kIOReturnNotReady = 1, kIOReturnBusy = 2, kIOReturnIOError = 3, kIOReturnTimeout = 4;
constexpr unsigned kMillisecondScale = 1;
struct FakeHost { uintptr_t hc = 1; uint64_t phys = 0x880000000ULL; } gHost;
UfsRootDiagnostics gRootDiagnostic;
uint32_t gIs = 0, gHcs = 0x00000208U;  // UCRDY=1, UPMCRS=2 (not PWR_LOCAL -> forces hostLinkCommand error after linkBit latches)
uint64_t gTick = 0;
bool gManualActive = false;
bool gLinkBitClearedBeforeUnmask = false;

uint32_t read32 (uintptr_t, unsigned off)
{
  if (off == 0x20) return gIs;
  if (off == 0x30) return gHcs;
  if (off == 0x98) return 0;  // UIC result = 0
  return 0;
}
void hostWrite (unsigned off, uint32_t v)
{
  if (off == 0x20) gIs &= ~v;
  if (off == 0x90) {
    // Latch UCCS + UHES/UHXS upon DME_HIBERNATE_ENTER (0x17) / DME_HIBERNATE_EXIT (0x18).
    gIs |= 0x400U | (v == 0x17U ? 0x40U : v == 0x18U ? 0x20U : 0U);
  }
}
void recordTransport (IOReturn, uint32_t) {}
void rootStage (const char *) {}
uint64_t mach_absolute_time () { return ++gTick; }
void clock_interval_to_deadline (unsigned ms, unsigned, uint64_t *dl) { *dl = gTick + ms + 10; }
void hostManualHibern8Notify (bool on)
{
  if (!on && gManualActive) {
    // When ~ManualHibern8Guard() unmasks UHES/UHXS, linkBit must already be cleared in IS.
    gLinkBitClearedBeforeUnmask = ((gIs & kUfsHibern8Status) == 0);
  }
  gManualActive = on;
}

#include "RootQueue.h"

void testManualHibern8GuardClearsLinkBitOnError ()
{
  for (uint32_t cmd : { 0x17U, 0x18U }) {
    const uint32_t expectedBit = cmd == 0x17U ? 0x40U : 0x20U;
    gIs = 0;
    gHcs = 0x00000208U;  // UPMCRS = 2 (!= 1 PWR_LOCAL) -> error path after linkBit latches
    gManualActive = false;
    gLinkBitClearedBeforeUnmask = false;
    const char *why = "";
    assert (!hostLinkCommand (cmd, 0, &why));
    assert ((gRootDiagnostic.linkStatus & expectedBit) == expectedBit);  // diagnostic kept the latched bit
    assert (gLinkBitClearedBeforeUnmask);                                // cleared before unmasking UHES/UHXS
    assert ((gIs & expectedBit) == 0 && !gManualActive);
  }
  (void) &hostStopQueue;
  (void) &hostStartQueue;
}
}  // namespace rq_test

}  // namespace

int main ()
{
  testDefaultEncodingAndStartup ();
  testAsyncIrqUhesUhxsRecovery ();
  testTransferPollUhesUhxs ();
  testSuspendResumeAndAbortTransitions ();
  rq_test::testManualHibern8GuardClearsLinkBitOnError ();
  std::printf ("ufs-auto-hibern8: all tests passed\n");
  return 0;
}
