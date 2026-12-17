// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Video: SM8750's video core (SM8750 Iris, VPU 3.5: H.264/HEVC/VP9 decode, H.264/HEVC encode) for macOS 27, native at EL1.
// Design, the ladder (power, firmware via PAS, HFI, one H.264 frame, VideoToolbox through the VM-era paravirtual decoder, HEVC/VP9,
// encode) and the test plan: docs/drivers/video.md. Facts and their sources: VideoHw.h.
//   sm8750-video=1  a read-only survey, logged as "Sm8750Video: ..." lines: GCC's four video branches; VIDEO_CC (only with GCC's
//                  video AHB on): PLL0, the core clock's RCG and dividers (the rate and the OPP it matches), both GDSCs, every
//                  branch; the core's controller registers (version, CTRL_INIT/CTRL_STATUS, the queue table and UC region words,
//                  the interrupt, LPI and power-status words) only with the controller GDSC powered and its clocks on, the codec's
//                  idle words only with the codec domain on too; the apps SMMU's entries for streams 0x1940..0x194f, the free
//                  stream-match groups and the banks in use. Nothing is written: every MMIO access is a load (VideoSurvey.h has no
//                  store), and the two registers whose access acts (A2HSOFTINTCLR, IC_SOFTINT) are never loaded.
//   sm8750-video=2  V1: the survey, then the core powered on and off at its lowest operating point (VideoPower.h, VideoRpmh.h):
//                  MXC/MMCX and BCM MM1 by RPMh under Sm8750Gpu's DRV-2 lock, GCC's video branches, VIDEO_CC's PLL0 at 720 MHz,
//                  the controller then the codec GDSC and clocks at 240 MHz, the readout with the gate open, off in Linux's order;
//                  sm8750-video-cycles=N times (default 1; the test plan's 20), sm8750-video-hold-ms=MS powered (default 50)
//   sm8750-video=3  V2: + the firmware (VideoFirmware.h): vpu35_4v.mbn read from the mounted project image via kernel VFS
//                  (/Library/Firmware/Sm8750Video/vpu35_4v.mbn, checked against the pinned size and SHA-256), PAS 9
//                  init_image / mem_setup / segments / auth_and_reset and MP_VIDEO_VAR under one hold of the kernel-wide
//                  secure-call lock (package/include/Sm8750ScmLock.h), then PAS shutdown before the power-off
//   sm8750-video=4  V3: + the streams' own SMMU bank and the UC region (VideoSmmu.h), the boot words and the HFI handshake
//                  (VideoHfi.h: SYS_INIT, IMAGE_VERSION, the version string), the collapse sm8750-video-idle-ms (1500) after the
//                  last activity with the firmware kept, sm8750-video-resumes=N collapse/resume cycles, sm8750-video-unload=1 to end
//                  with PAS shutdown and the bank released
// Levels 2-4 write registers only through VideoBringup.h (each (address, value) pair logged the first time it is written; every
// wait bounded; any failure powers everything down). Other arguments: sm8750-video-cc=0 (skip VIDEO_CC and the core in the survey:
// the fallback if a load there stalls; default 1), sm8750-video-smmu=N (0 skip the SMMU survey, 1 its global pages only, 2 (default)
// also the matching banks' registers), sm8750-video-carveout=1 (also load the first 32 bytes of the firmware carveout 0x9c300000,
// memory XNU does not own; default 0), sm8750-video-delay=S (wait S s first, default 0), sm8750-video-repeat=S with
// sm8750-video-samples=N (read the clock words again every S s, N times, default 3), sm8750-video-stop=STEP (levels 2-4: power
// everything down after that step), sm8750-video-mmcx-floor=VLVL (default 0x140: MMCX is never voted or lowered below the boot
// display's NOM_L1). Without sm8750-video the driver declines in probe() and maps nothing.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <stdarg.h>
#define SM8750_SCM_LOCK_KERNEL 1
#include <Sm8750PowerContract.h>
#include <Sm8750ScmLock.h>
#include <Sm8750SmmuLock.h>
extern "C" {
#include "Sm8750Scm.h"
// Sm8750Gpu's DRV-2 owner word (package/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.h, "DRV-2 lock"): one 32-bit word, 0 =
// free, else the holder's tag. Sm8750Gpu is listed before Sm8750Video in configs/k27-native-kexts.txt and named as a library in
// Sm8750Video.json, so the KC linker resolves it (and sm8750_scm_owner, Sm8750ScmLock.h) to A830's single copy.
extern volatile uint32_t sm8750_rpmh_drv2_owner;
// The shared multimedia votes (package/include/Sm8750MmVotes.h): MXC, MMCX and MM1 reference-counted with Sm8750Camera; the words are
// Sm8750Gpu's too (board/Sm8750Gpu.cpp).
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_video_stage = 0;
}
#include "VideoBringup.h"
#include "VideoIrq.h"
#include "VideoEncSession.h"
#include "vt/Sm8750VideoNative.h"
#include "vt/Sm8750VideoVTContract.h"

extern "C" boolean_t pmap_valid_address(uint64_t);
extern "C" unsigned long gPhysBase, gPhysSize;
extern "C" proc_t kernproc;
// Resolve ArmCpu SPI exports as direct kernel imports (same pattern as Sm8750Gpu irq-platform.patch).
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);

namespace sm8750video {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
}
using namespace sm8750video;

namespace {

struct Args {
  uint32_t level, cc, smmu, carveout, delay, repeat, samples;
  uint32_t cycles, holdMs, idleMs, resumes, unload, stop, mmcxFloor;
};
Args gArgs;
extern "C" int sm8750_video_vt_attach(void);
extern "C" void sm8750_video_vt_release_surface_root(void);

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(const char *name, uint32_t fallback, uint32_t most)
{
  const uint32_t v = bootArg(name, fallback);
  return v > most ? most : v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-video", 0);
  gArgs.cc = bootArg("sm8750-video-cc", 1) ? 1 : 0;
  gArgs.smmu = clampArg("sm8750-video-smmu", 2, 2);
  gArgs.carveout = bootArg("sm8750-video-carveout", 0) ? 1 : 0;
  gArgs.delay = clampArg("sm8750-video-delay", 0, 600);
  gArgs.repeat = clampArg("sm8750-video-repeat", 0, 3600);
  gArgs.samples = clampArg("sm8750-video-samples", 3, 100);
  gArgs.cycles = clampArg("sm8750-video-cycles", 1, 1000);
  if (!gArgs.cycles) gArgs.cycles = 1;
  gArgs.holdMs = clampArg("sm8750-video-hold-ms", 50, 60000);
  gArgs.idleMs = clampArg("sm8750-video-idle-ms", kIdleCollapseMs, 600000);
  gArgs.resumes = clampArg("sm8750-video-resumes", gArgs.level == 4 ? 10 : 0, 1000);
  gArgs.unload = bootArg("sm8750-video-unload", gArgs.level == 4 ? 1 : 0) ? 1 : 0;
  gArgs.stop = clampArg("sm8750-video-stop", 0, kStepDone);
  const uint32_t requestedFloor = clampArg("sm8750-video-mmcx-floor", kMmcxDisplayFloor, 0x1000);
  // Until a native display voter exists, V1 must not lower the boot framebuffer's MMCX rail.
  gArgs.mmcxFloor = requestedFloor < kMmcxDisplayFloor ? kMmcxDisplayFloor : requestedFloor;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vnote(const char *fmt, va_list ap)
{
  erhai_log::vlogf("Sm8750Video: ", fmt, ap);
}
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vnote(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_video_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr/str, as Sm8750Dpu, Sm8750Audio and Sm8750Wifi do: every store comes from a general register, never wzr (Qualcomm's
// trapped SMMU registers need that). Level 1 calls only load(); store() is reached only from VideoBringup.h (levels 2-4).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Sm8750Dpu's scheme: a page is mapped (device memory, uncached) the first time one of its words is accessed. The survey touches at
// most 20 pages; levels 2-4 add VIDEO_CC's 0x9000 page, the core's AON page, DRV-2's two TCS pages and, while V3's plan looks for a
// free bank from the top, one page per bank it reads (a page that cannot be mapped reads as all ones: "in use", never taken).
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 160;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

const char *onOff(uint32_t cbcr) { return branchOn(cbcr) ? "on" : "off"; }

// ------------------------------------------------------------------------------------------------------------- the report
void reportGcc(const Clocks &c)
{
  note("gcc: video ahb %08x (%s) xo %08x (%s) axi0 %08x (%s) axi1 %08x (%s)", c.gccAhb, onOff(c.gccAhb), c.gccXo, onOff(c.gccXo),
       c.gccAxi0, onOff(c.gccAxi0), c.gccAxi1, onOff(c.gccAxi1));
}

void reportVideoCc(const Clocks &c)
{
  const uint64_t pll = pllHz(c.pllL, c.pllAlpha), src = mvs0SourceHz(c), core = mvs0Hz(c);
  const Rcg m = rcg(c.mvs0RcgCmd, c.mvs0RcgCfg), a = rcg(c.ahbRcgCmd, c.ahbRcgCfg);
  const int opp = oppIndex(core);
  char oppText[32];
  if (opp >= 0) snprintf(oppText, sizeof oppText, "OPP %u MHz", kOppMHz[opp]);
  else snprintf(oppText, sizeof oppText, "no OPP");
  note("videocc: pll0 mode %08x (%s, %s) opmode %08x state %08x L %u alpha %04x -> %llu MHz%s; mvs0 rcg cmd %08x cfg %08x (root %s, "
       "source %s, divider %u.%u) div %08x -> source %llu MHz, mvs0 %llu MHz (%s); mvs0c div2 %08x; ahb rcg cmd %08x cfg %08x "
       "(root %s, source %u)",
       c.pllMode, pllLocked(c.pllMode) ? "locked" : "not locked", pllRunning(c) ? "running" : "not running", c.pllOpmode, c.pllState,
       c.pllL & 0xffffu, c.pllAlpha & 0xffffu, (unsigned long long)(pll / 1000000),
       (c.pllL & 0xffffu) == kPllConfigL && (c.pllAlpha & 0xffffu) == kPllConfigAlpha ? " (Linux's configuration)" : "",
       c.mvs0RcgCmd, c.mvs0RcgCfg, m.rootOff ? "off" : "on", m.source == 0 ? "xo" : m.source == 1 ? "pll0" : "other",
       m.halfDivider / 2, m.halfDivider & 1u ? 5 : 0, c.mvs0Div, (unsigned long long)(src / 1000000),
       (unsigned long long)(core / 1000000), oppText, c.mvs0cDiv2, c.ahbRcgCmd, c.ahbRcgCfg, a.rootOff ? "off" : "on", a.source);
  note("videocc: gdsc mvs0c %08x (%s) cfg %08x, mvs0 %08x (%s) cfg %08x; branches mvs0c %08x (%s) mvs0c-freerun %08x (%s) mvs0 %08x "
       "(%s) mvs0-freerun %08x (%s, mem %08x) ahb %08x (%s) xo %08x (%s) sleep %08x (%s) shift %08x/%08x",
       c.mvs0cGdsc, gdscState(c.mvs0cGdsc), c.mvs0cGdscCfg, c.mvs0Gdsc, gdscState(c.mvs0Gdsc), c.mvs0GdscCfg, c.mvs0c, onOff(c.mvs0c),
       c.mvs0cFreerun, onOff(c.mvs0cFreerun), c.mvs0, onOff(c.mvs0), c.mvs0Freerun, onOff(c.mvs0Freerun), c.mvs0FreerunMem, c.ahb,
       onOff(c.ahb), c.xo, onOff(c.xo), c.sleep, onOff(c.sleep), c.mvs0cShift, c.mvs0Shift);
}

void reportCore(const Clocks &c, const Core &r)
{
  if (!r.controllerRead) {
    note("core: not read (%s)", c.why);
    return;
  }
  const uint32_t v = r.hwVersion;
  note("core: wrapper version %08x (%u.%u.%u; venus v6 layout, inferred); ctrl init %08x status %08x (init %s, error %u, pc-ready %u, "
       "idle %u); queue table info %08x addr %08x; sfr %08x; uc region %08x + %08x; scia arg3 %08x h2x-int-en %08x x2rpmh %08x "
       "bridge-reset %08x",
       v, (v >> 28) & 7u, (v >> 16) & 0xfffu, v & 0xffffu, r.ctrlInit, r.ctrlStatus, (r.ctrlStatus & 1u) ? "done" : "not done",
       ctrlError(r.ctrlStatus), (r.ctrlStatus >> 8) & 1u, (r.ctrlStatus >> 30) & 1u, r.qtblInfo, r.qtblAddr, r.sfrAddr, r.ucAddr,
       r.ucSize, r.sciaArg3, r.h2xIntEn, r.x2rpmh, r.bridgeReset);
  note("core: wrapper intr status %08x mask %08x; lpi debug %08x/%08x cpu-noc %08x/%08x; spare0 %08x; power status %08x (codec %s) "
       "clock config %08x; tz cpu status %08x (%s) axi-clock %08x fifo-reset %08x; aon lpi %08x/%08x sw-reset %08x clk %08x spare "
       "%08x video-ctl lpi %08x/%08x",
       r.intrStatus, r.intrMask, r.dbgLpiCtl, r.dbgLpiStatus, r.cpuNocLpiCtl, r.cpuNocLpiStatus, r.spare0, r.powerStatus,
       (r.powerStatus >> 1) & 1u ? "powered" : "collapsed", r.clockConfig, r.tzCpuStatus, (r.tzCpuStatus & 1u) ? "WFI" : "running",
       r.tzAxiClock, r.tzFifoReset, r.aonLpiCtl, r.aonLpiStatus, r.aonSwReset, r.aonClkCtl, r.aonSpare, r.aonVideoLpiCtl,
       r.aonVideoLpiStatus);
  if (r.codecRead)
    note("codec: idle status %08x %08x %08x %08x (bit 22: idle)", r.idle[0], r.idle[1], r.idle[2], r.idle[3]);
  else
    note("codec: not read (the codec domain MVS0 is off or unclocked)");
}

void reportSmmu(const SmmuSurvey &m)
{
  note("SMMU scr0 %08x idr0 %08x idr1 %08x: %u stream-match groups (%u free), %u banks (%u in use by valid groups), %u pages, "
       "coherent table walks %s%s%s",
       m.scr0, m.idr0, m.idr1, m.groups, m.freeGroups, m.banks, m.banksReferenced, m.pages, coherentWalks(m) ? "yes" : "no",
       m.error ? ": " : "", m.error ? m.error : "");
  if (m.error) return;
  if (!m.count) note("SMMU streams 0x1940-0x194f: no stream-match entry");
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuEntry &e = m.found[i];
    note("SMMU group %u smr %08x (id %#x mask %#x) s2cr %08x (%s, bank %u) cbar %08x (%s) cba2r %08x", e.group, e.smr, e.smr & 0x7fffu,
         (e.smr >> 16) & 0x7fffu, e.s2cr, s2crType(e.s2cr), e.s2cr & 0xffu, e.bank.cbar, cbarType(e.bank.cbar), e.bank.cba2r);
    if (!e.bank.read) continue;
    const SmmuBank &b = e.bank;
    note("SMMU bank %u: sctlr %08x (translation %s) tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x fsr %08x", e.s2cr & 0xffu, b.sctlr,
         (b.sctlr & 1u) ? "on" : "off", b.tcr, b.tcr2, b.ttbr0hi, b.ttbr0lo, b.mair0, b.fsr);
  }
  if (m.more) note("SMMU: %u more matching groups not listed", m.more);
  note("SMMU route: %s", routeVerdict(m));
}

void summarize(const Clocks &c, const Core &r, const SmmuSurvey &m, char *out, size_t size)
{
  const CoreState s = coreState(c, r);
  const uint64_t core = c.ccRead ? mvs0Hz(c) : 0;
  snprintf(out, size, "gcc ahb %s axi0 %s axi1 %s; %s; mvs0c %s mvs0 %s; pll0 %s %llu MHz; core %s; smmu 0x1940 %s 0x1947 %s free %u",
           onOff(c.gccAhb), onOff(c.gccAxi0), onOff(c.gccAxi1), c.ccRead ? "videocc read" : "videocc not read",
           c.ccRead ? (gdscOn(c.mvs0cGdsc) ? "on" : "off") : "?", c.ccRead ? (gdscOn(c.mvs0Gdsc) ? "on" : "off") : "?",
           c.ccRead ? (pllRunning(c) ? "running" : "off") : "?", (unsigned long long)(core / 1000000), coreStateName(s),
           streamWord(m, kStreamFirst), streamWord(m, kStreamSecond), m.freeGroups);
}

// ------------------------------------------------------------------------------------------------------ the secure world (V2, V3)
// Sm8750Scm (MIT, a copy of Sm8750Power's): its own request mutex, and the kernel-wide secure-call lock around every yielding request
// (after the mutex: lock order SCM mutex -> hold mutex, docs/scm-lock.md) and once around the PAS sequence (scmHold).
Sm8750Scm gScm;
IOLock *gScmLock;
bool gScmReady;
uint64_t scmNowUs(void *) { return nowUs(); }
void scmSleepUs(void *, uint32_t us)
{
  if (us >= 1000) IOSleep(us / 1000);
  else IODelay(us);
}
SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagVideo, "Sm8750Video");
void scmLock(void *)
{
  IOLockLock(gScmLock);
  sm8750_scm_kernel_take(&gScmShared);
}
void scmUnlock(void *)
{
  sm8750_scm_kernel_give(&gScmShared);
  IOLockUnlock(gScmLock);
}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, scmNowUs, scmSleepUs, scmLock, scmUnlock, nullptr, nullptr};
bool scmReady()
{
  if (gScmReady) return true;
  if (!gScmLock && !(gScmLock = IOLockAlloc())) return false;
  Sm8750ScmInit(&gScm, &gScmOps);
  gScm.budget_us = 30u * 1000u * 1000u;   // as Sm8750Power: an image's authentication can take longer than the default second
  gScmReady = true;
  return true;
}
// One secure call with a line before it (and a moment for the console) and one after: a call that does not return leaves the first
// line last in the log. Ok means x0 == 0 and, for the calls that return a result, x1[31:0] == 0.
template <typename F>
int secure(const char *what, bool result, F call)
{
  if (!scmReady()) return -1;
  note("smc: %s: calling", what);
  IOSleep(20);
  Sm8750SmcResult r = {};
  const uint64_t t0 = nowUs();
  const Sm8750ScmStatus status = call(&r);
  const bool ok = status == Sm8750ScmOk && (!result || uint32_t(r.x1) == 0);
  note("smc: %s: %s (status %d, x0 %lld, x1 %#llx, %u SMCs: %u interrupted, %u wait-queue, %u busy; %llu us)", what, ok ? "ok" : "FAILED",
       int(status), (long long)r.x0, (unsigned long long)r.x1, r.calls, r.interrupted, r.waitq, r.busy,
       (unsigned long long)(nowUs() - t0));
  return ok ? 0 : 1;
}

// ------------------------------------------------------------------------------------------------------------ cache maintenance
void cleanToPoc(const void *start, uint64_t length)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

// ------------------------------------------------------------------------------------------------------------- the kernel's Hw
struct KernelHw {
  // MMIO, time, the log
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return ::nowUs(); }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vnote(fmt, ap);
    va_end(ap);
  }
  void stage(int n, const char *what) { ::stage(n, what); }
  void barrier() { dsb(); }
  void cleanToPoc(const void *p, uint64_t bytes) { ::cleanToPoc(p, bytes); }

  // Sm8750Gpu's DRV-2 owner word: compare-exchange 0 for our tag, 10 us between tries, at most 2 s (its documented protocol).
  bool drv2Take(uint32_t *waits)
  {
    const uint32_t held = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
    if (held) ::note("rsc: the DRV-2 lock is held by %#x; waiting (at most 2 s)", held);
    for (uint32_t n = 0;; ++n) {
      uint32_t expected = 0;
      if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2Tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        *waits = n;
        if (n) ::note("rsc: DRV-2 lock taken after %u waits of 10 us", n);
        return true;
      }
      if (n >= 200000) {
        *waits = n;
        ::note("rsc: the DRV-2 lock stayed held by %#x for 2 s: nothing voted", __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE));
        return false;
      }
      IODelay(10);
    }
  }
  void drv2Give()
  {
    uint32_t expected = kDrv2Tag;
    __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  volatile uint32_t *mmWords() { return sm8750_mm_votes; }
  volatile uint32_t *mmLock() { return &sm8750_mm_votes_owner; }

  // The AOP command database: copied once with aligned loads (no-map reserved memory, a device mapping).
  uint8_t *db = nullptr;
  const uint8_t *cmdDb(uint32_t *bytes)
  {
    *bytes = uint32_t(kCmdDbBytes);
    if (db) return db;
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      if (copy) IOFreeData(copy, kCmdDbBytes);
      ::note("cmd-db: %#llx does not map", (unsigned long long)kCmdDb);
      return nullptr;
    }
    const uintptr_t va = uintptr_t(map->getVirtualAddress());
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = rd32(va + i);
      memcpy(copy + i, &w, 4);
    }
    map->release();
    db = copy;
    return db;
  }

  // Read the bundled firmware from the mounted project image via kernel VFS (same pattern as ErhaiTouch Nt36536.cpp).
  // In level 6 (VideoToolbox) the project image is mounted before launchd starts; bring-up levels 3-5 run on an early
  // kernel thread and wait up to 60 s for the mount.
  uint8_t *fwBuf = nullptr;
  uint32_t fwSize = 0;
  int fwRead(const uint8_t **bytes, uint64_t *size)
  {
    fwRelease();
    *bytes = nullptr;
    *size = 0;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    const uint32_t waitSec = gArgs.level == 6 ? 0u : 60u;
    int err = ENOENT;
    for (uint32_t waited = 0;; ++waited) {
      err = vnode_lookup(kFirmwareFsPath, 0, &file, ctx);
      if (!err || (err != ENOENT && err != ENOTDIR) || waited >= waitSec) break;
      IOSleep(1000);
    }
    if (err) {
      ::note("firmware: %s: vnode_lookup failed (errno %d)", kFirmwareFsPath, err);
      return err;
    }
    if (!vnode_isreg(file)) {
      vnode_put(file);
      ::note("firmware: %s: not a regular file", kFirmwareFsPath);
      return EINVAL;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kFirmwareBytes));
    if (!buf) {
      vnode_put(file);
      return ENOMEM;
    }
    uint32_t off = 0;
    while (off < kFirmwareBytes) {
      const int want = int(kFirmwareBytes - off);
      int resid = want;
      err = vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(buf + off), want, off_t(off), UIO_SYSSPACE, 0,
                    vfs_context_ucred(ctx), &resid, kernproc);
      if (err) break;
      const int got = want - resid;
      if (got <= 0) {
        err = EFBIG;
        break;
      }
      off += uint32_t(got);
    }
    if (!err) {
      uint8_t extra = 0;
      int extraResid = 1;
      err = vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(&extra), 1, off_t(kFirmwareBytes), UIO_SYSSPACE, 0,
                    vfs_context_ucred(ctx), &extraResid, kernproc);
      if (!err && extraResid == 0) err = EFBIG;
    }
    vnode_put(file);
    if (err) {
      IOFreeData(buf, kFirmwareBytes);
      ::note("firmware: %s: read/size failed (errno %d, read %u/%u)", kFirmwareFsPath, err, off, kFirmwareBytes);
      return err;
    }
    uint8_t digest[32];
    sha256(buf, kFirmwareBytes, digest);
    if (!samePin(digest, kFirmwareSha256)) {
      IOFreeData(buf, kFirmwareBytes);
      ::note("firmware: %s: SHA-256 mismatch", kFirmwareFsPath);
      return EINVAL;
    }
    fwBuf = buf;
    fwSize = kFirmwareBytes;
    ::note("firmware: %s: ok (%u bytes)", kFirmwareFsPath, fwSize);
    *bytes = fwBuf;
    *size = fwSize;
    return 0;
  }
  void fwRelease()
  {
    if (fwBuf) {
      IOFreeData(fwBuf, fwSize);
      fwBuf = nullptr;
      fwSize = 0;
    }
  }
  void sha256(const uint8_t *p, uint64_t n, uint8_t out[32])
  {
    SHA256_CTX c;
    SHA256_Init(&c);
    SHA256_Update(&c, p, size_t(n));
    SHA256_Final(out, &c);
  }
  IOBufferMemoryDescriptor *meta = nullptr;
  uint8_t *fwMetadata(uint64_t bytes, uint64_t *phys)
  {
    fwMetadataFree();
    meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                            bytes, 0x0000000ffffff000ull);
    if (!meta || meta->prepare() != kIOReturnSuccess) {
      if (meta) meta->release();
      meta = nullptr;
      return nullptr;
    }
    *phys = meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    ::note("firmware: metadata %llu bytes at %#llx", (unsigned long long)bytes, (unsigned long long)*phys);
    return static_cast<uint8_t *>(meta->getBytesNoCopy());
  }
  void fwMetadataFree()
  {
    if (!meta) return;
    meta->complete();
    meta->release();
    meta = nullptr;
  }
  IOMemoryMap *carveMap = nullptr;
  volatile uint8_t *carveoutMap(uint64_t pa, uint64_t bytes)
  {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
    carveMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    return carveMap ? reinterpret_cast<volatile uint8_t *>(carveMap->getVirtualAddress()) : nullptr;
  }
  void carveoutUnmap()
  {
    if (carveMap) carveMap->release();
    carveMap = nullptr;
  }

  // The secure calls (each logged before and after).
  void scmHold(bool take)
  {
    if (take) {
      const int result = sm8750_scm_kernel_take(&gScmShared);
      if (result == Sm8750ScmLockTakenOver)
        ::note("secure-call lock: TAKEN OVER before the PAS 9 sequence (the previous holder exceeded its bound)");
    } else {
      sm8750_scm_kernel_give(&gScmShared);
    }
  }
  int scmPasInit(uint64_t metaPhys)
  {
    return secure("PAS init_image(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasInitImage(&gScm, kPasId, metaPhys, r); });
  }
  int scmPasMemSetup(uint64_t pa, uint64_t bytes)
  {
    return secure("PAS mem_setup(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasMemSetup(&gScm, kPasId, pa, bytes, r); });
  }
  int scmPasAuth()
  {
    return secure("PAS auth_and_reset(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasAuthAndReset(&gScm, kPasId, r); });
  }
  int scmMpVideoVar(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
  {
    const uint64_t args[4] = {a, b, c, d};
    return secure("MP_VIDEO_VAR (0x42000c08)", true, [&](Sm8750SmcResult *r) {
      return Sm8750ScmCall(&gScm, kScmMpVideoVar, SM8750_SCM_ARGS(kScmMpVideoVarArgs, 0, 0, 0, 0), args, r);
    });
  }
  int scmPasShutdown()
  {
    const uint64_t args[4] = {kPasId, 0, 0, 0};
    return secure("PAS shutdown(9)", true, [&](Sm8750SmcResult *r) {
      return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, kScmPilShutdownCmd), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r);
    });
  }
  int scmRemoteState(uint32_t state)
  {
    return secure(state ? "SET_REMOTE_STATE(1, 0)" : "SET_REMOTE_STATE(0, 0)", true,
                  [&](Sm8750SmcResult *r) { return Sm8750ScmPasSetRemoteState(&gScm, state, 0, r); });
  }

  // Prepared XNU owners; coherent SMMU bank shares cacheable Normal WB-RWA ISH views directly.
  IOBufferMemoryDescriptor *ucMem = nullptr, *tableMem = nullptr;
  bool ucPrepared = false, tablePrepared = false;
  // One session's arena and its ledger: the arena's pages, then a hash set proving no page of it is the core's or repeated.
  struct ArenaOwner {
    IOBufferMemoryDescriptor *arenaMem = nullptr, *ledgerMem = nullptr;
    bool arenaPrepared = false, ledgerPrepared = false;
    uint64_t *uniquePages = nullptr;
    unsigned uniqueCapacity = 0;
  };
  void dmaOwners(const char *stage)
  {
    ::note("V9h boot reservation owners %s UC %u tables %u prepared %u/%u coherent 1", stage, unsigned(ucMem != nullptr),
           unsigned(tableMem != nullptr), unsigned(ucPrepared), unsigned(tablePrepared));
  }
  static bool rememberPage(ArenaOwner &o, uint64_t pa)
  {
    if ((pa & 4095) || !managedPage(pa)) return false;
    const uint64_t n = pa >> 12;
    const unsigned mask = o.uniqueCapacity - 1;
    unsigned slot = unsigned(n ^ (n >> 15)) & mask;
    for (unsigned i = 0; i < o.uniqueCapacity; ++i) {
      if (o.uniquePages[slot] == pa) return false;
      if (!o.uniquePages[slot]) { o.uniquePages[slot] = pa; return true; }
      slot = (slot + 1) & mask;
    }
    return false;
  }
  uint32_t tableAllocatedBytes = 0;
  bool dmaAllocCore(Dma &d)
  {
    if (ucMem || tableMem || d.uc || d.tables) return false;
    const uint64_t bytes = (uint64_t(kUcBytes) + 4096 + 0x3fff) & ~0x3fffull;
    const unsigned tablePages = d.session ? vsmmu::kMaxSessionTablePages : vsmmu::kTablePages;
    const uint64_t tableBytes = (tablePages * 4096ull + 16383) & ~16383ull;
    ucMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), bytes, 0x0000000ffffff000ull);
    tableMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), tableBytes, 0x0000000fffffc000ull);
    if (!ucMem || !tableMem) {
      ::note("core DMA allocation refused UC %u tables %u", unsigned(ucMem != nullptr), unsigned(tableMem != nullptr));
      dmaFree(d);
      return false;
    }
    ucPrepared = ucMem->prepare() == kIOReturnSuccess;
    tablePrepared = tableMem->prepare() == kIOReturnSuccess;
    if (!ucPrepared || !tablePrepared) {
      dmaFree(d);
      return false;
    }
    uint8_t *cached = static_cast<uint8_t *>(ucMem->getBytesNoCopy());
    d.tables = static_cast<uint64_t *>(tableMem->getBytesNoCopy());
    IOByteCount tableSegment = 0;
    d.tablesPa = tableMem->getPhysicalSegment(0, &tableSegment, kIOMemoryMapperNone);
    bool ok = cached && d.tables && d.tablesPa && tableSegment >= tableBytes;
    if (ok) {
      bzero(cached, bytes);
      bzero(d.tables, tableBytes);
      for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) {
        IOByteCount segment = 0;
        d.pages[i] = ucMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
        ok = segment >= 4096 && (d.pages[i] & 4095) == 0 && managedPage(d.pages[i]);
      }
      d.scratch = ucMem->getPhysicalSegment(kUcBytes, nullptr, kIOMemoryMapperNone);
      ok = ok && (d.scratch & 4095) == 0 && managedPage(d.scratch);
      for (unsigned i = 0; ok && i < tableBytes / 4096; ++i)
        ok = ((d.tablesPa + 4096ull * i) & 4095) == 0 && managedPage(d.tablesPa + 4096ull * i);
    }
    d.uc = ok ? reinterpret_cast<volatile uint32_t *>(cached) : nullptr;
    if (!ok) {
      dmaFree(d);
      return false;
    }
    tableAllocatedBytes = uint32_t(tableBytes);
    dsb();
    ::note("dma: core UC %u bytes (%u pages, first %#llx), table %#llx (%llu pages)",
           kUcBytes, vsmmu::kUcPages, (unsigned long long)d.pages[0],
           (unsigned long long)d.tablesPa, (unsigned long long)(tableBytes / 4096));
    return true;
  }
  bool dmaAlloc(Dma &d) { return dmaAllocCore(d); }
  bool dmaAllocArena(const Dma &d, Arena &a, uint32_t arenaBytes)
  {
    if (a.owner || a.cpu || !arenaBytes || !d.uc || !d.tablesPa) return false;
    auto *o = new ArenaOwner;
    if (!o) return false;
    a.owner = o;
    static constexpr uint64_t arenaPhysicalMask = 0x0000000ffffff000ull;
    const unsigned arenaPages = arenaBytes / 4096;
    unsigned cap = 4096;
    const unsigned need = arenaPages + vsmmu::kUcPages + (tableAllocatedBytes / 4096) + 64u;
    while (cap < need * 2u) cap <<= 1;
    o->uniqueCapacity = cap;
    const uint64_t ledgerBytes = uint64_t(o->uniqueCapacity + arenaPages) * sizeof(uint64_t);
    o->ledgerMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), ledgerBytes, arenaPhysicalMask);
    o->arenaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), arenaBytes, arenaPhysicalMask);
    if (!o->ledgerMem || !o->arenaMem) {
      ::note("V11 arena allocation refused bytes %u metadata %llu owners ledger %u arena %u",
             arenaBytes, (unsigned long long)ledgerBytes, unsigned(o->ledgerMem != nullptr), unsigned(o->arenaMem != nullptr));
      dmaFreeArena(a);
      return false;
    }
    o->ledgerPrepared = o->ledgerMem->prepare() == kIOReturnSuccess;
    o->arenaPrepared = o->arenaMem->prepare() == kIOReturnSuccess;
    uint64_t *ledger = o->ledgerPrepared ? static_cast<uint64_t *>(o->ledgerMem->getBytesNoCopy()) : nullptr;
    uint8_t *arenaCached = o->arenaPrepared ? static_cast<uint8_t *>(o->arenaMem->getBytesNoCopy()) : nullptr;
    if (!ledger || !arenaCached) {
      dmaFreeArena(a);
      return false;
    }
    bzero(ledger, ledgerBytes);
    bzero(arenaCached, arenaBytes);
    a.pages = ledger;
    a.bytes = arenaBytes;
    o->uniquePages = ledger + arenaPages;
    bool ok = true;
    for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) ok = rememberPage(*o, d.pages[i]);
    ok = ok && rememberPage(*o, d.scratch);
    for (unsigned i = 0; ok && i < tableAllocatedBytes / 4096; ++i) ok = rememberPage(*o, d.tablesPa + 4096ull * i);
    for (unsigned i = 0; ok && i < arenaPages; ++i) {
      IOByteCount segment = 0;
      a.pages[i] = o->arenaMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
      ok = segment >= 4096 && rememberPage(*o, a.pages[i]);
    }
    a.cpu = ok ? reinterpret_cast<volatile uint8_t *>(arenaCached) : nullptr;
    if (!ok || !a.cpu) {
      dmaFreeArena(a);
      return false;
    }
    dsb();
    ::note("V11 session arena allocated %u bytes (%u pages, hash-cap %u)", arenaBytes, arenaPages, o->uniqueCapacity);
    return true;
  }
  void dmaFreeArena(Arena &a)
  {
    auto *o = static_cast<ArenaOwner *>(a.owner);
    if (o) {
      if (o->arenaMem) { if (o->arenaPrepared) o->arenaMem->complete(); o->arenaMem->release(); }
      if (o->ledgerMem) { if (o->ledgerPrepared) o->ledgerMem->complete(); o->ledgerMem->release(); }
      delete o;
    }
    a = Arena{};
  }
  IOMemoryDescriptor *arenaMemory(const Arena &a) const
  {
    const auto *o = static_cast<const ArenaOwner *>(a.owner);
    return o ? o->arenaMem : nullptr;
  }
  void hashActive(const volatile uint8_t *base, char text[65])
  {
    SHA256_CTX ctx; SHA256_Init(&ctx);
    session::activeRows(base, [&](const uint8_t *p, unsigned n) { SHA256_Update(&ctx, p, n); });
    uint8_t hash[32]; SHA256_Final(hash, &ctx); session::hexDigest(hash, text);
  }
  void dmaFree(Dma &d)
  {
    if (ucMem) { if (ucPrepared) ucMem->complete(); ucMem->release(); }
    if (tableMem) { if (tablePrepared) tableMem->complete(); tableMem->release(); }
    ucMem = tableMem = nullptr;
    ucPrepared = tablePrepared = false;
    tableAllocatedBytes = 0;
    d.uc = nullptr; d.tables = nullptr; d.tablesPa = 0;
  }

};

KernelHw gHw;
Bringup<KernelHw> gBringup(gHw);

// Level-6 decoder interrupt state (DT interrupts = <GIC_SPI 174 IRQ_TYPE_LEVEL_HIGH>, INTID 206).
// Mirrors Linux drivers/media/platform/qcom/iris/ (iris_vpu_interrupt_init,
// iris_vpu_clear_interrupt, iris_vpu_watchdog, iris_hfi_isr_handler): primary handler
// only acknowledges/clears the hardware interrupt and wakes the VT worker thread;
// queue reads and frame copies stay in the worker.
struct IrisIrq {
  uintptr_t statusVa = 0;   // kIris + kWrapperIntrStatus (0x0aab000c)
  uintptr_t maskVa = 0;     // kIris + kWrapperIntrMask (0x0aab0010)
  uintptr_t clearVa = 0;    // kIris + kCpuCsA2hSoftIntClr (0x0aaa001c)
  bool tried = false;
  bool attached = false;
  uint32_t readback = 0;
  uint64_t router = 0;
  volatile uint32_t active = 0;
  volatile uint32_t inFlight = 0;
  volatile uint32_t watchdog = 0;
  volatile uint32_t stormed = 0;
  volatile uint32_t stormLogged = 0;
  volatile uint32_t eventGen = 0;
  volatile uint64_t count = 0;
  volatile uint64_t spurious = 0;
  video_irq::Storm storm;      // primary handler only (one CPU at a time for a level SPI)
  uint64_t ticks100ms = 0;
  uint32_t stormStatus = 0;    // WRAPPER_INTR_STATUS the stuck line showed
};
IrisIrq gIrisIrq;

void irisWake()
{
  __atomic_add_fetch(&gIrisIrq.eventGen, 1u, __ATOMIC_SEQ_CST);
  thread_wakeup_prim((event_t)(uintptr_t)&gIrisIrq.eventGen, FALSE, THREAD_AWAKENED);
}

// Primary interrupt context (ArmCpu.cpp, before EOI): must not allocate, sleep or log.
// Mirrors Linux iris_vpu_clear_interrupt() and iris_vpu_watchdog() (iris_vpu_common.c).
void irisPrimaryIrq(void *)
{
  IrisIrq &q = gIrisIrq;
  __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n(&q.active, __ATOMIC_SEQ_CST) || !q.statusVa || !q.clearVa) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  const uint32_t status = rd32(q.statusVa);
  const uint32_t wd = status & kWrapperIntrA2hWd;
  if (wd) {
    // Mirror Linux iris_hfi_isr_handler / iris_vpu_watchdog: keep IRQ masked and
    // disabled once watchdog fires so the level-high SPI cannot re-trigger.
    __atomic_fetch_or(&q.watchdog, wd, __ATOMIC_RELEASE);
    __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    wr32(q.clearVa, kClearXtensa2HostIntr);
    dsb();
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  wr32(q.clearVa, kClearXtensa2HostIntr);
  dsb();
  // A message raised again right after the clear asserts the line anew: handled, not spurious.
  const bool handled = status & kWrapperIntrA2hCpu;
  if (handled) {
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
  } else {
    __atomic_fetch_add(&q.spurious, 1u, __ATOMIC_RELAXED);
  }
  if (q.storm.note(handled, mach_absolute_time(), q.ticks100ms)) {
    q.stormStatus = status;
    __atomic_store_n(&q.stormed, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    dsb();
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    irisWake();
  }
  __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
}

// Called in thread context once the level-6 core is powered and PAS 9 + HFI are up.
// Mirrors Linux iris_vpu_interrupt_init() (iris_vpu_common.c): unmask A2HCPU and A2HWD
// in WRAPPER_INTR_MASK after clearing any stale A2H status from cold bring-up.
void irisIrqEnable()
{
  IrisIrq &q = gIrisIrq;
  if (q.tried) {
    if (q.attached && q.maskVa && q.clearVa && !__atomic_load_n(&q.active, __ATOMIC_ACQUIRE)) {
      wr32(q.clearVa, kClearXtensa2HostIntr);
      q.storm = {};
      __atomic_store_n(&q.stormed, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&q.stormLogged, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
      wr32(q.maskVa, rd32(q.maskVa) & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
      dsb();
      armcpu_spi_set_enabled(kIrisIntid, true);
      dsb();
    }
    return;
  }
  q.tried = true;
  const uintptr_t wrapPage = pageVa(kIris + kWrapperIntrStatus);
  const uintptr_t cpuPage = pageVa(kIris + kCpuCsA2hSoftIntClr);
  if (!wrapPage || !cpuPage) {
    note("irq: cannot map WRAPPER/CPU_CS pages; progress-timeout fallback only");
    return;
  }
  q.statusVa = wrapPage + uintptr_t((kIris + kWrapperIntrStatus) & 0xfff);
  q.maskVa = wrapPage + uintptr_t((kIris + kWrapperIntrMask) & 0xfff);
  q.clearVa = cpuPage + uintptr_t((kIris + kCpuCsA2hSoftIntClr) & 0xfff);
  const uint32_t stale = rd32(q.statusVa);
  wr32(q.clearVa, kClearXtensa2HostIntr);
  const uint32_t maskBefore = rd32(q.maskVa);
  wr32(q.maskVa, maskBefore | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
  dsb();
  const IOReturn rc = armcpu_spi_attach(kIrisIntid, false, irisPrimaryIrq, nullptr, &q.readback, &q.router);
  // Group 1 (bit 0), enabled (bit 1), level-triggered (bit 2 == 0).
  if (rc != kIOReturnSuccess || (q.readback & 0x7u) != 0x3u) {
    if (rc == kIOReturnSuccess) armcpu_spi_set_enabled(kIrisIntid, false);
    note("irq: SPI %u (INTID %u, level) attach refused rc %#x readback %#x router %#llx; progress-timeout fallback only",
         kIrisSpi, kIrisIntid, unsigned(rc), q.readback, (unsigned long long)q.router);
    return;
  }
  q.attached = true;
  q.storm = {};
  nanoseconds_to_absolutetime(100000000ull, &q.ticks100ms);
  __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
  wr32(q.maskVa, maskBefore & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
  dsb();
  note("irq: SPI %u (INTID %u, level) attached readback %#x router %#llx stale %08x mask %08x->%08x",
       kIrisSpi, kIrisIntid, q.readback, (unsigned long long)q.router, stale, maskBefore, rd32(q.maskVa));
}

// Quiesce SPI 174 before PAS shutdown / power-off (mirrors Linux iris_vpu_disable_irq).
void irisIrqDisable(const Bringup<KernelHw> &core)
{
  IrisIrq &q = gIrisIrq;
  __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
  if (q.attached) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
  }
  if (q.maskVa && core.power.controllerReadable() && !core.watchdogSeen && !core.quarantineReason) {
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    dsb();
  }
  video_irq::quiesce(q.inFlight, [] { __asm__ volatile("yield"); });
}

// Level 6: the boot-lifetime core is shared by up to vload::kMaxSessions sessions (iris core->instances). gCoreLock serializes
// the core, the HFI queues and every session's state; a session's frames are read by its worker outside it.
struct NativeOwner {
  Lease lease;
  session::SelfTest<Bringup<KernelHw>> tx;
  IOMemoryDescriptor *loans[stream::Raws] = {};
  bool loanActive[stream::Raws] = {};
  IOBufferMemoryDescriptor *fallbackRawMem[stream::Raws] = {};
  uint8_t *fallbackRawCpu[stream::Raws] = {};
  uint32_t fallbackBoundIova[stream::Raws] = {};
  int fallbackBoundSlot[stream::Raws] = {};
  int fallbackLoanSlot[stream::Raws] = {};
  codec::Config config;
  diagnostic::History history;
  int error = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeOwner() : tx(gBringup, lease.layout)
  {
    for (unsigned i = 0; i < stream::Raws; ++i) {
      fallbackBoundSlot[i] = -1;
      fallbackLoanSlot[i] = -1;
    }
  }
  void freeFallbackRaws()
  {
    for (unsigned i = 0; i < stream::Raws; ++i) {
      if (fallbackRawMem[i]) {
        fallbackRawMem[i]->complete();
        fallbackRawMem[i]->release();
        fallbackRawMem[i] = nullptr;
      }
      fallbackRawCpu[i] = nullptr;
      fallbackBoundIova[i] = 0;
      fallbackBoundSlot[i] = -1;
      fallbackLoanSlot[i] = -1;
    }
  }
};
struct NativeEncOwner {
  Lease lease;
  session::EncSession<Bringup<KernelHw>> tx;
  int error = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeEncOwner() : tx(gBringup, lease.layout) {}
};
IOLock *gCoreLock;
bool gSystemSleeping;
bool gPmJoined;
vload::Sessions gSessions;
NativeOwner *gDecoders[vload::kMaxSessions];
NativeEncOwner *gEncoders[vload::kMaxSessions];
IOService *gVideoService;
session::Observation gPreviousNative;
bool gTimeoutCaptured=false;
// Independent of the session lifetime. IOLog also reaches the event-window export.
struct SnapshotText {
  char text[32768]={};
  unsigned used=0;
  bool truncated=false;
  void note(const char *fmt,...) __attribute__((format(printf,2,3))) {
    char line[480];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
    ::note("%s",line);
    if(used>=sizeof text-1){truncated=true;return;}
    const int n=snprintf(text+used,sizeof text-used,"Sm8750Video: %s\n",line);
    if(n<0||unsigned(n)>=sizeof text-used){truncated=true;used=sizeof text-1;}
    else used+=unsigned(n);
  }
} gTimeoutText;
diagnostic::Hardware gTimeoutHardware;
session::Observation gTimeoutCurrent;
void nativeSnapshot(NativeOwner &owner, bool sampleMmio)
{
  if(gTimeoutCaptured)return;
  gTimeoutCaptured=true;
  // All sampling precedes formatting/logging and any worker error cleanup.
  gTimeoutCurrent=owner.tx.observation();
  gTimeoutHardware.capture(gBringup,sampleMmio);
  auto &s=gTimeoutText;
  s.note("V6f native owner prepared %u attempted %u sessions %u serial %u previous-valid %u",
    unsigned(owner.prepared),unsigned(owner.attempted),gBringup.leaseCount(),gSessions.serial,unsigned(gPreviousNative.sid!=0));
  session::printTimeoutObservation(s,gTimeoutHardware,gPreviousNative,gTimeoutCurrent,owner.history);
  const bool exported=gVideoService&&gVideoService->setProperty("sm8750-video-first-error",s.text);
  ::note("V6f snapshot exported IORegistry %u bytes %u truncated %u",unsigned(exported),s.used,unsigned(s.truncated));
}
void nativeTimeoutSnapshot(void *context,const session::SelfTest<Bringup<KernelHw>> &)
{
  nativeSnapshot(*static_cast<NativeOwner *>(context),true);
}

void nativeStartTrace(Bringup<KernelHw> &core, uint32_t sid, bool resident, int rc)
{
  if (rc || !core.power.ccReadable() || !core.power.controllerReadable()) {
    note("V9h session start %08x resident %u registers-unavailable rc %d",sid,unsigned(resident),rc);
    return;
  }
  note("V9h session start %08x resident %u CTRL_STATUS %08x 0x8090 %08x AON-LPM mvp %08x/%08x video-ctl %08x/%08x",
       sid,unsigned(resident),core.ops.rd(kIris+kCtrlStatus),core.ops.rd(kVideoCc+kCcMvs0FreerunMem),
       core.ops.rd(kIris+kAonNocLpiCtl),core.ops.rd(kIris+kAonNocLpiStatus),
       core.ops.rd(kIris+kAonVideoCtlNocLpiCtl),core.ops.rd(kIris+kAonVideoCtlNocLpiStatus));
}

// Under gCoreLock.
NativeOwner *decoder(uint32_t sid)
{
  const int i = gSessions.index(sid);
  return i < 0 ? nullptr : gDecoders[i];
}
NativeEncOwner *encoder(uint32_t sid)
{
  const int i = gSessions.index(sid);
  return i < 0 ? nullptr : gEncoders[i];
}
struct CoreHold {
  CoreHold() { IOLockLock(gCoreLock); }
  ~CoreHold() { IOLockUnlock(gCoreLock); }
};
// The busy budget is what VideoToolbox must hear as "not available now", so its caller decodes in software.
int nativeStatus(int rc) { return rc == kErrBusy ? -16 : rc; }

// Brings the core up for the first session, then maps this session's arena. kErrBusy and kErrNoMemory are refused before any
// hardware or HFI is touched.
int bringUp(Lease &lease, uint32_t sid)
{
  auto &core = gBringup;
  if (core.quarantineReason) return core.quarantineReason;
  int rc = core.admit(lease);
  const bool resident = core.firstHfi;
  if (!rc && !resident) {
    Options options; options.level = 6; options.mmcxFloor = gArgs.mmcxFloor;
    rc = core.run(options);
  }
  if (!rc) rc = core.prepareResidentSession(lease);
  if (!rc) irisIrqEnable();
  nativeStartTrace(core, sid, resident, rc);
  return rc;
}
bool cleanReject(int rc)
{
  const auto &core = gBringup;
  return (rc == kErrBusy || rc == kErrNoMemory) && !core.watchdogSeen && !core.rep.fsr && !core.quarantineReason;
}

}  // namespace

extern "C" bool sm8750_video_native_ready(void)
{
  return gArgs.level == 6 && gCoreLock && gBringup.dmaHeld;
}

extern "C" int sm8750_video_native_open(uint32_t *sessionId)
{
  if (!sm8750_video_native_ready()) return -45;
  int rc;
  unsigned open;
  {
    CoreHold hold;
    rc = gBringup.quarantineReason ? -45 : gSessions.acquire(sessionId);
    open = gBringup.leaseCount();
  }
  note("V5 native reserve result %d session %08x sessions %u", rc, rc ? 0 : *sessionId, open);
  return rc;
}

extern "C" int sm8750_video_native_prepare(uint32_t sid, const codec::Config *format)
{
  // All work here depends on the validated format, not an access unit. VT's
  // synchronous StartSession must finish it before item/window eligibility.
  if (!sm8750_video_native_ready() || !format || !codec::nativeAdmitted(*format)) return -22;
  CoreHold hold;
  const int index = gSessions.index(sid);
  if (index < 0 || gDecoders[index] || gEncoders[index]) return -22;
  if (gSystemSleeping) {
    note("V11 sleep deferred session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeOwner;
  if (!owner) return kErrNoMemory;
  gDecoders[index] = owner;
  const uint64_t prepareUs = nowUs();
  owner->config = *format;
  note("V9c cycle begin reason session-format session %08x previous %08x previous-close %d previous-teardown %d",
       sid,gPreviousNative.sid,gPreviousNative.closeRc,gPreviousNative.teardownRc);
  owner->tx.timeoutObserver=nativeTimeoutSnapshot;owner->tx.observerContext=owner;
  owner->tx.history=&owner->history;owner->tx.streaming=true;
  owner->tx.sessionId=sid;owner->tx.checkGolden=false;
  owner->tx.initialRawCount=0;
  owner->tx.accessUnit=nullptr;owner->tx.accessUnitBytes=0;
  const uint32_t align = format->codecAlign();
  const uint32_t codedWidth = caps::codedAlignUp(format->s.codedWidth, align);
  const uint32_t codedHeight = caps::codedAlignUp(format->s.codedHeight, align);
  const auto *ccaps = caps::findById(format->codec());
  auto &d = owner->lease.demand;
  d.kind = format->format();
  d.kindLimit = ccaps->maxSessions;
  d.mbpf = vload::mbpf(codedWidth, codedHeight);
  d.fps = vload::kMaximumFps;
  d.decoder = true;
  int rc = kOk;
  if (!owner->lease.layout.initCodec(format->codec(), codedWidth, codedHeight, format->depth, format->dpbFrames(), true)) {
    rc = kErrNoMemory;
  } else {
    const uint64_t minZcBytes = uint64_t(owner->lease.layout.rawBytes()) * owner->lease.layout.rawCount;
    if (minZcBytes > vsmmu::kZeroCopyBytes || !gBringup.zcIova.canFit(uint32_t(minZcBytes))) {
      if (!owner->lease.layout.initCodec(format->codec(), codedWidth, codedHeight, format->depth, format->dpbFrames(), false))
        rc = kErrNoMemory;
    }
  }
  if (!rc) {
    owner->tx.activeWidth = format->s.width;
    owner->tx.activeHeight = format->s.height;
    d.stage = owner->tx.hfiStageValue();
    rc = bringUp(owner->lease, sid);
  }
  if (!rc && owner->lease.layout.zeroCopyRaw &&
      !gBringup.configureExternalBuffers(owner->lease, owner->lease.layout.rawBytes(),
                                         owner->lease.layout.rawCount + stream::Credits)) {
    const int relRc = gBringup.releaseResidentSession(owner->lease);
    rc = relRc ? relRc : kErrNoMemory;
  }
  owner->residentCleanReject = cleanReject(rc);
  owner->prepared = rc == 0;
  auto &core = gBringup;
  if (!rc) {
    note("V11 session arena leased session %08x codec %08x iova %08x layout %u dpb %u raw %u zc-raw %u sessions %u",
         sid, format->format(), owner->lease.layout.iovaBase, owner->lease.layout.arenaBytes(),
         owner->lease.layout.dpbCount, owner->lease.layout.rawCount,
         unsigned(owner->lease.layout.zeroCopyRaw), core.leaseCount());
    owner->tx.expectedPoc = format->s.pocType;
    owner->tx.expectedProfile = format->hfiProfile();
    owner->tx.expectedLevel = format->hfiLevel();
    owner->tx.expectedDepth = format->depth;
    owner->tx.expectedTier = format->hfiTier();
    owner->tx.psc.poc = owner->tx.expectedPoc;
    owner->tx.psc.profile = owner->tx.expectedProfile;
    owner->tx.psc.level = owner->tx.expectedLevel;
    owner->tx.psc.depth = (format->depth << 16) | format->depth;
    owner->tx.psc.tier = format->hfiTier();
    owner->tx.psc.n = ccaps->defaultMinOutput;
    owner->tx.psc.resolution = (codedWidth << 16) | codedHeight;
    owner->tx.psc.crop[0] = (format->s.left << 16) | format->s.top;
    owner->tx.psc.crop[1] = ((format->s.right + codedWidth - format->s.codedWidth) << 16) |
                            (format->s.bottom + codedHeight - format->s.codedHeight);
    owner->tx.psc.color = format->s.color;
    owner->tx.initialPsc = owner->tx.psc;
    owner->attempted = true;
    rc = owner->tx.prepareInput();
  }
  if (rc && !owner->residentCleanReject) { owner->error = rc; nativeSnapshot(*owner, false); }
  note("V9j eager-session input-ready session %08x status %d elapsed-us %llu before-dsta-reply 1 ETB %u",
       sid,rc,(unsigned long long)(nowUs()-prepareUs),owner->tx.r.etb);
  return nativeStatus(rc);
}

extern "C" int sm8750_video_native_submit(uint32_t sid, const uint8_t *bytes, uint32_t size, uint64_t token,
                                         const codec::Config *format)
{
  codec::Picture pic;
  if (!sm8750_video_native_ready() || !format || !codec::nativeAdmitted(*format) ||
      !codec::normalized(bytes, size, *format, &pic)) return -22;
  const bool expectNoShow = (format->isAv1() || format->isVp9()) && !pic.showFrame;
  CoreHold hold;
  NativeOwner *owner = decoder(sid);
  if (!owner || !owner->prepared || owner->error || !owner->config.same(*format) ||
      size > owner->lease.layout.inputBytes()) return -22;
  auto &d = owner->lease.demand;
  const uint64_t cycles = d.cycles();
  d.queued(nowUs(), size);
  if (d.cycles() != cycles) (void)gBringup.retune();
  int rc = 0;
  if (!owner->tx.r.etb) {
    if (!owner->tx.nativeInput(sid, bytes, size, token, expectNoShow)) return -22;
    const uint64_t inputUs = nowUs();
    rc = owner->tx.transaction();
    note("V11 native first-input session %08x status %d elapsed-us %llu output-ready %u",
         sid, rc, (unsigned long long)(nowUs() - inputUs), unsigned(owner->tx.rawStarted));
    if (!rc) gSessions.start(sid);
    if (rc) { owner->error = rc; nativeSnapshot(*owner, false); }
  } else {
    rc = owner->tx.streamSubmit(bytes, size, token, expectNoShow);
  }
  return rc;
}
extern "C" int sm8750_video_native_poll(uint32_t sid,native::Frame *frame)
{
  if (!frame || !gCoreLock) return -22;
  CoreHold hold;
  NativeOwner *owner = decoder(sid);
  if (!owner) return -22;
  NativeOwner &o = *owner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) gBringup.watchdogSeen |= wd;
  if (__atomic_load_n(&gIrisIrq.stormed, __ATOMIC_ACQUIRE) &&
      !__atomic_exchange_n(&gIrisIrq.stormLogged, 1u, __ATOMIC_ACQ_REL)) {
    note("irq: SPI %u stuck (status %08x, count %llu spurious %llu): line disabled until the next session or power-up",
         kIrisSpi, gIrisIrq.stormStatus, (unsigned long long)__atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&gIrisIrq.spurious, __ATOMIC_RELAXED));
  }
  // Caller may already hold one output loan during a guest request. Pumping
  // continues without replacing it; other RAW completions remain in the ledger.
  const unsigned delivered = gBringup.router.delivered, dropped = gBringup.router.dropped;
  const int rc=o.tx.pump();
  if (gBringup.router.dropped != dropped) note("V12 HFI messages for no open session dropped %u", gBringup.router.dropped);
  // Messages this pump handed to other sessions: their workers look again.
  if (gBringup.router.delivered != delivered) irisWake();
  if (rc) return rc;
  if (gBringup.mem.uc) {
    const uint32_t h = hfi::qhdr(hfi::kMsgq);
    if (gBringup.mem.ld(h + hfi::kQRead) != gBringup.mem.ld(h + hfi::kQWrite)) irisWake();
  }
  if(frame->hasFrame())return 1;
  session::SelfTest<Bringup<KernelHw>>::OutputFrame f;
  if(!o.tx.popOutput(f))return 1;
  if (f.index == ~0u) {
    // EBD+HFI_PROP_NO_OUTPUT without an output RAW loan: record has no image buffer.
    frame->memory = nullptr; frame->cpu = nullptr; frame->length = 0; frame->iova = 0;
    frame->token = f.token; frame->index = ~0u; frame->noOutput = true; frame->zeroCopySlot = -1;
    frame->layout = native::Layout{};
    frame->layout.codec = o.config.format();
    frame->layout.bitdepth = o.config.depth;
    frame->layout.format = o.config.pixelFormat();
    return 0;
  }
  auto *b=o.lease.layout.find(session::Raw,f.index);
  if(!b||b->queued||b->pendingRelease||b->readonly||o.loanActive[f.index])return kErrHfi;
  IOMemoryDescriptor *loan = nullptr;
  const volatile uint8_t *cpu = nullptr;
  int outZeroCopySlot = f.zeroCopySlot;
  int fallbackSlot = -1;
  if (f.zeroCopySlot < 0) {
    IOMemoryDescriptor *arenaMem = gHw.arenaMemory(o.lease.arena);
    if (!b->capacity || !arenaMem) return kErrHfi;
    loan=IOSubMemoryDescriptor::withSubRange(arenaMem,b->off,b->size,kIODirectionInOut);
    if(!loan)return kErrNoMemory;
    cpu = o.lease.layout.cpu + b->off;
  } else if (o.fallbackRawMem[f.index] &&
             unsigned(f.zeroCopySlot) < o.lease.extSlots.window.count &&
             o.lease.extSlots.entries[f.zeroCopySlot].active &&
             o.lease.extSlots.entries[f.zeroCopySlot].md == o.fallbackRawMem[f.index]) {
    loan = o.fallbackRawMem[f.index];
    loan->retain();
    cpu = o.fallbackRawCpu[f.index];
    fallbackSlot = f.zeroCopySlot;
    outZeroCopySlot = -1;
  }
  o.loans[f.index]=loan;
  o.loanActive[f.index]=true;
  o.fallbackLoanSlot[f.index]=fallbackSlot;
  frame->memory=loan;frame->cpu=cpu;frame->length=b->size;
  frame->iova=b->iova();frame->token=f.token;frame->index=f.index;frame->zeroCopySlot=outZeroCopySlot;
  const auto &l=o.lease.layout;const auto &psc=o.tx.psc;
  const uint32_t pixelBytes=o.config.depth==10?2:1;
  frame->layout.width=o.config.s.width;frame->layout.height=o.config.s.height;
  frame->layout.codedWidth=l.geo.width;frame->layout.codedHeight=l.geo.height;
  frame->layout.cropLeft=psc.crop[0]>>16;frame->layout.cropTop=psc.crop[0]&65535;
  frame->layout.stride=l.geo.stride;frame->layout.scanlines=l.geo.scanlines;
  frame->layout.yOffset=frame->layout.cropTop*l.geo.stride+frame->layout.cropLeft*pixelBytes;
  frame->layout.uvOffset=l.uvOffset()+(frame->layout.cropTop/2)*l.geo.stride+frame->layout.cropLeft*pixelBytes;
  frame->layout.bytes=l.rawBytes();frame->layout.codec=o.config.format();frame->layout.bitdepth=o.config.depth;frame->layout.format=o.config.pixelFormat();
  frame->layout.rawCount=o.tx.rawQueueCount();
  frame->noOutput=!f.bytes;
  return 0;
}
struct ZeroCopyPin {
  IOMemoryDescriptor *md = nullptr;
};
static void freeZeroCopyPin(void *h)
{
  auto *pin = static_cast<ZeroCopyPin *>(h);
  if (!pin) return;
  if (pin->md) {
    pin->md->complete();
    pin->md->release();
  }
  delete pin;
}
extern "C" bool sm8750_video_native_layout(uint32_t sid, native::Layout *out)
{
  if (!out || !gCoreLock) return false;
  CoreHold hold;
  NativeOwner *owner = decoder(sid);
  if (!owner || !owner->tx.rawStarted) return false;
  NativeOwner &o = *owner;
  const auto &l = o.lease.layout;
  const auto &psc = o.tx.psc;
  const uint32_t pixelBytes = o.config.depth == 10 ? 2 : 1;
  out->width = o.config.s.width;
  out->height = o.config.s.height;
  out->codedWidth = l.geo.width;
  out->codedHeight = l.geo.height;
  out->cropLeft = psc.crop[0] >> 16;
  out->cropTop = psc.crop[0] & 65535;
  out->stride = l.geo.stride;
  out->scanlines = l.geo.scanlines;
  out->yOffset = out->cropTop * out->stride + out->cropLeft * pixelBytes;
  out->uvOffset = l.uvOffset() + (out->cropTop / 2) * out->stride + out->cropLeft * pixelBytes;
  out->bytes = l.rawBytes();
  out->codec = o.config.format();
  out->bitdepth = o.config.depth;
  out->format = o.config.pixelFormat();
  out->rawCount = o.tx.rawQueueCount();
  return true;
}
// A session whose window the bank's IOVA space cannot hold copies its frames ("slots-full").
extern "C" bool sm8750_video_native_zerocopy_init(uint32_t sid)
{
  if (!gCoreLock) return false;
  CoreHold hold;
  NativeOwner *o = decoder(sid);
  if (!o || !o->tx.rawStarted || gSystemSleeping || gBringup.residentCollapsed) return false;
  (void)gBringup.configureExternalBuffers(o->lease, o->lease.layout.rawBytes(), o->tx.rawQueueCount() + stream::Credits);
  return true;
}
extern "C" int sm8750_video_native_zerocopy_bind(uint32_t sid, IOMemoryDescriptor *md, uint64_t offset,
                                                uint32_t bytes, uint32_t *outIova, int *outSlot)
{
  if (!gCoreLock || !md || !bytes || (bytes & 4095u) || (offset & 4095u) || !outIova || !outSlot)
    return -22;
  {
    CoreHold hold;
    NativeOwner *o = decoder(sid);
    if (!o) return -22;
    if (gSystemSleeping || gBringup.residentCollapsed) return kErrNoMemory;
    const int hitRc = gBringup.tryExternalBufferHit(o->lease, md, offset, bytes, outIova, outSlot);
    if (hitRc == kOk) return 0;
    if (hitRc != kErrNoMemory) return hitRc;
  }
  if (offset > md->getLength() || bytes > md->getLength() - offset) return -22;
  if (md->prepare() != kIOReturnSuccess) return kErrNoMemory;
  const unsigned pageCount = bytes / 4096u;
  uint64_t *pages = static_cast<uint64_t *>(IOMalloc(uint64_t(pageCount) * sizeof(uint64_t)));
  if (!pages) {
    md->complete();
    return kErrNoMemory;
  }
  bool ok = true;
  for (unsigned i = 0; ok && i < pageCount;) {
    IOByteCount seg = 0;
    const uint64_t pa = md->getPhysicalSegment(offset + 4096ull * i, &seg, kIOMemoryMapperNone);
    if (seg < 4096 || (pa & 4095)) { ok = false; break; }
    unsigned run = uint32_t(seg / 4096);
    if (run > pageCount - i) run = pageCount - i;
    for (unsigned k = 0; k < run; ++k) {
      const uint64_t p = pa + 4096ull * k;
      if (!managedPage(p)) { ok = false; break; }
      pages[i + k] = p;
    }
    i += run;
  }
  ZeroCopyPin *pin = ok ? new ZeroCopyPin{} : nullptr;
  if (!ok || !pin) {
    IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
    if (pin) delete pin;
    md->complete();
    return ok ? kErrNoMemory : -22;
  }
  md->retain();
  pin->md = md;
  bool handleOwned = false;
  int rc = kErrNoMemory;
  // Unbind order in core: unmap -> barrier -> per-bank tlbSync -> freeZeroCopyPin (complete+release).
  {
    CoreHold hold;
    NativeOwner *o = decoder(sid);
    if (!o) rc = -22;
    else if (!gSystemSleeping && !gBringup.residentCollapsed)
      rc = gBringup.importExternalBuffer(o->lease, md, offset, bytes, pages, pageCount, pin,
                                         outIova, outSlot, freeZeroCopyPin, &handleOwned);
  }
  IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
  if (rc && !handleOwned) {
    md->complete();
    pin->md->release();
    delete pin;
  }
  return rc;
}
extern "C" void sm8750_video_native_zerocopy_release_inflight(uint32_t sid, int slot)
{
  if (!gCoreLock) return;
  CoreHold hold;
  NativeOwner *o = decoder(sid);
  if (o && slot >= 0) (void)gBringup.releaseExternalBufferInFlight(o->lease, slot);
}
extern "C" int sm8750_video_native_raw_free_index(uint32_t sid)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  NativeOwner *o = decoder(sid);
  return o ? o->tx.findFreeRaw() : -22;
}
// Lazily allocate and bind a per-slot fallback linear RAW buffer into this session's L1[1]
// window when a zero-copy decode session falls back to CPU copy. Caller holds gCoreLock.
static int ensureFallbackRawLocked(NativeOwner &o, uint32_t sid, uint32_t index, uint32_t *outIova, int *outSlot)
{
  if (index >= stream::Raws || !outIova || !outSlot) return -22;
  auto *b = o.lease.layout.find(session::Raw, index);
  if (!b) return -22;
  if (b->capacity) {
    *outIova = 0;
    *outSlot = -1;
    return 0;
  }
  if (gSystemSleeping || gBringup.residentCollapsed) return kErrNoMemory;
  const uint32_t needBytes = o.lease.layout.rawBytes();
  if (!needBytes || (needBytes & 4095u)) return -22;
  if (!o.lease.extSlots.window.count &&
      !gBringup.configureExternalBuffers(o.lease, needBytes, o.tx.rawQueueCount() + stream::Credits))
    return kErrNoMemory;
  if (!o.fallbackRawMem[index]) {
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut), needBytes, 0x0000000ffffff000ull);
    if (!mem) return kErrNoMemory;
    if (mem->prepare() != kIOReturnSuccess) {
      mem->release();
      return kErrNoMemory;
    }
    uint8_t *cpu = static_cast<uint8_t *>(mem->getBytesNoCopy());
    if (!cpu) {
      mem->complete();
      mem->release();
      return kErrNoMemory;
    }
    bzero(cpu, needBytes);
    dsb();
    o.fallbackRawMem[index] = mem;
    o.fallbackRawCpu[index] = cpu;
    note("V12 zerocopy lazy fallback RAW allocated session %08x index %u bytes %u", sid, index, needBytes);
  }
  IOMemoryDescriptor *md = o.fallbackRawMem[index];
  uint32_t fbIova = 0;
  int fbSlot = -1;
  const int hitRc = gBringup.tryExternalBufferHit(o.lease, md, 0, needBytes, &fbIova, &fbSlot);
  if (hitRc == kOk) {
    o.fallbackBoundIova[index] = fbIova;
    o.fallbackBoundSlot[index] = fbSlot;
    *outIova = fbIova;
    *outSlot = fbSlot;
    return 0;
  }
  if (hitRc != kErrNoMemory) return hitRc;
  if (md->prepare() != kIOReturnSuccess) return kErrNoMemory;
  const unsigned pageCount = needBytes / 4096u;
  uint64_t *pages = static_cast<uint64_t *>(IOMalloc(uint64_t(pageCount) * sizeof(uint64_t)));
  if (!pages) {
    md->complete();
    return kErrNoMemory;
  }
  bool ok = true;
  for (unsigned i = 0; ok && i < pageCount;) {
    IOByteCount seg = 0;
    const uint64_t pa = md->getPhysicalSegment(4096ull * i, &seg, kIOMemoryMapperNone);
    if (seg < 4096 || (pa & 4095)) { ok = false; break; }
    unsigned run = uint32_t(seg / 4096);
    if (run > pageCount - i) run = pageCount - i;
    for (unsigned k = 0; k < run; ++k) {
      const uint64_t p = pa + 4096ull * k;
      if (!managedPage(p)) { ok = false; break; }
      pages[i + k] = p;
    }
    i += run;
  }
  ZeroCopyPin *pin = ok ? new ZeroCopyPin{} : nullptr;
  if (!ok || !pin) {
    IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
    if (pin) delete pin;
    md->complete();
    return ok ? kErrNoMemory : -22;
  }
  md->retain();
  pin->md = md;
  bool handleOwned = false;
  const int rc = gBringup.importExternalBuffer(o.lease, md, 0, needBytes, pages, pageCount, pin,
                                               &fbIova, &fbSlot, freeZeroCopyPin, &handleOwned);
  IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
  if (rc) {
    if (!handleOwned) {
      md->complete();
      pin->md->release();
      delete pin;
    }
    return rc;
  }
  o.fallbackBoundIova[index] = fbIova;
  o.fallbackBoundSlot[index] = fbSlot;
  *outIova = fbIova;
  *outSlot = fbSlot;
  return 0;
}
extern "C" int sm8750_video_native_raw_requeue(uint32_t sid, uint32_t index, uint32_t extIova, int extSlot)
{
  if (!gCoreLock || index >= stream::Raws) return -22;
  CoreHold hold;
  NativeOwner *owner = decoder(sid);
  if (!owner) return -22;
  NativeOwner &o = *owner;
  return zerocopy::requeueRawWithFallback(
      o.tx, o.lease.layout, session::Raw, index, extIova, extSlot,
      o.fallbackBoundIova[index], o.fallbackBoundSlot[index],
      [&](uint32_t *outIova, int *outSlot) { return ensureFallbackRawLocked(o, sid, index, outIova, outSlot); },
      [&](int slot) { (void)gBringup.releaseExternalBufferInFlight(o.lease, slot); });
}
extern "C" int sm8750_video_native_frame_release_ext(uint32_t sid, native::Frame *frame,
                                                    uint32_t nextExtIova, int nextSlot, bool requeue)
{
  if (!frame || !gCoreLock) return -22;
  CoreHold hold;
  NativeOwner *owner = decoder(sid);
  if (!owner) return -22;
  NativeOwner &o=*owner;
  if(frame->index==~0u && !frame->memory && frame->noOutput){
    const uint64_t tok=frame->token; *frame=native::Frame{};
    return o.tx.ledger.retire(tok)?0:-22;
  }
  if(!frame->hasFrame()||frame->index>=stream::Raws)return -22;
  if(!o.loanActive[frame->index]||o.loans[frame->index]!=frame->memory)return -22;
  const auto index=frame->index;const auto token=frame->token;
  const int oldSlot = frame->zeroCopySlot >= 0 ? frame->zeroCopySlot : o.fallbackLoanSlot[index];
  const bool wasFallback = frame->zeroCopySlot < 0 && o.fallbackLoanSlot[index] >= 0;
  o.fallbackLoanSlot[index] = -1;
  if(o.loans[index]){o.loans[index]->release();o.loans[index]=nullptr;}
  o.loanActive[index]=false;*frame=native::Frame{};
  return zerocopy::releaseOutputWithFallback(
      o.tx, o.lease.layout, session::Raw, index, token, oldSlot, wasFallback,
      nextExtIova, nextSlot, requeue,
      o.fallbackBoundIova[index], o.fallbackBoundSlot[index],
      [&](uint32_t *outIova, int *outSlot) { return ensureFallbackRawLocked(o, sid, index, outIova, outSlot); },
      [&](int slot) { (void)gBringup.releaseExternalBufferInFlight(o.lease, slot); });
}
extern "C" int sm8750_video_native_frame_release(uint32_t sid,native::Frame *frame)
{
  return sm8750_video_native_frame_release_ext(sid, frame, 0, -1, true);
}
extern "C" void sm8750_video_native_cancel(uint32_t sid)
{
  if (!gCoreLock) return;
  CoreHold hold;
  if (NativeOwner *o = decoder(sid)) o->tx.cleanup = true;
}
extern "C" int sm8750_video_native_drain(uint32_t sid)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  if (gSessions.index(sid) < 0) return -22;
  NativeOwner *o = decoder(sid);
  return o ? o->tx.beginDrain() : 0;
}
extern "C" int sm8750_video_native_drain_status(uint32_t sid,uint64_t *noOutputToken)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  if (gSessions.index(sid) < 0) return -22;
  NativeOwner *o = decoder(sid);
  if (!o) return 1;
  auto &tx=o->tx;
  const int status=tx.drainStatus();
  if(status!=2)return status;
  // All FBDs preceding LAST must be copied/released first; no-output does not
  // consume a CVPixelBuffer. Never infer it merely from EBD.
  if(tx.outputCount||!tx.ledger.loansEmpty())return 0;
  for(auto &f:tx.ledger.frames)if(f.phase==stream::Phase::Submitted){
    if(!noOutputToken)return -22;
    *noOutputToken=f.token;
    return tx.retireNoOutput(f.token)?kErrHfi:2;
  }
  return 0;
}

namespace {
// A core failure (firmware, watchdog, SMMU) ends every session and quarantines the core; anything else ends this session only.
int coreError()
{
  const auto &core = gBringup;
  return core.rep.error ? core.rep.error : core.watchdogSeen ? kErrWatchdog : core.rep.fsr ? kErrFault : core.quarantineReason;
}
void quarantine(int rc)
{
  auto &core = gBringup;
  if (!core.quarantineReason) core.quarantineReason = rc;
  irisIrqDisable(core);
  if (!core.teardownRc) (void)core.teardown();
}
}  // namespace

extern "C" int sm8750_video_native_close(uint32_t sid)
{
  if (!gCoreLock) return -45;
  CoreHold hold;
  const int index = gSessions.index(sid);
  NativeOwner *owner = index < 0 ? nullptr : gDecoders[index];
  bool loans=false;
  if(owner)for(unsigned i=0;i<stream::Raws;++i)loans|=(owner->loans[i]!=nullptr||owner->loanActive[i]);
  const int start = gSessions.closing(sid,loans);
  if (start) return start; // never free while worker or descriptor consumer owns it
  auto &core = gBringup;
  int rc = 0;
  bool held = false;
  if (owner) {
    const int coreRc = coreError();
    const int sessionRc = owner->error ? owner->error : owner->tx.r.error;
    bool recovered = false;
    if (!coreRc && owner->residentCleanReject && !owner->attempted) {
      rc = 0;
      recovered = true;
      note("V9c cycle end reason resident-layout-rejected session %08x error %d close 0", sid, sessionRc);
    } else if (!coreRc && !sessionRc && owner->attempted) {
      owner->tx.ledger.cancel();
      rc = owner->tx.shutdown(true);
      note("V6 ownership session %08x input-reuse %u raw-reuse %u high-water %u cancelled %u loans %u zc-hits %llu zc-misses %llu zc-evictions %llu",sid,
           owner->tx.ledger.inputReuse,owner->tx.ledger.rawReuse,owner->tx.ledger.highWater,owner->tx.ledger.cancelled,unsigned(loans),
           (unsigned long long)owner->lease.extSlots.hits,(unsigned long long)owner->lease.extSlots.misses,(unsigned long long)owner->lease.extSlots.evictions);
    } else if (!coreRc && sessionRc && owner->prepared && owner->attempted && owner->tx.sessionRecoverable()) {
      // Session-scoped failure on a healthy resident core (e.g. rejected PSC or
      // firmware HFI_ERROR_*): run bounded STOP/CLOSE to fence arena DMA so only
      // this session fails while keeping the VPU resident (Linux iris_common.c).
      owner->tx.ledger.cancel();
      const int closeRc = owner->tx.shutdown(true, true);
      if (!closeRc && (!owner->tx.openSent || owner->tx.r.closed) && !owner->tx.coreFatal &&
          !core.watchdogSeen && !core.rep.fsr) {
        rc = 0;
        recovered = true;
        note("V9c cycle end reason session-error-recovered session %08x error %d close 0", sid, sessionRc);
      } else {
        rc = closeRc ? closeRc : sessionRc;
      }
    } else {
      rc = coreRc ? coreRc : sessionRc;
    }
    if (rc) {
      nativeSnapshot(*owner,false);
      // A failed cold bring-up may already have entered quarantine.
      quarantine(rc);
    }
    if (owner->prepared && !recovered)
      note("V9c cycle end reason %s session %08x status %d",rc?"native-failure":"healthy-session-close",sid,rc);
    held = core.dmaHeld;
    // Only after firmware STOP/CLOSE or core power-off/teardown: unmap -> bank tlbSync -> complete/release.
    const bool fwQuiesced = !core.pst.on || !core.fst.loaded ||
                            !owner->tx.rawStarted || owner->tx.r.stopRaw || owner->tx.r.closed;
    if (!core.quarantineReason || !core.pst.on) {
      const int zcRc = core.unbindAllExternalBuffers(owner->lease, freeZeroCopyPin, fwQuiesced);
      if (zcRc && !rc) {
        rc = zcRc;
        nativeSnapshot(*owner, false);
        quarantine(rc);
        held = core.dmaHeld;
      }
    } else {
      owner->lease.extSlots.leaked += owner->lease.extSlots.activeCount();
    }
    gPreviousNative=owner->tx.observation();gPreviousNative.closeRc=rc;
    gPreviousNative.teardownRc=core.teardownRc;gPreviousNative.dmaHeld=held;
    note("V6 native close session %08x result %d ETB %u EBD %u PSC %u decoded %u drain-ack %u LAST %u STOP %u/%u CLOSE %u "
         "teardown %d dma-held %u watchdog %u fault-bits %08x zc-restored %llu zc-leaked %llu zc-tlb-fail %llu",
         sid, rc, owner->tx.r.etb, owner->tx.r.ebd, owner->tx.r.psc,
         owner->tx.r.decoded, unsigned(owner->tx.r.drainAck), unsigned(owner->tx.r.last), unsigned(owner->tx.r.stopRaw),
         unsigned(owner->tx.r.stopInput), unsigned(owner->tx.r.closed), core.teardownRc, unsigned(held),
         unsigned(core.watchdogSeen != 0), core.rep.fsr,
         (unsigned long long)owner->lease.extSlots.restored, (unsigned long long)owner->lease.extSlots.leaked,
         (unsigned long long)owner->lease.extSlots.tlbFailures);
    if (!rc) {
      rc = core.releaseResidentSession(owner->lease);
      if (rc) {
        nativeSnapshot(*owner, false);
        quarantine(rc);
        held = core.dmaHeld;
      }
    }
    if (!rc) {
      owner->freeFallbackRaws();
      delete owner;
      gDecoders[index] = nullptr;
    } else note("V9c cycle quarantined session %08x status %d dma-held %u no-reopen 1",sid,rc,unsigned(held));
  } else note("V5 native close session %08x result 0 no-input 1 firmware-open %u DMA 0", sid,unsigned(core.firstHfi));
  // Boot backing stays wired in both cases. Only quarantine poisons the entry.
  gSessions.closed(sid, rc && held);
  return rc;
}

extern "C" uint32_t sm8750_video_native_event_seq(void)
{
  return __atomic_load_n(&gIrisIrq.eventGen, __ATOMIC_SEQ_CST);
}

extern "C" void sm8750_video_native_wake(void)
{
  irisWake();
}

extern "C" int sm8750_video_native_wait(uint32_t seen, uint64_t deadlineUs)
{
  IrisIrq &q = gIrisIrq;
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) return 0;
  if (deadlineUs != UINT64_MAX) {
    const uint64_t nowAbs = mach_absolute_time();
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const uint64_t now = nowNs / 1000;
    if (now >= deadlineUs) return 3;
    const uint64_t deltaUs = deadlineUs - now;
    const uint64_t clampedUs = deltaUs > (UINT64_MAX / 1000ull) ? (UINT64_MAX / 1000ull) : deltaUs;
    uint64_t deltaAbs = 0, oneUsAbs = 0;
    nanoseconds_to_absolutetime(clampedUs * 1000ull, &deltaAbs);
    nanoseconds_to_absolutetime(1000ull, &oneUsAbs);
    assert_wait_deadline((event_t)(uintptr_t)&q.eventGen, THREAD_UNINT, nowAbs + deltaAbs + oneUsAbs + 1);
  } else {
    // 60 s bounded wakeup (iris_core.h): avoid untimed sleep if an IRQ is lost.
    assert_wait_timeout((event_t)(uintptr_t)&q.eventGen, THREAD_UNINT, 60000u, kMillisecondScale);
  }
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) {
    clear_wait(current_thread(), THREAD_AWAKENED);
    return 0;
  }
  const wait_result_t r = thread_block(THREAD_CONTINUE_NULL);
  return (r == THREAD_AWAKENED || __atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) ? 1 : 2;
}

extern "C" uint64_t sm8750_video_native_deadline_us(uint32_t sid)
{
  if (!gCoreLock) return UINT64_MAX;
  CoreHold hold;
  NativeOwner *o = decoder(sid);
  return o ? o->tx.deadline : UINT64_MAX;
}

extern "C" uint64_t sm8750_video_native_irq_count(void)
{
  return __atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED);
}

extern "C" int sm8750_video_native_enc_prepare(uint32_t sid, const session::EncParams *params)
{
  if (!sm8750_video_native_ready() || !params) return -22;
  session::EncGeometry geom;
  if (!geom.configure(params->width, params->height, params->stage1,
                      params->rateControl == 2 || params->rateControl == 3, params->hevc, params->bitDepth))
    return -22;
  CoreHold hold;
  const int index = gSessions.index(sid);
  if (index < 0 || gDecoders[index] || gEncoders[index]) return -22;
  if (gSystemSleeping) {
    note("V11 sleep deferred enc session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeEncOwner;
  if (!owner) return kErrNoMemory;
  gEncoders[index] = owner;
  auto &d = owner->lease.demand;
  d.mbpf = vload::mbpf(params->width, params->height);
  d.fps = params->fps ? params->fps : vload::kDefaultFps;
  d.stage = params->stage1 ? 1 : 2;
  d.maxInput = geom.raw;   // iris_scale_clocks sizes an encoder's cycles by its raw input frames
  int rc = session::populateEncLayout(owner->lease.layout, geom) ? kOk : kErrNoMemory;
  if (!rc) rc = bringUp(owner->lease, sid);
  owner->residentCleanReject = cleanReject(rc);
  owner->prepared = (rc == 0);
  if (!rc) {
    owner->attempted = true;
    rc = owner->tx.start(sid, *params);
    if (!rc) {
      gSessions.start(sid);
      note("V11 native enc ready session %08x %ux%u layout %u iova %08x sessions %u",
           sid, params->width, params->height, owner->lease.layout.bytes, owner->lease.layout.iovaBase, gBringup.leaseCount());
    }
  }
  if (rc && !owner->residentCleanReject) owner->error = rc;
  return nativeStatus(rc);
}

extern "C" int sm8750_video_native_enc_acquire_input(uint32_t sid, uint32_t *index, uint8_t **cpu, uint32_t *capacity)
{
  if (!index || !cpu || !capacity || !gCoreLock) return -22;
  CoreHold hold;
  NativeEncOwner *o = encoder(sid);
  return o ? o->tx.acquireInput(*index, *cpu, *capacity) : -22;
}

extern "C" void sm8750_video_native_enc_abort_input(uint32_t sid, uint32_t index)
{
  if (!gCoreLock) return;
  CoreHold hold;
  if (NativeEncOwner *o = encoder(sid)) o->tx.abortInput(index);
}

extern "C" int sm8750_video_native_enc_submit_input(uint32_t sid, uint32_t index, uint64_t token, bool forceKeyFrame,
                                                   uint32_t dynamicBitrate, int32_t dynamicGop, uint32_t dynamicColorInfo)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  NativeEncOwner *o = encoder(sid);
  return o ? o->tx.submitInput(index, token, forceKeyFrame, dynamicBitrate, dynamicGop, dynamicColorInfo) : -22;
}

extern "C" int sm8750_video_native_enc_poll(uint32_t sid, native::EncOutput *out)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  NativeEncOwner *owner = encoder(sid);
  if (!owner) return -22;
  auto &o = *owner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) gBringup.watchdogSeen |= wd;
  const unsigned delivered = gBringup.router.delivered;
  const int rc = o.tx.pump();
  if (gBringup.router.delivered != delivered) irisWake();
  if (rc) return rc;
  if (!out) return 1;
  session::EncOutput f;
  if (!o.tx.popOutput(f)) return 1;
  const auto *b = o.lease.layout.find(session::Bitstream, f.index);
  if (!b || f.offset > b->capacity || f.bytes > b->capacity - f.offset) return kErrHfi;
  out->cpu = o.lease.layout.cpu + b->off + f.offset;
  out->bytes = f.bytes;
  out->index = f.index;
  out->flags = f.flags;
  out->token = f.token;
  return 0;
}

extern "C" int sm8750_video_native_enc_release_output(uint32_t sid, uint32_t index)
{
  if (!gCoreLock) return -22;
  CoreHold hold;
  NativeEncOwner *o = encoder(sid);
  return o ? o->tx.releaseOutput(index) : -22;
}

extern "C" void sm8750_video_native_enc_cancel(uint32_t sid)
{
  if (!gCoreLock) return;
  CoreHold hold;
  if (NativeEncOwner *o = encoder(sid)) o->tx.cleanup = true;
}

extern "C" int sm8750_video_native_enc_close(uint32_t sid)
{
  if (!gCoreLock) return -45;
  CoreHold hold;
  const int index = gSessions.index(sid);
  NativeEncOwner *owner = index < 0 ? nullptr : gEncoders[index];
  const int start = gSessions.closing(sid, false);
  if (start) return start;
  auto &core = gBringup;
  int rc = 0;
  bool held = false;
  if (owner) {
    const int coreRc = coreError();
    const int sessionRc = owner->error ? owner->error : owner->tx.stats.error;
    bool recovered = false;
    if (!coreRc && owner->residentCleanReject && !owner->attempted) {
      rc = 0;
      recovered = true;
      note("V11 enc cycle end reason resident-layout-rejected session %08x error %d close 0", sid, sessionRc);
    } else {
      rc = coreRc ? coreRc : sessionRc;
      if (!rc && owner->attempted) rc = owner->tx.shutdown();
      if (rc) quarantine(rc);
    }
    held = core.dmaHeld;
    note("V11 native enc close session %08x result %d raw %u/%u bs %u/%u stop %u/%u close %u teardown %d",
         sid, rc, owner->tx.stats.rawQueued, owner->tx.stats.rawDone,
         owner->tx.stats.bsQueued, owner->tx.stats.bsDone,
         unsigned(owner->tx.stats.stopRawAck), unsigned(owner->tx.stats.stopBsAck),
         unsigned(owner->tx.stats.closeAck), core.teardownRc);
    if (!rc) {
      rc = core.releaseResidentSession(owner->lease);
      if (rc && !recovered) {
        quarantine(rc);
        held = core.dmaHeld;
      }
    }
    if (!rc) { delete owner; gEncoders[index] = nullptr; }
  }
  gSessions.closed(sid, rc && held);
  return rc;
}

extern "C" uint64_t sm8750_video_native_enc_deadline_us(uint32_t sid)
{
  if (!gCoreLock) return UINT64_MAX;
  CoreHold hold;
  NativeEncOwner *o = encoder(sid);
  return o ? o->tx.deadlineUs() : UINT64_MAX;
}

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Video : public IOService {
  OSDeclareDefaultStructors(Sm8750Video)
  void run();
  void bringup();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Video, IOService)

IOService *Sm8750Video::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Video::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (gArgs.level == 6) {
    gCoreLock = IOLockAlloc();
    if (!gCoreLock) return false;
    gVideoService=this;
    gBringup.dma.session = true;
    if (!bootArg("sm8750-video-vt", 0)) {
      note("V11 boot core reservation skipped: sm8750-video-vt=0, no session can open");
    } else if ((gBringup.dmaHeld = gHw.dmaAllocCore(gBringup.dma))) {
      gHw.dmaOwners("core-ready");
      note("V11 boot core-only DMA ready (no session arena allocated at idle)");
    } else {
      note("V11 boot core reservation failed no-decoders 1");
    }
    note("V6 bounded AVC streaming ready level 6 sessions %u credits8 inputs2 RAW-reuse coherent 1", vload::kMaxSessions);
    note("V6c completion disposition AVC-known NOSHOW40 ancillary-ignored finish-sticky");
    note("V6f first-timeout snapshot armed passive console IORegistry before-cleanup");
    note("V8 bounded AVC High geometry1920x1080 aperture256 Ncap16 scratch4");
    note("V9 HEVC Main/Main10 geometry3840x2160 aperture-layout max768 Ncap10 P010 sync8s candidate-unqualified");
    note("V9e HEVC layout-sized backing round2MiB AVC256 unchanged quarantine-preserved");
    note("V9c native-failure quarantine no-reopen no-cleanup-MMIO owning-task identity");
    note("V9d HEVC admission1080 level120 before-native no4K quarantine-preserved");
  }
  if (bootArg("sm8750-video-vt", 0)) {
    const int vt = sm8750_video_vt_attach();
    note("vt attach: sm8750-video-vt=1 result=%d", vt);
  }
  note("start: sm8750-video=%u cc=%u smmu=%u carveout=%u delay=%u repeat=%u samples=%u (Iris %#llx, VIDEO_CC %#llx, SPI %u, streams "
       "%#x/%#x, carveout %#llx)",
       gArgs.level, gArgs.cc, gArgs.smmu, gArgs.carveout, gArgs.delay, gArgs.repeat, gArgs.samples, (unsigned long long)kIris,
       (unsigned long long)kVideoCc, kIrisSpi, kStreamFirst, kStreamSecond, (unsigned long long)kCarveout);
  if (gArgs.level > 6) note("sm8750-video=%u: the highest level is 6; running the survey only", gArgs.level);
  if (gArgs.level >= 2 && gArgs.level <= 5)
    note("levels 2-4: cycles=%u hold-ms=%u idle-ms=%u resumes=%u unload=%u stop=%u mmcx-floor=%#x", gArgs.cycles, gArgs.holdMs,
         gArgs.idleMs, gArgs.resumes, gArgs.unload, gArgs.stop, gArgs.mmcxFloor);
  if (gArgs.level != 6) note("level 1: loads only, nothing written");
  setProperty("sm8750-video", gArgs.level, 32);
  if (gArgs.level == 6) {
    gPmJoined = (sm8750power::join(this) == kIOReturnSuccess);
    note("sleep: PM tree %s", gPmJoined ? "joined" : "failed");
  }
  if (!gArgs.level || gArgs.level == 6) return true;
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Video::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750Video::stop(IOService *provider)
{
  if (gPmJoined) {
    PMstop();
    gPmJoined = false;
  }
  sm8750_video_vt_release_surface_root();
  IOService::stop(provider);
}

IOReturn Sm8750Video::setPowerState(unsigned long state, IOService *)
{
  if (gArgs.level != 6 || !gCoreLock) return sm8750power::kAckNow;
  IOLockLock(gCoreLock);
  if (state == sm8750power::kOff) {
    gSystemSleeping = true;
    int rc = kOk;
    if (gBringup.firstHfi && !gBringup.residentCollapsed && !gBringup.quarantineReason) {
      irisIrqDisable(gBringup);
      rc = gBringup.suspendResident(freeZeroCopyPin);
      if (rc != kOk && !gBringup.residentCollapsed && gBringup.domainPowerReady()) irisIrqEnable();
    }
    note("sleep: kOff resident=%u collapsed=%u sessions=%u rc=%d", unsigned(gBringup.firstHfi),
         unsigned(gBringup.residentCollapsed), gBringup.leaseCount(), rc);
  } else {
    gSystemSleeping = false;
    int rc = kOk;
    if (gBringup.leaseCount() && gBringup.residentCollapsed) {
      rc = gBringup.resumeResident();
      if (!rc) irisIrqEnable();
      note("sleep: kOn active-session resume rc=%d", rc);
    } else {
      note("sleep: kOn lazy collapsed=%u", unsigned(gBringup.residentCollapsed));
    }
  }
  IOLockUnlock(gCoreLock);
  return sm8750power::kAckNow;
}

void Sm8750Video::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-video");
  static_cast<Sm8750Video *>(self)->run();
}

void Sm8750Video::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.level == 4 || gArgs.level == 5) {
    note("V3 survey deferred: c5 power precedes Iris MMIO and video TLB maintenance");
    bringup();
    unmapAll();
    return;
  }
  unsigned loads = 0;
  Clocks c;
  stage(1, "GCC video branches (read only)");
  surveyGcc(c, load, &loads);
  reportGcc(c);
  stage(2, gArgs.cc ? "VIDEO_CC behind GCC's video AHB (read only)" : "VIDEO_CC skipped (sm8750-video-cc=0)");
  surveyVideoCc(c, load, gArgs.cc, &loads);
  if (c.ccRead) reportVideoCc(c);
  note("gate: %s", c.why);
  Core r;
  if (c.controller) {
    stage(3, "the core's controller registers (and the codec's idle words when its domain is on), read only");
    r = surveyCore(c, load, &loads);
  } else {
    stage(3, "the core skipped: its gate is closed");
  }
  reportCore(c, r);
  const CoreState s = coreState(c, r);
  note("core: %s: %s", coreStateName(s), coreVerdict(s));
  SmmuSurvey m;
  if (gArgs.smmu) {
    stage(4, gArgs.smmu >= 2 ? "SMMU streams 0x1940-0x194f and their banks (read only)" : "SMMU streams 0x1940-0x194f (global pages, read only)");
    Sm8750AppsSmmuGuard guard(kDrv2Tag);
    if (!guard.held) { note("SMMU survey busy"); unmapAll(); return; }
    m = surveySmmu(gArgs.smmu, [](uint32_t off) { return load(kSmmu + off); });
    reportSmmu(m);
  }
  Carveout fw;
  if (gArgs.carveout) {
    stage(5, "the firmware carveout's first words (read only; memory XNU does not own)");
    fw = surveyCarveout(load, &loads);
    note("carveout %#llx: %08x %08x %08x %08x %08x %08x %08x %08x: %s", (unsigned long long)kCarveout, fw.words[0], fw.words[1],
         fw.words[2], fw.words[3], fw.words[4], fw.words[5], fw.words[6], fw.words[7], carveoutVerdict(fw));
  }
  char summary[240];
  summarize(c, r, m, summary, sizeof summary);
  setProperty("sm8750-video-survey", summary);
  note("summary: %s", summary);
  for (uint32_t i = 1; gArgs.repeat && i <= gArgs.samples; ++i) {
    IOSleep(gArgs.repeat * 1000);
    unsigned again = 0;
    const Clocks k = surveyClocks(load, gArgs.cc, &again);
    note("sample %u (+%u s): gcc ahb %08x axi0 %08x axi1 %08x; mvs0c gdsc %08x mvs0 gdsc %08x pll0 mode %08x mvs0 %08x", i, i * gArgs.repeat,
         k.gccAhb, k.gccAxi0, k.gccAxi1, k.mvs0cGdsc, k.mvs0Gdsc, k.pllMode, k.mvs0);
  }
  stage(6, "done");
  note("done: %llu MMIO loads, %llu stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  if (gArgs.level >= 2 && gArgs.level <= 5) bringup();
  unmapAll();   // the register pages only: V3's steady state keeps its UC region and table (KernelHw), and a later level maps again
}

void Sm8750Video::bringup()
{
  Options o;
  o.level = gArgs.level;
  o.cycles = gArgs.cycles;
  o.holdMs = gArgs.holdMs;
  o.idleMs = gArgs.idleMs;
  o.resumes = gArgs.resumes;
  o.unload = gArgs.unload != 0;
  o.stop = int(gArgs.stop);
  o.mmcxFloor = gArgs.mmcxFloor;
  note("level %u: writes start here; every register write is logged the first time it is written", gArgs.level);
  const uint64_t loads0 = gLoads, stores0 = gStores;
  const int rc = gBringup.run(o);
  setProperty("sm8750-video-bringup", gBringup.rep.summary);
  note("bring-up: %s", gBringup.rep.summary);
  note("bring-up %s: %llu MMIO loads, %llu stores (%u distinct writes logged, %u repeats); %u pages mapped, %u map failures; DRV-2 "
       "requests %u",
       rc ? "FAILED" : "done", (unsigned long long)(gLoads - loads0), (unsigned long long)(gStores - stores0), gBringup.log.logged,
       gBringup.log.repeats, gPageCount, gMapFailures, gBringup.votes.requests);
}
