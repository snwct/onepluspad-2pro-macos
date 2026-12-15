// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// Native dual SmartSens camera service and UserClient for SM8750.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750PowerContract.h>
#include "CameraPower.h"
#include "CameraStream.h"
#include "CameraRpmh.h"
#include "CameraSurvey.h"
#include "Sm8750CameraABI.h"
#include "SpmiObserver.h"
#include "CameraReset.h"
#include "CameraLease.h"
#include <Sm8750SmmuLock.h>
extern "C" boolean_t pmap_valid_address(uint64_t);

using namespace sm8750camera;
using sm8750power::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage or step reached, negative when it failed there.
volatile int32_t sm8750_camera_stage = 0;
// Sm8750Gpu's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c): Sm8750Gpu is listed before this kext and named as a library in
// Sm8750Camera.json, so the KC link resolves both to its one copy (as for Sm8750Wifi, ErhaiTouch, Sm8750Bluetooth).
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
// The shared multimedia votes (package/include/Sm8750MmVotes.h: MXC, MMCX, MM1 with Sm8750Video), Sm8750Gpu's words too.
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
// XNU's (osfmk/arm64): the bytes left on the current thread's kernel stack (or the interrupt stack it is on).
vm_offset_t ml_stack_remaining(void);
}
#include <Sm8750MmVotes.h>

namespace {

constexpr uint32_t kTag = 0x43414d31u;   // camera lock owner tag
// 4 KiB-aligned physical address mask within the TFE Write Master's 40-bit address limit (kWmAddressLimit, CameraHw.h:398).
constexpr uint64_t kDmaPhysicalMask = (kWmAddressLimit - 1) & ~uint64_t(kIovaPageBytes - 1);

IOLock *gServeLock;
bool gServing;

// gServeLock protects leases, the worker's reference, and PM/start arbitration.
// The DMA target is never mapped to userspace. Each connection gets different
// memory, so a mapping retained after close cannot see a later session.

LiveSlotState gSlotState[kSm8750CameraSlots];
Sm8750CameraLiveFrame gSlots[kSm8750CameraSlots];
Sm8750CameraLiveStatus gLiveStatus;
// Under gServeLock, cleared with gLiveStatus; only the stop line reports them (the ABI's status is unchanged): the frames the
// hardware did not write (liveFrame/livePaced `missing`) and the frames dropped with all three slots taken.
uint64_t gLiveMissed, gLiveSlotFull;
IOBufferMemoryDescriptor *gLiveMemory;
uint64_t gLiveToken;
bool gLiveActive, gLiveStop, gSuspended, gHardwareUnsafe;
uint32_t gLiveSensor, gLiveAntiBandingHz;

void cancelLiveLocked()
{
  gLiveStop = true;
  IOLockWakeup(gServeLock, &gLiveStatus, false);
}

// ------------------------------------------------------------------------------------------------ the camera thread's stack
// XNU's kernel threads have 16 KiB of stack (KERNEL_STACK_SIZE; the exception vector's check is SP within kstackptr - 0x4000).
// The sequence's objects overflow it, so they live in static slots (gWork below); the least free stack
// seen at a log line or before an IOKit mapping is logged at the end of every run, and a mapping with less than kStackWarn left
// says so first (the line a further overflow would leave in the mailbox).
constexpr vm_offset_t kStackBytes = 16384, kStackWarn = 6144;
thread_t gThread;                    // the camera thread (the only one measured)
vm_offset_t gStackStart, gStackLeast = kStackBytes;
int32_t gStackLeastAt;               // sm8750_camera_stage when the least was seen
bool gStackWarned;
vm_offset_t stackMark()
{
  if (!gThread || current_thread() != gThread) return kStackBytes;
  const vm_offset_t left = ml_stack_remaining();
  if (left < gStackLeast) {
    gStackLeast = left;
    gStackLeastAt = sm8750_camera_stage;
  }
  return left;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Before an IOKit mapping or allocation (several KiB of XNU's VM path below the caller): the margin, and a line when it is short.
void stackCheck(const char *what)
{
  const vm_offset_t left = stackMark();
  if (left >= kStackWarn || gStackWarned) return;
  gStackWarned = true;
  note("stack: only %lu bytes of the thread's stack left before %s at step %d (an overflow would follow as a panic)",
       (unsigned long)left, what, sm8750_camera_stage);
}
void reportStack()
{
  note("stack: %lu of %lu bytes free at the thread's start, the least %lu at step %d (logging and IOKit mappings measured)",
       (unsigned long)gStackStart, (unsigned long)kStackBytes, (unsigned long)gStackLeast, gStackLeastAt);
}

void note(const char *fmt, ...)
{
  stackMark();
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("Sm8750Camera: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_camera_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 64;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores, gQuietStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  stackCheck("a register page's mapping");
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
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}
uint32_t loaderRd(void *, uint64_t pa) { return load(pa); }
const Loader gLoader = {nullptr, loaderRd};

// ------------------------------------------------------------------------------------------------------------------- SPMI
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv;
unsigned gSpmiReads;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  stackCheck("an SPMI window's mapping");
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}
uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written this way.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  ++gSpmiReads;
  wr32(windowBase(w) + offset, value);
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
sm8750power::Arbiter gArbiter;
bool gSpmiTried, gSpmiOk;

bool mapSpmi()
{
  using namespace sm8750power;
  if (gSpmiTried) return gSpmiOk;
  gSpmiTried = true;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map: no PMIC is read");
    return false;
  }
  gArbiter = spmiArbiter(gIo);
  note("spmi: arbiter %#x, %u APIDs%s", gArbiter.version, gArbiter.count, gArbiter.v7 ? "" : ": NOT the v7 layout, no PMIC is read");
  gSpmiOk = gArbiter.v7;
  return gSpmiOk;
}
int pmicApid(void *, uint16_t ppid, int *apid, uint32_t *owner)
{
  if (!mapSpmi()) return -19;
  const sm8750power::Apid a = sm8750power::spmiFindApid(gIo, gArbiter, ppid);
  *apid = a.apid;
  *owner = a.owner;
  return a.apid < 0 ? -19 : 0;
}
int pmicRead(void *, int apid, uint8_t reg, uint8_t *value, unsigned n)
{
  if (!mapSpmi()) return -19;
  return sm8750power::spmiRead(gIo, apid, reg, value, n) == sm8750power::ReadResult::ok ? 0 : -5;
}

// ---------------------------------------------------------------------------------------------------------------- cmd-db
uint8_t *gCmdDb;   // a copy, read once (IOMallocData), freed at the end of the run
int cmdDbLookup(void *, const char *name, uint32_t *address)
{
  if (!gCmdDb) {
    stackCheck("cmd-db's mapping");
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      if (copy) IOFreeData(copy, kCmdDbBytes);
      return -12;
    }
    const uintptr_t va = uintptr_t(map->getVirtualAddress());
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = rd32(va + i);
      memcpy(copy + i, &w, 4);
    }
    map->release();
    gCmdDb = copy;
  }
  return sm8750_rpmh::cmdDbFind(gCmdDb, kCmdDbBytes, name, address);
}
const Pmic gPmic = {nullptr, pmicApid, pmicRead, cmdDbLookup};

// ---------------------------------------------------------------------------------------------------------- the lock words
bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(10);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// --------------------------------------------------------------------------------------------------------------- RPMh DRV-2
IOMemoryMap *gRscMap;
uintptr_t gRscVa;
Rsc gRsc;
uint32_t rscRd(void *, uint32_t off) { return rd32(gRscVa + kRscTcsBlock + off); }
void rscWr(void *, uint32_t off, uint32_t v)
{
  wr32(gRscVa + kRscTcsBlock + off, v);
  dsb();
}
void rscSleep(void *, unsigned ms) { IOSleep(ms); }
const RscIo gRscIo = {nullptr, rscRd, rscWr, rscSleep};
bool mapRsc()
{
  if (gRscVa) return true;
  stackCheck("DRV-2's mapping");
  IODeviceMemory *m = IODeviceMemory::withRange(kRscDrv2, kRscDrv2Bytes);
  gRscMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!gRscMap) {
    note("rsc: cannot map apps DRV-2 (%#llx)", (unsigned long long)kRscDrv2);
    return false;
  }
  gRscVa = uintptr_t(gRscMap->getVirtualAddress());
  const uint32_t id = rd32(gRscVa);
  gRsc.layout = sm8750_rpmh::rscLayout(id);
  note("rsc: apps DRV-2 id %#x (version %u.%u), TCS block +%#x", id, (id >> 16) & 0xff, (id >> 8) & 0xff, kRscTcsBlock);
  return true;
}

// ------------------------------------------------------------------ the shared multimedia votes (Sm8750MmVotes.h): MXC, MMCX, MM1
// This kext is the helper's camera client: CAMCC's domains (levels 2 and 3), MM1 for the camera NoC (level 3). The resources from
// the cmd-db copy (the helper's reader), each transaction one TCS on apps DRV-2 under the DRV-2 lock (rpmhSend).
Sm8750MmArc gArc[2];   // mxc.lvl, mmcx.lvl
uint32_t gMm1Addr;
int gMmLookup = 1;    // 1 not looked up, 0 found, negative missing
const char *gMmMissing = "";
int mmLookup()
{
  if (gMmLookup <= 0) return gMmLookup;
  uint32_t any = 0;
  (void)cmdDbLookup(nullptr, "mxc.lvl", &any);   // the copy, made once
  if (!gCmdDb) {
    gMmMissing = "cmd-db";
    return gMmLookup = -12;
  }
  int rc = sm8750_mm_cmd_db_arc(gCmdDb, kCmdDbBytes, "mxc.lvl", &gArc[0]);
  if (rc) gMmMissing = "mxc.lvl";
  if (!rc && (rc = sm8750_mm_cmd_db_arc(gCmdDb, kCmdDbBytes, "mmcx.lvl", &gArc[1]))) gMmMissing = "mmcx.lvl";
  if (!rc && (rc = sm8750_mm_cmd_db(gCmdDb, kCmdDbBytes, "MM1", SM8750_MM_SLAVE_BCM, &gMm1Addr, nullptr, nullptr))) gMmMissing = "MM1";
  if (!rc && (gArc[0].addr == gArc[1].addr || gMm1Addr == gArc[0].addr || gMm1Addr == gArc[1].addr)) {
    rc = -3;
    gMmMissing = "distinct addresses";
  }
  gMmLookup = rc ? rc : 0;
  if (!rc)
    note("votes: mxc.lvl %#x (%u levels, top vlvl %#x), mmcx.lvl %#x (%u levels), MM1 %#x", gArc[0].addr, gArc[0].count,
         gArc[0].vlvl[gArc[0].count - 1], gArc[1].addr, gArc[1].count, gMm1Addr);
  return gMmLookup;
}
uint32_t mmAddress(void *, unsigned r) { return r == SM8750_MM_MXC ? gArc[0].addr : r == SM8750_MM_MMCX ? gArc[1].addr : r == SM8750_MM_MM1 ? gMm1Addr : 0; }
int mmLevel(void *, unsigned r, uint32_t vlvl, uint32_t *hlvl) { return r < 2 ? sm8750_mm_arc_level(&gArc[r], vlvl, hlvl) : -3; }
int mmSend(void *, const Sm8750MmCmd *cmds, unsigned n)
{
  if (!mapRsc()) return -19;
  RpmhCmd c[3];
  for (unsigned i = 0; i < n && i < 3; ++i) c[i] = {cmds[i].addr, cmds[i].data};
  VrmResult res;
  const int rc = rpmhSend(gRsc, gRscIo, c, n, res);
  note("rsc: shared votes: %u command(s) (%#x=%#x%s) via sm8750_rpmh_write_batch %s (rc %d)", n, c[0].addr, c[0].data,
       n > 1 ? ", ..." : "", rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed", rc);
  return rc;
}
void mmSleep(void *, uint32_t ms) { IOSleep(ms); }
void mmReport(void *, uint32_t event, uint32_t a, uint32_t b)
{
  if (event == Sm8750MmLockWaiting) note("votes: the shared vote lock is held by %#x; waiting", a);
  else if (event == Sm8750MmLockGot) note("votes: the shared vote lock taken after %u ms (from %#x)", b, a);
  else if (event == Sm8750MmLockBusy) note("votes: the shared vote lock stayed held by %#x for %u ms: nothing voted", a, b);
  else if (event == Sm8750MmLockLost) note("votes: the shared vote lock was found held by %#x when given back", a);
}
const Sm8750MmVotesOps gMmOps = {nullptr, mmAddress, mmLevel, mmSend, mmSleep, mmReport};
Sm8750MmVotes gMm;
int mmUpdate(uint32_t mask, const uint32_t need[SM8750_MM_RESOURCES], const char *what)
{
  if (mmLookup()) {
    note("votes: %s: cmd-db lacks %s: nothing voted", what, gMmMissing);
    return -19;
  }
  gMm.words = sm8750_mm_votes;
  gMm.lock = &sm8750_mm_votes_owner;
  gMm.tag = Sm8750MmTagCamera;
  gMm.client = SM8750_MM_CAMERA;
  gMm.floor[SM8750_MM_MMCX] = kCamMmcxFloor;
  gMm.ops = &gMmOps;
  const int rc = sm8750_mm_votes_update(&gMm, mask, need);
  if (mask & (1u << SM8750_MM_MXC))
    note("votes: %s: %s; mxc hlvl %u (vlvl %#x, others %#x), mmcx hlvl %u (vlvl %#x, floor %#x, others %#x); %u command(s) sent", what,
         rc ? "FAILED" : "ok", gMm.level[SM8750_MM_MXC], gMm.vote[SM8750_MM_MXC], gMm.others[SM8750_MM_MXC], gMm.level[SM8750_MM_MMCX],
         gMm.vote[SM8750_MM_MMCX], kCamMmcxFloor, gMm.others[SM8750_MM_MMCX], gMm.count);
  else
    note("votes: %s: %s; MM1 %08x (other clients %s it); %u command(s) sent", what, rc ? "FAILED" : "ok", gMm.level[SM8750_MM_MM1],
         gMm.others[SM8750_MM_MM1] ? "need" : "do not need", gMm.count);
  return rc;
}

// --------------------------------------------------------------------------------------------------------------- the report
const char *branchWord(uint32_t v)
{
  if (branchRunning(v)) return branchEnabled(v) ? "on" : "on (not ours: voted/hw)";
  if (branchEnabled(v)) return branchHwGated(v) ? "on (hardware-gated, idle)" : "ENABLED but halted";
  return branchHwGated(v) ? "off (hardware-gated)" : "off";
}

// Items joined into lines of at most ~200 characters, each line under its title (a continuation says "(cont.)").
class Lines {
 public:
  explicit Lines(const char *title) : title_(title) {}
  void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char item[120];
    va_list ap;
    va_start(ap, fmt);
    const int written = vsnprintf(item, sizeof item, fmt, ap);
    va_end(ap);
    if (written < 0) return;
    const size_t len = strlen(item);
    if (n_ && n_ + 2 + len > kWidth) flush();
    if (n_) {
      line_[n_++] = ',';
      line_[n_++] = ' ';
    }
    memcpy(line_ + n_, item, len + 1);
    n_ += len;
  }
  void flush()
  {
    if (!n_) return;
    note("%s%s: %s", title_, parts_ ? " (cont.)" : "", line_);
    ++parts_;
    n_ = 0;
    line_[0] = 0;
  }
  // The same buffer under the next title (one Lines at a time on the camera thread's stack).
  void restart(const char *title)
  {
    flush();
    title_ = title;
    parts_ = 0;
  }

 private:
  static constexpr size_t kWidth = 190;
  const char *title_;
  char line_[kWidth + 130] = {};
  size_t n_ = 0;
  unsigned parts_ = 0;
};

// GCC's camera branches, the two clock controllers, the CAMSS blocks and CCI0 (level 1's survey; again after level 2's step 201).
void reportControllers(const Survey &s)
{
  const GccState &g = s.gcc;
  note("gcc: camera ahb %08x (%s) xo %08x (%s) mclk-cc ahb %08x (%s) hf-axi %08x (%s) sf-axi %08x (%s); qmip %08x %08x %08x",
       g.cameraAhb, branchWord(g.cameraAhb), g.cameraXo, branchWord(g.cameraXo), g.mclkAhb, branchWord(g.mclkAhb), g.hfAxi,
       branchWord(g.hfAxi), g.sfAxi, branchWord(g.sfAxi), g.qmip[0], g.qmip[1], g.qmip[2]);
  note("gcc: QUP2 vote %08x (s1 %u); m-ahb %08x s-ahb %08x core %08x core2x %08x s1 %08x; s1 rcg cmd %08x cfg %08x (source %u): SE1 %s",
       g.qupVote, (g.qupVote & kVoteS1) != 0, g.qup[0], g.qup[1], g.qup[2], g.qup[3], g.qup[4], g.s1RcgCmd, g.s1RcgCfg,
       rcgSource(g.s1RcgCfg), g.qupSe1Clocked ? "clocked" : "not clocked");
  const CcState &c = s.cc;
  if (!c.read) {
    note("camcc: not read (%s)", c.why);
  } else {
    // Lines of at most ~200 characters: the console cuts a line at 255 with its prefix and loses its newline.
    // One Lines for the four (each is 0.3 KiB of the camera thread's stack).
    Lines l("camcc gdsc");
    for (unsigned i = 0; i < kCcGdscCount; ++i)
      l.add("%s %08x/%08x (%s)", kCcGdscs[i].name, c.gdsc[i].gdscr, c.gdsc[i].cfg, gdscOn(c.gdsc[i].gdscr) ? "ON" : "off");
    l.restart("camcc branches");
    for (unsigned i = 0; i < kCcBranchCount; ++i) l.add("%s %08x", kCcBranches[i].name, c.branch[i]);
    l.restart("camcc rcgs");
    for (unsigned i = 0; i < kCcRcgCount; ++i)
      l.add("%s %08x/%08x src %u%s", kCcRcgs[i].name, c.rcg[i].cmd, c.rcg[i].cfg, rcgSource(c.rcg[i].cfg), c.rcg[i].rootOff ? " root-off" : "");
    l.restart("camcc plls");
    for (unsigned p = 0; p < kCcPllCount; ++p)
      l.add("pll%u mode %08x op %x L %#x (%s)", p, c.pllMode[p], c.pllOpmode[p], c.pllL[p],
            pllRunning(c.pllMode[p], c.pllOpmode[p]) ? "RUNNING" : pllLocked(c.pllMode[p]) ? "locked" : "off");
    l.flush();
  }
  const MclkState &m = s.mclk;
  if (!m.read) {
    note("mclk-cc: not read (%s)", m.why);
  } else {
    note("mclk-cc: pll0 mode %08x op %x L %#x user %08x (%s); sleep branch %08x", m.pllMode, m.pllOpmode, m.pllL, m.pllUser,
         pllRunning(m.pllMode, m.pllOpmode) ? "RUNNING" : pllLocked(m.pllMode) ? "locked" : "off", m.sleep);
    for (unsigned i = 0; i < kMclkCount; ++i)
      note("mclk%u: rcg %08x/%08x m %02x n %02x d %02x (source %u%s, %llu Hz from the XO) branch %08x (%s)%s", i, m.rcg[i].cmd,
           m.rcg[i].cfg, m.rcg[i].m & 0xff, m.rcg[i].n & 0xff, m.rcg[i].d & 0xff, rcgSource(m.rcg[i].cfg),
           m.rcg[i].rootOff ? ", root off" : "", (unsigned long long)m.rcg[i].hz, m.branch[i], branchWord(m.branch[i]),
           i == 1 ? " <- rear (24 MHz in Linux)" : i == 4 ? " <- front (19.2 MHz)" : "");
  }
  for (unsigned i = 0; i < kBlockCount; ++i) {
    const BlockState &b = s.blocks[i];
    if (b.read)
      note("camss %s: HW_VERSION %08x (%u.%u.%u)", kBlocks[i].name, b.version, b.version >> 28, (b.version >> 16) & 0xfff, b.version & 0xffff);
    else
      note("camss %s: not read (%s)", kBlocks[i].name, b.why);
  }
  if (s.cci.read)
    note("cci0: HW_VERSION %08x; irq mask %08x status %08x; m1 scl %08x sda0 %08x misc %08x; queues %u/%u words; read level %u",
         s.cci.version, s.cci.irqMask, s.cci.irqStatus, s.cci.sclCtl, s.cci.sdaCtl0, s.cci.miscCtl, s.cci.curCount[0],
         s.cci.curCount[1], s.cci.readLevel);
  else
    note("cci0: not read (%s)", s.cci.why);
}

// --------------------------------------------------------------------------------------------------------------- level 2 ops
class Ops {
 public:
  struct SmmuGuard {
    Sm8750AppsSmmuGuard guard;
    bool held;
    explicit SmmuGuard(Ops &) : guard(kTag), held(guard.held) {}
  };
  bool rearReset(bool high) {
    if (!mapSpmi()) return false;
    auto a = sm8750power::spmiFindApid(gIo, gArbiter, ERHAI_CAMERA_REAR_RESET_PPID);
    if (a.apid < 0 || a.owner != 0) return false;
    Region channel = {};
    if (!mapRegion(channel, 0x0c500000ull + uint64_t(a.apid)*0x1000, 0x20)) return false;
    const bool ok = erhaicamera::pmicReset(high,
      [&](uint8_t reg, uint8_t &value) { return pmicRead(nullptr,a.apid,reg,&value,1)==0; },
      [&](uint8_t reg, uint8_t value) {
        return sm8750spmi::write([&](uint32_t off) { return rd32(channel.va+off); },
          [&](uint32_t off,uint32_t v) { wr32(channel.va+off,v); },
          [&](unsigned us) { IODelay(us); },reg,&value,1)==sm8750spmi::Result::ok;
      });
    unmapRegion(channel);
    return ok;
  }
  static bool managedPage(uint64_t pa) { return pmap_valid_address(pa) != 0; }
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v, const char *what)
  {
    ++gStores;
    note("write %#llx = %08x (%s)", (unsigned long long)pa, v, what);
    store(pa, v);
  }
  void wrQuiet(uint64_t pa, uint32_t v)
  {
    ++gQuietStores;
    store(pa, v);
  }
  void udelay(unsigned us)
  {
    if (us >= 2000) IOSleep((us + 999) / 1000);
    else IODelay(us);
  }
  void msleep(unsigned ms) { IOSleep(ms); }
  int vrm(unsigned rail, const VrmCmd *cmds, unsigned n)
  {
    if (sharedRail(rail)) for (unsigned i=0;i<n;++i)
      if (cmds[i].reg==kVrmEnable && !cmds[i].value) return -1;
    const uint32_t base = survey ? survey->rails[rail].address : 0;
    if (!base || !mapRsc()) {
      note("rsc: %s: no RPMh address (or no DRV-2 mapping), nothing sent", kRails[rail].cmdDb);
      return -19;
    }
    VrmResult res;
    const int rc = vrmSend(gRsc, gRscIo, base, cmds, n, res);
    char line[120] = {};
    size_t at = 0;
    for (unsigned i = 0; i < n && at < sizeof line - 24; ++i) {
      const int written = snprintf(line + at, sizeof line - at, "%s%s %u", i ? ", " : "",
                                   cmds[i].reg == kVrmVoltage ? "mV" : cmds[i].reg == kVrmEnable ? "enable" : "mode", cmds[i].value);
      if (written < 0) {
        line[at] = 0;
        break;
      }
      at += size_t(written);
    }
    note("rsc: %s (%#x): %s through TCS %d %s after %u ms", kRails[rail].cmdDb, base, line, res.tcs,
         res.done ? "completed" : rc == -16 ? "NOT sent (no idle TCS)" : "NOT completed (left in flight, not used again)", res.waited);
    return rc;
  }
  int pmic(unsigned rail, RailState &r)
  {
    r = RailState();
    if (!survey || !survey->rails[rail].found) return -19;
    r = survey->rails[rail];
    r.read = false;
    uint8_t vset[2] = {}, me[2] = {};
    if (pmicRead(nullptr, r.apid, kPmicStatus1, &r.status, 1) || pmicRead(nullptr, r.apid, kPmicVset, vset, 2) ||
        pmicRead(nullptr, r.apid, kPmicMode, me, 2))
      return -5;
    r.mv = uint16_t(vset[0] | vset[1] << 8);
    r.mode = me[0];
    r.en = me[1];
    r.read = true;
    note("rail %s (%s): status %02x %u mV mode %02x en %02x", kRails[rail].supply, kRails[rail].cmdDb, r.status, r.mv, r.mode, r.en);
    return 0;
  }
  bool gccLock(bool take)
  {
    if (!take) {
      if (gccHeld) lockRelease(&sm8750_gcc_vote_owner);
      gccHeld = false;
      return true;
    }
    uint32_t waits = 0;
    gccHeld = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
    if (!gccHeld)
      note("GCC vote lock held by %#x for 50 ms: the camera branch is written anyway (no other driver writes it)",
           __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
    return gccHeld;
  }
  void surveyed(const Survey &s)
  {
    note("step 202: the controllers with GCC's branches enabled (the survey again):");
    reportControllers(s);
  }
  int mmRails(bool on)
  {
    const uint32_t need[SM8750_MM_RESOURCES] = {on ? kCamMxcNeed : 0u, on ? kCamMmcxNeed : 0u, 0u};
    return mmUpdate(1u << SM8750_MM_MXC | 1u << SM8750_MM_MMCX, need, on ? "CAMCC's domains up" : "CAMCC's domains withdrawn");
  }
  int mmBus(bool on)
  {
    const uint32_t need[SM8750_MM_RESOURCES] = {0u, 0u, on ? SM8750_MM_BCM_ON : 0u};
    return mmUpdate(1u << SM8750_MM_MM1, need, on ? "the camera NoC (MM1) on" : "the camera NoC (MM1) withdrawn");
  }
  void step(int n, const char *what)
  {
    sm8750_camera_stage = n;
    note("step %d: %s", n, what);
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    stackMark();
    va_list ap;
    va_start(ap, fmt);
    erhai_log::vlogf("Sm8750Camera: ", fmt, ap);
    va_end(ap);
  }
  // Allocate non-contiguous 4 KiB DMA pages and L1/L2/L3 page tables on demand per camera
  // session (CameraSmmuWindow.h), avoiding any boot-time wired reservation. Failed hardware
  // teardown keeps both descriptors prepared and pinned until reboot.
  bool dmaAlloc(uint64_t bytes, bool tables, Dma &d)
  {
    renew(d);
    if (!bytes || bytes > kMaxCameraArenaBytes || (bytes & (kIovaPageBytes - 1))) {
      ::note("dma: failed step=frame-args bytes=%llu result=%#x", (unsigned long long)bytes, kIOReturnBadArgument);
      return false;
    }
    const uint32_t pageCount = uint32_t(bytes / kIovaPageBytes);
    const unsigned tablePages = tables ? iova::tablePagesForRange(kIovaWindowBase, uint32_t(bytes)) : 0;
    if (tables && (!tablePages || tablePages > iova::kMaxTablePages)) {
      ::note("dma: failed step=table-count bytes=%llu pages=%u result=%#x", (unsigned long long)bytes, tablePages,
             kIOReturnBadArgument);
      return false;
    }
    stackCheck("the frame buffer's allocation");
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut), bytes, kDmaPhysicalMask);
    if (!buf || buf->getLength() < bytes) {
      ::note("dma: failed step=frame-alloc bytes=%llu got=%llu result=%#x", (unsigned long long)bytes,
             (unsigned long long)(buf ? buf->getLength() : 0), kIOReturnNoMemory);
      if (buf) buf->release();
      return false;
    }
    const IOReturn prepared = buf->prepare();
    if (prepared != kIOReturnSuccess) {
      ::note("dma: failed step=frame-prepare bytes=%llu result=%#x", (unsigned long long)bytes, prepared);
      buf->release();
      return false;
    }
    d.cookie = buf;
    d.bytes = bytes;
    d.cpu = static_cast<uint8_t *>(buf->getBytesNoCopy());
    if (!d.cpu) {
      ::note("dma: failed step=frame-cpu bytes=%llu result=%#x", (unsigned long long)bytes, kIOReturnNoMemory);
      dmaFree(d);
      return false;
    }
    d.pagePas = static_cast<uint64_t *>(IOMallocData(uint64_t(pageCount) * sizeof(uint64_t)));
    if (!d.pagePas) {
      ::note("dma: failed step=page-list pages=%u result=%#x", pageCount, kIOReturnNoMemory);
      dmaFree(d);
      return false;
    }
    d.pageCount = pageCount;
    for (uint32_t i = 0; i < pageCount;) {
      IOByteCount length = 0;
      const uint64_t segPa = buf->getPhysicalSegment(uint64_t(i) * kIovaPageBytes, &length, kIOMemoryMapperNone);
      if (!segPa || (segPa & (kIovaPageBytes - 1)) || length < kIovaPageBytes) {
        ::note("dma: failed step=frame-segment page=%u pa=%#llx seg=%llu result=%#x", i,
               (unsigned long long)segPa, (unsigned long long)length, kIOReturnBadArgument);
        dmaFree(d);
        return false;
      }
      uint32_t run = uint32_t(length / kIovaPageBytes);
      if (run > pageCount - i) run = pageCount - i;
      for (uint32_t k = 0; k < run; ++k) {
        const uint64_t p = segPa + uint64_t(k) * kIovaPageBytes;
        if (p >= kWmAddressLimit || !managedPage(p)) {
          ::note("dma: failed step=frame-page page=%u pa=%#llx result=%#x", i + k,
                 (unsigned long long)p, kIOReturnBadArgument);
          dmaFree(d);
          return false;
        }
        d.pagePas[i + k] = p;
      }
      i += run;
    }
    d.pa = d.pagePas[0];
    if (tables) {
      const uint64_t tableBytes = uint64_t(tablePages) * kIovaPageBytes;
      IOBufferMemoryDescriptor *tmem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
          kernel_task, IOOptionBits(kIODirectionInOut), tableBytes, kDmaPhysicalMask);
      if (!tmem || tmem->getLength() < tableBytes) {
        ::note("dma: failed step=table-alloc bytes=%llu got=%llu result=%#x", (unsigned long long)tableBytes,
               (unsigned long long)(tmem ? tmem->getLength() : 0), kIOReturnNoMemory);
        if (tmem) tmem->release();
        dmaFree(d);
        return false;
      }
      const IOReturn tablePrepared = tmem->prepare();
      if (tablePrepared != kIOReturnSuccess) {
        ::note("dma: failed step=table-prepare result=%#x", tablePrepared);
        tmem->release();
        dmaFree(d);
        return false;
      }
      d.tableCookie = tmem;
      d.tableBytes = tableBytes;
      d.tablePages = tablePages;
      d.tables = static_cast<uint64_t *>(tmem->getBytesNoCopy());
      if (!d.tables) {
        ::note("dma: failed step=table-cpu bytes=%llu result=%#x", (unsigned long long)tableBytes, kIOReturnNoMemory);
        dmaFree(d);
        return false;
      }
      for (unsigned i = 0; i < tablePages; ++i) {
        IOByteCount tlen = 0;
        const uint64_t tpa = tmem->getPhysicalSegment(uint64_t(i) * kIovaPageBytes, &tlen, kIOMemoryMapperNone);
        if (!tpa || (tpa & (kIovaPageBytes - 1)) || tlen < kIovaPageBytes || tpa >= kWmAddressLimit || !managedPage(tpa)) {
          ::note("dma: failed step=table-page page=%u pa=%#llx seg=%llu result=%#x", i,
                 (unsigned long long)tpa, (unsigned long long)tlen, kIOReturnBadArgument);
          dmaFree(d);
          return false;
        }
        d.tablePagePa[i] = tpa;
      }
      d.tablePa = d.tablePagePa[0];
    }
    ::note("dma: frame buffer %llu bytes (%u x 4 KiB pages, first %#llx, cpu %p)%s",
           (unsigned long long)bytes, pageCount, (unsigned long long)d.pa, (void *)d.cpu,
           tables ? "; L3 page tables follow" : "");
    if (tables)
      ::note("dma: L3 page tables %u pages (%llu bytes, L1 %#llx)", d.tablePages,
             (unsigned long long)d.tableBytes, (unsigned long long)d.tablePa);
    return true;
  }
  void dmaFree(Dma &d)
  {
    if (IOBufferMemoryDescriptor *buf = static_cast<IOBufferMemoryDescriptor *>(d.cookie)) {
      buf->complete();
      buf->release();
    }
    if (IOBufferMemoryDescriptor *tmem = static_cast<IOBufferMemoryDescriptor *>(d.tableCookie)) {
      tmem->complete();
      tmem->release();
    }
    if (d.pagePas) IOFreeData(d.pagePas, uint64_t(d.pageCount) * sizeof(uint64_t));
    renew(d);
  }
  static void cacheLines(const void *p, uint64_t n)
  {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = uintptr_t(p) & ~(line - 1); a < uintptr_t(p) + n; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    dsb();
  }
  void cacheClean(const void *p, uint64_t n) { cacheLines(p, n); }        // clean + invalidate to the PoC before the device writes
  void cacheInvalidate(const void *p, uint64_t n) { cacheLines(p, n); }   // and after: the CPU wrote nothing in between
  uint64_t nowUs()
  {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
  }
  void frameReady(const uint8_t *, const StreamResult &) {}   // live frames go through liveFrame
  uint64_t hostTicks() { return mach_absolute_time(); }
  bool liveCancelled()
  {
    IOLockLock(gServeLock);
    const bool cancelled = gLiveStop;
    IOLockUnlock(gServeLock);
    return cancelled;
  }
  void livePaced(uint64_t missing)
  {
    IOLockLock(gServeLock);
    ++gLiveStatus.paced;
    gLiveStatus.dropped += missing;
    gLiveMissed += missing;
    IOLockUnlock(gServeLock);
  }
  void liveFrame(const uint8_t *buf, const StreamResult &r, uint64_t sequence, uint64_t sof, uint64_t missing)
  {
    const uint32_t bytes = r.frameBytes;
    IOLockLock(gServeLock);
    gLiveStatus.dropped += missing;
    gLiveMissed += missing;
    if (gLiveStop) {
      IOLockUnlock(gServeLock);
      return;
    }
    unsigned slot = 0;
    while (slot < kSm8750CameraSlots && gSlotState[slot] != slotFree) ++slot;
    if (slot == kSm8750CameraSlots || bytes > kSm8750CameraSlotBytes || !bytes) {
      ++gLiveStatus.dropped;
      ++gLiveSlotFull;
      IOLockUnlock(gServeLock);
      return;
    }
    auto *base = static_cast<uint8_t *>(gLiveMemory->getBytesNoCopy());
    gSlotState[slot] = slotWriting;
    IOLockUnlock(gServeLock);
    memcpy(base + uint64_t(slot) * kSm8750CameraSlotBytes, buf, bytes);
    IOLockLock(gServeLock);
    if (gLiveStop) {
      gSlotState[slot] = slotFree;
    } else {
      gSlots[slot] = describeLiveFrame(gLiveSensor, slot, r.width, r.height, bytes,
          r.exposure, r.gain, sequence, sof, gLiveStatus.dropped);
      // Unlock publishes both the metadata and completed payload. Wait acquires
      // the same lock before granting a lease.
      gSlotState[slot] = slotReady;
      gLiveStatus.state = kSm8750CameraStreaming;
      if (++gLiveStatus.produced == 1)
        ::note("abi2 first RAW sensor=%u seq=%llu sof=%llu bytes=%u", gLiveSensor, (unsigned long long)sequence,
               (unsigned long long)sof, bytes);
      IOLockWakeup(gServeLock, &gLiveStatus, false);
    }
    IOLockUnlock(gServeLock);
  }
  const Survey *survey = nullptr;
  bool gccHeld = false;
};

IOLock *gSequenceLock;   // held while a sequence runs: a power transition waits for its power-down

// ------------------------------------------------------------------------------------------- the sequence's objects, off the stack
// One object in static storage, built in place for each use and destroyed after it (a stream's Session and Stream): a Session is 2.6 KiB with its survey copy, a Stream 1.9 KiB with its result, on a 16 KiB stack (see stackMark).
template <class T>
class Slot {
 public:
  template <class... A>
  T &make(A &&...a)
  {
    drop();
    p_ = ::new (static_cast<void *>(buf_)) T(static_cast<A &&>(a)...);
    return *p_;
  }
  void drop()
  {
    if (p_) p_->~T();
    p_ = nullptr;
  }

 private:
  alignas(T) unsigned char buf_[sizeof(T)];
  T *p_ = nullptr;
};
// The one camera thread's (start() makes one per boot): level 1's survey, the options, the ops, the sequence's objects.
struct Work {
  Survey survey;
  SurveyOptions so;
  PowerOptions po;
  StreamOptions o;
  Ops ops;
  Slot<Session<Ops>> session;
  Slot<Stream<Ops>> stream;
};
Work gWork;

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Camera : public IOService {
  OSDeclareDefaultStructors(Sm8750Camera)
  void run();
  void serveLive(uint32_t sensor, uint32_t antiBandingHz);
  void serve();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Camera, IOService)

IOService *Sm8750Camera::probe(IOService *provider, SInt32 *score)
{
  if (!OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Camera::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: Sm8750CameraUserClient live ABI 2");
  setProperty("IOUserClientClass", "Sm8750CameraUserClient");
  gSequenceLock = IOLockAlloc();
  gServeLock = IOLockAlloc();
  thread_t t = nullptr;
  if (!gSequenceLock || !gServeLock || kernel_thread_start(&Sm8750Camera::thread, this, &t) != KERN_SUCCESS) {
    if (gSequenceLock) IOLockFree(gSequenceLock);
    if (gServeLock) IOLockFree(gServeLock);
    gSequenceLock = gServeLock = nullptr;
    stage(-1, "no lock or no thread; nothing done");
    return true;
  }
  thread_deallocate(t);
  sm8750power::join(this);   // setPowerState(kOff) waits for a running sequence's power-down
  registerService();
  return true;
}

void Sm8750Camera::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-camera");
  gThread = current_thread();
  gStackStart = ml_stack_remaining();
  gStackLeast = gStackStart;
  static_cast<Sm8750Camera *>(self)->run();
  reportStack();
}

// Everything of size in gWork (the camera thread's stack is 16 KiB).
void Sm8750Camera::run()
{
  // DMA frame buffers and 4 KiB L3 SMMU tables are allocated on demand per capture
  // session and freed on close; no wired memory is reserved at boot.
  serve();
}

// One live stream (ABI 2): power the sensor, stream into the two targets, hand frames to the client ring, power down.
void Sm8750Camera::serveLive(uint32_t sensor, uint32_t antiBandingHz)
{
  IOLockLock(gSequenceLock);
  Work &k = gWork;
  IOLockLock(gServeLock);
  const bool cancelled = gLiveStop || gSuspended;
  IOLockUnlock(gServeLock);
  const StreamResult *result = nullptr;
  if (!cancelled) {
    note("abi2 worker start sensor=%u antiBandingHz=%u", sensor, antiBandingHz);
    renew(k.po);
    renew(k.o);
    k.o.live = true;
    k.o.antiBandingHz = validAntiBandingHz(antiBandingHz) ? antiBandingHz : 0u;
    k.ops.survey = &k.survey;
    const Sensor which = sensor == kSm8750CameraRear ? Sensor::rear : Sensor::front;
    Session<Ops> &session = k.session.make(k.ops, k.po);
    Stream<Ops> &stream = k.stream.make(k.ops, session, k.o);
    result = &stream.run(which, gLoader, gPmic, k.so, k.survey);
  } else {
    note("abi2 worker cancelled before hardware sensor=%u", sensor);
  }
  IOLockLock(gServeLock);
  gLiveStatus.cleanOff = !result || result->cleanOff;
  gLiveStatus.failedStep = result ? uint32_t(result->failedStep) : 0;
  gLiveStatus.guardFault = result && result->failure == StreamFailure::guard;
  gLiveStatus.smmuFault = result ? result->fault.fsr & iova::kFsrFaults : 0;
  gLiveStatus.aeSamples = result ? result->aeCount : 0;
  gLiveStatus.state = !result || result->ok ? kSm8750CameraStopped : kSm8750CameraFailed;
  if (!gLiveStatus.cleanOff || gLiveStatus.guardFault || gLiveStatus.smmuFault) gHardwareUnsafe = true;
  note("abi2 live stopped sensor=%u state=%u clean=%u guard=%u smmu=%#x frames=%llu drops=%llu paced=%llu ae=%u failedStep=%d "
       "sof=%u bufdone=%u missed=%llu slotfull=%llu drained=%u targets=%u",
       sensor, gLiveStatus.state, gLiveStatus.cleanOff, gLiveStatus.guardFault, gLiveStatus.smmuFault,
       (unsigned long long)gLiveStatus.produced, (unsigned long long)gLiveStatus.dropped,
       (unsigned long long)gLiveStatus.paced, gLiveStatus.aeSamples, int(gLiveStatus.failedStep),
       result ? result->sof : 0u, result ? result->bufDone : 0u, (unsigned long long)gLiveMissed,
       (unsigned long long)gLiveSlotFull, result ? result->liveDrained : 0u, result ? result->liveTargets : 0u);
  IOBufferMemoryDescriptor *mem = gLiveMemory;
  gLiveMemory = nullptr;
  gLiveActive = false;
  IOLockWakeup(gServeLock, &gLiveStatus, false);
  IOLockUnlock(gServeLock);
  if (result) {
    k.stream.drop();
    k.session.drop();
  }
  IOLockUnlock(gSequenceLock);
  mem->release();
}

// The camera thread waits for a client's live stream and runs it; everything is powered down between streams.
void Sm8750Camera::serve()
{
  IOLockLock(gServeLock);
  gServing = true;
  IOLockUnlock(gServeLock);
  stage(7, "ready for live streams (Sm8750CameraUserClient)");
  for (;;) {
    IOLockLock(gServeLock);
    while (!gLiveActive) IOLockSleep(gServeLock, &gLiveActive, THREAD_UNINT);
    const uint32_t sensor = gLiveSensor;
    const uint32_t antiBandingHz = gLiveAntiBandingHz;
    IOLockUnlock(gServeLock);
    serveLive(sensor, antiBandingHz);
  }
}

// ------------------------------------------------------------------------------------------------------- the user client
class Sm8750CameraUserClient : public IOUserClient {
  OSDeclareDefaultStructors(Sm8750CameraUserClient)

 public:
  bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn clientClose() override;
  void free() override;

 private:
  IOReturn liveMethod(uint32_t selector, IOExternalMethodArguments *a);
  IOReturn startLive(const Sm8750CameraLiveStartArgs &args);
  IOBufferMemoryDescriptor *ring_ = nullptr;
  task_t owningTask_ = nullptr;
  uint64_t token_ = 0;
  uint32_t antiBandingHz_ = 0;
  bool admin_ = false, closed_ = false;

 public:
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};

OSDefineMetaClassAndStructors(Sm8750CameraUserClient, IOUserClient)

// An administrator or a client with the camera entitlement opens it.
bool Sm8750CameraUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties)
{
  admin_ = clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  if (type != 0) {
    note("camera open failed step=client-type type=%u", type);
    return false;
  }
  if (!admin_) {
    OSObject *e = IOUserClient::copyClientEntitlement(owningTask, "org.erhai.camera.client");
    const bool allowed = e == kOSBooleanTrue;
    if (e) e->release();
    if (!allowed) {
      note("camera open failed step=client-entitlement");
      return false;
    }
  }
  if (!admin_) note("abi2 entitled role user client");

  const bool initialized = IOUserClient::initWithTask(owningTask, securityToken, type, properties);
  if (initialized) owningTask_ = owningTask;
  else note("camera open failed step=client-init");
  return initialized;
}

IOReturn Sm8750CameraUserClient::setProperties(OSObject *properties)
{
  if (!gServeLock) return kIOReturnNotReady;
  // is_io_registry_entry_set_properties invokes setProperties() on any IORegistryEntry port; bind mutations to owningTask_.
  const task_t caller = current_task();
  IOLockLock(gServeLock);
  const bool callerOk = owningTask_ && caller == owningTask_;
  IOLockUnlock(gServeLock);
  if (!callerOk) return kIOReturnNotPrivileged;
  OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict || dict->getCount() != 1) return kIOReturnBadArgument;
  OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("AntiBandingHz"));
  if (!num) return kIOReturnBadArgument;
  const uint64_t raw = num->unsigned64BitValue();
  if (raw > 60u || !validAntiBandingHz(uint32_t(raw))) return kIOReturnBadArgument;
  IOLockLock(gServeLock);
  IOReturn rc = kIOReturnSuccess;
  if (!owningTask_ || caller != owningTask_) rc = kIOReturnNotPrivileged;
  else if (closed_) rc = kIOReturnNotOpen;
  else if (token_) rc = kIOReturnBusy;
  else antiBandingHz_ = uint32_t(raw);
  IOLockUnlock(gServeLock);
  return rc;
}

IOReturn Sm8750CameraUserClient::clientClose()
{
  if (!gServeLock) return kIOReturnNotReady;
  IOLockLock(gServeLock);
  closed_ = true;
  IOReturn result = kIOReturnSuccess;
  if (token_ && token_ == gLiveToken && gLiveActive) {
    cancelLiveLocked();
    uint64_t deadline;
    clock_interval_to_deadline(4000, kMillisecondScale, &deadline);
    while (gLiveActive && token_ == gLiveToken)
      if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
        result = kIOReturnTimeout; break;
      }
  }
  IOLockUnlock(gServeLock);
  if (!isInactive()) terminate();
  return result;
}

void Sm8750CameraUserClient::free()
{
  if (ring_) ring_->release();
  IOUserClient::free();
}

IOReturn Sm8750CameraUserClient::startLive(const Sm8750CameraLiveStartArgs &args)
{
  if (args.version != kSm8750CameraLiveVersion || (args.sensor != kSm8750CameraRear && args.sensor != kSm8750CameraFront)) {
    note("abi2 start failed sensor=%u step=arguments version=%u result=%#x", args.sensor, args.version, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  IOLockLock(gServeLock);
  if (closed_ || token_ || gLiveActive || !gServing || gSuspended || gHardwareUnsafe) {
    note("abi2 start failed sensor=%u step=arbitration closed=%u token=%llu active=%u serving=%u suspended=%u unsafe=%u result=%#x",
         args.sensor, closed_, (unsigned long long)token_, gLiveActive, gServing, gSuspended, gHardwareUnsafe,
         kIOReturnBusy);
    IOLockUnlock(gServeLock);
    return kIOReturnBusy;
  }
  IOLockUnlock(gServeLock);

  const IOOptionBits options = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
  const uint64_t ringBytes = kSm8750CameraSlots * uint64_t(kSm8750CameraSlotBytes);
  // The ring is CPU copy transport, never a DMA target. Sharing supplies runtime
  // page alignment; an explicit alignment above page_size makes IOBMD physically
  // contiguous (16 KiB alignment did so on our 4 KiB-page kernel).
  auto *ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options,
                                                          ringBytes, 1);
  if (!ring || !ring->getBytesNoCopy()) {
    note("abi2 start failed sensor=%u step=%s bytes=%llu result=%#x", args.sensor, ring ? "ring-cpu-view" : "ring-alloc",
         (unsigned long long)ringBytes, kIOReturnNoMemory);
    if (ring) ring->release();
    return kIOReturnNoMemory;
  }
  // A new mapping can be read even before the first lease.
  memset(ring->getBytesNoCopy(), 0, ringBytes);
  IOLockLock(gServeLock);
  if (closed_ || token_ || gLiveActive || gSuspended || gHardwareUnsafe) {
    note("abi2 start failed sensor=%u step=publish-arbitration closed=%u token=%llu active=%u suspended=%u unsafe=%u result=%#x",
         args.sensor, closed_, (unsigned long long)token_, gLiveActive, gSuspended, gHardwareUnsafe, kIOReturnBusy);
    IOLockUnlock(gServeLock);
    ring->release();
    return kIOReturnBusy;
  }
  ring_ = ring;
  ring->retain();
  gLiveMemory = ring;
  token_ = ++gLiveToken;
  gLiveSensor = args.sensor;
  gLiveAntiBandingHz = antiBandingHz_;
  gLiveStatus = {};
  gLiveMissed = gLiveSlotFull = 0;
  gLiveStatus.version = kSm8750CameraLiveVersion;
  gLiveStatus.sensor = args.sensor;
  gLiveStatus.state = kSm8750CameraStarting;
  for (auto &state : gSlotState) state = slotFree;
  gLiveStop = false;
  gLiveActive = true;
  note("abi2 ring ready sensor=%u bytes=%llu alignment=runtime-page token=%llu", args.sensor, (unsigned long long)ringBytes,
       (unsigned long long)token_);
  IOLockWakeup(gServeLock, &gLiveActive, false);
  IOLockUnlock(gServeLock);
  return kIOReturnSuccess;
}

IOReturn Sm8750CameraUserClient::liveMethod(uint32_t selector, IOExternalMethodArguments *a)
{
  if (selector == kSm8750CameraLiveStart) {
    if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CameraLiveStartArgs) || a->structureOutputSize) {
      note("abi2 start failed step=method-layout input=%u output=%u result=%#x", a->structureInputSize, a->structureOutputSize,
           kIOReturnBadArgument);
      return kIOReturnBadArgument;
    }
    Sm8750CameraLiveStartArgs args;
    memcpy(&args, a->structureInput, sizeof args);
    return startLive(args);
  }
  Sm8750CameraLiveReleaseArgs release = {};
  if (selector == kSm8750CameraLiveRelease) {
    if (!a->structureInput || a->structureInputSize != sizeof release || a->structureOutputSize)
      return kIOReturnBadArgument;
    memcpy(&release, a->structureInput, sizeof release);
    if (release.version != kSm8750CameraLiveVersion || release.slot >= kSm8750CameraSlots) return kIOReturnBadArgument;
  } else {
    const size_t size = selector == kSm8750CameraLiveWait ? sizeof(Sm8750CameraLiveFrame) : sizeof(Sm8750CameraLiveStatus);
    if (a->structureInputSize || !a->structureOutput || a->structureOutputSize != size) return kIOReturnBadArgument;
  }

  IOLockLock(gServeLock);
  IOReturn rc = kIOReturnNotOpen;
  if (closed_ || !token_ || token_ != gLiveToken) {
    IOLockUnlock(gServeLock);
    return rc;
  }
  switch (selector) {
  case kSm8750CameraLiveStop: {
    cancelLiveLocked();
    uint64_t deadline;
    clock_interval_to_deadline(4000, kMillisecondScale, &deadline);
    while (gLiveActive && token_ == gLiveToken) {
      if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    rc = token_ != gLiveToken ? kIOReturnNotOpen : gLiveActive ? kIOReturnTimeout : kIOReturnSuccess;
    if (!rc) memcpy(a->structureOutput, &gLiveStatus, sizeof gLiveStatus);
    break;
  }
  case kSm8750CameraLiveInfo:
    memcpy(a->structureOutput, &gLiveStatus, sizeof gLiveStatus);
    rc = kIOReturnSuccess;
    break;
  case kSm8750CameraLiveWait: {
    uint64_t deadline;
    clock_interval_to_deadline(250, kMillisecondScale, &deadline);
    while (!closed_ && gLiveActive && !gLiveStop && token_ == gLiveToken) {
      const unsigned best = leaseOldest(gSlotState, gSlots);
      if (best < kSm8750CameraSlots) {
        memcpy(a->structureOutput, &gSlots[best], sizeof(Sm8750CameraLiveFrame));
        rc = kIOReturnSuccess;
        break;
      }
      const auto wake = IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_ABORTSAFE);
      if (wake != THREAD_AWAKENED) {
        rc = wake == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
        break;
      }
    }
    break;
  }
  case kSm8750CameraLiveRelease:
    rc = kIOReturnBadArgument;
    if (releaseLease(gSlotState, gSlots, release)) rc = kIOReturnSuccess;
    break;
  default: rc = kIOReturnUnsupported; break;
  }
  IOLockUnlock(gServeLock);
  return rc;
}


IOReturn Sm8750CameraUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *,
                                                void *)
{
  if (!a || a->scalarInputCount || a->scalarOutputCount || !gServeLock) {
    note("camera method failed selector=%u step=method-arguments result=%#x", selector, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  if (selector >= kSm8750CameraLiveStart && selector <= kSm8750CameraLiveRelease) return liveMethod(selector, a);
  return kIOReturnUnsupported;
}

IOReturn Sm8750CameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  if (!gServeLock) return kIOReturnNotReady;
  IOLockLock(gServeLock);
  IOBufferMemoryDescriptor *buffer = nullptr;
  if (!closed_) {
    if (type == kSm8750CameraMemoryRing) buffer = ring_;
  }
  if (buffer) buffer->retain();
  IOLockUnlock(gServeLock);
  if (!buffer) {
    note("camera map failed type=%u step=memory-descriptor result=%#x", type, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  *memory = buffer;
  *options = kIOMapReadOnly;
  return kIOReturnSuccess;
}

// Block new capture requests and signal live cancellation before waiting for the hardware sequence.
IOReturn Sm8750Camera::setPowerState(unsigned long state, IOService *)
{
  const bool off = state == sm8750power::kOff;
  if (gServeLock) {
    IOLockLock(gServeLock);
    gSuspended = off;
    if (off && gLiveActive) cancelLiveLocked();
    IOLockUnlock(gServeLock);
  }
  if (off && gSequenceLock) {
    IOLockLock(gSequenceLock);
    IOLockUnlock(gSequenceLock);
  }
  return sm8750power::kAckNow;
}
