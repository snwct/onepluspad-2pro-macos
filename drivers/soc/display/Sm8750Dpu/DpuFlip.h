// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu B1b: zero-copy scanout (docs/drivers/dpu.md sections 4.2 and 8). The pipes the boot loader left scanning the boot
// framebuffer (the B1a survey's path) are pointed at another buffer by their source address and stride alone, with one CTL flush; the
// hardware latches the new values at the next frame start (video mode: no START) and CTL_FLUSH reads back 0 for the pipes' bits once
// it did. Below 4 GiB nothing of XNU's: a surface is reached through the DPU's SMMU bank (DpuSmmu.h).
//
// Portable (host tests in tests/dpu_flip_host.cpp): the hardware is an Hw object (the kernel's is in DpuFlip.cpp):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v); void barrier()   MDSS/DPU registers (physical addresses)
//   uint32_t smmuRd(uint32_t off); void smmuWr(uint32_t off, uint32_t v)        the apps SMMU (offsets from kSmmu)
//   uint64_t nowUs(); void delayUs(uint32_t); void sleepMs(uint32_t)
//   void vsyncArm(); bool waitVsync(uint32_t us)   the vsync wake-up (true: the interrupt woke it; polled: false after ~1 ms)
//   void attachIrq()                                the MDSS SPI's handler (serviceIrq), once, after setup() found the line low
//   bool irqLive(); void irqMiss(); void irqDelivered(); uint32_t takeIrqBits()   the SPI's state, the status bits its handler cleared
//   uint64_t irqCount()                             the SPI's entries so far (for the summary)
//   void clean(const void *p, size_t n)            the CPU caches over [p, p + n) to the point of coherency (the tables)
//   bool allocTables(uint64_t **cpu, uint64_t *pa); bool allocGuard(uint64_t *pa)
//   uint64_t surfaceLength(const Sm8750DpuFlipRequest &)                         the memory's length
//   bool surfaceMap(const Sm8750DpuFlipRequest &, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
//                                                prepared (wired), listed as 4 KiB pages
//   uint32_t surfaceCacheMode(void *cookie)                                      IOSurface allocation mode (0 if unknown)
//   CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)           physical attributes of a page list or PTEs
//   bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)  PoC clean through the DRAM aperture
//   void surfaceRelease(void *cookie)
//   bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)   level 3's 3200x2136 pattern, drawn and cleaned
//   void note(const char *fmt, ...)                 one "Sm8750Dpu: ..." line
// Every entry point is called with the caller's lock held (one flip at a time).
//
// A missed latch (kLatchTimeoutMs) or an underrun is that frame's alone, as Linux dpu_encoder_phys_vid.c reports and goes on: the
// frame is refused (the caller copies it) or stays, both counted, and the next frame flips. A flush that timed out stays programmed
// and may still latch: settle() reads that back before a window is reused. An SMMU fault stops flips for the boot (the translation
// is not trusted): revert() points the pipes at the boot framebuffer and, once that latched, puts the translation back as found and
// lets the surfaces go (a pipe that may still fetch a window keeps it mapped: translation off would make its IOVA a PA).
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif
#include "DpuClean.h"
#include "DpuCursor.h"
#include "DpuSmmu.h"
#include "DpuCadence.h"
#include "DpuScale.h"
#include "DpuUbwc.h"
#include "Sm8750DpuFlipClient.h"

namespace sm8750dpu {
namespace flip {

// ------------------------------------------------------------------------------------------------------------------ facts
// TOP0 interrupts (msm dpu_hw_interrupts: INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18; the status latches whether or not the
// bit is enabled, msm clears every set bit and masks by the enable afterwards): INTF1 vsync 27, underruns INTF1 26 / INTF2 28.
constexpr uint32_t kTopIntrClear = 0x018;
constexpr uint32_t kVsyncIntf1 = 1u << 27, kUnderrunBits = 1u << 26 | 1u << 28;
// MDSS HW_INTR_STATUS bit 0: the DPU (its hwirq 0); the MDSS line is GIC SPI 83, level high (DT display-subsystem@ae00000).
constexpr uint32_t kMdssIntrMdp = 1u << 0;
constexpr uint32_t kSpiMdss = 83;
constexpr uint32_t kFormatAlphaEnable = 1u << 8;   // SRC_FORMAT SRCC3_EN: per-pixel alpha
constexpr uint32_t kFourccBgra = 0x42475241u;      // 'BGRA'
constexpr uint32_t kShiftRows = 64;                // level 2: the boot framebuffer shown 64 rows lower
constexpr uint32_t kRowAlign = 64;                 // rows and offsets: multiples of 64 bytes (the policy: see checkSurface)
// Linux drm/msm dpu_encoder_phys.h KICKOFF_TIMEOUT_MS (dpu_encoder_phys_vid_wait_for_tx_complete).
constexpr uint32_t kLatchTimeoutMs = 84;

// The SPI handler: what the MDSS line carries now. Clears the DPU's enabled status bits (the line drops) and returns them; 0 is a
// stray (the caller's storm guard counts it).
template <class Rd, class Wr>
uint32_t serviceIrq(Rd rd, Wr wr)
{
  if (!(rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) return 0;
  const uint32_t mine = rd(kMdp + kTopIntrStatus) & rd(kMdp + kTopIntrEn);
  if (mine) wr(kMdp + kTopIntrClear, mine);
  return mine;
}

// --------------------------------------------------------------------------------------------------------------- the path
// One pipe of the boot framebuffer's path, as found (what the revert writes back) and where each of its rects starts in it.
struct PipeState {
  unsigned pipe = 0;          // kPipes index
  bool multirect = false;     // rect 1 fetches too (SRC1, YSTRIDE0's upper half, SRC_FORMAT_REC1)
  uint32_t addr[2] = {0, 0}, offset[2] = {0, 0}, ystride0 = 0, format[2] = {0, 0}, unpack = 0;
  uint32_t addr2 = 0, ystride1 = 0, opMode = 0, ubwcStatic = 0, fetchConfig = 0, cdpCntl = 0, creqLut[2] = {0, 0};
  uint32_t srcXy = 0, srcSize = 0;
};
struct FlipPath {
  bool ok = false;
  const char *why = nullptr;
  int ctl = -1;
  uint32_t flushMask = 0;
  unsigned count = 0;         // pipes
  PipeState pipe[4];
  unsigned rects = 0;
  bool alpha = false;         // a rect's format uses per-pixel alpha: cleared while a surface is shown
  bool counter = false;       // INTF1's frame counter runs
  uint64_t ctlPa() const { return kMdp + kCtlBase + kCtlStride * unsigned(ctl); }
  uint64_t flushPa() const { return ctlPa() + kCtlFlush; }
};
inline FlipPath flipPath(const Survey &s, uint32_t flushOverride)
{
  FlipPath f;
  if (!s.clocks.readable) {
    f.why = "the display clocks' gate is closed: nothing was surveyed";
    return f;
  }
  const Path p = viewPath(s);
  f.ctl = p.ctl;
  f.alpha = p.alpha;
  f.counter = viewIntf(s.intfs[1]).frameCounter;
  if (p.ctl < 0) f.why = "no CTL drives INTF1/INTF2";
  else if (!p.view.video) f.why = "the CTL is in command mode (a flip there needs START)";
  else if (!p.splashRects) f.why = "no pipe fetches the boot framebuffer";
  else if (!p.flippable) f.why = "the boot framebuffer's pipes need more than an address change ('BGRA' linear, boot stride)";
  else if (!p.stagedOk) f.why = "a pipe of the boot framebuffer is not staged in the CTL's mixers";
  if (f.why) return f;
  for (unsigned i = 0; i < kPipeCount; ++i) {
    if (!((p.splashPipes >> i) & 1u)) continue;
    const PipeRegs &r = s.pipes[i];
    const PipeView v = viewPipe(r);
    if (v.rect1 && !(v.fromSplash[0] && v.fromSplash[1])) {
      f.why = "a multirect pipe with one rect outside the boot framebuffer";
      return f;
    }
    if (f.count == 4) {
      f.why = "more than four pipes fetch the boot framebuffer";
      return f;
    }
    PipeState &ps = f.pipe[f.count++];
    ps.pipe = i;
    ps.multirect = v.rect1;
    ps.ystride0 = r.ystride[0];
    ps.format[0] = r.format;
    ps.format[1] = r.format1;
    ps.unpack = r.unpack;
    ps.addr2 = r.addr[2];
    ps.ystride1 = r.ystride[1];
    ps.opMode = r.opMode;
    ps.ubwcStatic = r.ubwcStatic;
    ps.fetchConfig = r.fetchConfig;
    ps.cdpCntl = r.cdpCntl;
    ps.creqLut[0] = r.creqLut[0];
    ps.creqLut[1] = r.creqLut[1];
    ps.srcXy = r.srcXy;
    ps.srcSize = r.srcSize;
    for (unsigned k = 0; k < (v.rect1 ? 2u : 1u); ++k) {
      ps.addr[k] = v.addr[k];
      ps.offset[k] = v.addr[k] - uint32_t(kSplash);
      ++f.rects;
    }
  }
  f.flushMask = flushOverride ? flushOverride : flipFlushMask(p.splashPipes);
  f.ok = true;
  return f;
}

// Where the pipes fetch: the address of the boot framebuffer's pixel (0, 0) in the buffer shown, and its row bytes. A rect that starts
// at offset o in the boot framebuffer (row o / 12800, byte o % 12800) starts at the same row and byte of that buffer.
struct Target {
  uint32_t base = uint32_t(kSplash), stride = kSplashStride;
  bool surface = false;       // not the boot framebuffer (the alpha bit cleared when the path has one)
  uint32_t sourceX = 0, sourceY = 0, sourceWidth = kPanelWidth, sourceHeight = kPanelHeight;
  bool ubwc = false;
  uint32_t ubwcFlagPitch = 0, ubwcPixelOffset = 0, ubwcTotalBytes = 0;
};
constexpr uint32_t rectAddress(uint32_t offset, const Target &t)
{
  return t.base + (offset / kSplashStride) * t.stride + offset % kSplashStride;
}
inline bool isScaled(const Target &t)
{
  return t.surface && (t.sourceWidth != kPanelWidth || t.sourceHeight != kPanelHeight || t.sourceX || t.sourceY);
}
inline bool sameScale(const Target &a, const Target &b)
{
  const bool sa = isScaled(a), sb = isScaled(b);
  if (!sa && !sb) return true;
  return sa == sb && a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
         a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight;
}
inline bool sameTarget(const Target &a, const Target &b)
{
  return a.base == b.base && a.stride == b.stride && a.surface == b.surface &&
         a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
         a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight &&
         a.ubwc == b.ubwc && a.ubwcFlagPitch == b.ubwcFlagPitch &&
         a.ubwcPixelOffset == b.ubwcPixelOffset && a.ubwcTotalBytes == b.ubwcTotalBytes;
}

// The surface rules (the 'BGRA' requests NativeGopDisplay sends). Rows and offsets in multiples of 64 bytes is this driver's policy,
// not a measured DPU limit: the boot framebuffer's 12800 and msm's buffers on this DPU (32-pixel aligned pitch, 128 bytes) satisfy
// it, an odd surface is copied instead. Only plain 'BGRA' is taken: an '&BGA' frame (27.3's WindowServer framebuffers) arrives here
// already normalized by its producer (NativeGopDisplay, native-gop-display-flip-lossless=1: plane 0's offset and rows as 'BGRA'),
// since this driver has no plane accessors to repair a top-level layout itself.
struct Need {
  uint32_t result = kSm8750DpuFlipShown;
  uint64_t bytes = 0;         // from the offset: the last row's end
};
inline Need checkSurface(const Sm8750DpuFlipRequest &r)
{
  Need n;
  if (r.size < sizeof(Sm8750DpuFlipRequest) || r.version != kSm8750DpuFlipVersion) {
    n.result = kSm8750DpuFlipVersionMismatch;
    return n;
  }
  const uint32_t w = r.sourceWidth ? r.sourceWidth : kPanelWidth, h = r.sourceHeight ? r.sourceHeight : kPanelHeight;
  if (r.ubwc) {
    if (r.format != kFourccBgra) n.result = kSm8750DpuFlipFormat;
    else if (r.planes > 1) n.result = kSm8750DpuFlipPlanes;
    else if (r.width != kPanelWidth || r.height != kPanelHeight || w != kPanelWidth || h != kPanelHeight || r.sourceX || r.sourceY)
      n.result = kSm8750DpuFlipSize;
    else if (r.offset & (ubwc::kPlaneSizeAlign - 1u)) n.result = kSm8750DpuFlipAlign;
    else {
      const ubwc::Layout ul = ubwc::layoutBgra8(uint32_t(r.width), uint32_t(r.height));
      if (!ul.ok || r.rowBytes != ul.pixelPitch || r.ubwcFlagPitch != ul.flagPitch)
        n.result = kSm8750DpuFlipStride;
      else if (r.ubwcPixelOffset != ul.pixelOffset || r.ubwcTotalBytes != ul.totalBytes)
        n.result = kSm8750DpuFlipSize;
      else {
        n.bytes = ul.totalBytes;
        if (r.offset > smmu::kSlotBytes || r.offset + n.bytes + 4096 > smmu::kSlotBytes - smmu::kGuardPages * 4096ull)
          n.result = kSm8750DpuFlipSize;
      }
    }
    return n;
  }
  if (r.format != kFourccBgra) n.result = kSm8750DpuFlipFormat;
  else if (r.planes > 1) n.result = kSm8750DpuFlipPlanes;
  else if (!w || !h || w > 8192 || h > 8192 || uint64_t(r.sourceX) + w > r.width || uint64_t(r.sourceY) + h > r.height) n.result = kSm8750DpuFlipSize;
  else if (r.rowBytes > 0xffff || r.width > r.rowBytes / 4 || r.rowBytes % kRowAlign) n.result = kSm8750DpuFlipStride;
  else if (r.offset % kRowAlign) n.result = kSm8750DpuFlipAlign;
  if (n.result != kSm8750DpuFlipShown) return n;
  n.bytes = (uint64_t(r.sourceY) + h - 1) * r.rowBytes + (uint64_t(r.sourceX) + w) * 4;
  if (r.offset > smmu::kSlotBytes || r.offset + n.bytes + 4096 > smmu::kSlotBytes - smmu::kGuardPages * 4096ull)
    n.result = kSm8750DpuFlipSize;
  return n;
}

// The boot loader's translation of the splash, walked every 2 MiB and at its last page (a bank with translation on is taken over
// only when it maps the boot framebuffer to itself: the switch through "off" then changes nothing on the panel).
template <class Load64>
bool splashIdentity(const SmmuBank &b, Load64 load64, unsigned *walks, uint64_t *badIova)
{
  *walks = 0;
  for (uint64_t at = kSplash;; at += 0x200000) {
    const uint64_t iova = at < kSplash + kSplashBytes ? at : kSplash + kSplashBytes - 0x1000;
    const Walk w = walk(b, iova, load64);
    ++*walks;
    if (!w.ok || w.pa != iova) {
      *badIova = iova;
      return false;
    }
    if (at >= kSplash + kSplashBytes) return true;
  }
}

// --------------------------------------------------------------------------------------------------------------- the engine
struct Config {
  uint32_t level = 1;         // sm8750-dpu-flip: 1 reflush, 2 + shifted flip, 3 + SMMU in place and a test pattern, 4 serve flips
  bool irq = true;            // the vsync interrupt (else CTL_FLUSH polled every ~1 ms: the MDSS line held by another block)
  bool forceFullClean = false;  // machdep.sm8750_dpu_clean_skip=0: every flip cleans whole
  uint32_t flush = 0;         // sm8750-dpu-flush: a CTL_FLUSH mask instead of the pipes' bits (0)
  bool underrun = true;       // the bring-up levels 1..3 fail a step on an underrun; serving (level 4) counts them per frame
  uint32_t latchMs = kLatchTimeoutMs;
  uint32_t watchS = 10;       // sm8750-dpu-watch: the fault/underrun check while a surface is shown (0 off)
  uint32_t reflushes = 3;     // level 1
  uint32_t holdMs = 2000;     // levels 2 and 3: how long the shifted picture / the pattern stays
  uint32_t minuteMs = 60000;  // level 3: the second fault check
  uint32_t summaryS = 60;     // the rate-limited summary line
  uint32_t detailFlips = 8;   // flips logged one by one
  uint32_t cadenceS = 0;      // sm8750-dpu-cadence=S (default 0 off): a "cadence N:" line every S s of flips (DpuCadence.h)
  uint32_t ubwcMode = 2;      // sm8750-dpu-ubwc / machdep.sm8750_dpu_ubwc_scanout: 0 off (linear), 2 on (UBWC 5.0)
};

enum class State : uint8_t { off, ready, failed };

struct Latch {
  bool ok = false;
  bool waited = false;
  uint32_t us = 0, irqs = 0, slices = 0, flush = 0;
  uint64_t latchTimeAbs = 0, latchSeq = 0;
};

// DRM-style vblank off delay for INTF1 vsync IRQ (kVsyncIntf1): keep the IRQ armed across active swaps
// and turn it off after `idleLeft` consecutive vsync interrupts with no flip in flight or new activity.
struct VblankGate {
  bool flipBusy = false;
  uint32_t idleLeft = 0;
  bool enabled = false;

  bool wanted() const { return flipBusy || idleLeft > 0; }
  bool beginFlip(uint32_t keepFrames)
  {
    flipBusy = true;
    if (keepFrames > idleLeft) idleLeft = keepFrames;
    const bool turnOn = !enabled;
    enabled = true;
    return turnOn;
  }
  bool endFlip()
  {
    flipBusy = false;
    if (idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool activity(uint32_t frames)
  {
    if (frames > idleLeft) idleLeft = frames;
    const bool turnOn = !enabled && wanted();
    if (turnOn) enabled = true;
    return turnOn;
  }
  bool onVsyncIrq()
  {
    if (flipBusy) return false;
    if (idleLeft > 0 && --idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool disable()
  {
    flipBusy = false;
    idleLeft = 0;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
};

// sm8750-dpu-cadence: what a period of flips showed (the 120 Hz analysis, private notes GPU-120.md: the interval between two latched
// flips of new surfaces is the presented cadence; the CPU part before the flush decides whether one period of 8.333 ms is enough).
struct Cadence {
  Hist interval, clean, latch, work, arrive;
  uint64_t lastLatchUs = 0, windowStartUs = 0, flips = 0, reshows = 0, gaps = 0, lines = 0;
  static constexpr uint64_t kGapUs = 100000;   // a longer interval is idle, not a cadence: counted, not in the histogram
  void reset(uint64_t now)
  {
    interval.clear();
    clean.clear();
    latch.clear();
    work.clear();
    arrive.clear();
    windowStartUs = now;
    flips = reshows = gaps = 0;
  }
};

struct Stats {
  uint64_t flips = 0, reshows = 0, toBoot = 0, maps = 0, evictions = 0, cleans = 0;
  uint64_t ubwcFlips = 0, linearFlips = 0, ubwcErrors = 0;
  uint64_t cursorFlips = 0, cursorOnlyFlips = 0, cursorMaps = 0, cursorCleans = 0, cursorCleanUs = 0;
  uint64_t latchUs = 0, latchMaxUs = 0, mapUs = 0, cleanUs = 0, workUs = 0, copyUs = 0;
  uint64_t latchTimeouts = 0;   // flushes that did not latch within the timeout (that frame refused, the next one flips)
  uint64_t lateLatches = 0;     // ... of which the hardware latched later, found by settle()
  uint64_t underruns = 0;       // underrun events seen at a latch or by the watch (the frame stayed)
  uint64_t refused[kSm8750DpuFlipResults] = {};
  uint64_t windowStartUs = 0, windowFlips = 0, windowRefused = 0;
  uint64_t cleanSkips = 0, cleanInits = 0, cleanFailures = 0, cleanCheckUs = 0;
  uint64_t cleanFull = 0, cleanPolicyWrites = 0, cleanUnderruns = 0;
  uint64_t cleanReasons[unsigned(CleanReason::count)] = {};

  void recordCleanShown(CleanEpoch::Action action)
  {
    if (action == CleanEpoch::Action::skipped) ++cleanSkips;
    else if (action == CleanEpoch::Action::initialized) ++cleanInits;
    else if (action == CleanEpoch::Action::fallback) ++cleanFull;
  }

  template<class Line>
  void formatClean(Line line) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("clean: shown %llu maps %llu evictions %llu passes %llu init %llu skip %llu failed %llu",
         n(flips + reshows), n(maps), n(evictions), n(cleans), n(cleanInits), n(cleanSkips), n(cleanFailures));
    const auto reason = [&](CleanReason r) { return n(cleanReasons[unsigned(r)]); };
    line("clean: fallback forced %llu handoff %llu unknown-mode %llu mode %llu attrs %llu backing %llu init-clean %llu",
         reason(CleanReason::forced), reason(CleanReason::handoff), reason(CleanReason::unknownMode), reason(CleanReason::mode),
         reason(CleanReason::attributes), reason(CleanReason::backing), reason(CleanReason::initialClean));
    line("clean: pixel-us %llu check-us %llu", n(cleanUs), n(cleanCheckUs));
  }
};

template <class Hw>
class Flipper {
 public:
  constexpr explicit Flipper(Hw &h) : hw(h) {}   // constant-initialized as a kernel global: no static constructor

  Hw &hw;
  Config cfg;
  FlipPath path;
  State state = State::off;
  bool smmuOn = false;
  smmu::BankPlan plan;
  smmu::BankRegs found;
  smmu::Tables tables;
  smmu::Slots slots;
  smmu::CursorSlots cursorSlots;
  uint64_t guardPa = 0;
  scale::Saved scaling[4];
  bool scaleReady = false;
  bool ubwcReady = false;
  bool mdssUbwcProgrammed = false;
  bool cursorReady = false;
  cursor::PipeDefaults cursorDefaults{};
  Target current;             // what the pipes fetch (latched)
  Target programmed;          // shadow register state, including a flush that has not latched
  bool programmedValid = false;
  cursor::Target cursorCurrent{};
  cursor::Target cursorProgrammed{};
  bool cursorProgrammedValid = false;
  bool unlatched = false;     // programmed was flushed but has not been seen to latch (a latch timeout)
  uint32_t pendingFlushMask = 0;
  uint32_t intrEn = 0;        // TOP INTR_EN as this driver keeps it
  uint32_t baseEn = 0;        // bits enabled whenever we run (the underruns, when their status does not latch by itself)
  VblankGate vblank;
  uint32_t vblankKeepFrames = 0;
  bool rawLatch = true;       // TOP INTR_STATUS latches the vsync with its enable off
  uint32_t foundIntrEn = 0;
  uint32_t mdssBefore = 0;    // MDSS HW_INTR_STATUS after the DPU's enables went off: another block holds the line when not 0
  const char *failure = nullptr;
  Stats st;
  Cadence cad;
  CleanEpoch cleanEpochs[smmu::kSlots];
  uint64_t backingBytes[smmu::kSlots] = {};
  uint64_t cursorBackingBytes[smmu::kCursorSlots] = {};
  uint64_t *pages = nullptr;   // kSlotPages entries, the caller's (kSlotPages * 8 bytes: not in the kext's __DATA)

  void invalidateCleanEpochs()
  {
    for (auto &epoch : cleanEpochs) epoch = {};
    programmedValid = false;  // timing/power discontinuities also invalidate register assumptions
    mdssUbwcProgrammed = false;
    cursorProgrammedValid = false;
    cursorCurrent = {};
    cursorProgrammed = {};
    cursorSlots.shown = cursorSlots.pending = -1;
  }

  // --------------------------------------------------------------------------------------------- the interrupt enables
  void writeEn(uint32_t v)
  {
    hw.withIntrLock([&] {
      intrEn = v;
      hw.wr(kMdp + kTopIntrEn, v);
      hw.barrier();
    });
  }
  void vsyncOn()
  {
    hw.vsyncArm();   // first: an interrupt right after the enable already counts
    hw.withIntrLock([&] {
      if (vblank.beginFlip(vblankKeepFrames)) {
        hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
        intrEn |= kVsyncIntf1;
        hw.wr(kMdp + kTopIntrEn, intrEn);
        hw.barrier();
      }
    });
  }
  void vsyncOff()
  {
    hw.withIntrLock([&] {
      if (vblank.endFlip()) {
        intrEn &= ~kVsyncIntf1;
        hw.wr(kMdp + kTopIntrEn, intrEn);
        hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
        hw.barrier();
      }
    });
  }
  // Underrun bits since the last call (the raw status, and what the handler cleared), cleared.
  uint32_t underruns()
  {
    const uint32_t bits = (hw.rd(kMdp + kTopIntrStatus) | hw.takeIrqBits()) & kUnderrunBits;
    if (bits) {
      ++st.cleanUnderruns;
      hw.wr(kMdp + kTopIntrClear, bits);
    }
    return bits;
  }
  uint32_t fsr() { return smmuOn ? hw.smmuRd(plan.cb + smmu::kFsr) : 0; }
  uint32_t frames() { return hw.rd(kMdp + kIntfBase + kIntfStride + kIntfFrameCount); }

  // ------------------------------------------------------------------------------------------------- program and latch
  // Vertical downscaling raises the per-pipe clock floor by src_h / dst_h (Linux dpu_plane.c _dpu_plane_calc_clk and
  // dpu_core_perf.c dpu_core_perf_adjusted_mode_clk, clk_inefficiency_factor = 105 in catalog/dpu_12_0_sm8750.h).
  // On Erhai (dst_w = 848 per pipe, vtotal = 2658, 120 Hz), 150% (src_h = 3200 -> dst_h = 2400) needs 360.64 MHz raw /
  // 378.67 MHz adjusted. Boot leaves DISP_CC_MDSS_MDP_CLK fixed at SM8750's top OPP of 575 MHz (disp_cc_pll0 = 1725 MHz
  // div 3, MMCX NOM_L1), leaving 34.1% headroom with no runtime clock vote change required.
  void programMdssUbwc()
  {
    if (mdssUbwcProgrammed) return;
    hw.wr(kMdss + ubwc::kMdssStatic, ubwc::kMdssStaticValue);
    hw.wr(kMdss + ubwc::kMdssCtrl2, ubwc::kMdssCtrl2Value);
    hw.wr(kMdss + ubwc::kMdssPredMode, ubwc::kMdssPredModeValue);
    hw.barrier();
    mdssUbwcProgrammed = true;
  }
  uint32_t checkUbwcErrors(const char *where)
  {
    uint32_t err = 0;
    for (unsigned i = 0; i < path.count; ++i) {
      const uint64_t b = kMdp + kPipes[path.pipe[i].pipe].base;
      const uint32_t v = hw.rd(b + kUbwcError) & ubwc::kErrorStatusMask;
      if (v) {
        err |= v;
        hw.wr(b + kUbwcError, ubwc::kErrorClearBit);
      }
    }
    if (err) {
      if (++st.ubwcErrors <= 8 || st.ubwcErrors % 1000 == 0)
        hw.note("ubwc-err %08x %s (%llu so far)", err, where, (unsigned long long)st.ubwcErrors);
    }
    return err;
  }
  void programBase(const Target &t)
  {
    if (t.ubwc) programMdssUbwc();
    const bool scaleChanged = !programmedValid || !sameScale(programmed, t);
    const bool ubwcTransition = !programmedValid || programmed.ubwc != t.ubwc;
    for (unsigned i = 0; i < path.count; ++i) {
      const PipeState &ps = path.pipe[i];
      const uint64_t b = kMdp + kPipes[ps.pipe].base;
      if (scaleReady && scaleChanged) {
        if (isScaled(t)) {
          const unsigned row = scale::program(hw, b, scaling[i], t.sourceWidth, t.sourceHeight, kPanelWidth, kPanelHeight,
                                              t.sourceX, t.sourceY);
          // Read back what the scaler holds, so a log shows whether the table and filter landed.
          if (i == 0 && row < scale::kSepLuts)
            hw.note("QSEED %ux%u: table %u, op mode %08x, LUT ctrl %08x, LUT words 0/16/32 %08x %08x %08x", t.sourceWidth,
                    t.sourceHeight, row, hw.rd(b + 0xa04), hw.rd(b + scale::kLutCtrl), hw.rd(b + 0xb00),
                    hw.rd(b + 0xb40), hw.rd(b + 0xb80));
        } else
          scale::restore(hw, b, scaling[i]);
      }
      if (t.ubwc) {
        hw.wr(b + kSrc0Addr, t.base + t.ubwcPixelOffset);
        hw.wr(b + kSrc1Addr, 0);
        hw.wr(b + kSrc2Addr, t.base);
        hw.wr(b + kSrc3Addr, 0);
        hw.wr(b + kYStride0, t.stride);
        hw.wr(b + kYStride1, t.ubwcFlagPitch);
        const uint32_t clear = path.alpha ? kFormatAlphaEnable : 0;
        hw.wr(b + kSrcFormat, ((ps.format[0] & ~(clear | ubwc::kSrcFormatFrameMask)) | ubwc::kSrcFormatUbwc));
        hw.wr(b + kUnpack, ubwc::kUnpackRgba8);
        hw.wr(b + kOpMode, (ps.opMode & ~ubwc::kOpModeBwcMask) | ubwc::kOpModeBwcEn);
        hw.wr(b + kUbwcStatic, ubwc::kStaticCtrlRgb8);
        hw.wr(b + kFetchConfig, ubwc::kFetchConfigUbwc);
        hw.wr(b + kCdpCntl, ubwc::kCdpUbwc);
        hw.wr(b + kCreqLut0, ubwc::kCreqMacrotile0);
        hw.wr(b + kCreqLut1, ubwc::kCreqMacrotile1);
        hw.wr(b + kUbwcError, ubwc::kErrorClearBit);
      } else {
        if (ubwcTransition && (programmed.ubwc || current.ubwc)) {
          hw.wr(b + kSrc2Addr, ps.addr2);
          hw.wr(b + kYStride1, ps.ystride1);
          hw.wr(b + kUnpack, ps.unpack);
          hw.wr(b + kUbwcStatic, ps.ubwcStatic);
          hw.wr(b + kFetchConfig, ps.fetchConfig);
          hw.wr(b + kCdpCntl, ps.cdpCntl);
          hw.wr(b + kCreqLut0, ps.creqLut[0]);
          hw.wr(b + kCreqLut1, ps.creqLut[1]);
          if (!isScaled(t)) hw.wr(b + kOpMode, ps.opMode);
        }
        hw.wr(b + kSrc0Addr, rectAddress(ps.offset[0], t));
        if (ps.multirect) hw.wr(b + kSrc1Addr, rectAddress(ps.offset[1], t));
        hw.wr(b + kYStride0, ps.multirect ? t.stride << 16 | t.stride : (ps.ystride0 & 0xffff0000u) | t.stride);
        const uint32_t clear = t.surface && path.alpha ? kFormatAlphaEnable : 0;
        hw.wr(b + kSrcFormat, ps.format[0] & ~clear);
        if (ps.multirect) hw.wr(b + kSrcFormatRec1, ps.format[1] & ~clear);
      }
    }
    // Follow staged values, not current: rollback must restore a failed flush too.
    programmed = t;
    programmedValid = true;
  }
  void program(const Target &t)
  {
    programBase(t);
    hw.barrier();
    hw.wr(path.flushPa(), path.flushMask);
    hw.barrier();
  }
  Latch waitLatch(uint64_t beforeSeq = 0, uint32_t waitMask = 0)
  {
    Latch l;
    const uint32_t mask = waitMask ? waitMask : path.flushMask;
    const uint64_t t0 = hw.nowUs(), limit = uint64_t(cfg.latchMs) * 1000;
    for (;;) {
      l.flush = hw.rd(path.flushPa());
      const uint64_t dt = hw.nowUs() - t0;
      l.us = uint32_t(dt);
      if (!(l.flush & mask)) {
        l.ok = true;
        const uint64_t seqNow = hw.lastVsyncSeq();
        const uint64_t tsNow = hw.lastVsyncAbs();
        if (tsNow && (l.irqs > 0 || seqNow != beforeSeq)) {
          l.latchTimeAbs = tsNow;
          l.latchSeq = seqNow;
        }
        return l;
      }
      if (dt >= limit) return l;
      const bool live = hw.irqLive();
      const uint64_t before = hw.nowUs();
      ++l.slices;
      const bool woke = hw.waitVsync(uint32_t(limit - dt < 10000 ? limit - dt : 10000));
      if (woke) {
        ++l.irqs;
        hw.irqDelivered();
      } else if (live && hw.nowUs() - before >= 10000 && (hw.rd(kMdp + kTopIntrStatus) & intrEn & kVsyncIntf1)) {
        hw.irqMiss();   // the vsync is pending with its enable on and the handler never cleared it: the interrupt was lost
      }
    }
  }
  Latch flushCombined(const Target *baseNext, const cursor::Target *curNext, int nextBaseSlot = -1, int nextCurSlot = -1)
  {
    const uint32_t baseFlush = baseNext ? path.flushMask : 0u;
    const uint32_t curFlush = (curNext && cursorReady) ? cursor::flushMask(cursorProgrammed, cursorProgrammedValid, *curNext) : 0u;
    const uint32_t mask = baseFlush | curFlush;
    if (!mask) {
      Latch l{};
      l.ok = true;
      return l;
    }
    if (baseNext && nextBaseSlot >= 0) slots.pending = nextBaseSlot;
    if (curNext && nextCurSlot >= 0) cursorSlots.pending = nextCurSlot;
    const uint64_t beforeSeq = hw.lastVsyncSeq();
    vsyncOn();
    if (baseNext) programBase(*baseNext);
    if (curNext && curFlush) {
      cursor::program(hw, path.ctlPa(), cursorProgrammed, cursorProgrammedValid, *curNext, cursorDefaults);
      cursorProgrammed = *curNext;
      cursorProgrammed.dirtyPixels = false;
      cursorProgrammedValid = true;
    }
    hw.barrier();
    hw.wr(path.flushPa(), mask);
    hw.barrier();
    Latch l = waitLatch(beforeSeq, mask);
    l.waited = true;
    vsyncOff();
    if (l.ok) {
      if (baseNext) current = *baseNext;
      if (curNext && curFlush) {
        cursorCurrent = cursorProgrammed;
        cursorCurrent.dirtyPixels = false;
      }
      unlatched = false;
      pendingFlushMask = 0;
    } else {
      unlatched = true;
      pendingFlushMask |= mask;
    }
    return l;
  }
  // One flush to t with the vsync interrupt on for it. current follows only a latch.
  Latch flushTo(const Target &t)
  {
    const uint64_t beforeSeq = hw.lastVsyncSeq();
    vsyncOn();
    program(t);
    Latch l = waitLatch(beforeSeq, path.flushMask);
    l.waited = true;
    vsyncOff();
    if (l.ok) {
      current = t;
      unlatched = false;
      pendingFlushMask = 0;
    } else {
      unlatched = true;
      pendingFlushMask |= path.flushMask;
    }
    return l;
  }
  // A flush that timed out may have latched since: what the pipes fetch is read back before a window is picked.
  void settle()
  {
    const uint32_t mask = pendingFlushMask ? pendingFlushMask : path.flushMask;
    if (!unlatched || (hw.rd(path.flushPa()) & mask)) return;
    unlatched = false;
    pendingFlushMask = 0;
    if (programmedValid) current = programmed;
    if (slots.pending >= 0) {
      slots.shown = programmed.surface ? slots.pending : -1;
      slots.pending = -1;
    } else if (programmedValid && !programmed.surface) {
      slots.shown = -1;
    }
    if (cursorProgrammedValid) cursorCurrent = cursorProgrammed;
    if (cursorSlots.pending >= 0) {
      cursorSlots.shown = cursorProgrammed.visible() ? cursorSlots.pending : -1;
      cursorSlots.pending = -1;
    } else if (cursorProgrammedValid && !cursorProgrammed.visible()) {
      cursorSlots.shown = -1;
    }
    ++st.lateLatches;
  }
  // Linux dpu_encoder_underrun_callback: counted and told, the frame stays.
  void noteUnderrun(uint32_t bits, const char *where)
  {
    if (++st.underruns <= 8 || st.underruns % 1000 == 0)
      hw.note("underrun %08x %s (%llu so far): reported, the frame stays", bits, where, (unsigned long long)st.underruns);
  }
  void noteLatchTimeout(const Latch &l, const char *what)
  {
    if (++st.latchTimeouts <= 8 || st.latchTimeouts % 1000 == 0)
      hw.note("%s did not latch in %u ms (ctl%d flush %08x, %u vsync interrupts): that frame refused, left programmed (%llu so far)", what,
              cfg.latchMs, path.ctl, l.flush, l.irqs, (unsigned long long)st.latchTimeouts);
  }

  // ------------------------------------------------------------------------------------------------------------ setup
  // The path from the survey, the DPU's interrupt enables off (this driver's from now on), their status cleared, then 20 ms:
  // whether the vsync status latches with its enable off (the latch wait and the underrun check rely on it), the underrun
  // baseline, the frame counter. True when the path can be flipped.
  bool setup(const Survey &s)
  {
    programmedValid = false;
    path = flipPath(s, cfg.flush);
    if (!path.ok) {
      hw.note("B1b: not flippable: %s", path.why);
      return false;
    }
    scaleReady = path.count == 4;
    for (unsigned i = 0; i < path.count && scaleReady; ++i) {
      const PipeState &ps = path.pipe[i];
      scaleReady = kPipes[ps.pipe].vig && !ps.multirect && !ps.offset[0] &&
                   scale::capture(hw, kMdp + kPipes[ps.pipe].base, scaling[i], kPanelWidth, kPanelHeight);
    }
    if (scaleReady) {
      programmed = Target{};
      programmedValid = true;
    }
    hw.note("QSEED full-panel scaling: %s", scaleReady ? "ready" : "unsupported boot geometry");
    ubwcReady = path.count > 0;
    for (unsigned i = 0; i < path.count && ubwcReady; ++i) {
      const PipeState &ps = path.pipe[i];
      ubwcReady = ubwc::pipeEligible(ps.multirect, ps.offset[0], ps.srcXy & 0xffffu, ps.srcXy >> 16,
                                     ps.srcSize & 0xffffu, ps.srcSize >> 16);
    }
    mdssUbwcProgrammed = false;
    hw.note("UBWC 5.0 direct scanout: %s (mode %u)", ubwcReady ? "ready" : "unsupported boot geometry",
            ubwcReady ? cfg.ubwcMode : 0u);
    cursorReady = cursor::capable(s, path.ctl, &cursorDefaults);
    cursorCurrent = {};
    cursorProgrammed = {};
    cursorProgrammedValid = cursorReady;
    hw.note("hardware cursor (DMA4+DMA5): %s", cursorReady ? "ready" : "unsupported topology");
    foundIntrEn = hw.rd(kMdp + kTopIntrEn);
    writeEn(0);
    hw.wr(kMdp + kTopIntrClear, 0xffffffffu);
    hw.barrier();
    mdssBefore = hw.rd(kMdss + kMdssIntrStatus);
    const uint32_t f0 = frames();
    hw.sleepMs(20);
    const uint32_t status = hw.rd(kMdp + kTopIntrStatus), f1 = frames();
    rawLatch = (status & kVsyncIntf1) != 0;
    hw.wr(kMdp + kTopIntrClear, status);
    baseEn = rawLatch ? 0 : kUnderrunBits;
    if (baseEn) writeEn(baseEn);
    char list[64];
    size_t n = 0;
    list[0] = 0;
    for (unsigned i = 0; i < path.count && n < sizeof list; ++i)
      n += size_t(snprintf(list + n, sizeof list - n, "%s%s%s", i ? "+" : "", kPipes[path.pipe[i].pipe].name,
                           path.pipe[i].multirect ? " (2 rects)" : ""));
    hw.note("B1b: path %s, ctl%d flush %08x%s, alpha %s; dpu intr en was %08x (now %08x), status in 20 ms %08x (vsync %s with its "
            "enable off, underrun %s), mdss status %08x%s; intf1 frames %u -> %u%s",
            list, path.ctl, path.flushMask, cfg.flush ? " (sm8750-dpu-flush)" : "", path.alpha ? "on: cleared while a surface is shown" : "off",
            foundIntrEn, intrEn, status, rawLatch ? "latches" : "does NOT latch (underruns enabled to latch)",
            (status & kUnderrunBits) ? "SET" : "clear", mdssBefore, mdssBefore ? " (another block holds the line: no interrupt)" : "",
            f0, f1, path.counter ? "" : " (counter off)");
    if (cfg.underrun && (status & kUnderrunBits)) {
      hw.note("B1b: an underrun before any flip: the ladder's underrun check would mean nothing; stopped");
      return false;
    }
    return true;
  }
  bool interruptWanted() const { return cfg.irq && !mdssBefore; }

  // ------------------------------------------------------------------------------------------------- the ladder steps
  // Step 1: the boot framebuffer's own addresses written again and flushed: latched, the frame counter moving, no underrun.
  bool reflush(unsigned n, unsigned of)
  {
    const uint32_t f0 = frames();
    const Latch l = flushTo(Target{});
    const uint32_t f1 = frames(), u = underruns();
    const bool pass = l.ok && (!path.counter || f1 != f0) && !(cfg.underrun && u);
    hw.note("flip 1: reflush %u/%u: ctl%d flush %08x %s in %u us (%u vsync interrupts, %u waits), frames %u -> %u, underrun %s: %s", n,
            of, path.ctl, path.flushMask, l.ok ? "latched" : "did NOT latch", l.us, l.irqs, l.slices, f0, f1, u ? "SET" : "none",
            pass ? "pass" : "FAIL");
    if (!pass) fail(!l.ok ? "the reflush did not latch" : u ? "an underrun at the reflush" : "the frame counter stopped");
    return pass;
  }
  // Step 2: the boot framebuffer 64 rows lower for holdMs (a visible jolt, no SMMU), then back.
  bool shift()
  {
    const Target down{uint32_t(kSplash) + kShiftRows * kSplashStride, kSplashStride, false};
    const Latch a = flushTo(down);
    hw.note("flip 2: the boot framebuffer + %u rows (address %08x): %s in %u us; held %u ms", kShiftRows, rectAddress(path.pipe[0].offset[0], down),
            a.ok ? "latched" : "did NOT latch", a.us, cfg.holdMs);
    if (!a.ok) {
      revert("the shifted flip did not latch");
      return false;
    }
    hw.sleepMs(cfg.holdMs);
    const uint32_t u = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 2: back to the boot framebuffer: %s in %u us; underrun %s: %s", b.ok ? "latched" : "did NOT latch", b.us, u ? "SET" : "none",
            b.ok && !(cfg.underrun && u) ? "pass" : "FAIL");
    if (!b.ok) {
      revert("the flip back did not latch");
      return false;
    }
    if (cfg.underrun && u) {
      fail("an underrun while shifted");
      return false;
    }
    return true;
  }

  // Step 3 (and 4): the bank in place. smmuLevel: sm8750-dpu-smmu; identityVerified: the boot loader's tables (when translation is on)
  // map the boot framebuffer to itself.
  bool smmuStart(const SmmuSurvey &m, bool identityVerified)
  {
    SmmuIo io{hw};
    const uint32_t idr0 = io.rd(smmu::kIdr0), idr2 = io.rd(smmu::kIdr2);
    plan = smmu::planBank(m, idr0, idr2, identityVerified);
    if (!plan.ok) {
      hw.note("smmu: not taken: %s (route %s)", plan.why, routeName(plan.route));
      return false;
    }
    tables.stage = plan.stage;
    if (!hw.allocTables(&tables.cpu, &tables.pa) || !hw.allocGuard(&guardPa)) {
      hw.note("smmu: no memory for the tables (%u pages, physically contiguous) or the guard page", smmu::kTablePages);
      return false;
    }
    smmu::buildTables(tables, [&](const void *p, size_t n) { hw.clean(p, n); });
    const Walk splash = smmu::lookup(tables, uint32_t(kSplash)), end = smmu::lookup(tables, uint32_t(kSplash + kSplashBytes - 4));
    const Walk window = smmu::lookup(tables, smmu::kWindowBase), low = smmu::lookup(tables, 0x1000);
    if (!splash.ok || splash.pa != kSplash || !end.ok || end.pa != kSplash + kSplashBytes - 4 || window.ok || low.ok) {
      hw.note("smmu: our own table does not translate as built: not taken");
      return false;
    }
    found = smmu::readBank(io, plan.cb);
    if ((found.sctlr & smmu::kSctlrM) != (route(m) == Route::bankOn ? smmu::kSctlrM : 0u)) {
      hw.note("smmu: bank %u's SCTLR changed since the survey (now %08x): not taken", plan.bank, found.sctlr);
      return false;
    }
    hw.note("smmu: bank %u (group %u, %s, cbar %08x cba2r %08x) as found: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; idr0 %08x "
            "idr2 %08x (output %u bits); our table at %#llx (%u pages): identity 0x80000000-0xffffffff, windows %#x + %u x 32 MiB",
            plan.bank, plan.group, plan.stage == smmu::Stage::s1 ? "stage 1" : "stage 2", plan.cbar, plan.cba2r, found.sctlr, found.tcr,
            found.tcr2, found.ttbr0hi, found.ttbr0lo, found.mair0, idr0, idr2, smmu::kPaBits[plan.pasize], (unsigned long long)tables.pa,
            smmu::kTablePages, smmu::kWindowBase, smmu::kSlots);
    const smmu::EnableResult r = smmu::enableBank(plan, found, tables.pa, 50000, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    if (!r.ok) {
      hw.note("smmu: translation NOT on: %s; fsr %08x far %08x%08x fsynr0 %08x after %u us; bank %s (sctlr %08x ttbr0 %08x%08x)", r.why, r.fsr,
              r.farHi, r.farLo, r.fsynr0, r.watchedUs, r.restored ? "back as found" : "NOT as found", now.sctlr, now.ttbr0hi, now.ttbr0lo);
      return false;
    }
    smmuOn = true;
    hw.note("smmu: translation on in place: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; fsr 0 for %u us of the display's "
            "own fetches", now.sctlr, now.tcr, now.tcr2, now.ttbr0hi, now.ttbr0lo, now.mair0, r.watchedUs);
    return true;
  }
  bool smmuStop(const char *why)
  {
    if (!smmuOn) return true;
    SmmuIo io{hw};
    const bool ok = smmu::restoreBank(plan, found, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    hw.note("smmu: translation back as found (%s): %s (sctlr %08x ttbr0 %08x%08x tcr %08x)", why, ok ? "done" : "readback DIFFERS",
            now.sctlr, now.ttbr0hi, now.ttbr0lo, now.tcr);
    if (ok) smmuOn = false;
    return ok;
  }

  // Map pages into slot s (TLB synced), checked through our own tables. False: the slot left empty.
  bool mapPages(unsigned s, unsigned count, const char **why)
  {
    if (!smmu::mapSlot(tables, s, pages, count, guardPa, [&](const void *p, size_t n) { hw.clean(p, n); }, why)) return false;
    SmmuIo io{hw};
    const Walk first = smmu::lookup(tables, smmu::slotIova(s)), last = smmu::lookup(tables, smmu::slotIova(s) + (count - 1) * 4096u + 4092u);
    const Walk guard = smmu::lookup(tables, smmu::slotIova(s) + count * 4096u);
    const bool synced = smmu::tlbSync(io, plan.cb);
    if (!first.ok || first.pa != pages[0] || !last.ok || last.pa != pages[count - 1] + 4092 || !guard.ok || guard.pa != guardPa || !synced) {
      *why = synced ? "the window does not translate as written" : "TLB sync timeout";
      smmu::unmapSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
      smmu::tlbSync(io, plan.cb);
      return false;
    }
    return true;
  }
  static constexpr uint32_t kCursorAlign = 16;
  inline Need checkCursor(const Sm8750DpuCursorRequest &c)
  {
    Need n;
    if (c.op == kSm8750DpuCursorKeep || c.op == kSm8750DpuCursorHide) return n;
    if (c.op != kSm8750DpuCursorShow) {
      n.result = kSm8750DpuFlipFormat;
      return n;
    }
    if (!c.surface || !c.memory) n.result = kSm8750DpuFlipMemory;
    else if (c.format != kFourccBgra) n.result = kSm8750DpuFlipFormat;
    else if (!c.width || !c.height || c.width > cursor::kMaxDim || c.height > cursor::kMaxDim) n.result = kSm8750DpuFlipSize;
    else if (c.rowBytes > 0xffff || c.width > c.rowBytes / 4 || (c.rowBytes % kCursorAlign) != 0) n.result = kSm8750DpuFlipStride;
    else if ((c.offset % kCursorAlign) != 0) n.result = kSm8750DpuFlipAlign;
    else if (c.glyphX < 0 || c.glyphY < 0 || c.glyphW < 0 || c.glyphH < 0 ||
             uint64_t(c.glyphX) + uint64_t(c.glyphW) > c.width ||
             uint64_t(c.glyphY) + uint64_t(c.glyphH) > c.height)
      n.result = kSm8750DpuFlipSize;
    if (n.result != kSm8750DpuFlipShown) return n;
    n.bytes = (uint64_t(c.height) - 1) * c.rowBytes + uint64_t(c.width) * 4;
    if (c.offset > smmu::kCursorSlotBytes || c.offset + n.bytes + 4096 > smmu::kCursorSlotBytes - smmu::kGuardPages * 4096ull)
      n.result = kSm8750DpuFlipSize;
    return n;
  }

  void unmap(unsigned s)
  {
    SmmuIo io{hw};
    smmu::unmapSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
    smmu::tlbSync(io, plan.cb);
  }
  bool mapCursorPages(unsigned s, unsigned count, const char **why)
  {
    if (!smmu::mapCursorSlot(tables, s, pages, count, guardPa, [&](const void *p, size_t n) { hw.clean(p, n); }, why)) return false;
    SmmuIo io{hw};
    const Walk first = smmu::lookup(tables, smmu::cursorSlotIova(s));
    const Walk last = smmu::lookup(tables, smmu::cursorSlotIova(s) + (count - 1) * 4096u + 4092u);
    const Walk guard = smmu::lookup(tables, smmu::cursorSlotIova(s) + count * 4096u);
    const bool synced = smmu::tlbSync(io, plan.cb);
    if (!first.ok || first.pa != pages[0] || !last.ok || last.pa != pages[count - 1] + 4092 || !guard.ok || guard.pa != guardPa || !synced) {
      *why = synced ? "the cursor window does not translate as written" : "TLB sync timeout";
      smmu::unmapCursorSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
      smmu::tlbSync(io, plan.cb);
      return false;
    }
    return true;
  }
  void unmapCursor(unsigned s)
  {
    SmmuIo io{hw};
    smmu::unmapCursorSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
    smmu::tlbSync(io, plan.cb);
  }

  // Step 3: the test pattern at IOVA 0x10000000 for holdMs and back, then the minute's fault check, then the bank as found.
  bool pattern()
  {
    unsigned count = 0;
    void *cookie = nullptr;
    if (!hw.testBuffer(pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie)) {
      hw.note("flip 3: no test buffer");
      return false;
    }
    const char *why = nullptr;
    if (!mapPages(0, count, &why)) {
      hw.note("flip 3: the test buffer not mapped: %s", why);
      hw.surfaceRelease(cookie);
      return false;
    }
    slots.take(0, cookie, nullptr, cookie, count);
    slots.pending = 0;
    const Latch a = flushTo(Target{smmu::slotIova(0), kSplashStride, true});
    const uint32_t f = fsr(), u = underruns();
    hw.note("flip 3: the test pattern (8 colour bars, a white border, a checker at the top left) at iova %#x (%u pages): %s in %u us, "
            "fsr %08x, underrun %s; held %u ms", smmu::slotIova(0), count, a.ok ? "latched" : "did NOT latch", a.us, f, u ? "SET" : "none",
            cfg.holdMs);
    if (!a.ok || (f & smmu::kFsrFaults) || (cfg.underrun && u)) {
      revert(!a.ok ? "the test pattern did not latch" : (f & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = 0;
    slots.pending = -1;
    hw.sleepMs(cfg.holdMs);
    const uint32_t f2 = fsr(), u2 = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 3: back to the boot framebuffer: %s in %u us; fsr %08x, underrun %s while shown", b.ok ? "latched" : "did NOT latch", b.us,
            f2, u2 ? "SET" : "none");
    if (!b.ok || (f2 & smmu::kFsrFaults) || (cfg.underrun && u2)) {
      revert(!b.ok ? "the flip back did not latch" : (f2 & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = -1;
    unmap(0);
    slots.clear(0);
    hw.surfaceRelease(cookie);
    hw.note("flip 3: translation stays on with the identity blocks for %u s, then the fault status again", cfg.minuteMs / 1000);
    hw.sleepMs(cfg.minuteMs);
    const uint32_t f3 = fsr(), u3 = underruns();
    const bool pass = !(f3 & smmu::kFsrFaults) && !(cfg.underrun && u3);
    hw.note("flip 3: after %u s: fsr %08x, underrun %s: %s", cfg.minuteMs / 1000, f3, u3 ? "SET" : "none", pass ? "pass" : "FAIL");
    if (!pass) {
      revert((f3 & smmu::kFsrFaults) ? "an SMMU fault with the identity table" : "an underrun with the identity table");
      return false;
    }
    smmuStop("step 3 done");
    return true;
  }

  // The steps of cfg.level, in order; a failure stops them. Level 4 ends ready to serve.
  bool ladder(const Survey &s, const SmmuSurvey &m, bool identityVerified)
  {
    st.windowStartUs = hw.nowUs();
    if (!pages) {
      hw.note("B1b: no page list (%u entries)", smmu::kSlotPages);
      return false;
    }
    if (!setup(s)) return false;
    if (interruptWanted()) hw.attachIrq();   // the DPU's enables are off and the MDSS line is low: attaching raises nothing
    const unsigned n = cfg.level == 1 ? (cfg.reflushes ? cfg.reflushes : 1) : 1;
    for (unsigned i = 1; i <= n; ++i) {
      if (!reflush(i, n)) return false;
      if (i < n) hw.sleepMs(1000);
    }
    if (cfg.level == 1) {
      hw.note("B1b step 1 passed: %u reflushes latched; the next image takes sm8750-dpu-flip=2", n);
      return true;
    }
    if (cfg.level == 2) {
      if (!shift()) return false;
      hw.note("B1b step 2 passed; the next image takes sm8750-dpu-flip=3");
      return true;
    }
    if (!smmuStart(m, identityVerified)) {
      fail("the SMMU bank was not taken");
      return false;
    }
    if (cfg.level == 3) {
      if (!pattern()) return false;
      hw.note("B1b step 3 passed; the next image takes sm8750-dpu-flip=4 with native-gop-display-flip=1");
      return true;
    }
    state = State::ready;
    hw.note("B1b: serving flips (NativeGopDisplay with native-gop-display-flip=1): %u windows, latch timeout %u ms, watch %u s, "
            "vsync %s; a window's surface is prepared with its own direction (read-only only when refused)", smmu::kSlots,
            cfg.latchMs, cfg.watchS, hw.irqLive() ? "interrupt" : "polled");
    return true;
  }

  // ------------------------------------------------------------------------------------------------------- the service
  void evict(unsigned s)
  {
    unmap(s);
    hw.surfaceRelease(slots.slot[s].cookie);
    slots.clear(s);
    cleanEpochs[s] = {};
    ++st.evictions;
  }
  void evictCursor(unsigned s)
  {
    unmapCursor(s);
    hw.surfaceRelease(cursorSlots.slot[s].cookie);
    cursorSlots.clear(s);
    cursorBackingBytes[s] = 0;
  }
  struct PreparedCursor {
    bool apply = false;
    int slot = -1;
    cursor::Target target{};
  };
  uint32_t prepareCursor(const Sm8750DpuCursorRequest &c, PreparedCursor &out, bool dirtyPixels = false)
  {
    out = {};
    if (c.op == kSm8750DpuCursorKeep) return kSm8750DpuFlipShown;
    if (c.op == kSm8750DpuCursorHide) {
      out.apply = cursorReady;
      return kSm8750DpuFlipShown;
    }
    if (c.op != kSm8750DpuCursorShow) return kSm8750DpuFlipFormat;
    if (!cursorReady) return kSm8750DpuFlipOff;
    const Need need = checkCursor(c);
    if (need.result != kSm8750DpuFlipShown) return need.result;
    if (!c.glyphW || !c.glyphH) {
      out.apply = true;
      return kSm8750DpuFlipShown;
    }
    const int64_t gx = int64_t(c.panelX) + c.glyphX, gy = int64_t(c.panelY) + c.glyphY;
    if (gx >= int64_t(kPanelWidth) || gy >= int64_t(kPanelHeight) || gx + c.glyphW <= 0 || gy + c.glyphH <= 0) {
      out.apply = true;
      return kSm8750DpuFlipShown;
    }
    Sm8750DpuFlipRequest cr{};
    cr.surface = c.surface;
    cr.memory = c.memory;
    cr.width = c.width;
    cr.height = c.height;
    int cs = cursorSlots.find(c.surface, c.memory);
    const uint64_t length = hw.surfaceLength(cr);
    const bool spanFits = c.offset <= length && need.bytes <= length - c.offset;
    if (cs >= 0 && (length != cursorBackingBytes[cs] || !spanFits)) return kSm8750DpuFlipSize;
    if (!spanFits || length > uint64_t(smmu::kCursorSlotPages - smmu::kGuardPages) * 4096) return kSm8750DpuFlipSize;
    if (cs < 0) {
      cs = cursorSlots.victim();
      if (cs < 0) return kSm8750DpuFlipSlots;
      if (cursorSlots.slot[cs].key) evictCursor(unsigned(cs));
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = "?";
      if (!hw.surfaceMap(cr, pages, smmu::kCursorSlotPages - smmu::kGuardPages, &count, &cookie, &why)) {
        hw.note("cursor: a %llux%llu surface not mapped: %s", (unsigned long long)c.width, (unsigned long long)c.height, why);
        return kSm8750DpuFlipMemory;
      }
      if (uint64_t(count) * 4096 < c.offset + need.bytes) {
        hw.surfaceRelease(cookie);
        return kSm8750DpuFlipSize;
      }
      if (!mapCursorPages(unsigned(cs), count, &why)) {
        hw.note("cursor: a %llux%llu surface not mapped into cursor window %d: %s", (unsigned long long)c.width,
                (unsigned long long)c.height, cs, why);
        hw.surfaceRelease(cookie);
        return kSm8750DpuFlipMemory;
      }
      cursorSlots.take(unsigned(cs), c.surface, c.memory, cookie, count);
      cursorBackingBytes[cs] = length;
      ++st.cursorMaps;
    }
    const uint64_t cleanOff = c.offset + uint64_t(c.glyphY) * c.rowBytes;
    const uint64_t cleanLen = (uint64_t(c.glyphH) - 1) * c.rowBytes + uint64_t(c.glyphX + c.glyphW) * 4;
    const uint64_t cleanStart = hw.nowUs();
    const bool cleaned = hw.surfaceCleanPhysical(tables.cursorSlotL3(unsigned(cs)), cleanOff, cleanLen);
    st.cursorCleanUs += hw.nowUs() - cleanStart;
    if (!cleaned) return kSm8750DpuFlipClean;
    ++st.cursorCleans;
    const uint32_t iova = smmu::cursorSlotIova(unsigned(cs)) + uint32_t(c.offset);
    out.target = cursor::plan(iova, uint32_t(c.rowBytes), uint32_t(c.width), uint32_t(c.height), c.panelX, c.panelY,
                              c.glyphX, c.glyphY, c.glyphW, c.glyphH, dirtyPixels);
    out.apply = true;
    out.slot = out.target.visible() ? cs : -1;
    return kSm8750DpuFlipShown;
  }
  uint32_t flipCursorOnly(Sm8750DpuFlipRequest &r)
  {
    const uint64_t t0 = hw.nowUs();
    r.latchUs = r.workUs = 0;
    if (state != State::ready || !cursorReady || slots.shown < 0) return refuse(r, kSm8750DpuFlipOff);
    PreparedCursor pc{};
    const uint32_t curErr = prepareCursor(r.cursor, pc, true);
    if (curErr != kSm8750DpuFlipShown) return refuse(r, curErr);
    const bool curChanged = pc.apply && (!cursorProgrammedValid || !cursorCurrent.sameGeometry(pc.target) ||
                                         !cursorProgrammed.sameGeometry(pc.target) || pc.target.dirtyPixels ||
                                         cursorSlots.pending >= 0);
    if (!curChanged) {
      r.result = kSm8750DpuFlipShown;
      r.workUs = uint32_t(hw.nowUs() - t0);
      st.workUs += r.workUs;
      summary(false);
      return r.result;
    }
    const uint64_t p0 = hw.nowUs();
    const Latch l = flushCombined(nullptr, &pc.target, -1, pc.slot);
    r.latchUs = l.us;
    const uint32_t f = fsr();
    if (f & smmu::kFsrFaults) {
      hw.note("cursor: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi),
              hw.smmuRd(plan.cb + smmu::kFarLo), hw.smmuRd(plan.cb + smmu::kFsynr0));
      revert("an SMMU fault at a cursor flip");
      return refuse(r, kSm8750DpuFlipFault);
    }
    if (!l.ok) {
      noteLatchTimeout(l, "a cursor flip");
      return refuse(r, kSm8750DpuFlipLatch);
    }
    if (const uint32_t u = underruns()) noteUnderrun(u, "at a cursor flip");
    cursorSlots.shown = pc.slot;
    cursorSlots.pending = -1;
    r.latched = 1;
    r.latchTimeAbs = l.latchTimeAbs;
    r.latchSeq = l.latchSeq;
    const uint64_t work = p0 - t0;
    r.result = kSm8750DpuFlipShown;
    r.workUs = uint32_t(work);
    ++st.cursorFlips;
    ++st.cursorOnlyFlips;
    ++st.windowFlips;
    st.latchUs += l.us;
    if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    st.workUs += work;
    summary(false);
    return r.result;
  }
  uint32_t refuse(Sm8750DpuFlipRequest &r, uint32_t why)
  {
    ++st.refused[why < kSm8750DpuFlipResults ? why : 0];
    ++st.windowRefused;
    r.result = why;
    summary(false);
    return why;
  }
  uint32_t flipSurface(Sm8750DpuFlipRequest &r, bool producerComplete = false)
  {
    const uint64_t t0 = hw.nowUs();
    r.latchUs = r.workUs = 0;
    if (state != State::ready) return refuse(r, kSm8750DpuFlipOff);
    if (r.ubwc && !ubwcReady) return refuse(r, kSm8750DpuFlipFormat);
    const Need need = checkSurface(r);
    if (need.result != kSm8750DpuFlipShown) return refuse(r, need.result);
    const uint32_t sw = r.sourceWidth ? r.sourceWidth : kPanelWidth, sh = r.sourceHeight ? r.sourceHeight : kPanelHeight;
    if (sw != kPanelWidth || sh != kPanelHeight || r.sourceX || r.sourceY) {
      if (!scaleReady) return refuse(r, kSm8750DpuFlipSize);
      for (unsigned i = 0; i < path.count; ++i)
        if (!scale::supported(scaling[i], sw, sh, kPanelWidth, kPanelHeight)) return refuse(r, kSm8750DpuFlipSize);
    }
    for (unsigned i = 0; i < smmu::kSlots; ++i)
      if (slots.slot[i].key == r.surface && slots.slot[i].key2 != r.memory) cleanEpochs[i] = {};
    int s = slots.find(r.surface, r.memory);
    const uint64_t length = hw.surfaceLength(r);
    const bool spanFits = r.offset <= length && need.bytes <= length - r.offset;
    if (s >= 0 && (length != backingBytes[s] || !spanFits)) {
      cleanEpochs[s] = {};
      ++st.cleanReasons[unsigned(CleanReason::backing)];
      return refuse(r, kSm8750DpuFlipSize);
    }
    if (!spanFits || length > uint64_t(smmu::kSlotPages - smmu::kGuardPages) * 4096)
      return refuse(r, kSm8750DpuFlipSize);
    uint64_t mapUs = 0;
    bool mapped = false;
    if (s < 0) {
      s = slots.victim();
      if (s < 0) return refuse(r, kSm8750DpuFlipSlots);
      if (slots.slot[s].key) evict(unsigned(s));
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = "?";
      if (!hw.surfaceMap(r, pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie, &why)) {
        hw.note("flip: a %llux%llu surface not mapped: %s", (unsigned long long)r.width, (unsigned long long)r.height, why);
        return refuse(r, kSm8750DpuFlipMemory);
      }
      if (uint64_t(count) * 4096 < r.offset + need.bytes) {
        hw.surfaceRelease(cookie);
        return refuse(r, kSm8750DpuFlipSize);
      }
      if (!mapPages(unsigned(s), count, &why)) {
        hw.note("flip: a %llux%llu surface not mapped into window %d: %s", (unsigned long long)r.width, (unsigned long long)r.height, s, why);
        hw.surfaceRelease(cookie);
        return refuse(r, kSm8750DpuFlipMemory);
      }
      slots.take(unsigned(s), r.surface, r.memory, cookie, count);
      backingBytes[s] = length;
      cleanEpochs[s] = {};
      mapUs = hw.nowUs() - t0;
      mapped = true;
      ++st.maps;
      st.mapUs += mapUs;
    }
    const uint64_t c0 = hw.nowUs();
    const auto action = cleanForFlip(unsigned(s), r, need.bytes, producerComplete, mapped);
    if (action == CleanEpoch::Action::refused) return refuse(r, kSm8750DpuFlipClean);
    const uint64_t cleanUs = hw.nowUs() - c0;
    PreparedCursor pc{};
    const uint32_t curErr = prepareCursor(r.cursor, pc, false);
    if (curErr != kSm8750DpuFlipShown) return refuse(r, curErr);
    const Target t{smmu::slotIova(unsigned(s)) + uint32_t(r.offset), uint32_t(r.rowBytes), true,
                   r.sourceX, r.sourceY, sw, sh, r.ubwc != 0, r.ubwcFlagPitch, r.ubwcPixelOffset, r.ubwcTotalBytes};
    const bool baseChanged = !(s == slots.shown && sameTarget(current, t) && programmedValid && sameTarget(programmed, t));
    const bool curNewProgram = pc.apply && (!cursorProgrammedValid || !cursorProgrammed.sameGeometry(pc.target) ||
                                            cursorSlots.pending >= 0);
    const bool curNeedsWait = pc.apply && (curNewProgram || !cursorCurrent.sameGeometry(pc.target));
    if (!baseChanged && !curNeedsWait) {
      ++st.reshows;
      st.recordCleanShown(action);
      if (cfg.cadenceS) ++cad.reshows;
      ++st.windowFlips;
      r.result = kSm8750DpuFlipShown;
      r.workUs = uint32_t(hw.nowUs() - t0);
      st.workUs += r.workUs;
      st.copyUs += r.copyUs ? r.copyUs : 39000;
      summary(false);
      return r.result;
    }
    const uint64_t p0 = hw.nowUs();
    const Latch l = flushCombined(baseChanged ? &t : nullptr, curNewProgram ? &pc.target : nullptr,
                                  baseChanged ? s : -1, curNewProgram ? pc.slot : -1);
    r.latchUs = l.us;
    const uint32_t f = fsr();
    if (f & smmu::kFsrFaults) {
      hw.note("flip: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
              hw.smmuRd(plan.cb + smmu::kFsynr0));
      revert("an SMMU fault at a flip");
      return refuse(r, kSm8750DpuFlipFault);
    }
    if (!l.ok) {   // pending keeps the window: the hardware may still latch it
      noteLatchTimeout(l, "a flip");
      return refuse(r, kSm8750DpuFlipLatch);
    }
    if (const uint32_t u = underruns()) noteUnderrun(u, "at a flip");
    if (t.ubwc) checkUbwcErrors("at a flip");
    if (baseChanged) {
      slots.shown = s;
      slots.pending = -1;
    }
    if (curNewProgram) {
      cursorSlots.shown = pc.slot;
      cursorSlots.pending = -1;
      ++st.cursorFlips;
    }
    if (l.waited) {
      r.latched = 1;
      r.latchTimeAbs = l.latchTimeAbs;
      r.latchSeq = l.latchSeq;
      st.latchUs += l.us;
      if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    }
    const uint64_t work = p0 - t0;   // map + clean: the CPU's part (the latch is a wait)
    if (cfg.cadenceS && baseChanged) cadenceFlip(hw.nowUs(), t0, cleanUs, l.us, work);
    r.result = kSm8750DpuFlipShown;
    r.workUs = uint32_t(work);
    if (baseChanged) {
      ++st.flips;
      if (t.ubwc) ++st.ubwcFlips;
      else ++st.linearFlips;
    } else ++st.reshows;
    st.recordCleanShown(action);
    ++st.windowFlips;
    st.workUs += work;
    st.copyUs += r.copyUs ? r.copyUs : 39000;
    if (baseChanged && st.flips <= cfg.detailFlips)
      hw.note("flip %llu: %llux%llu row %llu%s -> window %d iova %#x%s, clean %llu us, ctl%d flush %08x latched in %u us (%u vsync "
              "interrupts)", (unsigned long long)st.flips, (unsigned long long)r.width, (unsigned long long)r.height,
              (unsigned long long)r.rowBytes, t.ubwc ? " UBWC5" : "", s, t.base, mapped ? " (mapped now)" : "",
              (unsigned long long)cleanUs, path.ctl, path.flushMask, l.us, l.irqs);
    summary(false);
    return r.result;
  }
  // Back to the boot framebuffer (the caller copied a frame there); unstages hardware cursor atomically.
  uint32_t toBoot(Sm8750DpuFlipRequest &r)
  {
    r.result = kSm8750DpuFlipShown;
    r.latchUs = r.workUs = 0;
    const bool baseBoot = sameTarget(current, Target{}) && programmedValid && sameTarget(programmed, Target{}) && slots.pending < 0;
    const bool curHidden = !cursorReady ||
                           (cursorProgrammedValid && !cursorCurrent.visible() && !cursorProgrammed.visible() &&
                            cursorSlots.pending < 0);
    if (baseBoot && curHidden) return r.result;
    if (state != State::ready) return r.result = kSm8750DpuFlipOff;
    const Target boot{};
    const cursor::Target hide{};
    const Latch l = flushCombined(baseBoot ? nullptr : &boot, curHidden ? nullptr : &hide);
    r.latchUs = l.us;
    if (!l.ok) {   // the copied frame is not on the panel: not reported as latched; the next request settles what the pipes fetch
      noteLatchTimeout(l, "the flip back to the boot framebuffer");
      r.result = kSm8750DpuFlipLatch;
      return r.result;
    }
    if (!baseBoot) slots.shown = slots.pending = -1;
    if (!curHidden) cursorSlots.shown = cursorSlots.pending = -1;
    r.latched = 1;
    r.latchTimeAbs = l.latchTimeAbs;
    r.latchSeq = l.latchSeq;
    ++st.toBoot;
    return r.result;
  }
  uint32_t request(Sm8750DpuFlipRequest &r, bool producerComplete = false)
  {
    if (r.size < sizeof(Sm8750DpuFlipRequest) || r.version != kSm8750DpuFlipVersion) {
      if (sm8750DpuFlipResultFits(r.size)) r.result = kSm8750DpuFlipVersionMismatch;
      return kSm8750DpuFlipVersionMismatch;
    }
    r.latched = 0;
    r.latchTimeAbs = 0;
    r.latchSeq = 0;
    if (state == State::ready) settle();
    if (r.keepBase) return flipCursorOnly(r);
    return r.surface ? flipSurface(r, producerComplete) : toBoot(r);
  }

  // The watch while a surface is shown (the caller's thread, every cfg.watchS): a fault reverts, an underrun is counted. Also the
  // summary.
  void watch()
  {
    if (state == State::ready && (slots.shown >= 0 || cursorSlots.shown >= 0)) {
      const uint32_t f = fsr();
      if (f & smmu::kFsrFaults) {
        hw.note("watch: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
                hw.smmuRd(plan.cb + smmu::kFsynr0));
        revert("an SMMU fault while a surface was shown");
      } else if (const uint32_t u = underruns()) {
        noteUnderrun(u, "while a surface was shown");
      } else if (current.ubwc) {
        checkUbwcErrors("while a surface was shown");
      }
    }
    summary(false);
  }
  bool watching() const { return state == State::ready && (slots.shown >= 0 || cursorSlots.shown >= 0) && cfg.watchS; }

  // sm8750-dpu-cadence: one latched flip of a new surface at latchedUs (just after its latch: the presented time to within the wake-up),
  // whose request reached the flip at arrivedUs (after the caller's GPU fence wait): arrive = arrivedUs - the previous latch, so a
  // late frame (the producer's) and a slow flip (map, clean, the latch wait: ours) tell apart.
  void cadenceFlip(uint64_t latchedUs, uint64_t arrivedUs, uint64_t cleanUs, uint64_t latchUs, uint64_t workUs)
  {
    if (!cad.windowStartUs) cad.reset(latchedUs);
    if (cad.lastLatchUs) {
      const uint64_t d = latchedUs - cad.lastLatchUs;
      if (d < Cadence::kGapUs) {
        cad.interval.add(d);
        if (arrivedUs >= cad.lastLatchUs) cad.arrive.add(arrivedUs - cad.lastLatchUs);
      } else {
        ++cad.gaps;
      }
    }
    cad.lastLatchUs = latchedUs;
    ++cad.flips;
    cad.clean.add(cleanUs);
    cad.latch.add(latchUs);
    cad.work.add(workUs);
    cadenceReport(false);
  }
  // "cadence N:" every cfg.cadenceS s with flips in it (or force with any): the intervals' percentiles and bands, new frames per second;
  // then "cadence N cpu:": the clean's, the latch wait's, the CPU part's and the arrival's percentiles. Values in us; bands <=9.5,
  // 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms.
  void cadenceReport(bool force)
  {
    const uint64_t now = hw.nowUs();
    if (!cfg.cadenceS || !cad.windowStartUs || !cad.flips) return;
    const uint64_t span = now - cad.windowStartUs;
    if (!force && span < uint64_t(cfg.cadenceS) * 1000000) return;
    uint64_t band[6];
    cad.interval.bands(band);
    const Hist &i = cad.interval;
    // Two lines, each well under the console's 256-byte line (gpu-hz120-1: one 400-byte line lost its tail on the console).
    ++cad.lines;
    hw.note("cadence %llu: %llu ms: %llu flips (%llu.%01llu/s), %llu again, %llu gaps; iv n %llu p50 %llu p95 %llu p99 %llu max %llu mean %llu us; "
            "bands %llu/%llu/%llu/%llu/%llu/%llu",
            (unsigned long long)cad.lines, (unsigned long long)(span / 1000), (unsigned long long)cad.flips,
            (unsigned long long)(span ? cad.flips * 1000000 / span : 0), (unsigned long long)(span ? cad.flips * 10000000 / span % 10 : 0),
            (unsigned long long)cad.reshows, (unsigned long long)cad.gaps, (unsigned long long)i.n, (unsigned long long)i.pct(500),
            (unsigned long long)i.pct(950), (unsigned long long)i.pct(990), (unsigned long long)i.maxUs,
            (unsigned long long)(i.n ? i.sumUs / i.n : 0), (unsigned long long)band[0], (unsigned long long)band[1],
            (unsigned long long)band[2], (unsigned long long)band[3], (unsigned long long)band[4], (unsigned long long)band[5]);
    hw.note("cadence %llu cpu: clean p50 %llu p95 %llu; latch p50 %llu p95 %llu; work p50 %llu p95 %llu p99 %llu; arrive p50 %llu p95 %llu "
            "p99 %llu us",
            (unsigned long long)cad.lines, (unsigned long long)cad.clean.pct(500), (unsigned long long)cad.clean.pct(950),
            (unsigned long long)cad.latch.pct(500), (unsigned long long)cad.latch.pct(950), (unsigned long long)cad.work.pct(500),
            (unsigned long long)cad.work.pct(950), (unsigned long long)cad.work.pct(990), (unsigned long long)cad.arrive.pct(500),
            (unsigned long long)cad.arrive.pct(950), (unsigned long long)cad.arrive.pct(990));
    cad.reset(now);
  }

  // At most one line per cfg.summaryS, and only when something happened in it (or force).
  void summary(bool force)
  {
    if (force) cadenceReport(true);
    if (!cfg.summaryS) return;
    const uint64_t now = hw.nowUs();
    if (!force && (now - st.windowStartUs < uint64_t(cfg.summaryS) * 1000000 || (!st.windowFlips && !st.windowRefused))) return;
    const uint64_t saved = st.copyUs > st.workUs ? st.copyUs - st.workUs : 0;
    hw.note("flips: %llu in the last %llu s (%llu in all: latch mean %llu us max %llu us; %llu shown again; %llu maps mean %llu us; "
            "%llu cleans mean %llu us; %llu back to the boot framebuffer); refused: format %llu planes %llu size %llu stride %llu "
            "align %llu memory %llu slots %llu clean %llu off %llu; copies avoided %llu, CPU time saved ~%llu ms (copies at %llu us mean "
            "minus %llu ms of flip work); latch timeouts %llu (%llu latched later), underruns %llu; vsync interrupts %llu (%s); state %s",
            (unsigned long long)st.windowFlips, (unsigned long long)((now - st.windowStartUs) / 1000000), (unsigned long long)st.flips,
            (unsigned long long)(st.flips ? st.latchUs / st.flips : 0), (unsigned long long)st.latchMaxUs, (unsigned long long)st.reshows,
            (unsigned long long)st.maps, (unsigned long long)(st.maps ? st.mapUs / st.maps : 0), (unsigned long long)st.cleans,
            (unsigned long long)(st.cleans ? st.cleanUs / st.cleans : 0), (unsigned long long)st.toBoot,
            (unsigned long long)st.refused[kSm8750DpuFlipFormat], (unsigned long long)st.refused[kSm8750DpuFlipPlanes],
            (unsigned long long)st.refused[kSm8750DpuFlipSize], (unsigned long long)st.refused[kSm8750DpuFlipStride],
            (unsigned long long)st.refused[kSm8750DpuFlipAlign], (unsigned long long)st.refused[kSm8750DpuFlipMemory],
            (unsigned long long)st.refused[kSm8750DpuFlipSlots], (unsigned long long)st.refused[kSm8750DpuFlipClean],
            (unsigned long long)st.refused[kSm8750DpuFlipOff], (unsigned long long)(st.flips + st.reshows), (unsigned long long)(saved / 1000),
            (unsigned long long)(st.flips + st.reshows ? st.copyUs / (st.flips + st.reshows) : 0), (unsigned long long)(st.workUs / 1000),
            (unsigned long long)st.latchTimeouts, (unsigned long long)st.lateLatches, (unsigned long long)st.underruns,
            (unsigned long long)hw.irqCount(), hw.irqLive() ? "live" : "polled",
            state == State::ready ? "serving" : state == State::failed ? "off for the boot (copies)" : "not serving");
    st.formatClean([&](auto... args) { hw.note(args...); });
    if (cursorReady)
      hw.note("cursor: flips %llu (only %llu) maps %llu cleans %llu mean %llu us",
              (unsigned long long)st.cursorFlips, (unsigned long long)st.cursorOnlyFlips,
              (unsigned long long)st.cursorMaps, (unsigned long long)st.cursorCleans,
              (unsigned long long)(st.cursorCleans ? st.cursorCleanUs / st.cursorCleans : 0));
    st.windowStartUs = now;
    st.windowFlips = st.windowRefused = 0;
  }

  // ------------------------------------------------------------------------------------------------------- the safety
  // No flip from now on (nothing on the panel to undo): the bring-up ladder's failures and an SMMU fault.
  void fail(const char *why)
  {
    if (state != State::failed) hw.note("B1b off for the boot: %s", why);
    state = State::failed;
    failure = why;
  }
  // An SMMU fault: the boot framebuffer back, then (once latched) the translation as found and the surfaces let go; flips off for
  // the boot. Also the ladder's own failed steps.
  void revert(const char *why)
  {
    hw.note("revert: %s: the pipes back to the boot framebuffer", why);
    fail(why);
    const Target boot{};
    const cursor::Target hide{};
    const Latch l = flushCombined(&boot, cursorReady ? &hide : nullptr);
    if (!l.ok) {
      hw.note("revert: the boot framebuffer did NOT latch (flush %08x after %u us): translation and windows left as they are", l.flush, l.us);
      return;
    }
    slots.shown = slots.pending = -1;
    cursorSlots.shown = cursorSlots.pending = -1;
    const bool restored = smmuStop("revert");
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (!slots.slot[i].key) continue;
      if (!restored) unmap(i);
      hw.surfaceRelease(slots.slot[i].cookie);
      slots.clear(i);
      cleanEpochs[i] = {};
    }
    for (unsigned i = 0; i < smmu::kCursorSlots; ++i) {
      if (!cursorSlots.slot[i].key) continue;
      if (!restored) unmapCursor(i);
      hw.surfaceRelease(cursorSlots.slot[i].cookie);
      cursorSlots.clear(i);
      cursorBackingBytes[i] = 0;
    }
    hw.withIntrLock([&] {
      vblankKeepFrames = 0;
      vblank.disable();
      intrEn = baseEn;
      hw.wr(kMdp + kTopIntrEn, baseEn);
      hw.barrier();
    });
    hw.note("revert: done in %u us: the boot framebuffer on the panel, the translation %s, every window let go; copies from now on", l.us,
            restored ? "back as found" : "left on (identity)");
  }

 private:
  CleanEpoch::Action cleanForFlip(unsigned s, const Sm8750DpuFlipRequest &r, uint64_t bytes, bool producerComplete, bool mapped)
  {
    const smmu::Slot &slot = slots.slot[s];
    const uint64_t *ptes = tables.slotL3(s);
    const bool reportMap = mapped && st.maps <= cfg.detailFlips;
    uint32_t mode = 0;
    CleanPages attrs{};
    const auto verify = [&] {
      const uint64_t start = hw.nowUs();
      mode = hw.surfaceCacheMode(slot.cookie);
      if (reportMap || mode == kSurfaceWriteCombined) attrs = hw.surfaceAttributes(ptes, slot.pages);
      st.cleanCheckUs += hw.nowUs() - start;
      return cleanEligibility(mode, attrs);
    };
    CleanReason reason = CleanReason::eligible;
    if (cfg.forceFullClean) reason = CleanReason::forced;
    else if (!producerComplete) reason = CleanReason::handoff;
    if (reason == CleanReason::eligible) {
      if (cleanEpochs[s].initialized) {
        // Retained, wired slot pages and their pmap cache attributes stay pinned until eviction,
        // rebind, or invalidation; skip the per-flip full-backing page walk on steady-state flips.
        mode = hw.surfaceCacheMode(slot.cookie);
        if (!mode) reason = CleanReason::unknownMode;
        else if (mode != kSurfaceWriteCombined) reason = CleanReason::mode;
      } else {
        reason = verify();
      }
    } else if (reportMap) {
      verify();
    }
    const auto clean = [&](bool wholeBacking) {
      const uint64_t start = hw.nowUs();
      const bool ok = hw.surfaceCleanPhysical(ptes, wholeBacking ? 0 : r.offset, wholeBacking ? backingBytes[s] : bytes);
      st.cleanUs += hw.nowUs() - start;
      if (ok) ++st.cleans;
      else ++st.cleanFailures;
      return ok;
    };
    const auto result = cleanEpochs[s].prepare(reason, clean, verify, [&] { hw.barrier(); });
    if (result.reason != CleanReason::eligible) ++st.cleanReasons[unsigned(result.reason)];
    if (reportMap)
      hw.note("clean map %llu: span %u off %u row %u mode %#x WC/other/unknown %u/%u/%u init %u reason %s",
              static_cast<unsigned long long>(st.maps), unsigned(backingBytes[s]), unsigned(r.offset), unsigned(r.rowBytes), mode,
              attrs.wc, attrs.other, attrs.unknown, result.action == CleanEpoch::Action::initialized, cleanReasonName(result.reason));
    return result.action;
  }

  struct SmmuIo {
    Hw &hw;
    uint32_t rd(uint32_t off) { return hw.smmuRd(off); }
    void wr(uint32_t off, uint32_t v) { hw.smmuWr(off, v); }
    void delayUs(uint32_t us) { hw.delayUs(us); }
  };
  static const char *routeName(Route r)
  {
    return r == Route::bankOff ? "bank-off" : r == Route::bankOn ? "bank-on" : r == Route::bypass ? "bypass" : r == Route::none ? "none"
           : r == Route::unread ? "unread" : r == Route::fault ? "fault" : r == Route::bankUnread ? "bank unread" : "other";
  }
};

}  // namespace flip
}  // namespace sm8750dpu
