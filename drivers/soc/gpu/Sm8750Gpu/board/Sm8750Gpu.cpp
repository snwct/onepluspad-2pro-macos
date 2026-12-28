// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Gpu's IOKit side (k27 native kext, tooling/k27/kext/Sm8750Gpu.json):
//  - Sm8750Gpu, matched on the platform expert like Sm8750Dwc3/Sm8750Power: probe() declines unless sm8750-gpu=N is given, so without
//    the boot argument nothing is mapped, read or published. N=1: the read-only survey (Sm8750GpuSurvey.cpp) around the driver's S0,
//    which only reads (pins, cmd-db, SMEM, the speed-bin fuse); N=2: the staged bring-up S1..S10 (Adreno830Start.cpp) in polled mode
//    (no interrupt is attached: the k27 KC has no armcpu_spi_enable/disable, the driver's weak defaults refuse the attach and every
//    stage takes its polled path), sm8750-gpu-stop=N stopping after S_N. Both run on a
//    kernel thread of their own, never in matching.
//  - AGXAccelerator: the macOS accelerator, an ordinary IOAccelerator subclass of IOGraphicsFamily. Its personality matches the
//    NativeAdrenoGpuPublished service the driver's S9 registers (only after S0..S8 passed) and carries MetalPluginName
//    TurnipMetal / MetalPluginClassName TurnipMetalDevice, the VM's plugin contract; opens go to
//    core/GpuUserClient.cpp. Without a starter class or virtio-gpu paths (provenance:
//    ../UPSTREAM).
//  - The BootProgress hooks the driver calls (strong definitions; tooling/k27/coalesce-weak.py drops the driver's weak defaults):
//    status rows and stage results, the bring-up register trace (sm8750-gpu-trace) as "Sm8750Gpu: t ..." lines, all through a line
//    ring that a logger thread prints (the hooks run with interrupts off; see the ring below). sm8750-gpu-trace=3 prints the trace
//    synchronously instead, from the thread that makes the access, before it (see "the synchronous trace" below).
//  sm8750-gpu-delay=<s> (default 0): the survey or bring-up thread waits that long first (after the root is up, say), so a hang there
//  does not also stop the boot.
//  The GPU's events (recoveries and their snapshot, page faults) are printed as "Sm8750Gpu: gpu ..." through the same ring, whatever
//  sm8750-gpu-trace says.
//  2026-11-11 (docs/drivers/gpu.md "System suspend", "The LLCC island", "Ceiling slots"):
//  - "sm8750-llcc-island-ready": whether the ADSP's slice of the system cache is reserved;
//  - sm8750-gpu-suspend=1 (A830Suspend.h): in the power tree once the GPU runs; kOff powers it down (the full slumber), the platform
//    sleep action lowers its host votes, the wake action puts them back, kOn wakes it;
//  - "sm8750-gpu-ceiling" with one slot per caller (Sm8750GpuCeiling.h), the lowest wins; sm8750-gpu-ceiling-clients.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <Sm8750BoardTemps.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
SYSCTL_DECL(_machdep);
extern "C" uint32_t erhai_gpu_max_mhz(void);
extern "C" uint32_t erhai_gpu_irq_control(int);
extern "C" uint32_t erhai_gpu_irq_active(void);
extern "C" uint64_t erhai_gpu_irq_diagnostic(unsigned);
#include "Sm8750Gpu.h"
#include "VendorFirmware.h"
#include "Sm8750GpuRows.h"
#include "A830Idle.h"
#include "A830Dcvs.h"
#include "Adreno830Status.h"
#include "Adreno830Device.h"
#include "A830Recovery.h"
#include "GpuFrame.h"
#include "GpuUserClient.h"
#include "Sm8750BandwidthVotes.h"
#include <IOKit/IODeviceTreeSupport.h>
#include "FrameTrace.h"               // erhai: machdep.erhai_trace_gpu_on, the frame timeline ring (off by default)
extern "C" ErhaiTraceRing erhai_trace_gpu;
ErhaiTraceRing erhai_trace_gpu={0,32768,0,nullptr};
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#define SM8750_SCM_LOCK_KERNEL 1
#include <Sm8750ScmLock.h>
#include <Sm8750PowerContract.h>
#include "A830Suspend.h"
#include "A830RsccSnap.h"
#include "A830PowerState.h"
#include "Sm8750GpuCeiling.h"
#include "Sm8750GpuCpuQos.h"
#include "Sm8750GpuIdle.h"
#include "Sm8750GpuSysctl.h"

extern "C" int sm8750_cpuidle_latency_hold(uint32_t max_exit_us);
extern "C" void sm8750_cpuidle_latency_release(int handle);
extern "C" bool adreno830_gpu_busy(void);

extern "C" uint64_t gPhysBase,gPhysSize,gDramBase;
#include <Sm8750DisplayFollow.h>

SYSCTL_DECL(_machdep);

extern "C" const Adreno830Board *sm8750_a830_board(void);

extern "C" int vsnprintf(char *, size_t, const char *, va_list) __attribute__((format(printf, 3, 0)));
extern "C" int get_preemption_level(void);

namespace {
uint32_t gLevel;    // sm8750-gpu
uint32_t gTrace;    // the trace hook writes lines (sm8750-gpu=2 and sm8750-gpu-trace != 0)
uint32_t gTraceSync;   // sm8750-gpu-trace=3: the trace printed synchronously (below)
thread_t gRunThread;   // the starter thread (run below); sm8750-gpu-trace=3's heartbeat reports its IOLog in progress
uint64_t gRunNoteSince;   // mach_absolute_time at which the starter entered sm8750_a830_note's IOLog (0: not inside one)
char gRows[Adreno830StatusRows][Adreno830StatusRowBytes];

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t value = fallback;
  if (!PE_parse_boot_argn(name, &value, sizeof value)) value = fallback;
  return value;
}

const char *stageName(unsigned stage)
{
  static const char *const names[] = {"S0 inputs", "S1 power", "S2 secure CX", "S3 SMMU", "S4 firmware memory", "S5 GMU/HFI",
                                      "S6 CP", "S7 ZAP", "S8 fence", "S9 Metal", "S10 DCVS"};
  return stage < sizeof names / sizeof names[0] ? names[stage] : stage == A830SRunning ? "running" : "?";
}
}  // namespace

extern "C" void sm8750_a830_note(const char *format, ...)
{
  char line[erhai_log::kFormatBufSize];
  va_list ap;
  va_start(ap, format);
  const int n = vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  const bool starter = gTraceSync && gRunThread && current_thread() == gRunThread;
  if (starter) __atomic_store_n(&gRunNoteSince, mach_absolute_time(), __ATOMIC_RELAXED);
  erhai_log::logLine("Sm8750Gpu: ", line);
  if (starter) __atomic_store_n(&gRunNoteSince, 0ull, __ATOMIC_RELAXED);
}

// ---- the line ring ----------------------------------------------------------------------------------------------------------------
// The driver calls its BootProgress hooks in contexts where nothing may be printed: the register trace inside its tracer lock with
// this CPU's interrupts off (A830TraceLock), the status rows under the status block's spin lock. Kernel printf/IOLog end in
// os_log_with_args, which must not run with interrupts off: sm8750-gpu=2's first run printed the trace's first line and hung the
// system right after it (2026-11-11 07:20). So the hooks only copy their line into this ring (a short spin lock with interrupts off,
// a bounded memcpy, nothing else), and the logger thread prints it with IOLog from plain thread context. Since 2026-11-12 a push
// wakes the logger (thread_wakeup after the ring's unlock, only while it waits: callable with interrupts off and with spin locks
// held, it never blocks or prints), so the logger no longer polls every millisecond (1000 wakeups a second whatever the GPU did,
// docs/power.md "Idle wakeups by driver"); it still looks once a second (the canary, the held rows). sm8750-gpu-logger-ms=N polls
// every N ms as before (1: the old behaviour); sm8750-gpu-trace=3 polls every millisecond as before (its heartbeat).
// A full ring drops lines and counts them; the logger says how many. The trace line of an access is in the ring before the access
// is made, but the console shows it only once the logger has printed every line before it: with -v each console line is drawn
// (tens of ms), so the logger can be many seconds and the whole bring-up behind the driver (2026-11-11 "power1": S1's lines 5 s
// after adreno830_start had returned, docs/forensics-2026-11-11.md). The last printed line is then where the logger was, not the
// access in flight; sm8750-gpu-trace=3 (below) prints each line before its access instead.
namespace {
enum : unsigned { RingLines = 2048, RingBytes = 160 };
struct LineRing {
  char (*text)[RingBytes];
  uint64_t *stamp;   // sm8750-gpu-trace=3: mach_absolute_time of each line's push (else null)
  uint32_t head, tail, drops, lock;
};
LineRing gRing;
uint32_t gLoggerPollMs;            // sm8750-gpu-logger-ms: 0 woken by the pushes (default), N poll every N ms (1: before 2026-11-12)
volatile uint32_t gLoggerWaiting;  // the logger is (about to be) blocked on it: a push wakes it

uintptr_t ringLock()
{
  const uintptr_t irq = uintptr_t(ml_set_interrupts_enabled(FALSE));
  while (__atomic_exchange_n(&gRing.lock, 1u, __ATOMIC_ACQUIRE)) {
  }
  return irq;
}
void ringUnlock(uintptr_t irq)
{
  __atomic_store_n(&gRing.lock, 0u, __ATOMIC_RELEASE);
  ml_set_interrupts_enabled(boolean_t(irq));
}

// Any context but a primary interrupt handler; never blocks, never prints.
void ringPush(const char *prefix, const char *text, size_t length)
{
  if (!gRing.text) return;
  const uintptr_t irq = ringLock();
  if (gRing.head - gRing.tail >= RingLines) {
    gRing.drops++;
  } else {
    char *line = gRing.text[gRing.head % RingLines];
    size_t n = 0;
    while (prefix[n] && n < RingBytes - 1) {
      line[n] = prefix[n];
      n++;
    }
    for (size_t i = 0; i < length && text[i] && n < RingBytes - 1; ++i) line[n++] = text[i];
    line[n] = 0;
    if (gRing.stamp) gRing.stamp[gRing.head % RingLines] = mach_absolute_time();
    gRing.head++;
  }
  ringUnlock(irq);
  // The line is in (head stored) before the logger's state is read; the logger stores its state before it reads head: one of the
  // two sees the other (seq_cst on both sides), so no line waits for the logger's next look.
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(&gLoggerWaiting, __ATOMIC_RELAXED)) thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gLoggerWaiting)));
}

bool ringPending()
{
  const uintptr_t irq = ringLock();
  const bool any = gRing.tail != gRing.head;
  ringUnlock(irq);
  return any;
}

bool ringPop(char *out, uint32_t *drops, uint64_t *stamp = nullptr)
{
  const uintptr_t irq = ringLock();
  const bool any = gRing.tail != gRing.head;
  if (any) {
    memcpy(out, gRing.text[gRing.tail % RingLines], RingBytes);
    if (stamp) *stamp = gRing.stamp ? gRing.stamp[gRing.tail % RingLines] : 0;
    gRing.tail++;
  }
  *drops = gRing.drops;
  gRing.drops = 0;
  ringUnlock(irq);
  return any;
}

// The console mailbox canary (2026-11-11): k27 0055/0058 mirror the console into pstore-console=<addr> (cvp@9cb00000, outside XNU's
// DRAM). Across a reset its DRAM decays (1 -> 0, worse when hot), which a dump shows as a damaged signature; during the run nothing
// decays, so a signature word that changes while XNU runs is a real overwrite (by a device, a GPU stream reaching memory untranslated
// above all: sm8750_a830_smmu_routes). The logger reads the word once a second through its own read-only uncached mapping.
struct Canary {
  IOMemoryMap *map;
  volatile const uint32_t *word;
  uint64_t phys;
  uint32_t expected, changes;
};
Canary gCanary;

void canaryStart()
{
  uint64_t base = 0;
  if (!PE_parse_boot_argn("pstore-console", &base, sizeof base) || !base || (base & 0xfff)) return;
  IODeviceMemory *memory = IODeviceMemory::withRange(base, 0x1000);
  gCanary.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
  if (memory) memory->release();
  if (!gCanary.map) return;
  gCanary.word = reinterpret_cast<volatile const uint32_t *>(gCanary.map->getVirtualAddress());
  gCanary.phys = base;
  gCanary.expected = *gCanary.word;
  IOLog("Sm8750Gpu: console mailbox canary at %#llx: signature %#x (watched once a second; a change while XNU runs is an overwrite)\n",
        base, gCanary.expected);
}

void canaryCheck()
{
  if (!gCanary.word) return;
  const uint32_t now = *gCanary.word;
  if (now == gCanary.expected) return;
  gCanary.changes++;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  IOLog("Sm8750Gpu: CONSOLE MAILBOX OVERWRITTEN at %#llx while running (t=%llu s, change %u): signature %#x -> %#x; GPU %s\n", gCanary.phys,
        ns / 1000000000ull, gCanary.changes, gCanary.expected, now, adreno830_running() ? "running" : "not running");
  gCanary.expected = now;
}

void flushHeldRows();   // the status rows held back (below)

// ---- the synchronous trace (sm8750-gpu-trace=3, 2026-11-11) ------------------------------------------------------------------------
// Every trace line is printed by the thread that pushed it, after the tracer's lock is given back and before the access the line
// names: Adreno830Start.cpp's traceAccess calls boot_progress_trace_sync once its line is in the ring, and that drains the ring
// (this line and every line before it) with IOLog. So the console's last "t" line is the access in flight or the one just made,
// whatever the logger was doing. Each line carries the uptime of its push: "Sm8750Gpu: [27.612] t g1.7 GPUCC w 3d99010 8000001".
// Printing only happens in thread context with interrupts on and preemption enabled (never with interrupts off: the 07:20 hang of
// 2026-11-11); a line pushed anywhere else (a caller that masked interrupts) stays in the ring for the logger, as with 1, and the
// heartbeat counts it. The driver itself gets sm8750-gpu-trace=1 (Sm8750GpuBoard.cpp): runs are counted, so a poll costs a few lines.
// The cost is the console's: with -v every line is drawn into the boot framebuffer, so the bring-up takes tens of seconds instead of
// one, and the time between two accesses grows to milliseconds (a sequence that only fails when it is slow fails here, see the
// forensics page). The driver's polls are all bounded already (iteration or time budgets); what cannot be bounded is one access
// or one SMC that never returns, and the heartbeat names that one instead of a guard.
// The heartbeat (the logger, once a second; every 30 s from 120 s after the bring-up returned): the uptime, the lines pushed and
// printed, what the bring-up thread is doing (printing a line, or past it: its access) and the starter thread's phase and whether it
// is inside an IOLog, each with how long. A stall then shows whether the rest of the system still ran, and where the thread stopped.
IOLock *gPrintLock;            // one printer at a time (the bring-up thread or the logger), so the lines keep their order
uint32_t gPrinted, gPrintedSync, gSyncSkipped;   // (lines pushed: gRing.head)
uint32_t gSyncState;           // 0 none yet, 1 printing a line, 2 past its print (the access), 3 adreno830_start returned
uint64_t gSyncSince;           // mach_absolute_time of the state's start
uint32_t gSyncLineNo;          // the number of the line the bring-up thread printed last
char gSyncLast[RingBytes];     // and its text (copied under gSyncSeq: even = stable)
uint32_t gSyncSeq;
uint32_t gRunPhase;            // RunPhase
uint64_t gRunSince;            // the phase's start
enum RunPhase : uint32_t { RunInit, RunDelay, RunSurvey, RunBringUp, RunReport, RunRoutes, RunWait, RunDone };
const char *const kRunPhases[] = {"starting", "sm8750-gpu-delay", "survey", "bring-up", "report", "SMMU routes", "waiting 60 s", "done"};

uint64_t msOf(uint64_t abs)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(abs, &ns);
  return ns / 1000000ull;
}

void runPhase(uint32_t phase)
{
  __atomic_store_n(&gRunSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gRunPhase, phase, __ATOMIC_RELEASE);
}

void printLine(const char *line, uint64_t stamp)
{
  if (gTraceSync && stamp) {
    char prefix[40];
    const uint64_t ms = msOf(stamp);
    snprintf(prefix, sizeof prefix, "Sm8750Gpu: [%llu.%03llu] ", ms / 1000, ms % 1000);
    erhai_log::logLine(prefix, line);
  } else {
    erhai_log::logLine("Sm8750Gpu: ", line);
  }
}

// Drains the ring with IOLog; the caller holds gPrintLock. bringUp: the bring-up thread's drain (its state and last line kept).
void drainRing(bool bringUp)
{
  char line[RingBytes];
  uint32_t drops = 0;
  uint64_t stamp = 0;
  while (ringPop(line, &drops, &stamp)) {
    if (drops) IOLog("Sm8750Gpu: (%u lines dropped: the ring was full)\n", drops);
    const uint32_t number = __atomic_add_fetch(&gPrinted, 1u, __ATOMIC_RELAXED);
    if (bringUp) {
      __atomic_add_fetch(&gSyncSeq, 1u, __ATOMIC_ACQ_REL);   // odd: being written
      memcpy(gSyncLast, line, RingBytes);
      gSyncLineNo = number;
      __atomic_add_fetch(&gSyncSeq, 1u, __ATOMIC_ACQ_REL);
      __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
      __atomic_store_n(&gSyncState, 1u, __ATOMIC_RELEASE);
      __atomic_add_fetch(&gPrintedSync, 1u, __ATOMIC_RELAXED);
    }
    printLine(line, stamp);
  }
  if (drops) IOLog("Sm8750Gpu: (%u lines dropped: the ring was full)\n", drops);
}

void heartbeat()
{
  const uint64_t now = mach_absolute_time();
  char last[RingBytes] = "-";
  uint32_t lineNo = 0;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {   // the bring-up thread may be copying it right now
    const uint32_t before = __atomic_load_n(&gSyncSeq, __ATOMIC_ACQUIRE);
    if (before & 1) continue;
    memcpy(last, gSyncLast, RingBytes);
    lineNo = gSyncLineNo;
    if (__atomic_load_n(&gSyncSeq, __ATOMIC_ACQUIRE) == before) break;
    strlcpy(last, "(changing)", sizeof last);
  }
  last[RingBytes - 1] = 0;
  const uint32_t state = __atomic_load_n(&gSyncState, __ATOMIC_ACQUIRE);
  const uint64_t stateMs = msOf(now - __atomic_load_n(&gSyncSince, __ATOMIC_RELAXED));
  const uint32_t phase = __atomic_load_n(&gRunPhase, __ATOMIC_ACQUIRE);
  const uint64_t noteSince = __atomic_load_n(&gRunNoteSince, __ATOMIC_RELAXED);
  const uint64_t ms = msOf(now);
  const uint32_t head = __atomic_load_n(&gRing.head, __ATOMIC_RELAXED), tail = __atomic_load_n(&gRing.tail, __ATOMIC_RELAXED);
  char what[RingBytes + 64], note[48] = "";
  if (state == 1) snprintf(what, sizeof what, "printing line %u for %llu ms (%s)", lineNo, stateMs, last);
  else if (state == 2) snprintf(what, sizeof what, "past line %u for %llu ms: its access (%s)", lineNo, stateMs, last);
  else if (state == 3) snprintf(what, sizeof what, "adreno830_start returned %llu ms ago", stateMs);
  else snprintf(what, sizeof what, "no line printed yet");
  if (noteSince) snprintf(note, sizeof note, ", inside IOLog for %llu ms", msOf(now - noteSince));
  IOLog("Sm8750Gpu: hb %llu.%03llu s: bring-up thread %s; starter: %s for %llu ms%s; lines pushed %u, printed %u (%u by the bring-up "
        "thread), sync prints skipped %u, backlog %u\n", ms / 1000, ms % 1000, what,
        phase < sizeof kRunPhases / sizeof kRunPhases[0] ? kRunPhases[phase] : "?",
        msOf(now - __atomic_load_n(&gRunSince, __ATOMIC_RELAXED)), note, head, __atomic_load_n(&gPrinted, __ATOMIC_RELAXED),
        __atomic_load_n(&gPrintedSync, __ATOMIC_RELAXED), __atomic_load_n(&gSyncSkipped, __ATOMIC_RELAXED), head - tail);
}

// The logger's wait between passes: woken by a push (ringPush) or at the next once-a-second look (deadline).
void loggerWait(uint64_t deadline)
{
  const wait_result_t w = assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gLoggerWaiting)), THREAD_UNINT, deadline);
  __atomic_store_n(&gLoggerWaiting, 1u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (ringPending()) {
    if (w == THREAD_WAITING) clear_wait(current_thread(), THREAD_AWAKENED);
  } else if (w == THREAD_WAITING) {
    thread_block(THREAD_CONTINUE_NULL);
  }
  __atomic_store_n(&gLoggerWaiting, 0u, __ATOMIC_RELAXED);
}

void logger(void *, wait_result_t)
{
  char line[RingBytes];
  canaryStart();
  uint64_t second = 0, lastBeat = 0, lastLook = mach_absolute_time();
  nanoseconds_to_absolutetime(1000000000ull, &second);
  for (;;) {
    if (gTraceSync && gPrintLock) {
      // Never wait for the bring-up thread's print: if it is stuck inside IOLog, the heartbeat must still come.
      if (IOLockTryLock(gPrintLock)) {
        drainRing(false);
        IOLockUnlock(gPrintLock);
      }
      const uint64_t now = mach_absolute_time();
      const bool late = __atomic_load_n(&gSyncState, __ATOMIC_ACQUIRE) == 3 && now - gSyncSince > 120 * second;
      if (now - lastBeat >= (late ? 30 * second : second)) {
        lastBeat = now;
        heartbeat();
      }
    } else {
      uint32_t drops = 0;
      while (ringPop(line, &drops)) {
        if (drops) IOLog("Sm8750Gpu: (%u lines dropped: the ring was full)\n", drops);
        erhai_log::logLine("Sm8750Gpu: ", line);
      }
      if (drops) IOLog("Sm8750Gpu: (%u lines dropped: the ring was full)\n", drops);
    }
    // Once a second (before 2026-11-12: every 1000th 1 ms pass): the canary and the rows held back.
    const uint64_t now = mach_absolute_time();
    if (now - lastLook >= second) {
      lastLook = now;
      canaryCheck();
      flushHeldRows();
    }
    if (gTraceSync || gLoggerPollMs) {
      IOSleep(gTraceSync ? 1 : gLoggerPollMs);
      continue;
    }
    loggerWait(lastLook + second);
  }
}
}  // namespace

// sm8750-gpu-trace=3: called by traceAccess (Adreno830Start.cpp) after the tracer's lock, before the access (see above).
extern "C" void boot_progress_trace_sync(void)
{
  if (!gTraceSync || !gPrintLock || !gRing.text) return;
  if (!ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level() != 0) {
    __atomic_add_fetch(&gSyncSkipped, 1u, __ATOMIC_RELAXED);   // the logger prints it
    return;
  }
  IOLockLock(gPrintLock);
  drainRing(true);
  __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gSyncState, 2u, __ATOMIC_RELEASE);
  IOLockUnlock(gPrintLock);
}

// ---- BootProgress hooks (Adreno830Status.h): into the ring only ------------------------------------------------------------------
// The overlay rows: each row whose text changed (row 0 the summary, rows 1-3 the diagnostic page of sm8750-gpu-status=2). Once the GPU
// runs ("GPU RUN ..."), the rows change every second (submissions, clock, temperature, the queue figures): the login run printed two
// of them a second for the whole session. From then on a row is printed when it changed and 10 s have passed since it was last, or at
// once when row 0's state (its second word: RUN, LOST, ...) or its fault or hang count changed; a row held back is printed by the
// logger thread when its 10 s are up, so the last state of an idle GPU still shows. Before the GPU runs (the bring-up) every change
// is printed at once, as before. Under the ring's lock (the hook runs under the status block's spin lock, the logger beside it).
namespace {
enum : unsigned { RowSlots = Adreno830StatusRows < 4 ? Adreno830StatusRows : 4 };
const char *const kRowPrefixes[] = {"row0 ", "row1 ", "row2 ", "row3 "};
char gRowHeld[RowSlots][Adreno830StatusRowBytes];
bool gRowPending[RowSlots];
uint64_t gRowShownAt[RowSlots];
uint64_t gRowEvery;   // 10 s in mach_absolute_time units (set by start())

}  // namespace

extern "C" void boot_progress_gpu_rows(const char (*rows)[Adreno830StatusRowBytes], unsigned count)
{
  char out[RowSlots][Adreno830StatusRowBytes];
  bool show[RowSlots] = {};
  const bool running = count && !strncmp(rows[0], "GPU RUN ", 8);
  const uint64_t now = mach_absolute_time();
  const uintptr_t irq = ringLock();
  for (unsigned i = 0; i < count && i < RowSlots; ++i) {
    if (!memcmp(gRows[i], rows[i], Adreno830StatusRowBytes)) {
      gRowPending[i] = false;   // back to what the console shows
      continue;
    }
    bool due = !running || !gRowEvery || now - gRowShownAt[i] >= gRowEvery;
    if (!due && i == 0) due = Sm8750GpuRowZeroStateChanged(gRows[0], rows[0], Adreno830StatusRowBytes);
    if (due) {
      memcpy(gRows[i], rows[i], Adreno830StatusRowBytes);
      gRows[i][Adreno830StatusRowBytes - 1] = 0;
      memcpy(out[i], gRows[i], Adreno830StatusRowBytes);
      gRowShownAt[i] = now;
      gRowPending[i] = false;
      show[i] = true;
    } else {
      memcpy(gRowHeld[i], rows[i], Adreno830StatusRowBytes);
      gRowHeld[i][Adreno830StatusRowBytes - 1] = 0;
      gRowPending[i] = true;
    }
  }
  ringUnlock(irq);
  for (unsigned i = 0; i < RowSlots; ++i)
    if (show[i]) ringPush(kRowPrefixes[i], out[i], Adreno830StatusRowBytes);
}

namespace {
// The logger's once-a-second look: a row held back for 10 s is printed now.
void flushHeldRows()
{
  char out[RowSlots][Adreno830StatusRowBytes];
  bool show[RowSlots] = {};
  const uint64_t now = mach_absolute_time();
  const uintptr_t irq = ringLock();
  for (unsigned i = 0; i < RowSlots; ++i) {
    if (!gRowPending[i] || (gRowEvery && now - gRowShownAt[i] < gRowEvery)) continue;
    memcpy(gRows[i], gRowHeld[i], Adreno830StatusRowBytes);
    memcpy(out[i], gRowHeld[i], Adreno830StatusRowBytes);
    gRowShownAt[i] = now;
    gRowPending[i] = false;
    show[i] = true;
  }
  ringUnlock(irq);
  for (unsigned i = 0; i < RowSlots; ++i)
    if (show[i]) ringPush(kRowPrefixes[i], out[i], Adreno830StatusRowBytes);
}
}  // namespace

// The GPU's event lines (Adreno830Status.h): whatever sm8750-gpu-trace and sm8750-gpu-status say.
extern "C" void boot_progress_gpu_event(const char *text)
{
  if (text) ringPush("gpu ", text, RingBytes);
}
// The hang verdict's snapshot (A830Recovery): what a hang after login has to be read from.
extern "C" void adreno830_board_hang_snapshot(const A830HangSnapshot *s)
{
  static const char *const causes[] = {"none", "hang detect", "CP HW error", "watchdog: no progress", "GMU fault", "GMU watchdog",
                                       "WPTR fence", "self-test", "slumber", "wake", "HFI"};
  using u64 = unsigned long long;
  char line[176];
  snprintf(line, sizeof line, "hang snapshot 1/3: %s (detail %#llx), fence %u of %u submitted, RBBM %08x/%08x INT0 %08x, CX %s GX %s",
           s->cause < sizeof causes / sizeof causes[0] ? causes[s->cause] : "?", u64(s->detail), s->fence, s->lastSubmitted,
           s->rbbmStatus, s->rbbmStatus1, s->int0Status, s->cxOn ? "on" : "off", s->gxOn ? "on" : "off");
  boot_progress_gpu_event(line);
  snprintf(line, sizeof line, "hang snapshot 2/3: RPTR %u WPTR %u, BR IB1 %#llx+%u IB2 %#llx+%u, RL error %08x %08x", s->cpRptr, s->cpWptr,
           u64(s->ib1Base), s->ib1Rem, u64(s->ib2Base), s->ib2Rem, s->cpRlError[0], s->cpRlError[1]);
  boot_progress_gpu_event(line);
  snprintf(line, sizeof line, "hang snapshot 3/3: BR hw %08x int %08x pipe %08x prot %08x, BV hw %08x int %08x, GPU bank FSR %08x FAR %#llx"
           " UCHE client %u", s->pipeHwFault[0], s->pipeIntStatus[0], s->pipeStatus[0], s->pipeProtect[0], s->pipeHwFault[1],
           s->pipeIntStatus[1], s->smmuFsr[0], u64(s->smmuFar[0]), s->ucheClientPf);
  boot_progress_gpu_event(line);
}

// The kernel-wide secure-call lock (package/include/Sm8750ScmLock.h, docs/scm-lock.md). Sm8750Gpu owns the word, as it owns the DRV-2
// word: it links before every other user, which import this single copy (their descriptors name org.erhai.driver.Sm8750Gpu as a
// library). Its own calls take it through adreno830_board_scm_hold: around every yielding request of the driver's Sm8750Scm (its
// ops->lock/unlock, after/before its SCM mutex) and once around the ZAP's PAS 13 sequence (init_image .. auth_and_reset).
extern "C" volatile uint32_t sm8750_scm_owner;
volatile uint32_t sm8750_scm_owner = 0;
namespace {
SM8750_SCM_KERNEL_LOCK(gScmLock, Sm8750ScmTagA830, "Sm8750Gpu");
}  // namespace
extern "C" void adreno830_board_scm_hold(int take)
{
  if (take) sm8750_scm_kernel_take(&gScmLock);
  else sm8750_scm_kernel_give(&gScmLock);
}

// CPU exit-latency QoS hold while GPU submissions are in flight (Sm8750GpuCpuQos.h; matches NativeUfs.cpp).
namespace {
sm8750gpu::GpuCpuQos gCpuQos;
IOLock *gCpuQosLock;
thread_call_t gCpuQosCall;

struct XnuGpuCpuQosPort {
  uint64_t now() { return mach_absolute_time(); }
  uint64_t ticks(uint32_t us)
  {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval(us, kMicrosecondScale, &abs);
    return abs;
  }
  int hold(uint32_t limitUs) { return sm8750_cpuidle_latency_hold(limitUs); }
  void release(int handle) { sm8750_cpuidle_latency_release(handle); }
  bool busy() { return adreno830_gpu_busy(); }
  void arm(uint64_t delayTicks)
  {
    if (gCpuQosCall) thread_call_enter_delayed(gCpuQosCall, mach_absolute_time() + delayTicks);
  }
  void cancel()
  {
    if (gCpuQosCall) thread_call_cancel(gCpuQosCall);
  }
  void lock() { IOLockLock(gCpuQosLock); }
  void unlock() { IOLockUnlock(gCpuQosLock); }
};
XnuGpuCpuQosPort gCpuQosPort;

void gpuCpuQosTimerFn(thread_call_param_t, thread_call_param_t)
{
  if (gCpuQosLock) sm8750gpu::gpuCpuQosTimer(gCpuQosPort, gCpuQos);
}
}  // namespace

extern "C" void adreno830_board_gpu_submitted(void)
{
  if (gCpuQosLock && gCpuQosCall) sm8750gpu::gpuCpuQosSubmit(gCpuQosPort, gCpuQos);
}
extern "C" void adreno830_board_gpu_retired(void)
{
  if (gCpuQosLock && gCpuQosCall) sm8750gpu::gpuCpuQosRetired(gCpuQosPort, gCpuQos);
}
extern "C" void adreno830_board_gpu_quiesce(void)
{
  if (gCpuQosLock && gCpuQosCall) sm8750gpu::gpuCpuQosQuiesce(gCpuQosPort, gCpuQos);
}
extern "C" void adreno830_board_gpu_resume(void)
{
  if (gCpuQosLock && gCpuQosCall) sm8750gpu::gpuCpuQosResume(gCpuQosPort, gCpuQos);
}

// The WCN7860 PMU's shared rails (package/include/Sm8750WcnRails.h, docs/drivers/bluetooth.md §7.1): the state and lock words of the
// two radios' drivers (Sm8750Wifi, Sm8750Bluetooth), kept here for the same reason as the words above: Sm8750Gpu links before both,
// which import this single copy. Sm8750Gpu itself never touches them.
extern "C" volatile uint32_t sm8750_wcn_rails_state;
volatile uint32_t sm8750_wcn_rails_state = 0;
extern "C" volatile uint32_t sm8750_wcn_pmu_owner;
volatile uint32_t sm8750_wcn_pmu_owner = 0;

// The shared multimedia votes (package/include/Sm8750MmVotes.h, docs/drivers/camera.md §4.3.1): MXC, MMCX and BCM MM1 on apps DRV-2,
// reference-counted between Sm8750Video and Sm8750Camera (the display's floor in its own word): the lock and the state words, kept
// here for the same reason as the words above. Sm8750Gpu itself never touches them (it votes none of the three).
extern "C" volatile uint32_t sm8750_mm_votes_owner;
volatile uint32_t sm8750_mm_votes_owner = 0;
extern "C" volatile uint32_t sm8750_mm_votes[32];
volatile uint32_t sm8750_mm_votes[32] = {};

namespace {
__attribute__((format(printf, 1, 2))) void gpuLine(const char *format, ...)
{
  char line[RingBytes];
  va_list ap;
  va_start(ap, format);
  vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  boot_progress_gpu_event(line);
}
}  // namespace

// The idle GPU (adreno830/A830Idle.h): sm8750-gpu-idle-ms=<ms> (4000, 100..60000): quiet this long -> slumber.
extern "C" void adreno830_board_idle(A830IdleConfig *config)
{
  if (!config) return;
  // 4 s quiet window avoids slumber/wake churn between interactive taps while still slumbering before idle_power's 5 s settle (A830Idle.h).
  const uint32_t ms = bootArg("sm8750-gpu-idle-ms", 4000);
  config->idleMs = ms < 100 ? 100 : ms > 60000 ? 60000 : ms;
  gpuLine("idle: slumber after %u ms", config->idleMs);
}

extern "C" void adreno830_board_idle_event(const A830IdleEvent *e)
{
  if (!e) return;
  switch (e->kind) {
  case A830IdleEventSlumber:
    gpuLine("idle -> slumber after %llu ms quiet (#%u, entry %u us); votes CX %#x MX %#x DDR %u MB/s, %u in each channel",
            (unsigned long long)e->ms, e->count, e->us, e->cxVlvl, e->mxVlvl, e->ddrAverage / 1000, e->ddrPeak / 1000);
    break;
  case A830IdleEventWake:
    gpuLine("wake after %llu ms asleep (#%u): the wake took %u.%03u ms (what the first submission waited)", (unsigned long long)e->ms,
            e->count, e->us / 1000, e->us % 1000);
    break;
  case A830IdleEventFloor:
    gpuLine("idle: the boot's votes %s (rpmh %d): DDR %u MB/s, %u in each channel, CX %#x MX %#x; the GMU votes the GPU's own",
            e->result ? "could not drop" : "went to what is needed", e->result, e->ddrAverage / 1000, e->ddrPeak / 1000, e->cxVlvl, e->mxVlvl);
    break;
  case A830IdleEventSummary:
    gpuLine("idle last %llu s: slumbers %u, wakes %u, longest wake %u.%03u ms", (unsigned long long)(e->ms / 1000), e->slumbers, e->wakes,
            e->maxWakeUs / 1000, e->maxWakeUs % 1000);
    break;
  default:
    break;
  }
}
extern "C" void boot_progress_display_status(const char *detail, uint64_t value)
{
  char text[96];
  snprintf(text, sizeof text, "%s %#llx", detail ? detail : "-", value);
  ringPush("status ", text, sizeof text);
}
// The register trace: called before each traced access, inside the tracer's lock with interrupts off.
extern "C" void boot_progress_trace(const char *text)
{
  if (gTrace && text) ringPush("t ", text, RingBytes);
}
extern "C" int boot_progress_trace_enabled(void) { return gTrace ? 1 : 0; }

extern "C" void sm8750_a830_report(IOReturn result)
{
  const Adreno830Status &s = adreno830_status;
  sm8750_a830_note("adreno830_start: %#x; stage %u (%s) state %u step %#x reason %u ioreturn %#x reg %#llx value %#llx expect %#llx",
                  result, s.stage, stageName(s.stage), s.state, s.step, s.reason, s.ioreturn, s.reg, s.value, s.expect);
  const Adreno830Failure *f = adreno830_last_failure();
  if (f && (f->stage || f->step || f->reason || f->ior))
    sm8750_a830_note("last failure: S%u step %#x reason %u ior %#x reg %#llx value %#llx expect %#llx", f->stage, f->step, f->reason,
                    f->ior, f->reg, f->value, f->expect);
  sm8750_a830_note("S0 facts: soc %u feature %#x speed-bin %#x boot %u ms; aux0 %#llx aux1 %#llx", s.soc_id,
                  s.feature_code, s.speed_bin, s.boot_ms, s.aux[0], s.aux[1]);
  for (unsigned i = 0; i < A830StageCount; ++i)
    if (s.stage_us[i]) sm8750_a830_note("stage %s: %u us", stageName(i), s.stage_us[i]);
  for (unsigned i = 0; i < Adreno830StatusRows; ++i)
    if (s.rows[i][0]) sm8750_a830_note("row%u %.*s", i, int(Adreno830StatusRowBytes), s.rows[i]);
}

// ---- the LLCC island slice --------------------------------------------------------------------------------------------------------
// ISLAND1 (SCID 12), the ADSP's island cache: the kernel reserves its ways before the ADSP starts (sm8750_pm.c), and a write after that
// is an SError. Read only here, for "sm8750-llcc-island-ready" (Sm8750PowerContract.h sm8750power::llccIslandReady).
namespace {
constexpr uint64_t kIslandAttr0 = 0x26800000 + 0x41000 + 64 * 12;   // llcc-qcom.c LLCC_V6_TRP_ATTR0_CFGn; ATTR1 at +8
volatile const uint32_t *gIsland;

bool islandReady()
{
  const volatile uint32_t *attr = __atomic_load_n(&gIsland, __ATOMIC_ACQUIRE);
  return attr && attr[0] == 0x7fffffff && attr[2] == 0;   // every way reserved, none a bonus way
}

void islandStart()
{
  IODeviceMemory *memory = IODeviceMemory::withRange(kIslandAttr0 & ~0xfffull, 0x1000);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
  OSSafeReleaseNULL(memory);
  if (!map) return;
  __atomic_store_n(&gIsland, reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress() + (kIslandAttr0 & 0xfff)), __ATOMIC_RELEASE);
  sm8750_a830_note("llcc: island %s", islandReady() ? "reserved" : "NOT reserved: the audio driver keeps the ADSP's clock votes");
}
}  // namespace

// machdep.sm8750_gpu_memory: what the GPU holds and for whom (GpuDevice::describe).
namespace {
int sysctlGpuMemory(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  GpuDevice *device=GpuStarted();
  if(!device)return SYSCTL_OUT(req,"none\n",6);
  constexpr size_t kBytes=8192;
  char *text=static_cast<char *>(IOMallocData(kBytes));
  if(!text)return ENOMEM;
  const int error=SYSCTL_OUT(req,text,device->describe(text,kBytes)+1);
  IOFreeData(text,kBytes);
  return error;
}
// machdep.sm8750_bandwidth: who needs how much of the DRAM and what is voted for it (Sm8750Bandwidth.h), and the rails' votes.
int sysctlBandwidth(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  static const char *const names[SM8750_BANDWIDTH_USERS]={"display","external display","storage","cpu0","cpu1"};
  Sm8750BandwidthVotes &votes=Sm8750Bandwidth();
  const Sm8750BandwidthVotes::Report r=votes.report();
  uint32_t cx=0,mx=0;
  adreno830_host_votes(&cx,&mx);
  char text[400];
  int used=snprintf(text,sizeof text,"voted %u MB/s, %u in each channel%s; raised %u, lowered %u, failed %u; CX %#x MX %#x\n",r.sent.average/1000,
                    r.sent.peak/1000,r.parked?" (asleep)":"",r.raised,r.lowered,r.failed,cx,mx);
  for(unsigned user=0;user<SM8750_BANDWIDTH_USERS;++user) {
    const Sm8750BandwidthRate need=votes.needOf(user);
    used+=snprintf(text+used,sizeof text-size_t(used),"%s %u MB/s, %u in each channel\n",names[user],need.average/1000,need.peak/1000);
  }
  return SYSCTL_OUT(req,text,size_t(used)+1);
}
void registerBandwidth()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="sm8750_bandwidth";oid.oid_handler=sysctlBandwidth;oid.oid_fmt="A";
  oid.oid_descr="who needs how much of the DRAM, and the votes for it";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- the boost floor (sm8750-gpu-boost, machdep.sm8750_gpu_boost) ----------------------------------------------------------------
volatile uint32_t gBoostEnabled;   // sm8750-gpu-boost=1 at start; machdep.sm8750_gpu_boost 0/1 at run time
uint32_t gBoostArg;                // sm8750-gpu-boost=1 on the command line (never changes)
IOReturn gpuBoost(uintptr_t arg, uintptr_t hold, uintptr_t cap)
{
  // Unsupported only without the boot argument (senders stop asking for the boot); switched off at run time: Offline, so the senders
  // keep asking and the next switch-on works at once (gpu-boost342a: the A/B's first "off" ended the senders for the rest of the boot).
  if (!gBoostArg) return kIOReturnUnsupported;
  if (!__atomic_load_n(&gBoostEnabled, __ATOMIC_ACQUIRE)) return kIOReturnOffline;
  if (!sm8750gpu::boostArgumentsFit(arg, hold, cap)) return kIOReturnBadArgument;
  const uint32_t mhzOrLevel = uint32_t(arg), holdMs = uint32_t(hold), capMhz = uint32_t(cap);
  // param4 a cap for the hold (Sm8750Thermal's launch); 0 none
  if (capMhz ? adreno830_dcvs_boost_capped(mhzOrLevel, holdMs, capMhz) : adreno830_dcvs_boost(mhzOrLevel, holdMs)) return kIOReturnNotReady;
  const uint32_t n = adreno830_dcvs_boost_requests();
  if (n <= 3 || n % 1000 == 0)
    gpuLine("boost #%u: %u%s for %u ms (sm8750-gpu-boost; every ceiling still wins)", n, mhzOrLevel, mhzOrLevel == 0 ? " (input)" :
            mhzOrLevel <= 16 ? " (GMU level)" : " MHz", holdMs);
  return kIOReturnSuccess;
}
int sysctlGpuBoost(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gBoostEnabled, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  if (value && !gBoostArg) return EPERM;   // the boot argument decides whether senders exist at all
  __atomic_store_n(&gBoostEnabled, uint32_t(value), __ATOMIC_RELEASE);
  gpuLine("boost %s (machdep.sm8750_gpu_boost; %u requests so far)", value ? "on" : "off", adreno830_dcvs_boost_requests());
  return 0;
}
void registerGpuBoost()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="sm8750_gpu_boost";oid.oid_handler=sysctlGpuBoost;oid.oid_fmt="I";
  oid.oid_descr="GPU boost floor requests (sm8750-gpu-boost) taken: 1, refused: 0";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// machdep.sm8750_gpu_busy (read-only, gpu-boost342c): the frame-weighted counters an A/B diffs between its marks (A830DcvsStats).
int sysctlGpuBusy(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  A830DcvsBusy v;
  if(!adreno830_dcvs_busy(&v))return SYSCTL_OUT(req,"none\n",6);
  char line[640];
  size_t used=0;
  const auto add=[&](const char *format,auto... values) {
    const int n=snprintf(line+used,sizeof line-used,format,values...);
    if(n>0)used+=size_t(n)<sizeof line-used?size_t(n):sizeof line-used-1;
  };
  add("busy_us %llu low_busy_us %llu submits %u bursts %u low_submits %u ms_at_mhz",(unsigned long long)(v.busyNs/1000),
      (unsigned long long)(v.lowBusyNs/1000),v.submits,v.bursts,v.lowSubmits);
  for(unsigned i=0;i<v.levels;++i)add(" %u:%llu",v.level[i].mhz,(unsigned long long)(v.level[i].ns/1000000));
  add("%s","\n");
  return SYSCTL_OUT(req,line,used+1);
}
void registerGpuBusy()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="sm8750_gpu_busy";oid.oid_handler=sysctlGpuBusy;oid.oid_fmt="A";
  oid.oid_descr="GPU busy time (all, at the lowest level), submissions, bursts, burst submissions at the lowest level, time at each clock (0: asleep)";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
void registerGpuMemory()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="sm8750_gpu_memory";oid.oid_handler=sysctlGpuMemory;oid.oid_fmt="A";
  oid.oid_descr="GPU memory held, surfaces, page faults and every client's bytes and unfinished jobs";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- test-only GPU fault injection (sm8750-gpu-fault-test=1, machdep.sm8750_gpu_fault_test; gpu-daily3, from gpu/daily3c 6b890883) ------
// Inert without the boot argument: the sysctl is then not registered. Root writes 1 (a software-watchdog hang, the class of the
// gpu-daily1 iconservicesagent hang) or 2 (a CP hang) and the fault is reported to A830Recovery exactly as the fence watchdog or the
// hang interrupt would report it; the recovery that follows is the real one (on the daily line: the daily recovery, no strict). Nothing
// stops the GPU: whoever's job happens to be in flight is the "culprit". Read:
// injections so far.
uint32_t gFaultTests;
int sysctlGpuFaultTest(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&gFaultTests,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value!=1 && value!=2)return EINVAL;
  const uint32_t n=__atomic_add_fetch(&gFaultTests,1u,__ATOMIC_ACQ_REL);
  gpuLine("fault test #%u: %s reported to the recovery (machdep.sm8750_gpu_fault_test, sm8750-gpu-fault-test=1)",n,
          value==1?"a watchdog hang":"a CP hang");
  adreno830_recovery_report(value==1?uint8_t(A830FaultWatchdog):uint8_t(A830FaultHang),0x7E57000000000000ull|n);
  return 0;
}
void registerGpuFaultTest()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="sm8750_gpu_fault_test";oid.oid_handler=sysctlGpuFaultTest;oid.oid_fmt="I";
  oid.oid_descr="Test only (sm8750-gpu-fault-test=1): 1 reports a watchdog hang, 2 a CP hang to the GPU recovery";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- the recovery's counters: machdep.sm8750_gpu_recovery (read only) ------------------------------------------------------------------
int sysctlGpuRecovery(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  A830RecoveryStats s{};
  if(!adreno830_recovery_stats(&s))return SYSCTL_OUT(req,"none\n",6);
  char line[sm8750gpu::kRecoverySnapshotBytes];
  const size_t bytes=sm8750gpu::recoverySnapshot(line,s);
  return bytes?SYSCTL_OUT(req,line,bytes):EIO;
}
void registerGpuRecovery()
{
  static struct sysctl_oid stats;
  stats.oid_parent=&sysctl__machdep_children;stats.oid_number=OID_AUTO;
  stats.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  stats.oid_name="sm8750_gpu_recovery";stats.oid_handler=sysctlGpuRecovery;stats.oid_fmt="A";
  stats.oid_descr="GPU recovery counters: lost, recoveries, replays, jobs replayed and failed, step failures, last and longest gate-to-open time (us), "
                  "the lost cause";
  stats.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&stats);
}
} // namespace

// ---- the GPU's ceiling slots (Sm8750GpuCeiling.h) ---------------------------------------------------------------------------------
namespace {
IOLock *gCeilingLock;
sm8750gpu::CeilingSlots gCeiling;
uint32_t gCeilingChanges;

IOReturn ceilingSet(uintptr_t client, uintptr_t khz)
{
  if (gCeilingLock) IOLockLock(gCeilingLock);
  bool changed = false;
  if (!gCeiling.set(client, khz, &changed)) {
    if (gCeilingLock) IOLockUnlock(gCeilingLock);
    return kIOReturnBadArgument;
  }
  const sm8750gpu::CeilingSlots now = gCeiling;
  if (changed) adreno830_dcvs_set_ceiling(now.effective);
  const uint32_t n = changed ? ++gCeilingChanges : 0;
  if (gCeilingLock) IOLockUnlock(gCeilingLock);
  if (changed && A830IdleLogged(n)) {
    if (now.effective)
      gpuLine("ceiling %u MHz (%s's; slots thermal %u, power profile %u, %u, %u MHz; the lowest wins; #%u)", now.effective / 1000,
              sm8750gpu::ceilingClientName(now.holder()), now.khz[0] / 1000, now.khz[1] / 1000, now.khz[2] / 1000, now.khz[3] / 1000, n);
    else
      gpuLine("ceiling cleared (no slot holds one; #%u)", n);
  }
  return kIOReturnSuccess;
}
}  // namespace

namespace {
struct sysctl_oid gGpuControls[12];
int gpuControl(struct sysctl_oid *oid,void *,int which,struct sysctl_req *req)
{
  if(which>=4) {
    uint64_t value=erhai_gpu_irq_diagnostic(unsigned(which-4));
    return sysctl_handle_quad(oid,&value,0,req);
  }
  int value=0;
  if(which==0) {
    IOLockLock(gCeilingLock);
    value=int(gCeiling.khz[2]/1000);
    IOLockUnlock(gCeilingLock);
  } else if(which==1)value=int(erhai_gpu_max_mhz());
  else if(which==2)value=int(erhai_gpu_irq_control(-1));
  else value=int(erhai_gpu_irq_active());
  const int error=sysctl_handle_int(oid,&value,0,req);
  if(error || !req->newptr)return error;
  if(which==0) {
    if(value<0 || uint32_t(value)>erhai_gpu_max_mhz())return EINVAL;
    return ceilingSet(2,uint32_t(value)*1000)==kIOReturnSuccess?0:EIO;
  }
  if(which!=2)return EPERM;
  if(value!=0 && value!=1)return EINVAL;
  erhai_gpu_irq_control(value);   // Applied by the power-serialized service at its next status tick.
  return 0;
}
void registerGpuControls()
{
  if(!gCeilingLock)return;
  const char *names[]={"sm8750_gpu_max_mhz","sm8750_gpu_max_available_mhz","sm8750_gpu_irq","sm8750_gpu_irq_active",
      "sm8750_gpu_irq_attached","sm8750_gpu_irq_off","sm8750_gpu_irq_polled","sm8750_gpu_irq_count",
      "sm8750_gpu_fence_irqs","sm8750_gpu_fence_signals","sm8750_gpu_irq_attach_result",
      "sm8750_gpu_fence_late_wakes"};
  const char *descriptions[]={"GPU user ceiling MHz (0: none)","GPU highest available MHz (the table top, or the fastest level without ACD when ACD is off)",
      "GPU fence interrupts requested (0/1)","GPU fence interrupts active (0: polling fallback)",
      "GPU SPI attached", "GPU storm guard off", "GPU polling selected", "GIC GPU SPI dispatches",
      "GPU cache flush timestamp interrupts", "Fence interrupt signals to waiters", "Boot GPU SPI attach IOReturn",
      "Fence completions after polling deadlines"};
  for(unsigned i=0;i<sizeof names/sizeof names[0];++i) {
    auto &o=gGpuControls[i];
    const bool quad=i>=4,writable=i==0 || i==2;
    o.oid_parent=&sysctl__machdep_children;o.oid_number=OID_AUTO;
    o.oid_kind=int((quad?CTLTYPE_QUAD:CTLTYPE_INT)|CTLFLAG_LOCKED|CTLFLAG_OID2|(writable?CTLFLAG_RW:CTLFLAG_RD));
    o.oid_name=names[i];o.oid_handler=gpuControl;o.oid_arg2=int(i);o.oid_fmt=quad?"QU":"I";
    o.oid_descr=descriptions[i];o.oid_version=SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
  }
  // erhai: the GPU half of the frame timeline (FrameTrace.h): submissions with their pid, fence retirements, DCVS frequency.
  static struct sysctl_oid traceOids[2];
  static bool traceRegistered;
  if(!traceRegistered) {
    erhaiTraceRegister(traceOids,"erhai_trace_gpu_on","erhai_trace_gpu",
        [](struct sysctl_oid *oid,void *,int,struct sysctl_req *req) {return erhaiTraceControl(&erhai_trace_gpu,oid,req);},
        [](struct sysctl_oid *,void *,int,struct sysctl_req *req) {return erhaiTraceRead(&erhai_trace_gpu,req);});
    traceRegistered=true;
  }
}
} // namespace

// ---- the system suspend (A830Suspend.h, sm8750-gpu-suspend=1) --------------------------------------------------------------------
// kOff and kOn on a thread call (acknowledgeSetPowerState when done: the wait for quiet and a recovery can take seconds); the host
// votes in the platform sleep and wake actions (IOPlatformSleepAction / IOPlatformWakeAction, installed from the service's properties:
// IOCPUSleepKernel runs them after every driver's kOff and before any kOn). Lines through sm8750_a830_note: all of it is thread context
// and the logger thread may not run again before the CPUs park.
namespace {
A830SuspendConfig gSuspendConfig;
A830SuspendMachine gSuspend;
IOService *gService;            // the Sm8750Gpu instance
IOService *gDpu;                // Sm8750Dpu, looked up at kOff (retained until kOn)
thread_call_t gPmCall;
unsigned long gPmTarget;
bool gJoined;
uint32_t gStartDone;
constexpr uint32_t kActionPriority = 100000;   // late in PreSleep, early in PostResume (the wake queue runs in reverse)
constexpr uint32_t kPmBudgetUs = 10 * 1000 * 1000;

const char *scanoutName(sm8750power::Scanout s)
{
  return s == sm8750power::Scanout::stopped ? "stopped" : s == sm8750power::Scanout::running ? "running" : "unknown (running)";
}

void suspendPublish()
{
  if (!gService) return;
  char text[160];
  snprintf(text, sizeof text, "suspends %u, refused %u, votes down %u, vote failures %u, wakes %u (failed %u, over %u ms: %u), longest %u us",
           gSuspend.suspends, gSuspend.refusals, gSuspend.voteDowns,
           gSuspend.voteFailures, gSuspend.wakes, gSuspend.wakeFailures, gSuspendConfig.wakeBoundMs, gSuspend.overBound,
           gSuspend.maxWakeUs);
  gService->setProperty("sm8750-gpu-suspend", text);
}

void suspendGpu()
{
  const unsigned n = gSuspend.suspends + gSuspend.refusals + 1;
  if (!gSuspend.sleepWanted()) {
    sm8750_a830_note("gpu suspend #%u: not taking part (its votes are still down): the GPU and its votes stay as they are", n);
    return;
  }
  if (gDpu) gDpu->release();
  OSDictionary *matching = IOService::serviceMatching("Sm8750Dpu");
  gDpu = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  A830SuspendReport r{};
  // sm8750-gpu-suspend-fail-test=N (a test hook, default 0): suspend N counts as a failed entry without touching the GPU.
  const bool failTest = gSuspendConfig.failTest && n == gSuspendConfig.failTest;
  const IOReturn result = failTest ? kIOReturnIOError : adreno830_suspend_gpu(&r);
  uint8_t outcome = A830SuspendFailed;
  if (result == kIOReturnSuccess) outcome = A830SuspendOk;
  else if (result == kIOReturnNotReady) outcome = A830SuspendOff;
  else if (result == kIOReturnNotResponding) outcome = A830SuspendLost;
  gSuspend.sleepDone(outcome);
  switch (outcome) {
  case A830SuspendOk:
    sm8750_a830_note("gpu suspend #%u: GPU down in %u.%03u ms (quiet after %u us; %s; %s): submissions wait for the resume", n,
                    (r.waitedUs + r.entryUs) / 1000, (r.waitedUs + r.entryUs) % 1000, r.waitedUs,
                    r.alreadyAsleep ? "already in its full slumber" : "full slumber entered",
                    r.cxCollapsed || r.alreadyAsleep ? "CX GDSC collapsed" : "CX STILL ON: another voter keeps the GDSC");
    a830FormatRsccSnap(adreno830_last_rscc_snap(), adreno830_cmd_db(), n, A830RsccMaxNoteBody,
                       [](void *, const char *line) { sm8750_a830_note("%s", line); }, nullptr);
    break;
  case A830SuspendOff:
    sm8750_a830_note("gpu suspend #%u: not taking part (the GPU is not running): its votes stay as they are", n);
    break;
  case A830SuspendLost:
    sm8750_a830_note("gpu suspend #%u: the GPU is lost: nothing of it is touched, its votes stay", n);
    break;
  default: {
    // The recovery has the GPU: it ends (brought back or lost) before this kOff does, so the sleep never freezes a GPU half down.
    A830PowerState *power = failTest ? nullptr : adreno830_power_state();
    if (power) power->waitSettled();
    const IOReturn c = sm8750power::cancelSystemSleep("Sm8750Gpu", "the GPU's slumber entry failed");
    sm8750_a830_note("gpu suspend #%u: the slumber entry FAILED (%#x%s); the recovery %s; cancel of the sleep: %s", n, unsigned(result),
                    failTest ? ", sm8750-gpu-suspend-fail-test" : "",
                    !power ? "was not involved" : power->phase() == A830PowerActive ? "brought the GPU back" : "lost it",
                    c == kIOReturnSuccess ? "taken, nothing is suspended"
                    : c == kIOReturnUnsupported ? "REFUSED by the kernel (no sm8750-sleep): the system sleeps with the GPU up"
                    : c == kIOReturnNotReady ? "no system sleep in progress" : "too late");
    break;
  }
  }
  suspendPublish();
}

void votesDown()
{
  if (!gSuspend.votesDownWanted()) return;
  sm8750power::Scanout scanout = sm8750power::displayScanout(gDpu);
  // Sm8750Dpu's panel sleep runs on its own thread after the display went off: give it displayWaitMs to finish.
  uint32_t waited = 0;
  while (gDpu && scanout == sm8750power::Scanout::running && waited < gSuspendConfig.displayWaitMs) {
    IOSleep(10);
    waited += 10;
    scanout = sm8750power::displayScanout(gDpu);
  }
  A830SuspendReport r{};
  const IOReturn result = adreno830_suspend_votes(uint8_t(scanout), &gSuspendConfig, &r);
  gSuspend.votesDownDone(result == kIOReturnSuccess);
  if (result == kIOReturnSuccess)
    sm8750_a830_note("gpu suspend: votes down in %u us (scanout %s%s): DDR %u -> %u MB/s%s, CX %#x -> %#x, MX %#x -> %#x%s", r.votesUs,
                    scanoutName(scanout), waited ? " after waiting for the panel" : "", r.ddrBefore / 1000, r.ddrAfter / 1000,
                    r.ddrAfter ? " (the display's)" : " (keepalive minimum)", r.cxBefore, r.cxAfter, r.mxBefore, r.mxAfter,
                    r.cxAfter ? "" : " (the rails' votes gone)");
  else
    sm8750_a830_note("gpu suspend: votes NOT lowered (rpmh %d, %#x): put back as they were; the GPU stays down", r.rpmh, unsigned(result));
  suspendPublish();
}

void votesUp(const char *where)
{
  if (!gSuspend.votesUpWanted()) return;
  A830SuspendReport r{};
  const IOReturn result = adreno830_resume_votes(&r);
  gSuspend.votesUpDone(result == kIOReturnSuccess);
  if (result == kIOReturnSuccess)
    sm8750_a830_note("gpu resume: votes back in %u us (%s): CX %#x MX %#x, DDR %u MB/s", r.votesUs, where, r.cxAfter, r.mxAfter,
                    r.ddrAfter / 1000);
  else
    sm8750_a830_note("gpu resume: votes NOT back (%s, rpmh %d): %s", where, r.rpmh,
                    strcmp(where, "kOn") ? "kOn tries again" : "the GPU stays asleep (its gate shut) until a later kOn");
  suspendPublish();
}

// What the wake's CX power-up found (A830CxWakeReading): whether GPU_CC kept the words the power-up programs and CX_MISC its TCM
// retention, and where a failed power-up stopped. One line after the wake's own.
void cxWakeNote(unsigned n, const A830CxWakeReading &cx)
{
  static const char *const steps[] = {"none", "gcc ahb", "resets", "CX GDSC", "GPLL0", "PLL0", "RCGs", "branches", "done"};
  static const char *const statuses[] = {"ok", "argument", "read/write failed", "timeout", "unexpected state"};
  char kept[320];
  int at = 0;
  if (!cx.compared)
    at = snprintf(kept, sizeof kept, "not compared (no reading after a power-up)");
  else if (!cx.lost)
    at = snprintf(kept, sizeof kept, "%u/%u words as after the last power-up", cx.compared, cx.compared);
  else {
    at = snprintf(kept, sizeof kept, "%u/%u words CHANGED since the last power-up:", __builtin_popcount(cx.lost), cx.compared);
    for (unsigned i = 0; i < A830CxKeptWords && at > 0 && size_t(at) < sizeof kept; ++i)
      if (cx.lost & (1u << i))
        at += snprintf(kept + at, sizeof kept - size_t(at), " +%#x %08x->%08x", Sm8750GpuKeptOffsets[i], cx.kept[i], cx.found[i]);
  }
  char tcm[24];
  if (cx.tcmRet == UINT32_MAX) snprintf(tcm, sizeof tcm, "not read");
  else snprintf(tcm, sizeof tcm, "%#x", cx.tcmRet);
  char failure[160] = "";
  if (cx.powerStatus)
    snprintf(failure, sizeof failure, "; the power-up stopped at %s (%s) on %s+%#x = %08x",
             cx.powerStep < sizeof steps / sizeof steps[0] ? steps[cx.powerStep] : "?",
             cx.powerStatus < sizeof statuses / sizeof statuses[0] ? statuses[cx.powerStatus] : "?",
             cx.powerBlock == Sm8750GpuGcc ? "GCC" : "GPU_CC", cx.powerOffset, cx.powerValue);
  sm8750_a830_note("gpu resume #%u: CX as found: GPU_CC %s; TCM_RET_CNTL %s%s%s", n, kept, tcm,
                  cx.coldFound ? ": CX lost, rebuilt cold" : "", failure);
  // The CX GDSC's words (GDSCR/CFG_GDSCR/GDS_HW_CTRL) and the GPU RSC's RSC_STATUS0_DRV0, on a line of their own: this wake against
  // the last one that powered up. Every word in full (%08x); the console continues a long line on the next ("+ ").
  char failed[48] = "";
  if (cx.powerStatus) snprintf(failed, sizeof failed, ", failure %08x/%08x/%08x", cx.gdscFail[0], cx.gdscFail[1], cx.gdscFail[2]);
  char prev[160] = "; no earlier wake that powered up";
  if (cx.prevValid)
    snprintf(prev, sizeof prev, "; the last good wake: off %08x/%08x/%08x, wake %08x/%08x/%08x, RSC %08x", cx.gdscPrevOff[0],
             cx.gdscPrevOff[1], cx.gdscPrevOff[2], cx.gdscPrevFound[0], cx.gdscPrevFound[1], cx.gdscPrevFound[2], cx.rsccPrevFound);
  sm8750_a830_note("gpu resume #%u: CX GDSC (GDSCR/CFG/HW_CTRL) up %08x/%08x/%08x, off %08x/%08x/%08x, wake %08x/%08x/%08x%s, RSC %08x%s", n,
                  cx.gdscUp[0], cx.gdscUp[1], cx.gdscUp[2], cx.gdscOff[0], cx.gdscOff[1], cx.gdscOff[2], cx.gdscFound[0],
                  cx.gdscFound[1], cx.gdscFound[2], failed, cx.rsccFound, prev);
  // The supplies and clocks the GDSC's power-up depends on: the APPS gfx/gmxc votes sent before it, and GPU_CC 0x9088/0x908c/0x9090
  // with the CLK_OFF bits of the six always-on CBCRs (bit i: 0x9004, 0x9008, 0x9064, 0x90cc, 0x93a4, 0x93a8) and of gcc_gpu_cfg_ahb_clk,
  // after the last power-up and where this one failed.
  char gx[64];
  if (cx.gxSent) snprintf(gx, sizeof gx, "gfx.lvl %u gmxc.lvl %u (rpmh %d)", cx.gfxHlvl, cx.gmxcHlvl, cx.gxRpmh);
  else snprintf(gx, sizeof gx, "none sent");
  char fail[96] = "";
  if (cx.powerStatus)
    snprintf(fail, sizeof fail, "; failure %08x/%08x/%08x, AON CLK_OFF %02x, cfg_ahb CLK_OFF %u", cx.cfgFail[0], cx.cfgFail[1],
             cx.cfgFail[2], cx.aonOffFail, cx.ahbOffFail);
  sm8750_a830_note("gpu resume #%u: CX supplies: APPS %s; GPU_CC 9088/908c/9090 up %08x/%08x/%08x, AON CLK_OFF %02x, cfg_ahb CLK_OFF %u%s", n,
                  gx, cx.cfgUp[0], cx.cfgUp[1], cx.cfgUp[2], cx.aonOffUp, cx.ahbOffUp, fail);
  // The same clocks as this wake and the last good one found them, before the votes and the power-up: per always-on CBCR (bit i as
  // above) CLK_OFF and enable, gcc_gpu_cfg_ahb_clk CLK_OFF/enable, GCC's GPLL0 branch votes for GPU_CC (bit 15/16) and GPLL0's lock.
  auto clocks = [](char *out, size_t size, const A830CxClocks &c) {
    if (!c.valid) snprintf(out, size, "not read");
    else
      snprintf(out, size, "AON CLK_OFF %02x EN %02x, cfg_ahb CLK_OFF %u EN %u, GPLL0 votes %u/%u lock %u", c.aonOff, c.aonEn, c.ahbOff,
               c.ahbEn, c.gpll0Vote, c.gpll0DivVote, c.gpll0Lock);
  };
  char pre[96], prevPre[96];
  clocks(pre, sizeof pre, cx.clocksPre);
  clocks(prevPre, sizeof prevPre, cx.clocksPrevPre);
  sm8750_a830_note("gpu resume #%u: CX clocks before the power-up: this wake %s; the last good wake %s", n, pre, prevPre);
}

void resumeGpu()
{
  votesUp("kOn");
  if (gSuspend.votesUpWanted() || !gSuspend.wakeWanted()) {
    suspendPublish();
    return;
  }
  A830SuspendReport r{};
  const IOReturn result = adreno830_resume_gpu(gSuspendConfig.eagerWake, &r);
  gSuspend.wakeDone(result == kIOReturnSuccess, r.wakeUs, gSuspendConfig.eagerWake ? gSuspendConfig.wakeBoundMs : 0);
  if (result != kIOReturnSuccess)
    sm8750_a830_note("gpu resume #%u: the WAKE FAILED (%#x): the recovery has the GPU", gSuspend.wakes + gSuspend.wakeFailures, unsigned(result));
  else if (gSuspendConfig.eagerWake)
    sm8750_a830_note("gpu resume #%u: GPU awake in %u.%03u ms (%s the %u ms bound): the first frame waits for nothing", gSuspend.wakes,
                    r.wakeUs / 1000, r.wakeUs % 1000, r.wakeUs > gSuspendConfig.wakeBoundMs * 1000 ? "OVER" : "within",
                    gSuspendConfig.wakeBoundMs);
  else
    sm8750_a830_note("gpu resume #%u: the gate open, the GPU left asleep (sm8750-gpu-suspend-wake=0): the first submission wakes it",
                    gSuspend.wakes);
  if (gSuspendConfig.eagerWake) cxWakeNote(gSuspend.wakes + gSuspend.wakeFailures, r.cx);
  if (gDpu) {
    gDpu->release();
    gDpu = nullptr;
  }
  suspendPublish();
}

void pmWork(thread_call_param_t, thread_call_param_t)
{
  if (gPmTarget == sm8750power::kOff) suspendGpu();
  else resumeGpu();
  if (gService) gService->acknowledgeSetPowerState();
}

void suspendConfigure(unsigned level)
{
  A830SuspendConfig &c = gSuspendConfig;
  c = A830SuspendConfig{};
  c.enabled = level >= 2 && bootArg("sm8750-gpu-suspend", 0) == 1;
  // 0 once the scanout is known stopped (A830SuspendRailVlvl).
  c.railVlvl = bootArg("sm8750-gpu-suspend-rails", 0);
  c.eagerWake = bootArg("sm8750-gpu-suspend-wake", 1) != 0;
  const uint32_t bound = bootArg("sm8750-gpu-suspend-wake-ms", 100);
  c.wakeBoundMs = bound < 1 ? 1 : bound > 10000 ? 10000 : bound;
  const uint32_t display = bootArg("sm8750-gpu-suspend-display-ms", 300);
  c.displayWaitMs = display > 2000 ? 2000 : display;
  c.failTest = c.enabled ? bootArg("sm8750-gpu-suspend-fail-test", 0) : 0;
}

// The starter thread, once the GPU runs: into the power tree (the contract's two states), so IOPMrootDomain takes the GPU down
// before a system sleep and up after it.
void suspendJoin()
{
  if (!gSuspendConfig.enabled || !gService || gJoined) return;
  while (!__atomic_load_n(&gStartDone, __ATOMIC_ACQUIRE)) IOSleep(10);   // start() always ends with it set
  gPmCall = thread_call_allocate_with_options(pmWork, nullptr, THREAD_CALL_PRIORITY_KERNEL_HIGH, 0);
  gJoined = true;
  const IOReturn r = sm8750power::join(gService);
  sm8750_a830_note("gpu suspend: sm8750-gpu-suspend=1: %s the power tree (%#x): kOff waits for the GPU to be quiet, then the full slumber; "
                  "PreSleep: DDR to the keepalive minimum (the display's need while it scans), CX/MX to %#x%s; PostResume "
                  "puts them back; kOn %s (bound %u ms)", r == kIOReturnSuccess ? "joined" : "COULD NOT JOIN", unsigned(r),
                  gSuspendConfig.railVlvl,
                  gSuspendConfig.railVlvl ? " (at least the panel's while it scans)" : " (the votes gone; the panel's while it scans)",
                  gSuspendConfig.eagerWake ? "wakes the GPU" : "opens the gate (the first submission wakes it)", gSuspendConfig.wakeBoundMs);
  if (r != kIOReturnSuccess) gJoined = false;
  suspendPublish();
}
}  // namespace

// ---- the starter ------------------------------------------------------------------------------------------------------------------
namespace {
void run(void *, wait_result_t)
{
  gRunThread = current_thread();
  runPhase(RunInit);
  const uint32_t delay = bootArg("sm8750-gpu-delay", 0);
  if (delay) {
    runPhase(RunDelay);
    sm8750_a830_note("sm8750-gpu-delay=%u: waiting %u s before the %s", delay, delay, gLevel == 1 ? "survey" : "bring-up");
    IOSleep(delay * 1000);
  }
  islandStart();
  const uint32_t defaultMask = gLevel == 1 ? uint32_t(Sm8750GpuSurveyDefault) : 0u;
  const uint32_t mask = bootArg("sm8750-gpu-survey", defaultMask);
  if (gLevel == 1) {
    runPhase(RunSurvey);
    sm8750_a830_note("sm8750-gpu=1: read-only survey (mask %#x) around the driver's S0; nothing is written, nothing is published", mask);
    sm8750_a830_survey(mask & Sm8750GpuSurveyInputs);
    sm8750_a830_note("S0 (board inputs, read only): adreno830_start with sm8750-gpu-stop=0");
    sm8750_a830_report(sm8750_a830_board_start(1));
    sm8750_a830_survey(mask & ~uint32_t(Sm8750GpuSurveyInputs));
    sm8750_a830_note("survey done (sm8750-gpu=1)");
    runPhase(RunDone);
    return;
  }
  sm8750_a830_note("sm8750-gpu=2: staged bring-up S1..S10, polled (sm8750-gpu-stop=%d, trace %u%s)", int(bootArg("sm8750-gpu-stop", ~0u)),
                  gTrace, gTraceSync ? ", synchronous: sm8750-gpu-trace=3, a heartbeat every second" : "");
  if (mask) {
    runPhase(RunSurvey);
    sm8750_a830_survey(mask);   // sm8750-gpu-survey=<mask>: the read-only survey first
  }
  runPhase(RunBringUp);
  const IOReturn result = sm8750_a830_board_start(2);
  __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gSyncState, 3u, __ATOMIC_RELEASE);
  runPhase(RunReport);
  sm8750_a830_report(result);
  sm8750_a830_note("bring-up %s", adreno830_running() ? "done: the GPU runs" : result == kIOReturnSuccess ? "stopped (sm8750-gpu-stop)" : "failed");
  if (adreno830_running()) suspendJoin();   // sm8750-gpu-suspend=1: the GPU's part of a system sleep (A830Suspend.h)
  else if (gSuspendConfig.enabled) sm8750_a830_note("gpu suspend: sm8750-gpu-suspend=1 but the GPU does not run: not in the power tree");
  // Where the GPU-side streams go, once S3 programmed the SMMU, and again once the session's Metal clients are up. Only while the GPU
  // stays on: sm8750-gpu-slumber would collapse CX, and an unclocked SMMU read can hang the bus.
  const Adreno830Board *board = sm8750_a830_board();
  if (result == kIOReturnSuccess && adreno830_status.stage >= A830SSmmu && board && !board->knobs.slumber) {
    runPhase(RunRoutes);
    sm8750_a830_smmu_routes("after the bring-up");
    if (adreno830_running()) {
      runPhase(RunWait);
      IOSleep(60000);
      runPhase(RunRoutes);
      // By now the GPU may sleep (its idle slumber, a system suspend's): read only while it is up, holding it
      // so (a slumber entry waits for the reader).
      A830PowerState *power = adreno830_power_state();
      if (!power || power->accessBegin(false)) {
        sm8750_a830_smmu_routes("60 s later");
        if (power) power->accessEnd(false);
      } else {
        sm8750_a830_note("SMMU routes (60 s later): skipped, the GPU sleeps (CX may be off: an unclocked SMMU read can hang the bus)");
      }
    }
  }
  runPhase(RunDone);
}
}  // namespace

class Sm8750Gpu : public IOService {
  OSDeclareDefaultStructors(Sm8750Gpu)
public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  IOReturn setProperties(OSObject *properties) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
  using IOService::callPlatformFunction;
};

OSDefineMetaClassAndStructors(Sm8750Gpu, IOService)

IOService *Sm8750Gpu::probe(IOService *provider, SInt32 *score)
{
  gLevel = bootArg("sm8750-gpu", 0);
  if (!gLevel || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

// The panel's display power (NativeGopDisplay's sm8750-display-power, followed through its messages: package/include/Sm8750DisplayFollow.h),
// for the DCVS screen rule's word (pagani_screen_state: read only with sm8750-screenoff bit 1). The callback runs in NativeGopDisplay's
// gated power change.
namespace {
sm8750display::Follow gDisplayFollow;
void displayChanged(void *, int state)
{
  const bool off = state == sm8750display::kOff;
  const uint32_t before = __atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE);
  __atomic_store_n(&pagani_screen_state, sm8750gpu::screenWord(before, off), __ATOMIC_RELEASE);
}
}  // namespace

IOReturn Sm8750Gpu::setProperties(OSObject *properties)
{
  auto *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict || !dict->getObject("AdrenoFirmware")) return IOService::setProperties(properties);
  if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
    return kIOReturnNotPrivileged;
  const IOReturn r = retainVendorFirmware(OSDynamicCast(OSDictionary, dict->getObject("AdrenoFirmware")));
  if (r != kIOReturnSuccess) return r;
  thread_t worker = nullptr;
  if (kernel_thread_start(run, nullptr, &worker) != KERN_SUCCESS) {
    releaseVendorFirmware();
    return kIOReturnNoResources;
  }
  thread_deallocate(worker);
  sm8750_a830_note("stock GPU firmware accepted");
  return kIOReturnSuccess;
}

bool Sm8750Gpu::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  static bool started;
  if (started) return true;
  started = true;
  if (gLevel > 2) {
    sm8750_a830_note("sm8750-gpu=%u: unknown level (1 survey, 2 bring-up); nothing done", gLevel);
    return true;
  }
  const uint32_t traceArg = bootArg("sm8750-gpu-trace", 0);
  gTrace = gLevel >= 2 && traceArg != 0;
  gTraceSync = gLevel >= 2 && traceArg == 3;   // the driver gets 1 (Sm8750GpuBoard.cpp)
  gLoggerPollMs = bootArg("sm8750-gpu-logger-ms", 0);
  if (gLoggerPollMs > 1000) gLoggerPollMs = 1000;
  nanoseconds_to_absolutetime(10ull * 1000000000ull, &gRowEvery);
  setProperty("sm8750-gpu", gLevel, 32);
  gService = this;
  registerGpuMemory();
  registerGpuBoost();
  registerBandwidth();
  registerGpuBusy();
  gBoostArg = bootArg("sm8750-gpu-boost", 0) == 1 ? 1u : 0u;
  __atomic_store_n(&gBoostEnabled, gBoostArg, __ATOMIC_RELEASE);
  // sm8750_a830_note: start() runs before the line ring exists (gpu-boost342a lost these two through gpuLine).
  if (gBoostArg) sm8750_a830_note("boost: sm8750-gpu-boost=1: the input kexts and callPlatformFunction(\"sm8750-gpu-boost\") raise a floor "
                                 "under every ceiling (machdep.sm8750_gpu_boost)");
  registerGpuRecovery();
  if (bootArg("sm8750-gpu-fault-test", 0) == 1) {
    registerGpuFaultTest();
    sm8750_a830_note("fault test: machdep.sm8750_gpu_fault_test (root, test only) reports a hang to the recovery");
  }
  gCeilingLock = IOLockAlloc();
  gCpuQosLock = IOLockAlloc();
  gCpuQosCall = thread_call_allocate_with_priority(gpuCpuQosTimerFn, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  registerGpuControls();
  setProperty("sm8750-gpu-ceiling-clients", sm8750gpu::kCeilingClients, 32);   // docs/policy.md §5.3: one slot per caller
  suspendConfigure(gLevel);
  if (gSuspendConfig.enabled) {
    // The platform sleep and wake actions (the host votes): installed from these properties when start() returns.
    setProperty("IOPlatformSleepAction", kActionPriority, 32);
    setProperty("IOPlatformWakeAction", kActionPriority, 32);
  }
  // The async line ring is not allocated yet: use the direct startup IOLog channel.
  sm8750_a830_note("start: sm8750-gpu=%u (A830 chip %#x, k27 native kext, polled)", gLevel, 0x44050001u);
  if (gTraceSync) {
    gRing.stamp = static_cast<uint64_t *>(IOMallocZero(size_t(RingLines) * sizeof(uint64_t)));
    gPrintLock = IOLockAlloc();
    if (!gRing.stamp || !gPrintLock) {
      sm8750_a830_note("sm8750-gpu-trace=3: no memory for the stamps or the print lock; the trace stays asynchronous (as 1)");
      if (gRing.stamp) IOFree(gRing.stamp, size_t(RingLines) * sizeof(uint64_t));
      if (gPrintLock) IOLockFree(gPrintLock);
      gRing.stamp = nullptr;
      gPrintLock = nullptr;
      gTraceSync = 0;
    }
  }
  thread_t thread = nullptr;
  gRing.text = static_cast<char (*)[RingBytes]>(IOMallocZero(size_t(RingLines) * RingBytes));
  if (!gRing.text || kernel_thread_start(logger, nullptr, &thread) != KERN_SUCCESS) {
    sm8750_a830_note("FAILED: no line ring or logger thread (%u KiB); the trace stays off", RingLines * RingBytes / 1024);
    if (gRing.text) IOFree(gRing.text, size_t(RingLines) * RingBytes);
    gRing.text = nullptr;
    gTrace = 0;
    gTraceSync = 0;
  } else {
    thread_deallocate(thread);
    sm8750_a830_note("line ring %u x %u bytes, logger thread running (%s)%s", RingLines, RingBytes,
                    gTraceSync ? "polling every 1 ms" : gLoggerPollMs ? "polling: sm8750-gpu-logger-ms" : "woken by each line, a look once a second",
                    gTraceSync ? "; sm8750-gpu-trace=3: each trace line printed before its access by the thread making it" : "");
  }
  const bool following = gDisplayFollow.start(displayChanged, nullptr);
  sm8750_a830_note("display power: %s", following ? "following NativeGopDisplay's messages" : "NOT followed (no notification)");
  // For the display's frames, the thermal and power-profile ceilings and the LLCC island query (callPlatformFunction below).
  // At sm8750-gpu=1 too since 2026-11-11 (the island query): the frames answer NotReady and a ceiling waits for a DCVS that never starts.
  registerService();
  __atomic_store_n(&gStartDone, 1u, __ATOMIC_RELEASE);
  return true;
}

// The contract's two states (Sm8750PowerContract.h), only once the GPU runs and sm8750-gpu-suspend=1 (suspendJoin): the work on a
// thread call, acknowledged when done.
IOReturn Sm8750Gpu::setPowerState(unsigned long state, IOService *)
{
  if (!gJoined) return sm8750power::kAckNow;
  gPmTarget = state;
  if (gPmCall) {
    thread_call_enter(gPmCall);   // (one already queued takes the new target: IOPM never overlaps two changes of one driver)
    return kPmBudgetUs;
  }
  if (state == sm8750power::kOff) suspendGpu();
  else resumeGpu();
  return sm8750power::kAckNow;
}

extern "C" int sm8750_gpu_frame_wait(GpuFrame *frame)
{
  GpuDevice *device = GpuStarted();
  if (!device) return kIOReturnNotReady;
  GpuRun run{};
  IOReturn status = kIOReturnSuccess;
  for (const void *surface : frame->surfaces)
    if (surface && status == kIOReturnSuccess) status = device->waitSurface(surface, frame->deadline, &run);
  frame->fence = run.seq;
  frame->done = run.done;
  if (status == kIOReturnSuccess && frame->wanted && run.done)
    adreno830_dcvs_frame(GpuAbsToNs(run.since), GpuAbsToNs(run.done), GpuAbsToNs(frame->wanted), GpuAbsToNs(frame->period));
  return status == kIOReturnAborted ? kIOReturnNotResponding : status;
}

IOReturn Sm8750Gpu::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                         void *param4)
{
  // The readers of the GPU's frames (GpuFrame.h). The display is linked before this kext, so it finds the service by class and calls here.
  if (functionName && functionName->isEqualTo(kGpuFrameFunction)) {
    return param1 ? sm8750_gpu_frame_wait(static_cast<GpuFrame *>(param1)) : kIOReturnBadArgument;
  }
  // Sm8750Thermal's passive trip (docs/drivers/thermal.md §10.5) and the power profile (Sm8750Policy, docs/policy.md §5.3): a reversible
  // DCVS ceiling, param1 = kHz (0 clears), param2 = the caller's slot (null: 0, thermal; 1 the power profile; 2..3 free). The lowest
  // non-zero slot is the ceiling (Sm8750GpuCeiling.h, adreno830_dcvs_set_ceiling; one set before S10 applies when the DCVS starts). A line
  // per change of the ceiling in force, the first 8 then every 10th, 100th, ...
  if (functionName && functionName->isEqualTo("sm8750-gpu-ceiling"))
    return ceilingSet(uintptr_t(param2), uintptr_t(param1));
  // A boost floor (Sm8750GpuBoost.h; boost342 / GPU-DAILY.md): param1 0 = the input boost, 1..16 a GMU level, else MHz; param2 the
  // hold in ms (0 = the touch hold). From the input kexts and the CPU agent's boost policy; every ceiling still wins. Only with
  // sm8750-gpu-boost=1 (machdep.sm8750_gpu_boost switches it at run time); otherwise unsupported, so senders stop asking.
  if (functionName && functionName->isEqualTo("sm8750-gpu-boost"))
    return gpuBoost(uintptr_t(param1), uintptr_t(param2), uintptr_t(param4));
  if (functionName && functionName->isEqualTo("sm8750-llcc-island-ready")) {
    if (!param1) return kIOReturnBadArgument;
    *static_cast<bool *>(param1) = islandReady();
    return kIOReturnSuccess;
  }
  // The system suspend's host votes (sm8750-gpu-suspend=1): IOCPUSleepKernel's PreSleep and PostResume platform actions.
  if (functionName && functionName->isEqualTo("IOPlatformSleepAction")) {
    if (gJoined) votesDown();
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("IOPlatformWakeAction")) {
    if (gJoined) votesUp("PostResume");
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---- the macOS accelerator --------------------------------------------------------------------------------------------------------
// Metal's discovery (MTLIOAccelServiceGlobalContext) watches IOServiceMatching("IOAccelerator"); IOGPU's +[IOGPUMetalDevice
// registerAcceleratorService:] loads <MetalPluginName>.bundle from /Library/GPUBundles (trusted by gpu_bundle_find_trusted) and takes
// MetalPluginClassName if it subclasses IOGPUMetalDevice. Named after Apple's accelerator, as on iOS and in the VM, so sandbox profiles
// that name the class accept the plugin's open.
class AGXAccelerator : public IOAccelerator {
  OSDeclareDefaultStructors(AGXAccelerator)
public:
  bool start(IOService *provider) override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

bool AGXAccelerator::start(IOService *provider)
{
  if (!IOAccelerator::start(provider)) return false;
  registerService();
  sm8750_a830_note("Metal accelerator AGXAccelerator on %s (MetalPluginName NativeAdrenoMetal)", provider->getName());
  return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
  return GpuNewUserClient(this, owningTask, securityID, type, properties, handler);
}
