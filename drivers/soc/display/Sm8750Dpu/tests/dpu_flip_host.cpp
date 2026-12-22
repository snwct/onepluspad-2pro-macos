// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Sm8750Dpu's B1b (DpuSmmu.h, DpuFlip.h) against models:
//   - RAM: the table buffer as the CPU writes it and as DRAM holds it; only cleaned 64-byte lines reach DRAM, and the SMMU walks DRAM;
//   - the SMMU: global pages, the DPU's bank 2 (SCTLR/TTBR0/TCR/TCR2/MAIR/FSR/RESUME, TLBIALL/TLBSYNC/TLBSTATUS), a TLB that only
//     TLBIALL empties, the walk of the bank's registers (SEP other than 7 faults every IOVA with bit 31 set, as on SM8550), faults
//     into FSR/FAR/FSYNR0; and a record of every write (the stream's group, S2CR, CBAR, CBA2R must never be written);
//   - the DPU: pipes with shadow and latched registers, CTL_FLUSH pending until the next frame start, TOP INTR EN/STATUS/CLEAR (the
//     status latches with its enable off), MDSS HW_INTR_STATUS, the INTF1 frame counter, and each frame's fetch of every rect's first
//     and last pixel through the SMMU (a fault is an underrun);
//   - time: a simulated clock with a frame every 8333 us; the vsync interrupt (when live) runs the SPI handler at a frame start.
// The tests: the table layout and its descriptors (stage 1 and 2), the window mapping and its guard, the bank plan for every route
// and bank kind, the in-place enable and its undo (readback refusals, a stuck TLB sync, a fault during the watch), the take-over of
// a bank the boot loader translates, the four ladder steps, the flip service (windows, LRU, TLB invalidation, refusals, the clean
// policy, the alpha bit, multirect), the safety reverts (missed latch, fault, underrun, the watch), the interrupt (service, misses),
// the rate-limited summary.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_flip_host.cpp -o /tmp/dpu_flip_host && /tmp/dpu_flip_host
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>
#include "DpuFlip.h"
#include "prepare_model.h"

using namespace sm8750dpu;
using namespace sm8750dpu::flip;
namespace sm = sm8750dpu::smmu;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// --------------------------------------------------------------------------------------------------------------- RAM
namespace sm8750dpu::smmu {
uint64_t dramEnd() { return 0xb00000000ULL; }
bool managedPage(uint64_t pa) { return pa >= 0x880000000ULL && pa < dramEnd(); }
}

struct Ram {
  std::vector<uint64_t> cpu, dram;   // the table buffer
  uint64_t pa = 0x8c1000000ull;
  unsigned cleans = 0;
  void alloc(size_t words)
  {
    cpu.assign(words, 0x5a5a5a5a5a5a5a5aull);   // garbage until written
    dram.assign(words, 0xa5a5a5a5a5a5a5a5ull);
  }
  bool contains(uint64_t a) const { return a >= pa && a < pa + dram.size() * 8; }
  void clean(const void *p, size_t n)
  {
    ++cleans;
    const size_t off = size_t(static_cast<const uint8_t *>(p) - reinterpret_cast<const uint8_t *>(cpu.data()));
    const size_t first = off / 64 * 8, last = (off + n + 63) / 64 * 8;
    for (size_t i = first; i < last && i < cpu.size(); ++i) dram[i] = cpu[i];
  }
  uint64_t load64(uint64_t a) const { return contains(a) ? dram[(a - pa) / 8] : 0; }
  bool coherent() const { return cpu == dram; }
};

// The boot loader's own tables (for a bank with translation on): another memory, walked through Load64.
struct BootTables {
  std::map<uint64_t, uint64_t> mem;
  uint64_t load64(uint64_t a) const
  {
    auto it = mem.find(a);
    return it == mem.end() ? 0 : it->second;
  }
};

// -------------------------------------------------------------------------------------------------------------- the SMMU
struct SmmuModel {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  std::map<uint64_t, uint64_t> tlb;   // 4 KiB IOVA page -> PA page
  Ram *ram = nullptr;
  BootTables *boot = nullptr;
  unsigned pages = 128, bank = 2;
  unsigned syncBusy = 2, syncLeft = 0;
  bool syncStuck = false, ignoreTtbr = false, ignoreSctlrM = false, walkFromLevel0 = false;
  unsigned faultAfter = 0;            // > 0: the n-th translation from now on faults
  unsigned translations = 0;
  uint32_t cb() const { return (pages + bank) * 4096; }
  explicit SmmuModel(uint32_t sctlr = 0xe0)
  {
    regs[0x20] = 0x6000007f;               // S1TS, S2TS, 127 groups
    regs[0x24] = 0x60000053;               // 128 pages, 83 banks
    regs[0x28] = 0x00001055;               // PTFS 4 KiB, OAS 48, IAS 48
    regs[0x800 + 4 * 1] = 0x80000060;      // UFS
    regs[0xc00 + 4 * 1] = 0x00000052;
    regs[0x800 + 4 * 5] = 0x80020800;      // 0x800 mask 2
    regs[0xc00 + 4 * 5] = 0x00000002;      // translate, bank 2
    regs[0x1000 + 4 * 2] = 0x0001f000;     // stage 1, stage 2 bypass
    regs[0x1800 + 4 * 2] = 0x1;            // VA64
    regs[cb()] = sctlr;
    regs[cb() + sm::kTcr] = 0x80000000;    // whatever the boot loader left
    regs[cb() + sm::kTcr2] = 0x00000000;
    regs[cb() + sm::kTtbr0Lo] = 0x12345000;
    regs[cb() + sm::kTtbr0Hi] = 0x00030000;   // ASID 3
    regs[cb() + sm::kMair0] = 0x0000ff44;
  }
  uint32_t rd(uint32_t off)
  {
    if (off == cb() + sm::kTlbStatus) {
      if (syncStuck) return 1;
      if (syncLeft) {
        --syncLeft;
        return 1;
      }
      return 0;
    }
    auto it = regs.find(off);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint32_t off, uint32_t v)
  {
    writes.push_back({off, v});
    if (off == cb() + sm::kFsr) {
      regs[off] &= ~v;
      return;
    }
    if (off == cb() + sm::kTlbiAll) {
      tlb.clear();
      return;
    }
    if (off == cb() + sm::kTlbSync) {
      syncLeft = syncBusy;
      return;
    }
    if (off == cb() + sm::kResume) {
      regs[cb() + sm::kFsr] &= ~sm::kFsrSs;
      return;
    }
    if (ignoreTtbr && (off == cb() + sm::kTtbr0Lo || off == cb() + sm::kTtbr0Hi)) return;
    if (ignoreSctlrM && off == cb() + sm::kSctlr) v &= ~1u;
    regs[off] = v;
  }
  bool onlyBankWrites() const
  {
    for (auto &w : writes)
      if (w.first < cb() || w.first >= cb() + 4096) return false;
    return true;
  }
  void fault(uint32_t iova, unsigned level, uint32_t bit)
  {
    uint32_t &fsr = regs[cb() + sm::kFsr];
    if (fsr & sm::kFsrFaults) {   // the first fault's syndrome stays; MULTI says there were more
      fsr |= 1u << 31;
      return;
    }
    fsr |= bit;
    regs[cb() + sm::kFarLo] = iova;
    regs[cb() + sm::kFarHi] = 0;
    regs[cb() + sm::kFsynr0] = level;
  }
  // A DPU read of one IOVA. False: a fault (recorded).
  bool translate(uint32_t iova, uint64_t *pa)
  {
    ++translations;
    if (!(rd(cb()) & 1u)) {
      *pa = iova;
      return true;
    }
    if (faultAfter && !--faultAfter) {
      fault(iova, 3, 1u << 1);
      return false;
    }
    auto hit = tlb.find(iova >> 12);
    if (hit != tlb.end()) {
      *pa = hit->second << 12 | (iova & 0xfffu);
      return true;
    }
    const uint32_t tcr2 = rd(cb() + sm::kTcr2), cbar = rd(0x1000 + 4 * bank);
    if (((cbar >> 16) & 3u) == 1 && ((tcr2 >> 15) & 7u) != 7 && (iova & 0x80000000u)) {   // SEP below bit 31: out of TTBR0's range
      fault(iova, 0, 1u << 1);
      return false;
    }
    SmmuBank b{};
    b.tcr = rd(cb() + sm::kTcr);
    if (walkFromLevel0) b.tcr = (b.tcr & ~0x3fu) | 16;   // as if the walk started at level 0
    b.ttbr0lo = rd(cb() + sm::kTtbr0Lo);
    b.ttbr0hi = rd(cb() + sm::kTtbr0Hi);
    const Walk w = walk(b, iova, [&](uint64_t a) { return ram && ram->contains(a) ? ram->load64(a) : boot ? boot->load64(a) : 0; });
    if (!w.ok) {
      fault(iova, w.level, 1u << 1);
      return false;
    }
    if (!(w.desc[w.loads - 1] & sm::kAf)) {
      fault(iova, w.level, 1u << 2);
      return false;
    }
    tlb[iova >> 12] = w.pa >> 12;
    *pa = w.pa;
    return true;
  }
};

// --------------------------------------------------------------------------------------------------------------- the DPU
struct DpuModel {
  std::map<uint64_t, uint32_t> regs, active;
  std::vector<std::pair<uint64_t, uint32_t>> writes;
  uint32_t pendingFlush = 0, status = 0, en = 0, frameCount = 1000, mdssOther = 0;
  bool latchNever = false, rawLatch = true, underrunNext = false;
  uint32_t ubwcErrNext = 0;
  unsigned flushWrites = 0;
  unsigned refusedStores = 0;
  SmmuModel *smmu = nullptr;
  std::vector<uint64_t> lastFetch;          // the PAs of the last frame's fetches (first and last pixel of every rect)
  std::vector<uint32_t> fetchIova;
  static constexpr uint64_t kFlush = kMdp + kCtlBase + kCtlFlush;
  uint32_t rd(uint64_t pa)
  {
    if (pa == kFlush) return pendingFlush;
    if (pa == kMdp + kTopIntrStatus) return status;
    if (pa == kMdp + kTopIntrEn) return en;
    if (pa == kMdss + kMdssIntrStatus) return ((status & en) ? kMdssIntrMdp : 0) | mdssOther;
    if (pa == kMdp + kIntfBase + kIntfStride + kIntfFrameCount) return frameCount;
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    const bool allowMdss = ubwc::isMdssUbwcReg(pa, kMdss);
    if ((pa & 3u) || (!allowMdss && (pa < kMdp || pa > kMdp + kMdpBytes - 4))) {
      ++refusedStores;
      return;
    }
    writes.push_back({pa, v});
    if (pa == kFlush) {
      pendingFlush |= v;
      ++flushWrites;
      return;
    }
    if (pa == kMdp + kTopIntrClear) {
      status &= ~v;
      return;
    }
    if (pa == kMdp + kTopIntrEn) {
      en = v;
      return;
    }
    for (unsigned i = 0; i < kPipeCount; ++i) {
      if (pa == kMdp + kPipes[i].base + kUbwcError && (v & ubwc::kErrorClearBit)) {
        regs[pa] = (regs[pa] & ~ubwc::kErrorStatusMask) | (v & ubwc::kErrorClearBit);
        return;
      }
    }
    regs[pa] = v;
  }
  void latchPipe(unsigned i)
  {
    const uint64_t b = kMdp + kPipes[i].base;
    for (uint32_t off : {kSrc0Addr, kSrc1Addr, kSrc2Addr, kYStride0, kYStride1, kSrcFormat, kSrcFormatRec1, kUnpack, kOpMode,
                         kUbwcStatic, kFetchConfig, kCdpCntl, kCreqLut0, kCreqLut1,
                         kSrcXy, kSrcXyRec1, kSrcSize, kSrcSizeRec1, kOutSize, kOutXy, kMultirect})
      active[b + off] = rd(b + off);
  }
  uint32_t act(unsigned pipe, uint32_t off) { return active[kMdp + kPipes[pipe].base + off]; }
  void fetch()
  {
    lastFetch.clear();
    fetchIova.clear();
    const uint32_t pipeAct = rd(kMdp + kCtlBase + kCtlPipeActive);
    for (unsigned i = 0; i < kPipeCount; ++i) {
      if (!((pipeAct >> kPipes[i].activeBit) & 1u)) continue;
      if (!act(i, kSrcSize) || !act(i, kSrc0Addr)) continue;
      if ((act(i, kSrcFormat) & ubwc::kSrcFormatFrameMask) == ubwc::kSrcFormatUbwc) {
        const uint32_t pxBase = act(i, kSrc0Addr), flBase = act(i, kSrc2Addr);
        const ubwc::Layout ul = ubwc::layoutBgra8(kPanelWidth, kPanelHeight);
        for (uint32_t iova : {flBase, flBase + ul.pixelOffset - 1u, pxBase, pxBase + ul.pixelSize - 1u}) {
          uint64_t pa = 0;
          fetchIova.push_back(iova);
          if (!smmu || smmu->translate(iova, &pa)) lastFetch.push_back(pa);
          else status |= 1u << 26;
        }
        continue;
      }
      const bool two = act(i, kMultirect) & 1u;
      for (unsigned r = 0; r < (two ? 2u : 1u); ++r) {
        const uint32_t addr = act(i, r ? kSrc1Addr : kSrc0Addr), xy = act(i, r ? kSrcXyRec1 : kSrcXy),
                       size = act(i, r ? kSrcSizeRec1 : kSrcSize);
        const uint32_t stride = r ? act(i, kYStride0) >> 16 : act(i, kYStride0) & 0xffffu;
        const uint32_t x = xy & 0xffffu, y = xy >> 16, w = size & 0xffffu, h = size >> 16;
        const uint32_t first = addr + y * stride + x * 4, last = addr + (y + h - 1) * stride + (x + w) * 4 - 1;
        for (uint32_t iova : {first, last}) {
          uint64_t pa = 0;
          fetchIova.push_back(iova);
          if (!smmu || smmu->translate(iova, &pa)) lastFetch.push_back(pa);
          else status |= 1u << 26;   // a fetch error: an underrun
        }
      }
    }
  }
  void frame()
  {
    ++frameCount;
    if (pendingFlush && !latchNever) {
      for (unsigned i = 0; i < kPipeCount; ++i)
        if ((pendingFlush >> kPipes[i].flushBit) & 1u) latchPipe(i);
      pendingFlush = 0;
    }
    if (rawLatch || (en & (1u << 27))) status |= 1u << 27;
    if (rawLatch || (en & (1u << 29))) status |= 1u << 29;
    fetch();
    if (underrunNext) {
      status |= 1u << 26;
      underrunNext = false;
    }
    if (ubwcErrNext) {
      regs[kMdp + kPipes[1].base + kUbwcError] |= ubwcErrNext;
      ubwcErrNext = 0;
    }
  }
  std::set<uint64_t> written() const
  {
    std::set<uint64_t> s;
    for (auto &w : writes) s.insert(w.first);
    return s;
  }
};

// The modelled boot-loader state (dpu_host.cpp's): VIG0 left half, VIG1 right half by SRC_XY, 'BGRA' with alpha, CTL0 video on
// INTF1+INTF2, LM0/LM1, DSC, 120 Hz; the clocks on. variant 1: VIG1 by its address (+6784) instead of SRC_XY; 2: one DMA0 pipe,
// multirect, rect 1 at +6784.
static void bootState(DpuModel &d, int variant = 0)
{
  auto set = [&](uint64_t pa, uint32_t v) { d.regs[pa] = v; };
  set(kGcc + kGccDispAhb, 1);
  set(kDispCc + kCcMdssGdsc, 0x80000000);
  set(kDispCc + kCcAhb, 1);
  set(kDispCc + kCcMdp, 1);
  const uint64_t c = kMdp + kCtlBase;
  set(c + kCtlTop, 0xf0000000);
  set(c + kCtlIntfActive, 0x6);
  set(c + kCtlIntfMaster, 0x2);
  set(c + kCtlLayerActive, 0x3);
  set(c + kCtlDscActive, 0x3);
  for (unsigned l = 0; l < kLmCount; ++l)
    for (unsigned st = 0; st < kLmStages; ++st) set(kMdp + kLmBase + kLmStride * l + lmStage(st) + kLmFgSrcSel, 0xc0c0);
  if (variant == 2) {
    const uint64_t b = kMdp + kPipes[4].base;   // DMA0
    set(b + kSrcSize, 2400u << 16 | 1696);
    set(b + kSrcSizeRec1, 2400u << 16 | 1696);
    set(b + kOutSize, 2400u << 16 | 1696);
    set(b + kSrc0Addr, uint32_t(kSplash));
    set(b + kSrc1Addr, uint32_t(kSplash) + 6784);
    set(b + kYStride0, kSplashStride << 16 | kSplashStride);
    set(b + kSrcFormat, 0x000236ff);
    set(b + kSrcFormatRec1, 0x000236ff);
    set(b + kUnpack, 0x03020001);
    set(b + kUnpackRec1, 0x03020001);
    set(b + kMultirect, 1);
    set(c + kCtlPipeActive, 1u << 0);
    set(c + kCtlFetchActive, 1u << 0);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc000);                 // DMA0 rect 0
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc010);     // DMA0 rect 1
  } else if (variant == 3) {
    set(c + kCtlLayerActive, 0xf);
    for (unsigned v = 0; v < 4; ++v) {
      const uint64_t b = kMdp + kPipes[v].base;
      set(b + 0xa00, scale::kQseed4Version);
      set(b + kSrcSize, kPanelHeight << 16 | (kPanelWidth / 4));
      set(b + kOutSize, kPanelHeight << 16 | (kPanelWidth / 4));
      set(b + kSrcXy, v * (kPanelWidth / 4));
      set(b + kSrc0Addr, uint32_t(kSplash));
      set(b + kYStride0, kSplashStride);
      set(b + kSrcFormat, 0x000237ff);
      set(b + kUnpack, 0x03020001);
      set(b + kUbwcStatic, 0xc0000101u);
      set(b + kFetchConfig, 0x00000087u);
      set(b + kQosCtrl, 0x00000001u);
      set(b + kCdpCntl, 0x00000009u);
      set(b + kCreqLut0, 0x22335777u);
      set(b + kCreqLut1, 0x00112222u);
      set(kMdp + kLmBase + kLmStride * v + lmStage(0) + kLmFgSrcSel, 0xc040u | v);
      set(kMdp + kLmBase + kLmStride * v + kLmOutSize, kPanelHeight << 16 | (kPanelWidth / 4));
      set(kMdp + kLmBase + kLmStride * v + kLmOpMode, (v & 1) ? 0x80000000u : 0u);
    }
    set(c + kCtlPipeActive, 0xfu << 16);
    set(c + kCtlFetchActive, 0xfu << 16);
  } else {
    for (unsigned v = 0; v < 2; ++v) {
      const uint64_t b = kMdp + kPipes[v].base;
      set(b + kSrcSize, 2400u << 16 | 1696);
      set(b + kOutSize, 2400u << 16 | 1696);
      set(b + kSrcXy, v && variant == 0 ? 1696 : 0);
      set(b + kSrc0Addr, uint32_t(kSplash) + (v && variant == 1 ? 6784 : 0));
      set(b + kYStride0, kSplashStride);
      set(b + kSrcFormat, 0x000237ff);
      set(b + kUnpack, 0x03020001);
    }
    set(c + kCtlPipeActive, 1u << 16 | 1u << 17);
    set(c + kCtlFetchActive, 1u << 16 | 1u << 17);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc040);
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc041);
  }
  if (variant != 3) {
    set(kMdp + kLmBase + kLmOutSize, 2400u << 16 | 1696);
    set(kMdp + kLmBase + kLmStride + kLmOutSize, 2400u << 16 | 1696);
    set(kMdp + kLmBase + kLmStride + kLmOpMode, 0x80000000);
  }
  for (unsigned i = 1; i <= 2; ++i) {
    const uint64_t b = kMdp + kIntfBase + kIntfStride * i;
    const unsigned htotal = 576, vtotal = 2310;
    set(b + kIntfEn, 1);
    set(b + kIntfHsyncCtl, htotal << 16 | 16);
    set(b + kIntfVsyncPeriod, vtotal * htotal);
    set(b + kIntfVsyncWidth, 2 * htotal);
    set(b + kIntfDispVStart, 106 * htotal);
    set(b + kIntfDispVEnd, (vtotal - 68) * htotal - 1);
    set(b + kIntfDispHctl, (htotal - 117 - 1) << 16 | 32);
    set(b + kIntfConfig2, 0x1011);
    set(b + kIntfCountEn, 3);
  }
  for (unsigned i = 0; i < kPipeCount; ++i) d.latchPipe(i);
}

// ----------------------------------------------------------------------------------------------------------- the surfaces
struct FakeSurface {
  std::vector<uint64_t> pages;   // 4 KiB pages of its memory
  uint64_t length = 0;
  int refs = 0;
  bool cleanable = true, mapFails = false;
  uint32_t cacheMode = 0;
  unsigned cleans = 0;
  PrepareModel md;   // its memory descriptor's prepares (XNU's read-only rule)
  // 16 KiB pages from base, every fourth 16 KiB page skipped (not contiguous)
  FakeSurface(uint64_t base, uint64_t bytes)
  {
    length = bytes;
    uint64_t pa = base;
    for (uint64_t off = 0; off < bytes; off += 4096) {
      pages.push_back(pa);
      pa += 4096;
      if ((off / 4096) % 4 == 3) pa += 16384 * ((off / 16384) % 4 == 3 ? 1 : 0);
    }
  }
};
struct Cookie {
  FakeSurface *s;
  bool prepared;
};

// ---------------------------------------------------------------------------------------------------------- the Hw model
struct HostHw {
  DpuModel &dpu;
  SmmuModel &smmu;
  Ram &ram;
  uint64_t now = 0, nextFrame = 8333;
  bool irq = true, deliver = true, irqDead = false;
  unsigned misses = 0, handled = 0, strays = 0;
  uint32_t gen = 0, armed = 0, sticky = 0;
  uint64_t vsyncAbs = 0, vsyncSeq = 0;
  std::function<bool()> onVsyncIrq;
  std::vector<std::string> notes;
  bool verbose = false, allocFails = false;
  FakeSurface testBuf{0x900000000ull, 2400ull * 13568};
  int liveCookies = 0;
  unsigned readOnlyPrepares = 0;
  uint64_t nonWcPage = 0, failCleanBytes = 0;
  std::vector<std::string> cleanEvents;
  bool traceClean = false;
  HostHw(DpuModel &d, SmmuModel &s, Ram &r) : dpu(d), smmu(s), ram(r) {}

  uint32_t rd(uint64_t pa) { return dpu.rd(pa); }
  void wr(uint64_t pa, uint32_t v)
  {
    if (traceClean && v && pa == DpuModel::kFlush) cleanEvents.emplace_back("flush");
    dpu.wr(pa, v);
  }
  void barrier() { if (traceClean) cleanEvents.emplace_back("barrier"); }
  uint32_t smmuRd(uint32_t off) { return smmu.rd(off); }
  void smmuWr(uint32_t off, uint32_t v) { smmu.wr(off, v); }
  uint64_t lastVsyncAbs() const { return vsyncAbs; }
  uint64_t lastVsyncSeq() const { return vsyncSeq; }
  template <class Fn>
  void withIntrLock(Fn &&fn) { fn(); }
  uint64_t nowUs() { return now; }
  void tick()   // one frame start: the DPU, then the interrupt when live
  {
    now = nextFrame;
    nextFrame += 8333;
    dpu.frame();
    if (irqLive() && deliver && (dpu.rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) {
      const uint32_t bits = serviceIrq([&](uint64_t pa) { return dpu.rd(pa); }, [&](uint64_t pa, uint32_t v) { dpu.wr(pa, v); });
      if (bits) {
        sticky |= bits;
        ++handled;
        ++gen;
        if (bits & kVsyncIntf1) {
          ++vsyncSeq;
          vsyncAbs = now * 24;   // 24 MHz mach absolute ticks in host model
          if (onVsyncIrq && onVsyncIrq()) {
            dpu.wr(kMdp + kTopIntrEn, dpu.rd(kMdp + kTopIntrEn) & ~kVsyncIntf1);
          }
        }
      } else {
        ++strays;
      }
    }
  }
  void advance(uint64_t us)
  {
    const uint64_t target = now + us;
    while (nextFrame <= target) tick();
    now = target;
  }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  void vsyncArm() { armed = gen; }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      advance(us < 1000 ? us : 1000);
      return false;
    }
    const uint64_t target = now + us;
    while (nextFrame <= target) {
      tick();
      if (gen != armed) {
        armed = gen;
        return true;
      }
    }
    now = target;
    return false;
  }
  bool attached = false;
  void attachIrq() { attached = irq; }
  bool irqLive() const { return attached && !irqDead; }
  void irqMiss()
  {
    if (++misses >= 3) irqDead = true;
  }
  void irqDelivered() { misses = 0; }
  uint64_t irqCount() const { return handled + strays; }
  uint32_t takeIrqBits()
  {
    const uint32_t b = sticky;
    sticky = 0;
    return b;
  }
  void clean(const void *p, size_t n) { ram.clean(p, n); }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (allocFails) return false;
    ram.alloc(size_t(sm::kTablePages) * 512);
    *cpu = ram.cpu.data();
    *pa = ram.pa;
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    *pa = 0x8c2000000ull;
    return true;
  }
  uint64_t surfaceLength(const Sm8750DpuFlipRequest &r) { return static_cast<FakeSurface *>(r.surface)->length; }
  bool surfaceMap(const Sm8750DpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
  {
    FakeSurface *f = static_cast<FakeSurface *>(r.surface);
    if (f->mapFails || f->pages.size() > max) {
      *why = "the model refuses";
      return false;
    }
    const Sm8750Prepared how = f->md.prepareShared();   // as DpuFlip.cpp's KernelHw::surfaceMap
    if (how == sm8750PrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == sm8750PrepareReadOnly) ++readOnlyPrepares;
    for (size_t i = 0; i < f->pages.size(); ++i) pages[i] = f->pages[i];
    *count = unsigned(f->pages.size());
    *cookie = new Cookie{f, true};
    ++f->refs;
    ++liveCookies;
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie) { return static_cast<Cookie *>(cookie)->s->cacheMode; }
  CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    if (traceClean) cleanEvents.emplace_back("check");
    advance(10);
    return cachePages(count, [&](unsigned i) { return pages[i] & sm::kOutMask; },
                      [&](uint64_t pa, unsigned &attr) { attr = pa == nonWcPage ? 0 : 1; return true; }, 1, 1);
  }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t, uint64_t bytes)
  {
    if (traceClean) cleanEvents.emplace_back("clean");
    advance(100);
    barrier();
    return failCleanBytes != bytes && failCleanBytes != UINT64_MAX;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (c->prepared) c->s->md.complete();
    --c->s->refs;
    --liveCookies;
    delete c;
  }
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    if (testBuf.pages.size() > max) return false;
    for (size_t i = 0; i < testBuf.pages.size(); ++i) pages[i] = testBuf.pages[i];
    *count = unsigned(testBuf.pages.size());
    *cookie = new Cookie{&testBuf, false};
    ++testBuf.refs;
    ++liveCookies;
    return true;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    notes.push_back(line);
    if (verbose) std::printf("Sm8750Dpu: %s\n", line);
  }
  bool said(const char *needle) const
  {
    for (auto &n : notes)
      if (n.find(needle) != std::string::npos) return true;
    return false;
  }
};

// One whole rig: models, the survey of them, the engine.
struct Rig {
  Ram ram;
  SmmuModel smmu;
  DpuModel dpu;
  HostHw hw{dpu, smmu, ram};
  Survey s;
  SmmuSurvey m;
  Flipper<HostHw> f{hw};
  std::vector<uint64_t> pageList = std::vector<uint64_t>(sm::kSlotPages);
  explicit Rig(int variant = 0, uint32_t sctlr = 0xe0) : smmu(sctlr)
  {
    f.pages = pageList.data();
    smmu.ram = &ram;
    dpu.smmu = &smmu;
    bootState(dpu, variant);
    survey(s, [&](uint64_t pa) { return dpu.rd(pa); });
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    smmu.writes.clear();
    dpu.writes.clear();
    f.cfg.holdMs = 100;
    f.cfg.minuteMs = 1000;
  }
  bool ready(bool identity = false)
  {
    f.cfg.level = 4;
    return f.ladder(s, m, identity) && f.state == State::ready;
  }
};

static Sm8750DpuFlipRequest req(FakeSurface *surface, uint64_t row = 13568, uint32_t format = kFourccBgra)
{
  Sm8750DpuFlipRequest r{};
  r.size = sizeof r;
  r.version = kSm8750DpuFlipVersion;
  r.surface = surface;
  r.memory = surface ? &surface->length : nullptr;   // any stable pointer per surface
  r.rowBytes = row;
  r.width = 3392;
  r.height = 2400;
  r.format = format;
  r.copyUs = 39000;
  return r;
}

// ----------------------------------------------------------------------------------------------------------------- tests
static void testTables()
{
  for (sm::Stage stage : {sm::Stage::s1, sm::Stage::s2}) {
    Ram ram;
    ram.alloc(size_t(sm::kTablePages) * 512);
    sm::Tables t;
    t.cpu = ram.cpu.data();
    t.pa = ram.pa;
    t.stage = stage;
    sm::buildTables(t, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent());
    Walk w = sm::lookup(t, uint32_t(kSplash) + 0x1234);
    CHECK(w.ok && w.pa == kSplash + 0x1234 && w.level == 1);
    CHECK(sm::lookup(t, 0x80000000u).ok && sm::lookup(t, 0x80000000u).pa == 0x80000000u);
    CHECK(sm::lookup(t, 0xffffffffu).ok && sm::lookup(t, 0xffffffffu).pa == 0xffffffffu);
    CHECK(!sm::lookup(t, 0x1000).ok);                     // nothing below the windows
    CHECK(!sm::lookup(t, sm::kWindowBase).ok);            // windows empty
    CHECK(!sm::lookup(t, 0x40000000).ok);                 // 1-2 GiB unmapped
    const uint64_t l1_3 = t.page(sm::kL1Page)[3];
    CHECK((l1_3 & sm::kAf) && sm::descWritable(stage, l1_3) && (l1_3 & 3u) == 1u && (l1_3 & sm::kXn));
    if (stage == sm::Stage::s1) CHECK(((l1_3 >> 2) & 7u) == 0 && ((l1_3 >> 6) & 3u) == 1);   // AttrIndx 0, AP 01
    else CHECK(((l1_3 >> 2) & 0xfu) == 5 && ((l1_3 >> 6) & 3u) == 3);                    // MemAttr NC, S2AP RW
    // A surface in slot 1: 16 KiB pages, not contiguous.
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    const char *why = nullptr;
    CHECK(sm::mapSlot(t, 1, a.pages.data(), unsigned(a.pages.size()), 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
    CHECK(ram.coherent());
    bool all = true;
    for (size_t i = 0; i < a.pages.size(); i += 97) {
      const Walk p = sm::lookup(t, sm::slotIova(1) + uint32_t(i) * 4096 + 8);
      all &= p.ok && p.pa == a.pages[i] + 8 && p.level == 3 && !sm::descWritable(stage, p.desc[2]);
    }
    CHECK(all);
    const uint32_t end = sm::slotIova(1) + uint32_t(a.pages.size()) * 4096;
    CHECK(sm::lookup(t, end).ok && sm::lookup(t, end).pa == 0x8c2000000ull);                       // the guard
    CHECK(sm::lookup(t, end + 3 * 4096).ok && sm::lookup(t, end + 3 * 4096).pa == 0x8c2003000ull);
    CHECK(!sm::lookup(t, end + 4 * 4096).ok);
    CHECK(!sm::lookup(t, sm::slotIova(0)).ok && !sm::lookup(t, sm::slotIova(2)).ok);
    // A table write without a clean is not seen by the walker's memory.
    t.slotL3(2)[0] = sm::pageDesc(stage, 0x8d0000000ull, false);
    CHECK(!ram.coherent());
    ram.clean(t.slotL3(2), 8);
    sm::unmapSlot(t, 1, [&](const void *p, size_t n) { ram.clean(p, n); });
    sm::unmapSlot(t, 2, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent() && !sm::lookup(t, sm::slotIova(1)).ok);
    // Refusals: outside XNU's RAM, unaligned, too many, a bad guard.
    uint64_t bad[2] = {0x80000000ull, 0x8d0000000ull};
    CHECK(!sm::mapSlot(t, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    bad[0] = 0x8d0000800ull;
    CHECK(!sm::mapSlot(t, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    std::vector<uint64_t> many(sm::kSlotPages, 0x8d0000000ull);
    CHECK(!sm::mapSlot(t, 0, many.data(), sm::kSlotPages - sm::kGuardPages + 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, 0, many.data(), UINT32_MAX, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(sm::mapSlot(t, 0, many.data(), sm::kSlotPages - sm::kGuardPages, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, 0, many.data(), 4, 0x8c2001000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSlots, many.data(), 4, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    // Verify the highest cursor slot (slot 15) translates both data and guard pages cleanly and out-of-range rejects.
    const uint64_t curPages[2] = {0x8e0000000ull, 0x8e0001000ull};
    CHECK(sm::mapCursorSlot(t, sm::kCursorSlots - 1, curPages, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    const Walk c0 = sm::lookup(t, sm::cursorSlotIova(sm::kCursorSlots - 1));
    const Walk c1 = sm::lookup(t, sm::cursorSlotIova(sm::kCursorSlots - 1) + 4096u);
    const Walk cg = sm::lookup(t, sm::cursorSlotIova(sm::kCursorSlots - 1) + 8192u);
    CHECK(c0.ok && c0.pa == 0x8e0000000ull && c1.ok && c1.pa == 0x8e0001000ull && cg.ok && cg.pa == 0x8c2000000ull);
    CHECK(!sm::mapCursorSlot(t, sm::kCursorSlots, curPages, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
  }
  CHECK(sm::kTablePages == 146 && sm::slotIova(3) == 0x1c000000u && sm::kSlotPages == 16384);
  CHECK(sm::kCursorSlots == 16 && sm::cursorSlotIova(0) == 0x20000000u && sm::cursorSlotIova(1) == 0x20200000u &&
        sm::cursorSlotIova(15) == 0x21e00000u && sm::kCursorSlotPages == 512);
  CHECK(sm::kTcrS1 == 0x00800020u && sm::tcr2S1(5) == 0x00038005u && sm::tcrS2(5) == 0x00050060u);
}

static void testSlotClockWrap()
{
  sm::Slots windows;
  int keys[sm::kSlots] = {};
  windows.clock = UINT64_MAX - 2;
  for (unsigned i = 0; i < sm::kSlots; ++i)
    windows.take(i, &keys[i], &keys[i], nullptr, 1);
  windows.shown = 3;
  windows.pending = 1;
  CHECK(windows.clock == 1 && windows.victim() == 0);
  CHECK(windows.find(&keys[0], &keys[0]) == 0 && windows.victim() == 2);
}

static void testPlan()
{
  {   // the expected case: bank off, stage 1, VA64
    SmmuModel smmu(0xe0);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.route == Route::bankOff && p.stage == sm::Stage::s1 && p.bank == 2 && p.group == 5 && p.cb == (128 + 2) * 4096u);
    CHECK(p.pasize == 5);
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00001005, false).ok);            // OAS 32 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001015, false).pasize == 1);    // OAS 36 bits: XNU's RAM ends at 48 GiB
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001025, false).pasize == 2);    // OAS 40 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001075, false).pasize == 5);    // above 48: 48
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00000055, false).ok);            // no 4 KiB AArch64 tables
    CHECK(!sm::planBank(m, 0x2000007f, smmu.rd(0x28), false).ok);            // no stage 1
    const sm::BankRegs found{0xe0, 0, 0x12345000, 0x00030000, 0x80000000, 0xff44, 0};
    const sm::BankRegs w = sm::wantRegs(p, found, 0x8c1000000ull);
    CHECK(w.ttbr0lo == 0xc1000000u && w.ttbr0hi == 0x00030008u && w.tcr == 0x00800020u && w.tcr2 == 0x00038005u && w.mair0 == 0x44);
    CHECK(w.sctlr == 0x61);   // 0xe0 without CFCFG, with M, CFRE, CFIE: sheng's 0x61
  }
  {   // translation on: only with the boot loader's tables verified
    SmmuModel smmu(0x1e5);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true);
    CHECK(p.ok && p.route == Route::bankOn);
    CHECK(sm::wantRegs(p, sm::BankRegs{0x1e5, 0, 0, 0, 0, 0, 0}, 0x8c1000000ull).sctlr == 0x165);   // CFCFG off, M CFRE CFIE on
  }
  {   // bypass, none, fault, level 1: refused
    SmmuModel smmu(0);
    smmu.regs[0xc00 + 4 * 5] = 0x00010000;
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[0x800 + 4 * 5] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    SmmuModel s1(0xe0);
    m = surveySmmu(1, [&](uint32_t off) { return s1.rd(off); });
    CHECK(!sm::planBank(m, s1.rd(0x20), s1.rd(0x28), true).ok);
  }
  {   // stage 2 alone, off: ours, the stage 2 format; stage 2 on, nested, stage-2-fault and AArch32 banks: refused
    SmmuModel smmu(0);
    smmu.regs[0x1000 + 4 * 2] = 0x00000005;   // type 0, VMID 5
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.stage == sm::Stage::s2 && route(m) == Route::other);
    CHECK(sm::wantRegs(p, sm::BankRegs{}, 0x8c1000000ull).tcr == 0x00050060u);
    smmu.regs[smmu.cb()] = 1;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[smmu.cb()] = 0;
    for (uint32_t type : {2u, 3u}) {
      smmu.regs[0x1000 + 4 * 2] = type << 16;
      m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
      CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    }
    smmu.regs[0x1000 + 4 * 2] = 0x0001f000;
    smmu.regs[0x1800 + 4 * 2] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
  }
}

struct Io {
  SmmuModel &m;
  HostHw *hw = nullptr;
  uint32_t rd(uint32_t off) { return m.rd(off); }
  void wr(uint32_t off, uint32_t v) { m.wr(off, v); }
  void delayUs(uint32_t us)
  {
    if (hw) hw->advance(us);
  }
};

static void testEnable()
{
  {   // the expected case, with the display fetching the splash through the new table every frame of the watch
    Rig r;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const unsigned before = r.smmu.translations;
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(e.ok && e.watchedUs == 50000 && e.fsr == 0);
    CHECK(r.smmu.translations > before + 20);              // 6 frames x 4 fetches, all identity
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash && !(r.dpu.status & (1u << 26)));
    CHECK(r.smmu.onlyBankWrites());                        // the route is never written
    // Order: TTBR0 first, SCTLR (M) last; the TLB synced before M.
    size_t ttbr = 99, sync = 99, sctlr = 99;
    for (size_t i = 0; i < r.smmu.writes.size(); ++i) {
      const uint32_t off = r.smmu.writes[i].first - p.cb;
      if (off == sm::kTtbr0Lo && ttbr == 99) ttbr = i;
      if (off == sm::kTlbSync) sync = i;
      if (off == sm::kSctlr) sctlr = i;
    }
    CHECK(ttbr < sync && sync < sctlr && sctlr == r.smmu.writes.size() - 1);
    for (auto &w : r.smmu.writes)   // the TLB operations' ignored values are never 0; MAIR1 is not written
      CHECK((w.second != 0 || (w.first - p.cb != sm::kTlbiAll && w.first - p.cb != sm::kTlbSync)) && w.first - p.cb != sm::kMair1);
    CHECK(r.smmu.rd(p.cb) == 0x61 && r.smmu.rd(p.cb + sm::kTcr2) == 0x38005 && r.smmu.rd(p.cb + sm::kMair0) == 0x44);
    // Back as found.
    CHECK(sm::restoreBank(p, found, io));
    const sm::BankRegs now = sm::readBank(io, p.cb);
    CHECK(now.sctlr == found.sctlr && now.ttbr0lo == found.ttbr0lo && now.ttbr0hi == found.ttbr0hi && now.tcr == found.tcr &&
          now.tcr2 == found.tcr2 && now.mair0 == found.mair0);
  }
  {   // the bank ignores TTBR0: refused, as found
    Rig r;
    r.smmu.ignoreTtbr = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "ignores") && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && r.smmu.rd(p.cb + sm::kTcr) == found.tcr);
  }
  {   // a stuck TLB sync: refused before M, as found
    Rig r;
    r.smmu.syncStuck = true;
    Io io{r.smmu, nullptr};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "TLB") && !(r.smmu.rd(p.cb) & 1u));
  }
  {   // M does not stick: refused, SCTLR exactly as found
    Rig r;
    r.smmu.ignoreSctlrM = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && e.restored && r.smmu.rd(p.cb) == 0xe0);
  }
  {   // the walk starts at level 0 (what SM8550 seemed to do with SEP 0): the splash faults, the watch catches it, undone
    Rig r;
    r.smmu.walkFromLevel0 = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(!e.ok && (e.fsr & 2u) && e.farLo == uint32_t(kSplash) && e.watchedUs < 10000 && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && !(r.smmu.rd(p.cb + sm::kFsr) & sm::kFsrFaults));
    r.dpu.status = 0;
    r.hw.advance(9000);
    CHECK(!(r.dpu.status & (1u << 26)) && r.dpu.lastFetch[0] == kSplash);   // the bank off again: the splash fetched as before
  }
}

static void testBankOn()
{
  // The boot loader's table at 0x9e000000: 1 GiB identity blocks for 2-4 GiB (SunUEFI's "translation on?" case).
  BootTables boot;
  boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
  boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
  Rig r(0, 0x1e5);
  r.smmu.boot = &boot;
  r.smmu.regs[r.smmu.cb() + sm::kTcr] = 32;
  r.smmu.regs[r.smmu.cb() + sm::kTcr2] = 0x38005;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash);
  unsigned walks = 0;
  uint64_t bad = 0;
  CHECK(splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return boot.load64(a); }, &walks, &bad) && walks == 23);
  BootTables shifted = boot;
  shifted.mem[0x9e000000 + 8 * 3] = 0x880000000ull | 0x401;   // the splash elsewhere: not identity
  CHECK(!splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return shifted.load64(a); }, &walks, &bad) && bad == kSplash);
  CHECK(!r.ready(false) && r.hw.said("walk them first"));
  Rig q(0, 0x1e5);
  q.smmu.boot = &boot;
  q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
  q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  q.m = surveySmmu(2, [&](uint32_t off) { return q.smmu.rd(off); });
  CHECK(q.ready(true));
  CHECK(q.smmu.writes.size() > 3 && q.smmu.writes[0].first == q.smmu.cb() && q.smmu.writes[0].second == (0x1e5u & ~1u));   // off first
  CHECK(q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == uint32_t(q.ram.pa) && (q.smmu.rd(q.smmu.cb() + sm::kTtbr0Hi) >> 16) == 5);   // ASID kept
  CHECK(q.f.smmuStop("test") && q.smmu.rd(q.smmu.cb()) == 0x1e5 && q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == 0x9e000000);
  q.hw.advance(9000);
  CHECK(q.dpu.lastFetch[0] == kSplash && q.smmu.onlyBankWrites());
}

static void testLadder()
{
  {   // step 1: three reflushes, interrupt
    Rig r;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false));
    CHECK(r.hw.said("flip 1: reflush 3/3") && r.hw.said("B1b step 1 passed") && r.hw.handled >= 3 && r.hw.strays == 0);
    CHECK(r.f.state == State::off && r.dpu.flushWrites == 3 && r.smmu.writes.empty());
    // Only the pipes' address/stride/format, the CTL flush and the interrupt enable/clear were written, all pipe values as found.
    std::set<uint64_t> allowed = {DpuModel::kFlush, kMdp + kTopIntrEn, kMdp + kTopIntrClear};
    for (unsigned v = 0; v < 2; ++v)
      for (uint32_t off : {kSrc0Addr, kYStride0, kSrcFormat}) allowed.insert(kMdp + kPipes[v].base + off);
    bool ok = true;
    for (auto &w : r.dpu.writes) {
      ok &= allowed.count(w.first) != 0;
      if (w.first == kMdp + kPipes[0].base + kSrc0Addr || w.first == kMdp + kPipes[1].base + kSrc0Addr) ok &= w.second == uint32_t(kSplash);
      if (w.first == kMdp + kPipes[1].base + kYStride0) ok &= w.second == kSplashStride;
      if (w.first == kMdp + kPipes[1].base + kSrcFormat) ok &= w.second == 0x000237ffu;
      if (w.first == DpuModel::kFlush) ok &= w.second == 0x3;
    }
    CHECK(ok);
    CHECK(r.dpu.en == 0);   // the vsync enable only while a flush is pending
  }
  {   // polled
    Rig r;
    r.f.cfg.level = 1;
    r.f.cfg.irq = false;
    r.hw.irq = false;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.handled == 0);
  }
  {   // a flush that never latches: failed, nothing more
    Rig r;
    r.f.cfg.level = 4;
    r.dpu.latchNever = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.f.state == State::failed && r.hw.said("did NOT latch") && r.smmu.writes.empty());
  }
  {   // an underrun before any flip: stopped
    Rig r;
    r.f.cfg.level = 1;
    r.dpu.underrunNext = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.hw.said("an underrun before any flip"));
    Rig q;
    q.f.cfg.level = 1;
    q.f.cfg.underrun = false;
    q.dpu.underrunNext = true;
    CHECK(q.f.ladder(q.s, q.m, false));
  }
  {   // another block holds the MDSS line: no interrupt wanted
    Rig r;
    r.dpu.mdssOther = 1u << 4;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && !r.f.interruptWanted() && !r.hw.attached && r.hw.handled == 0);
    CHECK(r.hw.said("another block holds the line"));
  }
  {   // the status does not latch with its enable off: underruns enabled to latch
    Rig r;
    r.dpu.rawLatch = false;
    r.f.cfg.level = 1;
    r.hw.irq = false;
    r.f.cfg.irq = false;
    CHECK(r.f.setup(r.s) && !r.f.rawLatch && r.f.baseEn == kUnderrunBits && r.dpu.en == kUnderrunBits);
  }
  {   // step 2: 64 rows lower while held, then back; the addresses as found at the end
    Rig r;
    r.f.cfg.level = 2;
    r.f.cfg.holdMs = 100;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 2 passed"));
    CHECK(r.hw.said("address fc8d4000"));   // 0xfc800000 + 64 * 13568
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) && r.smmu.writes.empty());
  }
  {   // step 3: the test pattern through window 0, then the bank as found
    Rig r;
    r.f.cfg.level = 3;
    r.f.cfg.holdMs = 100;
    r.f.cfg.minuteMs = 2000;
    std::vector<uint64_t> shown;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 3 passed"));
    CHECK(r.hw.testBuf.refs == 0 && r.hw.liveCookies == 0);
    CHECK(r.smmu.rd(r.smmu.cb()) == 0xe0 && r.smmu.rd(r.smmu.cb() + sm::kTtbr0Lo) == 0x12345000 && r.smmu.onlyBankWrites());
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.lastFetch[0] == kSplash);
  }
  {   // step 3, the pattern on the panel: what the DPU fetched is the buffer's pages
    Rig r;
    r.f.cfg.level = 3;
    CHECK(r.f.setup(r.s) && r.f.smmuStart(r.m, false));
    unsigned count = 0;
    void *cookie = nullptr;
    CHECK(r.hw.testBuffer(r.f.pages, sm::kSlotPages, &count, &cookie));
    const char *why = nullptr;
    CHECK(r.f.mapPages(0, count, &why));
    CHECK(r.f.flushTo(Target{sm::slotIova(0), kSplashStride, true}).ok);
    r.hw.advance(9000);
    const auto &tp = r.hw.testBuf.pages;
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == tp[0] && r.dpu.lastFetch[2] == tp[1] + 6784 % 4096);
    CHECK(r.dpu.lastFetch[3] == tp.back() + 4095 && !(r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults));
    CHECK(r.dpu.act(0, kSrcFormat) == 0x000236ffu);   // alpha cleared on a surface
    CHECK(r.f.flushTo(Target{}).ok && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
    r.hw.surfaceRelease(cookie);
  }
  {   // step 4 refused: tables not allocatable, bank changed since the survey
    Rig r;
    r.hw.allocFails = true;
    CHECK(!r.ready() && r.f.state == State::failed && r.hw.said("no memory for the tables"));
    BootTables boot;   // the bank turned on behind the survey's back, with an identity table (the display keeps fetching)
    boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
    boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
    Rig q;
    q.smmu.boot = &boot;
    q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
    q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
    q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
    q.smmu.regs[q.smmu.cb()] = 0xe1;
    CHECK(!q.ready() && q.hw.said("changed since the survey"));
  }
}

static void testService()
{
  Rig r;
  CHECK(r.ready() && r.hw.said("serving flips"));
  CHECK(r.smmu.rd(r.smmu.cb()) == 0x61);
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568),
      d(0x900000000ull + 0x4000000, 2400ull * 13568), e(0x910000000ull, 2400ull * 13568 + 16384);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latchUs > 0 && q.latchUs < 8400);
  r.hw.advance(9000);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrcXy) == 1696);
  CHECK(r.dpu.lastFetch[0] == a.pages[0] && r.dpu.lastFetch[2] == a.pages[1] + 6784 % 4096 && r.dpu.lastFetch[3] == a.pages.back() + 4095);
  CHECK(a.refs == 1 && r.f.st.cleans == 1 && a.cleans == 0 && r.f.slots.shown == 0 && r.dpu.act(0, kSrcFormat) == 0x000236ffu);
  CHECK(r.hw.said("flip 1: 3392x2400 row 13568 -> window 0 iova 0x10000000 (mapped now)"));
  // B, then A again (its window kept), C, D: four windows.
  q = req(&b);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 1 && a.refs == 1);
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 0 && r.f.st.maps == 2);
  q = req(&c);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 2);
  q = req(&d);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 3 && r.f.slots.used() == 4);
  // E takes the least recently used window that is not on screen: B's (window 1). The TLB had B's translations of it.
  r.hw.advance(9000);
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == 1 && b.refs == 0 && e.refs == 1 && r.f.st.evictions == 1 && q.latched == 1);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch[0] == e.pages[0] && r.dpu.lastFetch[3] == e.pages[(2399ull * 13568 + 13567) / 4096] + (2399ull * 13568 + 13567) % 4096);
  // E again: no flush, cleaned again (not verified write-combined: the whole backing through the aperture).
  const unsigned flushes = r.dpu.flushWrites;
  const uint64_t cleans = r.f.st.cleans;
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.flushWrites == flushes && r.f.st.cleans == cleans + 1 && r.f.st.reshows == 1 && q.latched == 0);
  // Refusals: nothing written to the pipes.
  const size_t writes = r.dpu.writes.size();
  q = req(&a, 13568, 0x52476841);   // 'RGhA'
  CHECK(r.f.request(q) == kSm8750DpuFlipFormat);
  q = req(&a, 12804);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a, 0x10000);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a, 12736);
  CHECK(r.f.request(q) == kSm8750DpuFlipStride);
  q = req(&a);
  q.width = 1696;
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  q = req(&a);
  q.offset = 32;
  CHECK(r.f.request(q) == kSm8750DpuFlipAlign);
  q = req(&a);
  q.planes = 2;
  CHECK(r.f.request(q) == kSm8750DpuFlipPlanes);
  q = req(&a);
  q.version = 7;
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch);
  FakeSurface small(0x920000000ull, 2399ull * 13568);
  q = req(&small);
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  FakeSurface huge(0x930000000ull, 65ull << 20);
  q = req(&huge);
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && huge.refs == 0);
  FakeSurface broken(0x940000000ull, 2400ull * 13568);
  broken.mapFails = true;
  q = req(&broken);
  CHECK(r.f.request(q) == kSm8750DpuFlipMemory && broken.refs == 0);
  CHECK(r.dpu.writes.size() == writes && r.f.slots.shown == 1);
  // A wider row (13696) and a surface larger than the panel.
  FakeSurface wide(0x950000000ull, 2416ull * 13696);
  q = req(&wide, 13696);
  q.width = 3424;
  q.height = 2416;
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  r.hw.advance(9000);
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == 13696 && r.dpu.lastFetch[3] == wide.pages[(2399ull * 13696 + 13567) / 4096] + (2399ull * 13696 + 13567) % 4096);
  // Back to the boot framebuffer.
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.slots.shown == -1 && r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash));
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == kSplashStride && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
  const unsigned again = r.dpu.flushWrites;
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.flushWrites == again);   // already there
  // All windows in use with one on screen and none free: the LRU one that is not shown goes.
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  CHECK(r.f.slots.victim() >= 0 && r.f.slots.victim() != r.f.slots.shown);
  // The summary after a minute.
  r.hw.advance(61000000);
  q = req(&c);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.hw.said("flips: ") && r.hw.said("copies avoided"));
  CHECK(r.smmu.onlyBankWrites() && r.hw.irqLive() && r.hw.strays == 0);
}

static void testClean()
{
  // One policy: a surface not verified write-combined is cleaned whole through the DRAM aperture at every flip, never through a
  // cacheable alias; a clean that fails refuses the frame and the panel keeps what it shows.
  Rig r;
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleans == 1 && r.f.st.cleanSkips == 0);
  q = req(&b);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleans == 2 && r.f.st.cleanSkips == 0);
  CHECK(a.cleans == 0 && b.cleans == 0);
  r.hw.failCleanBytes = UINT64_MAX;
  q = req(&a);
  CHECK(r.f.request(q, true) == kSm8750DpuFlipClean && r.f.slots.slot[r.f.slots.shown].key == &b && r.f.st.cleanFailures >= 1);
}

static void testConditionalClean()
{
  constexpr uint64_t pixels = 2400ull * 13568;
  constexpr uint64_t allocation = pixels + 8192;
  FakeSurface a(0x8d0000000ull, allocation), b(0x8e0000000ull, allocation), c(0x8f0000000ull, allocation);
  FakeSurface d(0x900000000ull, allocation), e(0x910000000ull, allocation);
  for (auto *surface : {&a, &b, &c, &d, &e}) surface->cacheMode = kSurfaceWriteCombined;
  Rig r;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface, bool complete = true) {
    auto q = req(&surface);
    return r.f.request(q, complete);
  };

  r.hw.traceClean = true;
  for (int i = 0; i < 5; ++i) {
    for (auto *surface : {&a, &b, &c}) {
      r.hw.cleanEvents.clear();
      r.hw.cleanEvents.emplace_back(i % 2 ? "CPU published" : "GPU retired");
      CHECK(show(*surface) == kSm8750DpuFlipShown);
      const auto &events = r.hw.cleanEvents;
      const auto checks = std::count(events.begin(), events.end(), "check");
      const auto check = std::find(events.begin(), events.end(), "check");
      const auto clean = std::find(events.begin(), events.end(), "clean");
      const auto flush = std::find(events.begin(), events.end(), "flush");
      CHECK(flush != events.end());
      if (i == 0) {
        // Initial bind performs pre-clean verify() + one-time post-clean TOCTOU verify() (2 walks, down from 3).
        CHECK(checks == 2 && check < clean && clean < flush);
        CHECK(std::find(check, flush, "barrier") != flush);
      } else {
        // Retained, pinned, initialized swapchain slots skip per-flip page-attribute walks and cache cleans.
        CHECK(checks == 0 && clean == events.end());
        CHECK(std::find(events.begin(), flush, "barrier") != flush);
      }
    }
  }
  CHECK(r.f.st.maps == 3 && r.f.st.cleanInits == 3 && r.f.st.cleans == 3 && r.f.st.cleanSkips == 12);
  CHECK(r.f.st.cleanUs == 300 && r.f.st.cleanCheckUs == 60);
  CHECK(r.ram.cleans >= 3 && r.smmu.onlyBankWrites());

  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanSkips == 13);
  CHECK((r.hw.cleanEvents == std::vector<std::string>{"barrier"}));
  auto q = req(&c);
  q.offset = 4096;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.current.base % sm::kSlotBytes == 4096);
  CHECK(r.f.st.cleanInits == 3 && r.f.st.cleanSkips == 14);
  q.offset = UINT64_MAX - 63;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipSize && r.f.st.cleanSkips == 14);

  // While initialized, steady-state flips skip the full page walk; invalidating or rebinding triggers a full
  // page-attribute re-verification covering the entire backing (including the last page outside the pixel span).
  r.hw.nonWcPage = c.pages.back();
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanSkips == 15);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 0 &&
        std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == 0);
  r.f.invalidateCleanEpochs();
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 1);
  r.hw.nonWcPage = 0;
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 4);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  c.cacheMode = 0x700;
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::mode)] == 1);
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c, false) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::handoff)] == 1);
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 5);

  r.f.cfg.forceFullClean = true;
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::forced)] == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == 1);
  CHECK(r.f.st.cleanSkips == 15 && !r.f.cleanEpochs[r.f.slots.shown].initialized);
  r.f.cfg.forceFullClean = false;
  CHECK(show(c) == kSm8750DpuFlipShown && r.f.st.cleanInits == 6);
  r.hw.failCleanBytes = allocation;   // the required initial clean fails; the scanout-only fallback works
  CHECK(show(d) == kSm8750DpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::initialClean)] == 1);
  CHECK(r.f.st.cleanFailures == 1 && r.f.st.cleanInits == 6 && r.f.st.cleanFull == 5);
  r.hw.failCleanBytes = UINT64_MAX;
  CHECK(show(e) == kSm8750DpuFlipClean && r.f.st.cleanFailures == 3 && r.f.st.cleanInits == 6);
  CHECK(r.f.slots.slot[r.f.slots.shown].key == &d && r.f.st.cleanSkips == 15);
  CHECK(a.refs == 0 && r.f.st.evictions == 1);
  r.hw.failCleanBytes = 0;
  CHECK(show(e) == kSm8750DpuFlipShown && r.f.st.cleanInits == 7);
  r.hw.cleanEvents.clear();
  CHECK(show(a) == kSm8750DpuFlipShown && r.f.st.cleanInits == 8 && a.refs == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  q = req(&a);
  q.memory = &q;   // new descriptor for the same surface identity -> rebind triggers re-verification
  r.hw.cleanEvents.clear();
  CHECK(r.f.request(q, true) == kSm8750DpuFlipShown && r.f.st.cleanInits == 9 && a.refs == 2);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "check") == 2);
  CHECK(show(a) == kSm8750DpuFlipShown && r.f.st.cleanInits == 10);

  e.mapFails = true;
  q = req(&e);
  q.memory = &q;
  CHECK(r.f.request(q, true) == kSm8750DpuFlipMemory && r.f.st.cleanInits == 10);
  // The failed replacement invalidated e's old epoch. Initialize it again before testing a failed skip.
  CHECK(show(e) == kSm8750DpuFlipShown && r.f.st.cleanInits == 11);
  r.dpu.latchNever = true;
  // A successful acquisition clean preceding a failed latch is a pass, but never a shown initialization.
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c) == kSm8750DpuFlipLatch && r.f.st.cleanInits == 11 && r.f.st.cleanSkips == 15 && r.f.st.cleanFull == 5);
  CHECK(r.f.st.flips + r.f.st.reshows == r.f.st.cleanInits + r.f.st.cleanSkips + r.f.st.cleanFull);
}

static void testVariants()
{
  {   // VIG1 by its address (+6784), SRC_XY 0
    Rig r(1);
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13696);
    Sm8750DpuFlipRequest q = req(&a, 13696);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    CHECK(r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) + 6784 && r.dpu.act(0, kSrc0Addr) == sm::slotIova(0));
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) + 6784);
  }
  {   // one DMA pipe, multirect: SRC0 and SRC1, both stride halves, the DMA0 flush bit
    Rig r(2);
    CHECK(r.ready() && r.f.path.count == 1 && r.f.path.rects == 2 && r.f.path.flushMask == (1u << 11) && !r.f.path.alpha);
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    CHECK(r.dpu.act(4, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(4, kSrc1Addr) == sm::slotIova(0) + 6784);
    CHECK(r.dpu.act(4, kYStride0) == (13568u << 16 | 13568u));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == a.pages[1] + 6784 % 4096);
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.dpu.act(4, kSrc1Addr) == uint32_t(kSplash) + 6784);
  }
  {   // the flush override
    Rig r;
    r.f.cfg.flush = 0x20003;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && r.f.path.flushMask == 0x20003);
  }
  {   // not flippable: command mode, no splash pipe, an RGBA format
    Rig r;
    r.dpu.regs[kMdp + kCtlBase + kCtlTop] |= 1u << 17;
    survey(r.s, [&](uint64_t pa) { return r.dpu.rd(pa); });
    CHECK(!flipPath(r.s, 0).ok);
    Rig q;
    q.dpu.regs[kMdp + kPipes[0].base + kUnpack] = 0x03010002;
    survey(q.s, [&](uint64_t pa) { return q.dpu.rd(pa); });
    CHECK(!flipPath(q.s, 0).ok);
    Rig z;
    z.dpu.regs[kMdp + kPipes[0].base + kSrc0Addr] = 0x10000000;
    z.dpu.regs[kMdp + kPipes[1].base + kSrc0Addr] = 0x10000000;
    survey(z.s, [&](uint64_t pa) { return z.dpu.rd(pa); });
    CHECK(!flipPath(z.s, 0).ok);
  }
  CHECK(rectAddress(6784, Target{0x10000000, 13696, true}) == 0x10000000 + 6784);
  CHECK(rectAddress(10 * 13568 + 6784, Target{0x10000000, 13696, true}) == 0x10000000 + 10 * 13696 + 6784);
}

static void testSafety()
{
  {   // a flip that never latches: that frame refused, nothing reverted; the boot framebuffer and the next flip work
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    r.dpu.latchNever = true;
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && q.latched == 0 && r.f.state == State::ready);
    CHECK(r.f.st.latchTimeouts == 1 && r.f.smmuOn && a.refs == 1 && r.f.slots.pending == 0 && r.f.slots.shown < 0);
    CHECK(!r.hw.said("revert"));
    q = req(nullptr);   // the caller's copy: not latched either, not reported as shown
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && q.latched == 0 && r.f.st.latchTimeouts == 2);
    r.dpu.latchNever = false;
    q = req(nullptr);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.slots.pending < 0);
    q = req(&a);   // the next frame flips zero-copy again
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.dpu.act(0, kSrc0Addr) == sm::slotIova(0));
  }
  {   // a flip that latches after its timeout: the next request reads it back before it picks a window
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    const int shownA = r.f.slots.shown;
    r.f.cfg.latchMs = 5;   // shorter than a frame: this flip "misses"
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipLatch && r.f.state == State::ready && r.f.slots.shown == shownA);
    const int pendingB = r.f.slots.pending;
    r.hw.advance(9000);   // the frame start comes: b latches
    r.f.cfg.latchMs = kLatchTimeoutMs;
    q = req(&c);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.st.lateLatches == 1 && r.f.slots.shown != pendingB);
    CHECK(r.f.state == State::ready && r.f.st.latchTimeouts == 1);
  }
  {   // an SMMU fault at a flip: reverted, translation back as found, every window let go
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.smmu.faultAfter = 1;
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipFault && r.f.state == State::failed && !r.f.smmuOn);
    CHECK(a.refs == 0 && b.refs == 0 && r.hw.liveCookies == 0 && r.smmu.rd(r.smmu.cb()) == 0xe0);
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.hw.said("revert: done"));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && r.smmu.onlyBankWrites());
  }
  {   // an underrun at a flip: counted, the frame stays on the panel, the next one flips
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
    r.dpu.underrunNext = true;
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.state == State::ready && r.f.st.underruns == 1);
    CHECK(a.refs == 1 && r.f.smmuOn && r.hw.said("underrun"));
    q = req(&b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.st.underruns == 1);
  }
  {   // the watch: a fault while a surface is shown
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.watching());
    r.f.watch();
    CHECK(r.f.state == State::ready);
    r.smmu.faultAfter = 1;
    r.smmu.tlb.clear();
    r.hw.advance(9000);
    r.f.watch();
    CHECK(r.f.state == State::failed && a.refs == 0 && r.hw.said("watch: SMMU fault") && !r.f.watching());
  }
  {   // the watch: an underrun the handler cleared (sticky bits): counted, the surface stays
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2400ull * 13568);
    Sm8750DpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    CHECK(r.f.state == State::ready && r.f.watching() && r.f.st.underruns == 1 && r.f.st.cleanUnderruns == 1);
  }
}

static void testIrq()
{
  DpuModel d;
  auto rd = [&](uint64_t pa) { return d.rd(pa); };
  auto wr = [&](uint64_t pa, uint32_t v) { d.wr(pa, v); };
  CHECK(serviceIrq(rd, wr) == 0);                         // nothing pending: a stray
  d.status = kVsyncIntf1 | 1u << 29;
  CHECK(serviceIrq(rd, wr) == 0);                         // pending but not enabled: the line is low, a stray
  d.en = kVsyncIntf1;
  CHECK(serviceIrq(rd, wr) == kVsyncIntf1 && d.status == 1u << 29);   // ours cleared, the rest kept
  d.mdssOther = 1u << 4;
  CHECK(serviceIrq(rd, wr) == 0);                         // DSI0's: not the DPU's
  // Interrupts that never come: three misses, then polled; the flips still latch.
  Rig r;
  CHECK(r.ready());
  r.hw.deliver = false;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latchUs < 11000);
  for (int i = 0; i < 4 && r.hw.irqLive(); ++i) {
    q = req(i & 1 ? &a : &b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(!r.hw.irqLive());
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  // No frame start for 60 ms (a stalled timing engine, or a slower mode): no vsync is pending, so no interrupt was lost.
  Rig t;
  CHECK(t.ready());
  t.hw.nextFrame = t.hw.now + 60000;
  q = req(&a);
  CHECK(t.f.request(q) == kSm8750DpuFlipShown && q.latchUs > 50000 && t.hw.misses == 0 && t.hw.irqLive());
}

// 2026-11-15 (zcflip1, zcflip-nc1): WindowServer's three frames got windows 0/1/2 at the first flips and kept them (a window is kept
// for the next flip of its surface, also once the boot framebuffer is back). Prepared kIODirectionOut, each was "prepared read only"
// for as long, and NativeGopDisplay's copy of it (a prepare with the memory's own direction) was refused: every copied frame black.
// Now a window prepares with the memory's own direction and only falls back to read-only, so a copy of any flipped surface prepares.
static void testSharedPrepare()
{
  {   // the model: the tablet's failure, and the rule's way out of it
    PrepareModel m;
    CHECK(m.prepare(true) && m.readOnly);           // the old window prepare: read-only first
    CHECK(!m.prepare(false) && m.refusals == 1);    // the copy: refused ("prepared read only")
    CHECK(m.prepareShared() == sm8750PrepareReadOnly && m.wired == 2);   // the rule: read-only as a fallback
    m.complete();
    m.complete();
    CHECK(m.wired == 0 && !m.readOnly && m.prepare(false) && !m.readOnly);   // the last complete clears the mark
    m.complete();
    PrepareModel locked;
    locked.writable = false;
    CHECK(locked.prepareShared() == sm8750PrepareReadOnly && locked.readOnly);   // cannot be written: read-only is all there is
    PrepareModel broken;
    broken.broken = true;
    CHECK(broken.prepareShared() == sm8750PrepareNone && broken.wired == 0);   // refused both ways: nothing to complete
  }
  Rig r;
  CHECK(r.ready());
  CHECK(r.hw.said("prepared with its own direction"));
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568), c(0x8f0000000ull, 2400ull * 13568);
  for (FakeSurface *s : {&a, &b, &c, &a, &b, &c}) {   // the boot's first frames: each takes a window once, then is shown again
    Sm8750DpuFlipRequest q = req(s);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    r.hw.advance(9000);
  }
  CHECK(r.f.st.maps == 3 && a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
  CHECK(!a.md.readOnly && !b.md.readOnly && !c.md.readOnly && r.hw.readOnlyPrepares == 0);
  Sm8750DpuFlipRequest back = req(nullptr);   // a cursor shows: the frame is copied into the boot framebuffer, that goes back on the panel
  CHECK(r.f.request(back) == kSm8750DpuFlipShown && r.f.slots.shown == -1);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1);   // the windows keep their surfaces (and their prepares) for the next flips
  for (FakeSurface *s : {&a, &b, &c}) {   // the copy thread's map of each: prepared with the memory's own direction, no refusal
    CHECK(s->md.prepareShared() == sm8750PrepareShared && s->md.refusals == 0);
    s->md.complete();
  }
  // The copy had a surface first (its kept map), then the flip: both shared, the copy's map stays good.
  FakeSurface d(0x900000000ull + 0x4000000, 2400ull * 13568);
  CHECK(d.md.prepareShared() == sm8750PrepareShared);
  Sm8750DpuFlipRequest q = req(&d);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && d.md.wired == 2 && !d.md.readOnly && r.hw.readOnlyPrepares == 0);
  d.md.complete();
  // Someone else prepared a surface read-only first: the window falls back to read-only (counted), the flip is shown.
  FakeSurface e(0x910000000ull, 2400ull * 13568);
  CHECK(e.md.prepare(true));
  q = req(&e);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.hw.readOnlyPrepares == 1 && e.md.wired == 2 && e.md.refusals == 1);
  // A surface whose memory cannot be prepared at all: refused as memory, nothing held.
  FakeSurface g(0x920000000ull, 2400ull * 13568);
  g.md.broken = true;
  q = req(&g);
  CHECK(r.f.request(q) == kSm8750DpuFlipMemory && g.refs == 0 && g.md.wired == 0 && r.hw.said("not mapped: prepare failed"));
  // An evicted window completed its prepare: each surface is held once per window it has (e also by its other holder).
  CHECK(r.f.st.evictions >= 1);
  for (FakeSurface *s : {&a, &b, &c, &d}) CHECK(s->md.wired == unsigned(s->refs));
  CHECK(e.md.wired == unsigned(e.refs) + 1 && e.refs == 1);
}

static void testCheckSurface()
{
  Sm8750DpuFlipRequest q = req(nullptr);
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown && checkSurface(q).bytes == 2399ull * 13568 + 13568);
  q.rowBytes = 13952;   // the widest row whose 2400 rows still fit a 32 MiB window with the guard
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown);
  q.rowBytes = 0xffc0;
  CHECK(checkSurface(q).result == kSm8750DpuFlipSize);
  // a raw '&BGA' request (its producer did not normalize it) is still refused by format, so it is copied
  q = req(nullptr);
  q.format = 0x26424741u;
  CHECK(checkSurface(q).result == kSm8750DpuFlipFormat);
  // the normalized one ('BGRA' at plane 0's rows, one plane) passes exactly as a plain 'BGRA' frame
  q.format = kFourccBgra;
  q.planes = 1;
  q.rowBytes = 13568;
  CHECK(checkSurface(q).result == kSm8750DpuFlipShown);
  q.rowBytes = 3392;   // the top-level row flip4 logged for '&BGA': not a pixel pitch, refused as a stride
  CHECK(checkSurface(q).result == kSm8750DpuFlipStride);
  q = req(nullptr);
  q.size = 8;
  CHECK(checkSurface(q).result == kSm8750DpuFlipVersionMismatch);
  CHECK(std::strcmp(sm8750DpuFlipResultName(kSm8750DpuFlipUnderrun), "underrun") == 0 && std::strcmp(sm8750DpuFlipResultName(99), "?") == 0);
}


// sm8750-dpu-cadence and sm8750-dpu-clean-threads' portable parts (DpuCadence.h), then the flipper's cadence on the 120 Hz model.
static void testCadence()
{
  Hist h;
  CHECK(h.pct(500) == 0 && h.n == 0);
  for (int i = 0; i < 90; ++i) h.add(8333);
  for (int i = 0; i < 9; ++i) h.add(16666);
  h.add(70000);   // overflow bucket
  CHECK(h.n == 100 && h.maxUs == 70000);
  CHECK(h.pct(500) == 8500 && h.pct(900) == 8500 && h.pct(950) == 16750 && h.pct(990) == 16750 && h.pct(1000) == 70000);
  uint64_t band[6];
  h.bands(band);
  CHECK(band[0] == 90 && band[1] == 0 && band[2] == 9 && band[3] == 0 && band[4] == 0 && band[5] == 1);
  CHECK(h.atMost(9500) == 90 && h.atMost(8250) == 0 && h.atMost(8333) == 90);
  Hist edges;
  for (uint64_t us : {0, 250, 251, 9500, 9501, 50000, 50001}) edges.add(us);
  edges.bands(band);
  CHECK(edges.atMost(250) == 2 && edges.atMost(50000) == 6 && edges.atMost(50001) == 7);
  CHECK(edges.pct(1000) == 50001 && band[0] == 4 && band[1] == 1 && band[5] == 2);
  Hist full;
  full.b[0] = UINT32_MAX;
  full.n = UINT32_MAX;
  full.add(1);
  full.add(UINT64_MAX);
  full.add(251);
  CHECK(full.atMost(250) == UINT32_MAX && full.n == uint64_t(UINT32_MAX) + 2 && full.sumUs == UINT64_MAX);
  CHECK(full.pct(1000) == UINT64_MAX);
  Hist one;
  one.add(12);
  CHECK(one.pct(500) == 250 && one.pct(999) == 250);
  // cleanBand: n bands of whole lines cover [0, bytes) exactly once, in order
  for (uint64_t bytes : {uint64_t(2400) * 13568, uint64_t(64), uint64_t(65), uint64_t(1) << 20, uint64_t(1000003)})
    for (unsigned n = 1; n <= 8; ++n) {
      uint64_t at = 0;
      bool ok = true;
      for (unsigned i = 0; i < n; ++i) {
        const Band b = cleanBand(bytes, i, n, 64);
        ok = ok && b.begin == at && b.end >= b.begin && (b.begin % 64) == 0 && (i + 1 == n || b.end % 64 == 0);
        at = b.end;
      }
      CHECK(ok && at == bytes);
    }
  CHECK(cleanBand(100, 3, 2, 64).end == 0 && cleanBand(100, 0, 0, 64).end == 0);
  const Band large = cleanBand(UINT64_MAX, UINT32_MAX - 1, UINT32_MAX, 1);
  CHECK(large.begin == UINT64_MAX - (uint64_t(UINT32_MAX) + 2) && large.end == UINT64_MAX);
  const Band partial = cleanBand(UINT64_MAX, 7, 8, 64);
  CHECK(partial.begin == (UINT64_MAX / 8 + 1) * 7 && partial.end == UINT64_MAX);
  // the flipper: two surfaces in turn, one flip per frame (8333 us), then one flip every 10 ms (each lands a frame later)
  Rig r;
  CHECK(r.ready());
  r.f.cfg.cadenceS = 1;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  for (int i = 0; i < 120; ++i) {
    Sm8750DpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(r.f.cad.flips + r.f.cad.lines > 0);
  r.f.cadenceReport(true);
  CHECK(r.hw.said("cadence 1:") || r.hw.said("cadence 2:"));
  CHECK(r.hw.said("p50 8500 "));
  CHECK(r.hw.said(" cpu: clean p50 ") && r.hw.said("; arrive p50 "));
  // each line well under the console's 256-byte line ("Sm8750Dpu: " + the note), the run of gpu-hz120-1 lost the tail of a longer one
  for (const std::string &n : r.hw.notes)
    if (n.find("cadence ") != std::string::npos) CHECK(n.size() + 10 < 240);
  for (int i = 0; i < 60; ++i) {
    r.hw.advance(10000);
    Sm8750DpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  r.f.cadenceReport(true);
  CHECK(r.hw.said("p50 16750 "));
  // the same surface again is not a new frame: counted as shown again
  const uint64_t flips = r.f.cad.flips;
  Sm8750DpuFlipRequest q = req(r.f.slots.shown == 0 ? &a : &b);
  r.f.request(q);
  CHECK(r.f.cad.flips == flips);
  // off: nothing counted, no line
  Rig off;
  CHECK(off.ready());
  Sm8750DpuFlipRequest q2 = req(&a);
  off.f.request(q2);
  CHECK(off.f.cad.flips == 0 && !off.hw.said("cadence "));
}

static void testHiDPIValidation()
{
  Rig r;
  CHECK(r.ready());
  FakeSurface surface(0x8d0000000ull, 2400ull * 13568);
  auto q = req(&surface);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  const auto before = r.f.current;
  const uint64_t length = surface.length;
  q.size = 16;  // legacy/short ABI: result lies outside the caller's advertised buffer
  q.result = 0xdecaf;
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch && q.result == 0xdecaf);
  q.size = offsetof(Sm8750DpuFlipRequest, result) + sizeof(q.result);
  CHECK(r.f.request(q) == kSm8750DpuFlipVersionMismatch && q.result == kSm8750DpuFlipVersionMismatch);
  q = req(&surface);
  surface.length -= 4096;  // cached backing changed, even with the legacy clean policy
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && sameTarget(before, r.f.current));
  surface.length = length;
  q.offset = 4096;  // same buffer and geometry; rows no longer fit its backing
  CHECK(r.f.request(q) == kSm8750DpuFlipSize && sameTarget(before, r.f.current));
  // 150% HiDPI canvas (4522x3200, stride 18112 = 57,958,400 bytes): refused on 2-pipe, shown on Erhai 4-pipe QSEED4.
  FakeSurface hidpi150(0x960000000ull, 3200ull * 18112);
  q = req(&hidpi150, 18112);
  q.width = q.sourceWidth = 4522;
  q.height = q.sourceHeight = 3200;
  CHECK(r.f.request(q) == kSm8750DpuFlipSize);
  CHECK(r.f.toBoot(q) == kSm8750DpuFlipShown);
  r.f.revert("validation test cleanup");
  CHECK(r.hw.liveCookies == 0);

  Rig r4(3);
  CHECK(r4.ready() && r4.f.scaleReady);
  q = req(&hidpi150, 18112);
  q.width = q.sourceWidth = 4522;
  q.height = q.sourceHeight = 3200;
  CHECK(r4.f.request(q) == kSm8750DpuFlipShown && r4.f.current.sourceWidth == 4522 && r4.f.current.sourceHeight == 3200);
  r4.hw.advance(9000);
  CHECK(r4.f.fsr() == 0 && r4.f.underruns() == 0);
  q = req(nullptr);
  CHECK(r4.f.toBoot(q) == kSm8750DpuFlipShown);
  r4.f.revert("4-pipe validation cleanup");
  CHECK(r4.hw.liveCookies == 0);
}

static void testVblankOffDelay()
{
  // Pure VblankGate state machine.
  VblankGate g;
  CHECK(!g.wanted() && !g.enabled);
  CHECK(g.beginFlip(0) && g.enabled && g.wanted());
  CHECK(g.endFlip() && !g.enabled && !g.wanted());

  // With keep-alive frames: stays enabled after endFlip, turns off after N idle IRQs.
  CHECK(g.beginFlip(3) && g.enabled && g.idleLeft == 3);
  CHECK(!g.endFlip() && g.enabled && g.idleLeft == 3);
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 2);
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 1);
  CHECK(g.onVsyncIrq() && !g.enabled && g.idleLeft == 0);
  CHECK(!g.onVsyncIrq() && !g.enabled);

  // Activity extends idle window and re-arms if off.
  CHECK(g.activity(2) && g.enabled && g.idleLeft == 2);
  CHECK(!g.activity(1) && g.idleLeft == 2);
  CHECK(g.beginFlip(4) == false && g.enabled && g.idleLeft == 4);  // already enabled: no re-arm needed
  CHECK(!g.onVsyncIrq() && g.enabled && g.idleLeft == 4);         // flipBusy freezes idle countdown
  CHECK(!g.endFlip() && g.enabled);
  CHECK(g.disable() && !g.enabled && g.idleLeft == 0);

  // Full Flipper integration: INTF1 stays enabled across active flips and turns off after idle delay.
  Rig r;
  CHECK(r.ready());
  r.hw.onVsyncIrq = [&] { return r.f.vblank.onVsyncIrq(); };
  r.f.vblankKeepFrames = 4;
  FakeSurface a(0x8d0000000ull, 2400ull * 13568), b(0x8e0000000ull, 2400ull * 13568);
  Sm8750DpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(q.latchTimeAbs == r.hw.vsyncAbs && q.latchTimeAbs != 0 && q.latchSeq == r.hw.vsyncSeq);
  CHECK((r.dpu.en & kVsyncIntf1) != 0);   // kept on after flip completion

  // Second flip does not clear pending vsync IRQ while already enabled and records a strictly newer seq/time.
  const uint64_t seq1 = q.latchSeq, ts1 = q.latchTimeAbs;
  q = req(&b);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(q.latchSeq > seq1 && q.latchTimeAbs > ts1);
  CHECK((r.dpu.en & kVsyncIntf1) != 0);

  // Advance 5 frames idle: vsync IRQ turns itself off after 4 idle vsyncs.
  r.hw.advance(5 * 8333);
  CHECK((r.dpu.en & kVsyncIntf1) == 0 && !r.f.vblank.enabled);

  // revert() turns vsync off as well.
  q = req(&a);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && (r.dpu.en & kVsyncIntf1) != 0);
  r.f.revert("vblank test");
  CHECK((r.dpu.en & kVsyncIntf1) == 0 && !r.f.vblank.enabled);
}

static Sm8750DpuCursorRequest curReq(FakeSurface *s, int32_t px, int32_t py, uint32_t w = 64, uint32_t h = 64)
{
  Sm8750DpuCursorRequest c{};
  if (!s) {
    c.op = kSm8750DpuCursorHide;
    return c;
  }
  c.op = kSm8750DpuCursorShow;
  c.surface = s;
  c.memory = s;
  c.rowBytes = w * 4;
  c.width = w;
  c.height = h;
  c.format = kFourccBgra;
  c.panelX = px;
  c.panelY = py;
  c.glyphX = 0;
  c.glyphY = 0;
  c.glyphW = int32_t(w);
  c.glyphH = int32_t(h);
  return c;
}

static void testCursorPlane()
{
  // 2-LM topology is not eligible for the 4-LM DMA4+DMA5 cursor plane.
  {
    Rig r2(0);
    CHECK(r2.ready() && !r2.f.cursorReady);
    FakeSurface desk(0x8d0000000ull, 2400ull * 13568);
    FakeSurface cur(0x8e0000000ull, 64ull * 256);
    Sm8750DpuFlipRequest q = req(&desk);
    q.cursor = curReq(&cur, 200, 300);
    CHECK(r2.f.request(q) == kSm8750DpuFlipOff);
  }

  // 4-LM Erhai topology: DMA4 on LM0+LM1 (left 0..1695), DMA5 on LM2+LM3 (right 1696..3391), stage 6.
  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.cursorReady);
  const uint64_t ctl = kMdp + kCtlBase;
  const uint64_t dma4 = kMdp + kPipes[8].base, dma5 = kMdp + kPipes[9].base;
  auto lm6Src = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmFgSrcSel); };
  auto lm6Op = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmBlendOp); };
  auto lm6Alpha = [&](unsigned m) { return r.dpu.rd(kMdp + kLmBase + kLmStride * m + lmStage(cursor::kStage) + kLmConstAlpha); };

  FakeSurface d0(0x8d0000000ull, 2400ull * 13568), d1(0x8d4000000ull, 2400ull * 13568);
  FakeSurface c0(0x8e0000000ull, 64ull * 256), c1(0x8e0100000ull, 64ull * 256), c2(0x8e0200000ull, 64ull * 256);

  // 1. Combined desktop + left-only cursor flip (x=200, y=300): DMA4 staged on LM0+LM1, DMA5 idle.
  //    Verify exact SSPP format/unpack/opmode registers (guarding against offset shadowing) and linear QoS/CDP defaults.
  r.dpu.writes.clear();
  Sm8750DpuFlipRequest q = req(&d0);
  q.cursor = curReq(&c0, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.f.slots.shown == 0 && r.f.cursorSlots.shown == 0);
  CHECK(lm6Src(0) == cursor::kSideSource[0] && lm6Src(1) == cursor::kSideSource[0]);
  CHECK(lm6Op(0) == cursor::kBlendOpValue && lm6Alpha(0) == cursor::kConstAlphaValue);
  CHECK(lm6Src(2) == cursor::kNoSource && lm6Src(3) == cursor::kNoSource);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kFetchBit[0] | cursor::kFetchBit[1])) == cursor::kFetchBit[0]);
  CHECK(r.dpu.rd(dma4 + kSrc0Addr) == sm::cursorSlotIova(0));
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((64u << 16) | 64u) && r.dpu.rd(dma4 + kOutXy) == ((300u << 16) | 200u));
  CHECK(r.dpu.rd(dma4 + sm8750dpu::kSrcFormat) == cursor::kFormatValue &&
        r.dpu.rd(dma4 + sm8750dpu::kUnpack) == cursor::kUnpackValue &&
        r.dpu.rd(dma4 + sm8750dpu::kOpMode) == cursor::kOpModeValue);
  CHECK(r.dpu.rd(dma4 + kFetchConfig) == 0x87u && r.dpu.rd(dma4 + kQosCtrl) == 1u);
  CHECK(r.dpu.rd(dma4 + kDangerLut) == 0x0003ffffu && r.dpu.rd(dma4 + kSafeLut) == 0x0000fe00u);
  CHECK(r.dpu.rd(dma4 + kCreqLut0) == 0x22335777u && r.dpu.rd(dma4 + kCreqLut1) == 0x00112222u);
  CHECK(r.dpu.rd(dma4 + kCdpCntl) == 0x00000009u);
  CHECK(r.dpu.rd(dma4 + kConstColor) == 0u && r.dpu.rd(dma4 + kUbwcError) == (1u << 31));
  for (auto &w : r.dpu.writes) CHECK(w.first != dma4 + kUbwcStatic && w.first != dma5 + kUbwcStatic);
  CHECK(r.f.fsr() == 0 && r.f.st.underruns == 0 && r.f.st.cursorFlips == 1 && r.f.st.cursorCleans == 1);

  // 2. Cursor-only flip across the center seam x=1696 (x=1660, w=64 -> left 36 px on DMA4, right 28 px on DMA5).
  r.dpu.writes.clear();
  q = {};
  q.size = sizeof q;
  q.version = kSm8750DpuFlipVersion;
  q.keepBase = 1;
  q.cursor = curReq(&c0, 1660, 400);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.f.st.cursorOnlyFlips == 1 && r.f.st.cursorFlips == 2 && r.f.st.cursorMaps == 1);
  CHECK(lm6Src(0) == cursor::kSideSource[0] && lm6Src(1) == cursor::kSideSource[0]);
  CHECK(lm6Src(2) == cursor::kSideSource[1] && lm6Src(3) == cursor::kSideSource[1]);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kFetchBit[0] | cursor::kFetchBit[1])) ==
        (cursor::kFetchBit[0] | cursor::kFetchBit[1]));
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((64u << 16) | 36u) && r.dpu.rd(dma4 + kSrcXy) == 0u &&
        r.dpu.rd(dma4 + kOutXy) == ((400u << 16) | 1660u));
  CHECK(r.dpu.rd(dma5 + kSrcSize) == ((64u << 16) | 28u) && r.dpu.rd(dma5 + kSrcXy) == 36u &&
        r.dpu.rd(dma5 + kOutXy) == ((400u << 16) | 0u));
  // Cursor-only flip must not write VIG0..3 registers (0x04000..0x0bfff).
  for (auto &w : r.dpu.writes)
    CHECK(w.first < kMdp + kPipes[0].base || w.first >= kMdp + kPipes[3].base + 0x2000u);

  // 3. Move cursor purely to right half (x=2600 -> outX=904 on DMA5): DMA4 unstaged, DMA5 active.
  q.cursor = curReq(&c0, 2600, 1200);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(1) == cursor::kNoSource);
  CHECK(lm6Src(2) == cursor::kSideSource[1] && lm6Src(3) == cursor::kSideSource[1]);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kFetchBit[0] | cursor::kFetchBit[1])) == cursor::kFetchBit[1]);
  CHECK(r.dpu.rd(dma5 + kSrcSize) == ((64u << 16) | 64u) && r.dpu.rd(dma5 + kOutXy) == ((1200u << 16) | 904u));

  // 4. Edge clipping (-20, -10) and off-screen hide (4000, 100).
  q.cursor = curReq(&c0, -20, -10);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.dpu.rd(dma4 + kSrcSize) == ((54u << 16) | 44u) && r.dpu.rd(dma4 + kSrcXy) == ((10u << 16) | 20u) &&
        r.dpu.rd(dma4 + kOutXy) == 0u);
  q.cursor = curReq(&c0, 4000, 100);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource && r.f.cursorSlots.shown == -1);

  // 5. Cursor SMMU pool (16 slots): rotating a WindowServer-sized pool (6 cursors) causes zero TLBIALL after initial map;
  //    overflowing past 16 slots cleanly LRU-evicts slot 0 without evicting desktop slots.
  const uint64_t deskEvictionsBefore = r.f.st.evictions;
  std::vector<FakeSurface> extraCursors;
  extraCursors.reserve(sm::kCursorSlots + 1);
  for (unsigned i = 0; i < sm::kCursorSlots + 1; ++i)
    extraCursors.emplace_back(0x8e0100000ull + uint64_t(i) * 0x100000ull, 64ull * 256);
  auto countTlbiAll = [&] {
    unsigned n = 0;
    for (auto &w : r.smmu.writes)
      if (w.first == r.smmu.cb() + sm::kTlbiAll) ++n;
    return n;
  };
  q = req(&d1);
  q.cursor = curReq(&c1, 100, 100);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 1);
  q = {};
  q.size = sizeof q;
  q.version = kSm8750DpuFlipVersion;
  q.keepBase = 1;
  q.cursor = curReq(&c2, 120, 120);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 2 && r.f.st.cursorMaps == 3);
  for (unsigned i = 0; i < 3; ++i) {
    q.cursor = curReq(&extraCursors[i], 130 + int32_t(i) * 4, 120);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == int(3 + i));
  }
  const unsigned tlbiAfterWarmup = countTlbiAll();
  const uint64_t mapsAfterWarmup = r.f.st.cursorMaps;
  FakeSurface *ring[6] = {&c0, &c1, &c2, &extraCursors[0], &extraCursors[1], &extraCursors[2]};
  for (unsigned round = 0; round < 12; ++round) {
    q.cursor = curReq(ring[round % 6], 140, 140);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  }
  CHECK(countTlbiAll() == tlbiAfterWarmup && r.f.st.cursorMaps == mapsAfterWarmup);
  for (unsigned i = 3; i < sm::kCursorSlots - 3; ++i) {
    q.cursor = curReq(&extraCursors[i], 150, 150);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == int(3 + i));
  }
  const unsigned tlbiBeforeEvict = countTlbiAll();
  q.cursor = curReq(&extraCursors[sm::kCursorSlots - 3], 160, 160);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown == 0 &&
        r.f.st.cursorMaps == sm::kCursorSlots + 1 && countTlbiAll() == tlbiBeforeEvict + 2);
  CHECK(r.f.st.evictions == deskEvictionsBefore && r.f.slots.find(&d0, &d0.length) == 0 && r.f.slots.find(&d1, &d1.length) == 1);

  // 6. Panel wake invalidation followed by explicit hide cleanly re-unstages both cursor halves.
  r.f.invalidateCleanEpochs();
  CHECK(!r.f.cursorProgrammedValid);
  q = req(&d1);
  q.cursor = curReq(nullptr, 0, 0);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.cursorProgrammedValid);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource);

  // 7. toBoot() atomically hides active cursor and restores splash; revert() frees all cookies.
  q = req(&d0);
  q.cursor = curReq(&c2, 1660, 200);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && r.f.cursorSlots.shown >= 0);
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.f.slots.shown == -1 && r.f.cursorSlots.shown == -1);
  CHECK(lm6Src(0) == cursor::kNoSource && lm6Src(2) == cursor::kNoSource);
  CHECK((r.dpu.rd(ctl + kCtlPipeActive) & (cursor::kFetchBit[0] | cursor::kFetchBit[1])) == 0);
  r.f.revert("cursor test cleanup");
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.hw.liveCookies == 0 && c0.refs == 0 && c1.refs == 0 && c2.refs == 0);
  for (auto &ec : extraCursors) CHECK(ec.refs == 0);
}

// A cursor-only request is one commit like any other: it programs the pipe, flushes and latches in the next frame (the display
// driver merges the swaps that arrive meanwhile into the following commit).
static void testCursorOnlyMoves()
{
  auto curOnly = [](FakeSurface *s, int32_t x, int32_t y) {
    Sm8750DpuFlipRequest q{};
    q.size = sizeof q;
    q.version = kSm8750DpuFlipVersion;
    q.keepBase = 1;
    q.cursor = curReq(s, x, y);
    return q;
  };

  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.cursorReady);
  FakeSurface d0(0x8d0000000ull, 2400ull * 13568), d1(0x8d4000000ull, 2400ull * 13568);
  FakeSurface c0(0x8e0000000ull, 64ull * 256);

  Sm8750DpuFlipRequest q = req(&d0);
  q.cursor = curReq(&c0, 200, 300);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.st.cursorFlips == 1);

  for (int32_t x : {260, 1660, 2300}) {   // in DMA4, across the seam, in DMA5
    const uint32_t frames = r.dpu.frameCount;
    q = curOnly(&c0, x, 340);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && q.latchTimeAbs != 0);
    CHECK(r.dpu.frameCount == frames + 1 && r.f.cursorSlots.pending == -1);
    CHECK(r.f.cursorCurrent.sameGeometry(r.f.cursorProgrammed));
  }
  CHECK(r.f.st.cursorOnlyFlips == 3 && r.f.st.lateLatches == 0);

  const uint32_t frames = r.dpu.frameCount;
  q = req(&d1);   // a new frame and the cursor in one commit
  q.cursor = curReq(&c0, 2200, 360);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.dpu.frameCount == frames + 1);
  CHECK(r.f.cursorCurrent.sameGeometry(r.f.cursorProgrammed) && r.f.st.cursorOnlyFlips == 3);

  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.slots.shown == -1 && r.f.cursorSlots.shown == -1);
  r.f.revert("cursor-only moves cleanup");
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.hw.liveCookies == 0 && d0.refs == 0 && d1.refs == 0 && c0.refs == 0);
}

static Sm8750DpuFlipRequest ubwcReq(FakeSurface *surface)
{
  const ubwc::Layout ul = ubwc::layoutBgra8(kPanelWidth, kPanelHeight);
  Sm8750DpuFlipRequest r = req(surface, ul.pixelPitch, kFourccBgra);
  r.ubwc = 1;
  r.ubwcFlagPitch = ul.flagPitch;
  r.ubwcPixelOffset = ul.pixelOffset;
  r.ubwcTotalBytes = ul.totalBytes;
  return r;
}

static void testUbwc5Scanout()
{
  // 1. Exact SM8750 BGRA8888 3392x2400 UBWC 5.0 plane geometry (matches Mesa fd6_layout.c & dpu_formats.c).
  const ubwc::Layout ul = ubwc::layoutBgra8(3392, 2400);
  CHECK(ul.ok);
  CHECK(ul.pixelPitch == 13568u && ul.flagPitch == 256u);
  CHECK(ul.pixelOffset == 0x26000u && ul.pixelSize == 0x1f0e000u && ul.totalBytes == 0x1f34000u);
  CHECK(ul.totalBytes <= 33128448u);   // fits in-place in WindowServer's 3392x2400 '&BGA' allocation
  CHECK(ubwc::kMdssStaticValue == 0x0000103eu && ubwc::kMdssCtrl2Value == 4u && ubwc::kMdssPredModeValue == 1u);
  CHECK(ubwc::kFetchConfigUbwc == 0x000c0087u && ubwc::kStaticCtrlRgb8 == 0xc0000000u);
  CHECK(ubwc::kUnpackRgba8 == 0x03010002u);

  // 2. Non-solo topologies (address-offset split or multirect) cannot scan UBWC 5.0 and refuse cleanly.
  {
    Rig rOff(1);
    CHECK(rOff.ready() && !rOff.f.ubwcReady);
    FakeSurface s(0x8d0000000ull, 33128448ull);
    Sm8750DpuFlipRequest q = ubwcReq(&s);
    CHECK(rOff.f.request(q) == kSm8750DpuFlipFormat);
  }
  {
    Rig rMr(2);
    CHECK(rMr.ready() && !rMr.f.ubwcReady);
    FakeSurface s(0x8d0000000ull, 33128448ull);
    Sm8750DpuFlipRequest q = ubwcReq(&s);
    CHECK(rMr.f.request(q) == kSm8750DpuFlipFormat);
  }

  // 3. 4-VIG solo topology (OPD2413): full UBWC 5.0 programming, live UBWC<->Linear switching, cursor, error & guard checks.
  Rig r(3);
  r.hw.attachIrq();
  CHECK(r.ready() && r.f.ubwcReady && r.f.cursorReady);

  // Non-allowlisted MDSS top stores are still refused.
  r.dpu.wr(kMdss + 0x100u, 1u);
  CHECK(r.dpu.refusedStores == 1);
  r.dpu.refusedStores = 0;

  FakeSurface u0(0x8d0000000ull, 33128448ull);   // exact OPD2413 WindowServer '&BGA' allocation size
  FakeSurface lin(0x8d4000000ull, 2400ull * 13568);
  FakeSurface cur(0x8e0000000ull, 64ull * 256);

  // 3a. First UBWC 5.0 flip programs MDSS global UBWC 5.0 regs + all 4 VIG SSPPs.
  r.dpu.writes.clear();
  Sm8750DpuFlipRequest q = ubwcReq(&u0);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.dpu.refusedStores == 0 && r.f.fsr() == 0 && r.f.st.underruns == 0);
  CHECK(r.f.st.ubwcFlips == 1 && r.f.st.linearFlips == 0 && r.f.st.ubwcErrors == 0);
  CHECK(r.f.current.ubwc && r.f.current.ubwcTotalBytes == ul.totalBytes && r.f.mdssUbwcProgrammed);
  CHECK(r.dpu.rd(kMdss + ubwc::kMdssStatic) == ubwc::kMdssStaticValue);
  CHECK(r.dpu.rd(kMdss + ubwc::kMdssCtrl2) == ubwc::kMdssCtrl2Value);
  CHECK(r.dpu.rd(kMdss + ubwc::kMdssPredMode) == ubwc::kMdssPredModeValue);
  const uint32_t u0Iova = sm::slotIova(0);
  for (unsigned v = 0; v < 4; ++v) {
    const uint64_t b = kMdp + kPipes[v].base;
    CHECK(r.dpu.rd(b + kSrc0Addr) == u0Iova + ul.pixelOffset);
    CHECK(r.dpu.rd(b + kSrc2Addr) == u0Iova);
    CHECK(r.dpu.rd(b + kYStride0) == ul.pixelPitch);
    CHECK(r.dpu.rd(b + kYStride1) == ul.flagPitch);
    CHECK(r.dpu.rd(b + kSrcFormat) == ((0x000237ffu & ~(kFormatAlphaEnable | ubwc::kSrcFormatFrameMask)) | ubwc::kSrcFormatUbwc));
    CHECK(r.dpu.rd(b + kUnpack) == ubwc::kUnpackRgba8);
    CHECK(r.dpu.rd(b + kOpMode) == ubwc::kOpModeBwcEn);
    CHECK(r.dpu.rd(b + kUbwcStatic) == ubwc::kStaticCtrlRgb8);
    CHECK(r.dpu.rd(b + kFetchConfig) == ubwc::kFetchConfigUbwc);
    CHECK(r.dpu.rd(b + kCdpCntl) == ubwc::kCdpUbwc);
    CHECK(r.dpu.rd(b + kCreqLut0) == ubwc::kCreqMacrotile0);
    CHECK(r.dpu.rd(b + kCreqLut1) == ubwc::kCreqMacrotile1);
  }

  // 3b. Seamless per-frame switch UBWC 5.0 -> Linear restores every SSPP register to boot linear values.
  q = req(&lin);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1);
  CHECK(r.f.st.linearFlips == 1 && r.f.st.ubwcFlips == 1 && !r.f.current.ubwc);
  const uint32_t linIova = sm::slotIova(1);
  for (unsigned v = 0; v < 4; ++v) {
    const uint64_t b = kMdp + kPipes[v].base;
    CHECK(r.dpu.rd(b + kSrc0Addr) == linIova);
    CHECK(r.dpu.rd(b + kSrc2Addr) == 0u);
    CHECK(r.dpu.rd(b + kYStride0) == 13568u);
    CHECK(r.dpu.rd(b + kYStride1) == 0u);
    CHECK(r.dpu.rd(b + kSrcFormat) == (0x000237ffu & ~kFormatAlphaEnable));
    CHECK(r.dpu.rd(b + kUnpack) == 0x03020001u);
    CHECK(r.dpu.rd(b + kOpMode) == 0u);
    CHECK(r.dpu.rd(b + kUbwcStatic) == 0xc0000101u);
    CHECK(r.dpu.rd(b + kFetchConfig) == 0x00000087u);
    CHECK(r.dpu.rd(b + kCdpCntl) == 0x00000009u);
    CHECK(r.dpu.rd(b + kCreqLut0) == 0x22335777u);
    CHECK(r.dpu.rd(b + kCreqLut1) == 0x00112222u);
  }

  // 3c. Switch Linear -> UBWC 5.0 + linear hardware cursor: MDSS regs are not rewritten redundantly, cursor stays linear.
  r.dpu.writes.clear();
  q = ubwcReq(&u0);
  q.cursor = curReq(&cur, 400, 500);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.current.ubwc);
  for (auto &w : r.dpu.writes) CHECK(!ubwc::isMdssUbwcReg(w.first, kMdss));
  const uint64_t dma4 = kMdp + kPipes[8].base;
  CHECK(r.dpu.rd(dma4 + kSrcFormat) == cursor::kFormatValue && r.dpu.rd(dma4 + kOpMode) == cursor::kOpModeValue);

  // 3d. Sleep/wake invalidation forces MDSS UBWC globals to be reprogrammed on next UBWC flip.
  r.f.invalidateCleanEpochs();
  CHECK(!r.f.mdssUbwcProgrammed);
  r.dpu.writes.clear();
  q = ubwcReq(&u0);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && r.f.mdssUbwcProgrammed);
  bool wroteMdssStatic = false;
  for (auto &w : r.dpu.writes)
    if (w.first == kMdss + ubwc::kMdssStatic) wroteMdssStatic = true;
  CHECK(wroteMdssStatic);

  // 3e. Refusals on malformed UBWC requests.
  {
    Sm8750DpuFlipRequest bad = ubwcReq(&u0);
    bad.sourceWidth = 2714;
    bad.sourceHeight = 1920;
    CHECK(r.f.request(bad) == kSm8750DpuFlipSize);

    bad = ubwcReq(&u0);
    bad.ubwcFlagPitch = 128;
    CHECK(r.f.request(bad) == kSm8750DpuFlipStride);

    bad = ubwcReq(&u0);
    bad.ubwcPixelOffset = 0x20000;
    CHECK(r.f.request(bad) == kSm8750DpuFlipSize);

    bad = ubwcReq(&u0);
    bad.offset = 256;
    CHECK(r.f.request(bad) == kSm8750DpuFlipAlign);

    bad = ubwcReq(&u0);
    bad.format = 0x52476841;
    CHECK(r.f.request(bad) == kSm8750DpuFlipFormat);

    FakeSurface small(0x8d8000000ull, 2400ull * 13568);   // linear 32,563,200 < UBWC 32,718,848
    bad = ubwcReq(&small);
    CHECK(r.f.request(bad) == kSm8750DpuFlipSize);
  }

  // 3f. SSPP UBWC error status is detected, counted, and cleared with bit 31 (both on watch() and on flip).
  r.dpu.regs[kMdp + kPipes[2].base + kUbwcError] = 0x00000003u;
  r.f.watch();
  CHECK(r.f.st.ubwcErrors == 1 && (r.dpu.rd(kMdp + kPipes[2].base + kUbwcError) & ubwc::kErrorStatusMask) == 0u);
  FakeSurface u1(0x8dc000000ull, 33128448ull);
  r.dpu.ubwcErrNext = 0x00000005u;
  q = ubwcReq(&u1);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown);
  CHECK(r.f.st.ubwcErrors == 2 && (r.dpu.rd(kMdp + kPipes[1].base + kUbwcError) & ubwc::kErrorStatusMask) == 0u);

  // 3g. toBoot() cleanly restores boot linear splash and revert() releases all surface cookies.
  q = req(nullptr);
  CHECK(r.f.request(q) == kSm8750DpuFlipShown && q.latched == 1 && !r.f.current.ubwc);
  for (unsigned v = 0; v < 4; ++v) {
    const uint64_t b = kMdp + kPipes[v].base;
    CHECK(r.dpu.rd(b + kSrc0Addr) == uint32_t(kSplash) && r.dpu.rd(b + kSrc2Addr) == 0u);
    CHECK(r.dpu.rd(b + kUnpack) == 0x03020001u);
    CHECK(r.dpu.rd(b + kOpMode) == 0u && r.dpu.rd(b + kFetchConfig) == 0x00000087u);
  }
  r.f.revert("ubwc5 test cleanup");
  CHECK(r.dpu.refusedStores == 0);
  CHECK(r.hw.liveCookies == 0 && u0.refs == 0 && lin.refs == 0 && cur.refs == 0);
}

int main(int argc, char **argv)
{
  if (argc > 1) {   // dpu_flip_host N: step N against the model, its log lines as the kernel prints them (docs/drivers/dpu.md §8)
    Rig r;
    r.hw.verbose = true;
    r.hw.attachIrq();
    r.f.cfg.level = unsigned(argv[1][0] - '0');
    r.f.cfg.holdMs = 2000;
    r.f.cfg.minuteMs = 60000;
    r.f.ladder(r.s, r.m, false);
    if (r.f.cfg.level == 4) {
      FakeSurface a(0x8d0000000ull, 2400ull * 13568);
      Sm8750DpuFlipRequest q = req(&a);
      r.f.request(q);
      r.hw.advance(61000000);
      q = req(nullptr);
      r.f.request(q);
      q = req(&a, 13568, 0x52476841);
      r.f.request(q);
    }
    return 0;
  }
  testTables();
  testSlotClockWrap();
  testPlan();
  testEnable();
  testBankOn();
  testLadder();
  testService();
  testClean();
  testConditionalClean();
  testVariants();
  testSafety();
  testIrq();
  testSharedPrepare();
  testCheckSurface();
  testHiDPIValidation();
  testCadence();
  testVblankOffDelay();
  testCursorPlane();
  testCursorOnlyMoves();
  testUbwc5Scanout();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("Sm8750Dpu B1b host tests: all passed\n");
  return 0;
}
