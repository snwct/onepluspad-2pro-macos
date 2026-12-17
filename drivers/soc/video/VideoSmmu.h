// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Video V3 (sm8750-video=4), the memory part: the video streams 0x1940 and 0x1947 through a stage-1 context bank of their own
// on the apps SMMU, with our table mapping the UC region (queue table, three queues, SFR) at IOVA 0x80000000. Portable (host tests
// in tests/bringup_host.cpp: the plan against SMMU models, the table walked as the SMMU would, the routes, the teardown, and a
// firmware model that reaches the queues only through this table).
//
// After two helpers of this repository (BSD-2-Clause-Patent; UPSTREAM has their sha256): package/Sm8750UsbHost/SmmuIdentity.h
// (the plan/apply split, the geometry checks, the bank search from one below the top skipping every bank a valid group translates
// through and every bank with translation on, the context bank's words in Linux arm_smmu_write_context_bank's order for stage 1,
// S2CR before SMR, the context TLBIALL + TLBSYNC and the global TLBIALLNSNH + sTLBGSYNC with non-zero values (Qualcomm's trapped
// SMMU MMIO), bounded waits, nothing panics) and package/Sm8750Dpu/DpuSmmu.h (the VMSAv8-64 4 KiB-granule table with a 32-bit
// input (T0SZ 32, the walk from level 1), TCR2 SEP 7 because SEP 0 faults every IOVA with bit 31 set under this hypervisor
// family, non-cacheable walks over tables cleaned to the PoC, the fault registers). Re-expressed for this case:
//   - two streams, each an exact stream-match group (mask 0, as the DT gives them), both translating through one fresh bank; the
//     groups are taken from the highest free ones down (the other kexts take the lowest), and a video stream that already has an
//     entry (level 1 lists it) is refused, never replaced;
//   - the table maps the UC region and session arena's 4 KiB pages (any physical pages of XNU's RAM) read-write, Normal
//     inner/outer write-back read/write-allocate (MAIR0 attribute 1 = 0xff), inner shareable, AF set, executable (matching
//     Linux arm-smmu + io-pgtable-arm for dma-coherent SM8750 Iris, with coherent inner-shareable WBWA table walks); the rest
//     of the 4 MiB UC window maps one zeroed scratch page; everything else faults (terminated, CFCFG 0);
//   - SCTLR = M | TRE | AFE | CFRE | ASIDPNE (Linux's stage-1 bits without CFIE: no fault interrupt is attached, FSR is polled);
//   - WifiSmmuWindow.h's required SCTLR bits and bank-number ASID; CameraSmmu.h's capability-checked restoration. Release
//     invalidates SMRs before a legal S2CR, disables translation and synchronizes with the video buses still on. A failed release
//     keeps the tables and UC memory. Unsupported reset words are never written back.
#pragma once
#include <stdint.h>
#include "VideoHw.h"

namespace sm8750video {
namespace vsmmu {

constexpr uint32_t kScr0 = 0x000, kIdr0 = 0x020, kIdr1 = 0x024, kIdr2 = 0x028, kTlbiAllNsnh = 0x068, kTlbGsync = 0x070,
                   kTlbGstatus = 0x074;
constexpr uint32_t kScr0ExidEnable = 1u << 3, kIdr0S1ts = 1u << 30, kIdr2Ptfs4k = 1u << 12;
constexpr uint32_t smrOffset(unsigned n) { return 0x800 + 4 * n; }
constexpr uint32_t s2crOffset(unsigned n) { return 0xc00 + 4 * n; }
constexpr uint32_t cbarOffset(unsigned n) { return 0x1000 + 4 * n; }
constexpr uint32_t cba2rOffset(unsigned n) { return 0x1800 + 4 * n; }
constexpr uint32_t kSctlr = 0x000, kResume = 0x008, kTcr2 = 0x010, kTtbr0Lo = 0x020, kTtbr0Hi = 0x024, kTtbr1Lo = 0x028,
                   kTtbr1Hi = 0x02c, kTcr = 0x030, kContextIdr = 0x034, kMair0 = 0x038, kMair1 = 0x03c, kFsr = 0x058, kFarLo = 0x060,
                   kFarHi = 0x064, kFsynr0 = 0x068, kTlbiAll = 0x618, kTlbSync = 0x7f0, kTlbStatus = 0x7f4;
constexpr uint32_t kSctlrM = 1u << 0, kSctlrVideo = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12;   // M TRE AFE CFRE ASIDPNE
constexpr uint32_t kSctlrRequired = kSctlrVideo & ~(1u << 12);
constexpr uint32_t kTcr2Fields = 0x0003801fu, kTcr2Tbi = 0x60u;
constexpr uint32_t kS2crFault = 2u << 16, kS2crFields = 0x300ffu, kS2crAttrs = 0x03000c00u;
constexpr uint32_t ttbrHi(uint64_t pa, unsigned asid) { return uint32_t(pa >> 32) | (asid & 0xffu) << 16; }
constexpr uint32_t kCbarStage1 = 1u << 16 | 0xfu << 12 | 3u << 8;   // stage 1, stage 2 bypass; MemAttr WB, BPSHCFG NSH (Linux)
constexpr uint32_t kCba2rVa64 = 1;
// Linux arm_64_lpae_alloc_pgtable_s1 (coherent_walk) + arm_smmu_lpae_tcr:
// T0SZ 32, IRGN0/ORGN0 WBWA (1), SH0 ISH (3), TG0 4 KiB, EPD1.
constexpr uint32_t kTcrVideo = 32u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
constexpr uint32_t tcr2For(unsigned pasize) { return uint32_t(pasize) | 7u << 15; }
// Linux io-pgtable-arm MAIR0: idx0 0x44 (NC), idx1 0xff (WB-RWA), idx2 0x04 (Device-nGnRE), idx3 0xf4 (INC-OWBRWA).
constexpr uint32_t kMair0Video = 0xf404ff44u;
constexpr uint32_t kFsrFaults = 0xc00001feu, kFsrSs = 1u << 30;
constexpr unsigned kPaBits[6] = {32, 36, 40, 42, 44, 48};
constexpr uint16_t kStreams[2] = {kStreamFirst, kStreamSecond};
constexpr unsigned kSyncPolls = 100000;                             // x 1 us

constexpr uint32_t kBankWords[9] = {kTcr2, kTcr, kTtbr0Lo, kTtbr0Hi, kTtbr1Lo, kTtbr1Hi, kContextIdr, kMair0, kMair1};

// ---------------------------------------------------------------------------------------------------------------- the plan
struct Plan {
  uint32_t scr0 = 0, idr0 = 0, idr1 = 0, idr2 = 0;
  unsigned groups = 0, banks = 0, pages = 0, freeGroups = 0, pasize = 0;
  unsigned group[2] = {~0u, ~0u}, bank = ~0u, asid = 0;
  uint32_t smrFound[2] = {}, s2crFound[2] = {}, sctlrFound = 0, cbarFound = 0, cba2rFound = 0;
  uint32_t bankFound[9] = {};
  const char *error = nullptr;
  uint32_t cb() const { return (pages + bank) * 4096; }
};

inline bool covers(uint32_t smr, uint16_t sid)
{
  const uint32_t mask = (smr >> 16) & 0x7fffu;
  return ((smr ^ sid) & 0x7fffu & ~mask) == 0;
}

template <class Read>
Plan plan(Read rd)
{
  Plan p;
  p.scr0 = rd(kScr0);
  p.idr0 = rd(kIdr0);
  p.idr1 = rd(kIdr1);
  p.idr2 = rd(kIdr2);
  if (!(p.idr0 & kIdr0S1ts) || !(p.idr2 & kIdr2Ptfs4k)) {
    p.error = "no stage 1 with 4 KiB AArch64 tables (IDR0/IDR2)";
    return p;
  }
  if (p.scr0 & kScr0ExidEnable) {
    p.error = "extended stream IDs are enabled (sCR0.EXIDENABLE): the stream-match layout differs";
    return p;
  }
  p.groups = p.idr0 & 0xffu;
  if (p.groups > 128) p.groups = 128;   // Qualcomm: groups above 128 do not behave architecturally
  p.banks = p.idr1 & 0xffu;
  p.pages = 1u << (((p.idr1 >> 28) & 7u) + 1);
  if ((p.idr1 >> 31) || p.groups < 2 || p.banks < 2 || p.banks > 128 || p.pages > 128 || uint64_t(p.pages + p.banks) * 4096 > kSmmuBytes) {
    p.error = "unsupported SMMU geometry (64 KiB pages or out of the 1 MiB window)";
    return p;
  }
  const unsigned oas = (p.idr2 >> 4) & 0xfu;
  p.pasize = oas > 5 ? 5 : oas;
  if ((dramEnd() - 1) >> kPaBits[p.pasize]) {
    p.error = "the SMMU's output size does not reach XNU's RAM";
    return p;
  }
  uint32_t used[4] = {};
  for (unsigned i = 0; i < p.groups; ++i) {
    const uint32_t smr = rd(smrOffset(i));
    if (!(smr & 0x80000000u)) {
      ++p.freeGroups;
      continue;
    }
    if (covers(smr, kStreamFirst) || covers(smr, kStreamSecond)) {
      p.error = "a video stream already has a stream-match entry (sm8750-video=1 lists it): not replaced";
      return p;
    }
    const uint32_t s2cr = rd(s2crOffset(i));
    if (((s2cr >> 16) & 3u) == 0 && (s2cr & 0xffu) < p.banks) used[(s2cr & 0x7fu) / 32] |= 1u << ((s2cr & 0x7fu) % 32);
  }
  // Two free groups, the highest first.
  unsigned taken = 0;
  for (unsigned i = p.groups; i-- > 0 && taken < 2;) {
    if (rd(smrOffset(i)) & 0x80000000u) continue;
    p.group[taken++] = i;
  }
  if (taken < 2) {
    p.error = "fewer than two free stream-match groups";
    return p;
  }
  for (unsigned b = p.banks - 1; b-- > 0;) {   // banks - 2 down to 0
    if ((used[b / 32] >> (b % 32)) & 1u) continue;
    if (rd((p.pages + b) * 4096 + kSctlr) & kSctlrM) continue;   // translation on: someone's
    p.bank = b;
    break;
  }
  if (p.bank == ~0u) {
    p.error = "no free context bank";
    return p;
  }
  for (unsigned k = 0; k < 2; ++k) {
    p.smrFound[k] = rd(smrOffset(p.group[k]));
    p.s2crFound[k] = rd(s2crOffset(p.group[k]));
  }
  p.asid = p.bank;   // Same shared ASID namespace contract as Sm8750Wifi.
  p.sctlrFound = rd(p.cb() + kSctlr);
  p.cbarFound = rd(cbarOffset(p.bank));
  p.cba2rFound = rd(cba2rOffset(p.bank));
  for (unsigned i = 0; i < 9; ++i) p.bankFound[i] = rd(p.cb() + kBankWords[i]);
  return p;
}

// --------------------------------------------------------------------------------------------------------------- the table
// Pre-allocated page-table pool sized from the IOVA range it covers: L1 + L2 + L3 tables for
// [kIovaBase, kIovaBase + kUcRegionBytes) (4 pages) or [kZeroCopyBase, kIovaLimit) (1284 pages).
constexpr uint64_t kL1Span = 1ull << 30, kL2Span = 1ull << 21;
constexpr unsigned tablePagesForRange(uint64_t start, uint64_t end)
{
  if (end <= start) return 1u;
  const uint64_t firstL1 = start >> 30, lastL1 = (end - 1u) >> 30;
  const uint64_t firstL2 = start >> 21, lastL2 = (end - 1u) >> 21;
  return unsigned(1u + (lastL1 - firstL1 + 1u) + (lastL2 - firstL2 + 1u));
}
constexpr uint32_t kZeroCopyBase = 0x40000000u;
constexpr uint32_t kZeroCopyEnd = kIovaBase;
constexpr uint32_t kZeroCopyBytes = kZeroCopyEnd - kZeroCopyBase;
static_assert(kZeroCopyBase > kCpStart + kCpSize, "zero-copy window must lie above TZ CP");
static_assert(kZeroCopyBase + kZeroCopyBytes == kIovaBase && kZeroCopyEnd < kIovaLimit,
              "zero-copy window must end at kIovaBase and stay below Iris dma_mask");
constexpr unsigned kTablePages = tablePagesForRange(kIovaBase, uint64_t(kIovaBase) + kUcRegionBytes);
constexpr unsigned kWindowPages = kUcRegionBytes / 4096, kUcPages = kUcBytes / 4096;
constexpr unsigned kMaxSessionTablePages = tablePagesForRange(kZeroCopyBase, kIovaLimit);
static_assert(kWindowPages == 2 * 512, "two level-3 tables");
constexpr uint64_t kOutMask = 0x0000fffffffff000ull;
constexpr uint64_t kDescTable = 3, kDescPage = 3, kAf = 1ull << 10, kShInner = 3ull << 8, kApRw = 1ull << 6, kAttrCache = 1ull << 2;
constexpr uint64_t tableDesc(uint64_t pa) { return (pa & kOutMask) | kDescTable; }
// Linux arm_lpae_prot_to_pte for IOMMU_CACHE: AttrIndx 1 (MAIR0 0xff WB-RWA), SH_IS (3).
constexpr uint64_t pageDesc(uint64_t pa) { return (pa & kOutMask) | kAf | kShInner | kApRw | kAttrCache | kDescPage; }
struct PageOps {
  void *ctx = nullptr;
  // Allocate one 4 KiB SMMU table page (< 2^36, managedPage(outPa) == true).
  bool (*alloc)(void *ctx, uint64_t &outPa, uint64_t *&outCpu) = nullptr;
  // Lookup CPU VA for a dynamically allocated table page PA (nullptr if unknown).
  uint64_t *(*cpuForPa)(void *ctx, uint64_t pa) = nullptr;
  // Queue a detached dynamic table page PA for release after barrier + TLB sync.
  void (*deferFree)(void *ctx, uint64_t pa) = nullptr;
  // Free all deferred dynamic table pages (only after barrier + tlbSync or SMMU teardown).
  void (*commitFree)(void *ctx) = nullptr;
  // Release a freshly allocated dynamic page that was never published into any parent table.
  void (*freeUnused)(void *ctx, uint64_t pa) = nullptr;
};
struct DemandSlab {
  uint64_t pa[4] = {};
  uint64_t *cpu[4] = {};
  void *handle = nullptr;
  uint8_t count = 0;           // 1..4 valid 4 KiB pages backed by this slab
  uint8_t usedMask = 0;        // sub-pages currently live in the SMMU tree
  uint8_t pendingFreeMask = 0; // detached sub-pages awaiting commitFree after tlbSync
};
// Demand allocator for non-contiguous 4 KiB L2/L3 SMMU table pages backed by 1..4 page slabs
// (16 KiB XNU DMA slabs in the kernel). Maintains an O(1) PA -> sub-page map with backward-shift
// deletion so detached pages are never reused before commitFree() runs after TLB sync.
template <class Backing>
struct DemandPagePool {
  static constexpr unsigned kMaxSlabs = 320u; // up to 1280 dynamic 4 KiB pages for [kZeroCopyBase, kIovaLimit)
  static constexpr unsigned kHashCap = 4096u; // <= 31.25% load factor
  static constexpr uint16_t kHashEmpty = 0xffffu;
  Backing backing = {};
  DemandSlab slabs[kMaxSlabs] = {};
  uint16_t paHash[kHashCap] = {};
  unsigned activeSlabs = 0;
  unsigned activePages = 0;
  unsigned pendingPages = 0;

  DemandPagePool() { resetHash(); }
  void resetHash()
  {
    for (unsigned i = 0; i < kHashCap; ++i) paHash[i] = kHashEmpty;
  }
  static unsigned hashSlot(uint64_t pa)
  {
    const uint64_t n = pa >> 12;
    return unsigned(n ^ (n >> 12) ^ (n >> 24)) & (kHashCap - 1u);
  }
  uint64_t slabPa(uint16_t id) const { return slabs[id >> 2].pa[id & 3u]; }
  bool hashFind(uint64_t pa, uint16_t &outId) const
  {
    if (pa & 0xfffu) return false;
    unsigned i = hashSlot(pa);
    for (unsigned step = 0; step < kHashCap; ++step) {
      const uint16_t id = paHash[i];
      if (id == kHashEmpty) return false;
      if (slabPa(id) == pa) {
        outId = id;
        return true;
      }
      i = (i + 1u) & (kHashCap - 1u);
    }
    return false;
  }
  bool hashInsert(uint64_t pa, uint16_t id)
  {
    unsigned i = hashSlot(pa);
    for (unsigned step = 0; step < kHashCap; ++step) {
      if (paHash[i] == kHashEmpty) {
        paHash[i] = id;
        return true;
      }
      if (slabPa(paHash[i]) == pa) return false;
      i = (i + 1u) & (kHashCap - 1u);
    }
    return false;
  }
  void hashRemove(uint64_t pa)
  {
    constexpr unsigned mask = kHashCap - 1u;
    unsigned i = hashSlot(pa);
    for (unsigned step = 0; step < kHashCap; ++step) {
      const uint16_t id = paHash[i];
      if (id == kHashEmpty) return;
      if (slabPa(id) == pa) {
        unsigned gap = i;
        unsigned cur = (i + 1u) & mask;
        while (paHash[cur] != kHashEmpty) {
          const unsigned home = hashSlot(slabPa(paHash[cur]));
          if (((cur - home) & mask) >= ((cur - gap) & mask)) {
            paHash[gap] = paHash[cur];
            gap = cur;
          }
          cur = (cur + 1u) & mask;
        }
        paHash[gap] = kHashEmpty;
        return;
      }
      i = (i + 1u) & mask;
    }
  }
  bool alloc(uint64_t &outPa, uint64_t *&outCpu)
  {
    for (unsigned s = 0; s < kMaxSlabs; ++s) {
      DemandSlab &slab = slabs[s];
      if (!slab.handle) continue;
      const uint8_t busy = uint8_t(slab.usedMask | slab.pendingFreeMask);
      for (unsigned k = 0; k < slab.count; ++k) {
        if (busy & (1u << k)) continue;
        const uint16_t id = uint16_t((s << 2) | k);
        if (!hashInsert(slab.pa[k], id)) return false;
        slab.usedMask |= uint8_t(1u << k);
        ++activePages;
        outPa = slab.pa[k];
        outCpu = slab.cpu[k];
        return true;
      }
    }
    unsigned freeSlot = kMaxSlabs;
    for (unsigned s = 0; s < kMaxSlabs; ++s) {
      if (!slabs[s].handle) {
        freeSlot = s;
        break;
      }
    }
    if (freeSlot == kMaxSlabs) return false;
    DemandSlab fresh;
    if (!backing.allocSlab(fresh)) return false;
    bool valid = fresh.handle && fresh.count >= 1u && fresh.count <= 4u;
    for (unsigned k = 0; valid && k < fresh.count; ++k) {
      uint16_t dup = 0;
      valid = fresh.cpu[k] && !(fresh.pa[k] & 0xfffu) && managedPage(fresh.pa[k]) && !hashFind(fresh.pa[k], dup);
      for (unsigned j = 0; valid && j < k; ++j)
        if (fresh.pa[j] == fresh.pa[k]) valid = false;
    }
    if (!valid) {
      if (fresh.handle) backing.freeSlab(fresh.handle);
      return false;
    }
    slabs[freeSlot] = fresh;
    slabs[freeSlot].usedMask = 1u;
    slabs[freeSlot].pendingFreeMask = 0u;
    const uint16_t id = uint16_t(freeSlot << 2);
    if (!hashInsert(slabs[freeSlot].pa[0], id)) {
      backing.freeSlab(slabs[freeSlot].handle);
      slabs[freeSlot] = DemandSlab{};
      return false;
    }
    ++activeSlabs;
    ++activePages;
    outPa = slabs[freeSlot].pa[0];
    outCpu = slabs[freeSlot].cpu[0];
    return true;
  }
  uint64_t *cpuForPa(uint64_t pa) const
  {
    uint16_t id = 0;
    if (!hashFind(pa, id)) return nullptr;
    const DemandSlab &slab = slabs[id >> 2];
    const unsigned k = id & 3u;
    if (!slab.handle || k >= slab.count || !(slab.usedMask & (1u << k))) return nullptr;
    return slab.cpu[k];
  }
  void deferFree(uint64_t pa)
  {
    uint16_t id = 0;
    if (!hashFind(pa, id)) return;
    DemandSlab &slab = slabs[id >> 2];
    const uint8_t bit = uint8_t(1u << (id & 3u));
    if (!slab.handle || !(slab.usedMask & bit)) return;
    slab.usedMask &= uint8_t(~bit);
    slab.pendingFreeMask |= bit;
    if (activePages) --activePages;
    ++pendingPages;
  }
  void commitFree()
  {
    if (!pendingPages) return;
    for (unsigned s = 0; s < kMaxSlabs; ++s) {
      DemandSlab &slab = slabs[s];
      if (!slab.handle || !slab.pendingFreeMask) continue;
      for (unsigned k = 0; k < slab.count; ++k) {
        const uint8_t bit = uint8_t(1u << k);
        if (!(slab.pendingFreeMask & bit)) continue;
        hashRemove(slab.pa[k]);
        slab.pendingFreeMask &= uint8_t(~bit);
        if (pendingPages) --pendingPages;
      }
      if (!slab.usedMask && !slab.pendingFreeMask) {
        backing.freeSlab(slab.handle);
        slab = DemandSlab{};
        if (activeSlabs) --activeSlabs;
      }
    }
  }
  void freeUnused(uint64_t pa)
  {
    uint16_t id = 0;
    if (!hashFind(pa, id)) return;
    DemandSlab &slab = slabs[id >> 2];
    const uint8_t bit = uint8_t(1u << (id & 3u));
    if (!slab.handle || !(slab.usedMask & bit)) return;
    hashRemove(pa);
    slab.usedMask &= uint8_t(~bit);
    if (activePages) --activePages;
    if (!slab.usedMask && !slab.pendingFreeMask) {
      backing.freeSlab(slab.handle);
      slab = DemandSlab{};
      if (activeSlabs) --activeSlabs;
    }
  }
  void freeAll()
  {
    for (unsigned s = 0; s < kMaxSlabs; ++s) {
      if (slabs[s].handle) {
        backing.freeSlab(slabs[s].handle);
        slabs[s] = DemandSlab{};
      }
    }
    resetHash();
    activeSlabs = activePages = pendingPages = 0;
  }
  template <class Fn>
  bool forEachSlabPage(Fn &&fn) const
  {
    for (unsigned s = 0; s < kMaxSlabs; ++s) {
      const DemandSlab &slab = slabs[s];
      if (!slab.handle) continue;
      for (unsigned k = 0; k < slab.count; ++k)
        if (!fn(slab.pa[k])) return false;
    }
    return true;
  }
  static bool allocThunk(void *ctx, uint64_t &outPa, uint64_t *&outCpu)
  {
    return static_cast<DemandPagePool *>(ctx)->alloc(outPa, outCpu);
  }
  static uint64_t *cpuForPaThunk(void *ctx, uint64_t pa)
  {
    return static_cast<const DemandPagePool *>(ctx)->cpuForPa(pa);
  }
  static void deferFreeThunk(void *ctx, uint64_t pa) { static_cast<DemandPagePool *>(ctx)->deferFree(pa); }
  static void commitFreeThunk(void *ctx) { static_cast<DemandPagePool *>(ctx)->commitFree(); }
  static void freeUnusedThunk(void *ctx, uint64_t pa) { static_cast<DemandPagePool *>(ctx)->freeUnused(pa); }
  PageOps pageOps()
  {
    return PageOps{this, &allocThunk, &cpuForPaThunk, &deferFreeThunk, &commitFreeThunk, &freeUnusedThunk};
  }
};
struct Tables {
  uint64_t *cpu = nullptr;   // pageCount x 512 descriptors, ordered with dsb before coherent SMMU walks
  uint64_t pa = 0;           // of page 0; 4 KiB aligned, all static table pages contiguous
  unsigned pageCount = kTablePages;
  unsigned usedPages = 0;
  unsigned dynamicPages = 0;
  bool lastAllocOom = false; // set when allocTable() failed due to demand-pool exhaustion
  PageOps ops = {};
};
inline bool isStaticTablePa(const Tables &t, uint64_t pa)
{
  return t.cpu && !(pa & 0xfffu) && pa >= t.pa && ((pa - t.pa) >> 12) < t.pageCount;
}
inline uint64_t *tablePtr(const Tables &t, uint64_t pa)
{
  if (!t.cpu || (pa & 0xfffu)) return nullptr;
  if (pa >= t.pa) {
    const uint64_t idx = (pa - t.pa) >> 12;
    if (idx < t.pageCount) return t.cpu + idx * 512;
  }
  if (t.ops.cpuForPa) return t.ops.cpuForPa(t.ops.ctx, pa);
  return nullptr;
}
inline bool allocTable(Tables &t, uint64_t &outPa, uint64_t *&outCpu, bool *outDynamic = nullptr)
{
  if (outDynamic) *outDynamic = false;
  if (!t.cpu) return false;
  if (t.usedPages < t.pageCount) {
    const unsigned idx = t.usedPages++;
    outPa = t.pa + uint64_t(idx) * 4096ull;
    outCpu = t.cpu + idx * 512;
    for (unsigned i = 0; i < 512; ++i) outCpu[i] = 0;
    return true;
  }
  if (t.ops.alloc) {
    uint64_t pa = 0;
    uint64_t *cpu = nullptr;
    if (!t.ops.alloc(t.ops.ctx, pa, cpu)) {
      t.lastAllocOom = true;
      return false;
    }
    if (!cpu || (pa & 0xfffu) || !managedPage(pa)) {
      if (t.ops.freeUnused) t.ops.freeUnused(t.ops.ctx, pa);
      return false;
    }
    for (unsigned i = 0; i < 512; ++i) cpu[i] = 0;
    ++t.dynamicPages;
    if (outDynamic) *outDynamic = true;
    outPa = pa;
    outCpu = cpu;
    return true;
  }
  return false;
}
inline bool reset(Tables &t)
{
  if (!t.cpu || (t.pa & 0xfff) || !t.pageCount || t.dynamicPages) return false;
  for (unsigned i = 0; i < t.pageCount * 512; ++i) t.cpu[i] = 0;
  t.usedPages = 1;
  t.dynamicPages = 0;
  t.lastAllocOom = false;
  return true;
}
inline bool map(Tables &t, uint32_t iova, uint64_t pa)
{
  if (!t.cpu || (t.pa & 0xfff) || (iova & 0xfff) || (pa & 0xfff) || !managedPage(pa) ||
      !t.usedPages || t.usedPages > t.pageCount)
    return false;
  uint64_t *l1 = t.cpu;
  const unsigned i1 = iova >> 30;
  uint64_t *l2 = nullptr;
  uint64_t newL2Pa = 0;
  bool l2Fresh = false, l2Dyn = false;
  if ((l1[i1] & 3) != kDescTable) {
    if (!allocTable(t, newL2Pa, l2, &l2Dyn)) return false;
    l2Fresh = true;
  } else {
    l2 = tablePtr(t, l1[i1] & kOutMask);
    if (!l2) return false;
  }
  const unsigned i2 = (iova >> 21) & 511u;
  uint64_t *l3 = nullptr;
  if ((l2[i2] & 3) != kDescTable) {
    uint64_t l3Pa = 0;
    if (!allocTable(t, l3Pa, l3)) {
      if (l2Fresh) {
        if (l2Dyn) {
          if (t.dynamicPages) --t.dynamicPages;
          if (t.ops.freeUnused) t.ops.freeUnused(t.ops.ctx, newL2Pa);
        } else if (t.usedPages > 1) {
          --t.usedPages;
        }
      }
      return false;
    }
    // Order child-table zeroing before coherent ISH SMMU table walks observe the parent descriptor.
    __atomic_store_n(&l2[i2], tableDesc(l3Pa), __ATOMIC_RELEASE);
  } else {
    l3 = tablePtr(t, l2[i2] & kOutMask);
    if (!l3) return false;
  }
  if (l2Fresh) __atomic_store_n(&l1[i1], tableDesc(newL2Pa), __ATOMIC_RELEASE);
  __atomic_store_n(&l3[(iova >> 12) & 511u], pageDesc(pa), __ATOMIC_RELAXED);
  return true;
}
inline void unmap(Tables &t, uint32_t iova, unsigned count)
{
  if (!t.cpu || (t.pa & 0xfff) || (iova & 0xfff) || !count || !t.usedPages || t.usedPages > t.pageCount)
    return;
  uint64_t cur = iova;
  uint64_t end = uint64_t(iova) + uint64_t(count) * 4096ull;
  if (end > (1ull << 32)) end = 1ull << 32;
  while (cur < end) {
    const uint64_t d1 = t.cpu[cur >> 30];
    if ((d1 & 3) != kDescTable) {
      cur = (cur + kL1Span) & ~(kL1Span - 1u);
      continue;
    }
    uint64_t *l2 = tablePtr(t, d1 & kOutMask);
    if (!l2) {
      cur = (cur + kL1Span) & ~(kL1Span - 1u);
      continue;
    }
    const uint64_t d2 = l2[(cur >> 21) & 511u];
    if ((d2 & 3) != kDescTable) {
      cur = (cur + kL2Span) & ~(kL2Span - 1u);
      continue;
    }
    uint64_t *l3 = tablePtr(t, d2 & kOutMask);
    if (!l3) {
      cur = (cur + kL2Span) & ~(kL2Span - 1u);
      continue;
    }
    uint64_t nextL2 = (cur + kL2Span) & ~(kL2Span - 1u);
    if (nextL2 > end) nextL2 = end;
    while (cur < nextL2) {
      __atomic_store_n(&l3[(cur >> 12) & 511u], 0ull, __ATOMIC_RELAXED);
      cur += 4096ull;
    }
  }
}
// Detach any empty dynamically-allocated L3 tables overlapping [iova, iova + bytes).
// Safe for concurrent multi-session leases: never frees L2 tables while sessions run, never touches
// static UC tables, and only detaches an L3 page once all 512 leaf PTEs are zero.
// Caller MUST run barrier + tlbSync (when bank is active) before commitDeferredFrees().
inline unsigned detachEmptyL3InRange(Tables &t, uint32_t iova, uint32_t bytes)
{
  if (!t.cpu || !t.ops.deferFree || !t.dynamicPages || !bytes) return 0;
  uint64_t cur = uint64_t(iova) & ~(kL2Span - 1u);
  uint64_t end = uint64_t(iova) + uint64_t(bytes);
  if (end > (1ull << 32)) end = 1ull << 32;
  unsigned detached = 0;
  while (cur < end) {
    const uint64_t d1 = t.cpu[cur >> 30];
    if ((d1 & 3) != kDescTable) {
      cur = (cur + kL1Span) & ~(kL1Span - 1u);
      continue;
    }
    uint64_t *l2 = tablePtr(t, d1 & kOutMask);
    if (!l2) {
      cur = (cur + kL1Span) & ~(kL1Span - 1u);
      continue;
    }
    const unsigned i2 = (cur >> 21) & 511u;
    const uint64_t d2 = l2[i2];
    if ((d2 & 3) == kDescTable) {
      const uint64_t l3Pa = d2 & kOutMask;
      if (!isStaticTablePa(t, l3Pa)) {
        uint64_t *l3 = tablePtr(t, l3Pa);
        if (l3) {
          bool empty = true;
          for (unsigned p = 0; p < 512; ++p) {
            if (l3[p]) {
              empty = false;
              break;
            }
          }
          if (empty) {
            __atomic_store_n(&l2[i2], 0ull, __ATOMIC_RELAXED);
            if (t.dynamicPages) --t.dynamicPages;
            t.ops.deferFree(t.ops.ctx, l3Pa);
            ++detached;
          }
        }
      }
    }
    cur += kL2Span;
  }
  return detached;
}
// Detach all remaining dynamic L2/L3 tables on full VPU teardown (bank detached and powered off).
inline unsigned detachSessionTables(Tables &t)
{
  if (!t.cpu || !t.ops.deferFree || !t.dynamicPages) return 0;
  unsigned detached = 0;
  for (unsigned i1 = 0; i1 < 4u; ++i1) {
    const uint64_t d1 = t.cpu[i1];
    if ((d1 & 3) != kDescTable) continue;
    const uint64_t l2Pa = d1 & kOutMask;
    uint64_t *l2 = tablePtr(t, l2Pa);
    if (l2) {
      for (unsigned i2 = 0; i2 < 512u; ++i2) {
        const uint64_t d2 = l2[i2];
        if ((d2 & 3) != kDescTable) continue;
        const uint64_t l3Pa = d2 & kOutMask;
        if (isStaticTablePa(t, l3Pa)) continue;
        __atomic_store_n(&l2[i2], 0ull, __ATOMIC_RELAXED);
        if (t.dynamicPages) --t.dynamicPages;
        t.ops.deferFree(t.ops.ctx, l3Pa);
        ++detached;
      }
    }
    if (!isStaticTablePa(t, l2Pa)) {
      __atomic_store_n(&t.cpu[i1], 0ull, __ATOMIC_RELAXED);
      if (t.dynamicPages) --t.dynamicPages;
      t.ops.deferFree(t.ops.ctx, l2Pa);
      ++detached;
    }
  }
  return detached;
}
inline void commitDeferredFrees(Tables &t)
{
  if (t.ops.commitFree) t.ops.commitFree(t.ops.ctx);
}
// pages: the UC region's kUcPages physical 4 KiB pages; scratch: a zeroed 4 KiB page for the rest of the window. False when a page
// is not a 4 KiB-aligned page of XNU's RAM.
inline bool build(Tables &t, const uint64_t *pages, unsigned count, uint64_t scratch)
{
  if (!t.cpu || (t.pa & 0xfff) || count != kUcPages) return false;
  if (t.pageCount < kTablePages || t.pageCount > kMaxSessionTablePages) return false;
  if (!reset(t)) return false;
  for (unsigned i = 0; i < kWindowPages; ++i)
    if (!map(t, kIovaBase + 4096u * i, i < count ? pages[i] : scratch)) return false;
  return true;
}
// The translation our table gives an IOVA (the SMMU's walk over the CPU's view): 0 when it faults.
inline uint64_t walk(const Tables &t, uint32_t iova)
{
  auto at = [&](uint64_t pa) -> uint64_t {
    const uint64_t *base = tablePtr(t, pa & ~0xfffull);
    if (!base) return 0;
    return base[(pa & 0xfffull) >> 3];
  };
  uint64_t d = at(t.pa + 8 * (iova >> 30));
  if ((d & 3) != kDescTable) return 0;
  d = at((d & kOutMask) + 8 * ((iova >> 21) & 511u));
  if ((d & 3) != kDescTable) return 0;
  d = at((d & kOutMask) + 8 * ((iova >> 12) & 511u));
  if ((d & 3) != kDescPage || !(d & kAf)) return 0;
  return (d & kOutMask) | (iova & 0xfff);
}

// ------------------------------------------------------------------------------------------------------- the bank and routes
// The bank programmed completely, translation on, then each stream's S2CR and SMR; TLBs maintained. nullptr on success, else what
// failed (the caller then tears down what was written). The Ops write offsets from kSmmu (logged once each).
template <class O>
bool tlbSync(O &ops, uint32_t cb)
{
  ops.wr(kSmmu + cb + kTlbiAll, 0xffffffffu, "smmu bank TLBIALL");
  ops.wr(kSmmu + cb + kTlbSync, 0xffffffffu, "smmu bank TLBSYNC");
  uint32_t last = 0;
  const bool ok = ops.poll(kSmmu + cb + kTlbStatus, 1, 0, kSyncPolls, 1, &last);
  if (!ok) ops.hw.note("smmu: bank sync cb %#x timed out, status %08x", cb, last);
  return ok;
}
template <class O>
bool globalSync(O &ops)
{
  ops.wr(kSmmu + kTlbiAllNsnh, 0xffffffffu, "smmu TLBIALLNSNH");
  ops.wr(kSmmu + kTlbGsync, 0xffffffffu, "smmu sTLBGSYNC");
  uint32_t last = 0;
  const bool ok = ops.poll(kSmmu + kTlbGstatus, 1, 0, kSyncPolls, 1, &last);
  ops.hw.note("smmu: global sync result %u status %08x", unsigned(ok), last);
  return ok;
}

// Recheck immediately before the first write. This detects stale plans, not an atomic reservation across kexts.
template <class O>
const char *available(const Plan &p, O &ops)
{
  auto rd = [&](uint32_t off) { return ops.rd(kSmmu + off); };
  if (rd(kScr0) != p.scr0 || rd(kIdr0) != p.idr0 || rd(kIdr1) != p.idr1 || rd(kIdr2) != p.idr2)
    return "SMMU geometry changed since plan";
  for (unsigned k = 0; k < 2; ++k)
    if (rd(smrOffset(p.group[k])) != p.smrFound[k] || rd(s2crOffset(p.group[k])) != p.s2crFound[k])
      return "a selected stream group changed since plan";
  if (rd(p.cb() + kSctlr) != p.sctlrFound || rd(cbarOffset(p.bank)) != p.cbarFound || rd(cba2rOffset(p.bank)) != p.cba2rFound)
    return "the selected bank changed since plan";
  for (unsigned i = 0; i < 9; ++i)
    if (rd(p.cb() + kBankWords[i]) != p.bankFound[i]) return "the selected S1 bank words changed since plan";
  for (unsigned g = 0; g < p.groups; ++g) {
    const uint32_t smr = rd(smrOffset(g));
    if (!(smr & 0x80000000u)) continue;
    if (covers(smr, kStreamFirst) || covers(smr, kStreamSecond)) return "a video SID acquired a route since plan";
    const uint32_t s2cr = rd(s2crOffset(g));
    if ((s2cr & 0x300ffu) == p.bank) return "the selected bank acquired a stream since plan";
  }
  return nullptr;
}

struct Routed {
  bool bank = false;           // the bank's registers were written
  bool group[2] = {};          // the group's S2CR was written
};

// A stable fingerprint is a checkable no-competition precondition, not an atomic cross-kext lock. Check it again before
// publishing either SID. Every active S1 bank's TTBR0 and TTBR1 shares the ASID namespace when ASIDPNE reads zero.
template <class O>
const char *owners(const Plan &p, O &ops, uint64_t &stamp)
{
  stamp = 1469598103934665603ull;
  auto mix = [&](uint32_t v) { stamp = (stamp ^ v) * 1099511628211ull; };
  for (unsigned g = 0; g < p.groups; ++g) {
    if (g == p.group[0] || g == p.group[1]) continue;
    mix(ops.rd(kSmmu + smrOffset(g)));
    mix(ops.rd(kSmmu + s2crOffset(g)));
  }
  for (unsigned b = 0; b < p.banks; ++b) {
    if (b == p.bank) continue;
    const uint64_t cb = kSmmu + (p.pages + b) * 4096;
    const uint32_t sctlr = ops.rd(cb + kSctlr);
    mix(sctlr);
    if (!(sctlr & kSctlrM)) continue;
    const uint32_t cbar = ops.rd(kSmmu + cbarOffset(b));
    mix(cbar);
    if (((cbar >> 16) & 3u) == 0) continue;   // S2 has no S1 ASID.
    const uint32_t t0 = ops.rd(cb + kTtbr0Hi), t1 = ops.rd(cb + kTtbr1Hi);
    mix(t0); mix(t1);
    if (((t0 >> 16) & 0xffffu) == p.asid || ((t1 >> 16) & 0xffffu) == p.asid) {
      ops.hw.note("smmu: ASID conflict bank %u asid %u active-bank %u ttbr-hi %08x/%08x", p.bank, p.asid, b, t0, t1);
      return "our ASID is held by an active S1 bank";
    }
  }
  return nullptr;
}

template <class O>
bool verify(O &ops, const char *word, uint64_t pa, uint32_t want, uint32_t mask)
{
  const uint32_t got = ops.rd(pa), mismatch = (want ^ got) & mask;
  ops.hw.note("smmu: verify %s want %08x got %08x mask %08x mismatch %08x %s", word, want, got, mask, mismatch,
              mismatch ? "FAIL" : "PASS");
  return !mismatch;
}

template <class O>
const char *apply(const Plan &p, uint64_t tablePa, O &ops, Routed &done)
{
  if (p.error) return p.error;
  if (!tablePa || (tablePa & 0xfff) || (tablePa + kTablePages * 4096 - 1) >> kPaBits[p.pasize])
    return "the table is not aligned or exceeds the output size";
  const char *conflict = available(p, ops);
  uint64_t before = 0, after = 0;
  if (!conflict) conflict = owners(p, ops, before);
  ops.hw.note("smmu: V3 recheck %s bank %u ASID %u owners %016llx", conflict ? conflict : "clear", p.bank,
              p.asid, (unsigned long long)before);
  if (conflict) return conflict;
  const uint32_t cb = p.cb();
  done.bank = true;
  ops.wr(kSmmu + cb + kSctlr, 0, "smmu bank SCTLR: translation off while programmed");
  if (!verify(ops, "SCTLR-off", kSmmu + cb + kSctlr, 0, kSctlrM)) return "bank translation did not stop";
  ops.wr(kSmmu + cba2rOffset(p.bank), kCba2rVa64, "smmu CBA2R: VA64");
  ops.wr(kSmmu + cbarOffset(p.bank), kCbarStage1, "smmu CBAR: stage 1, stage 2 bypass");
  ops.wr(kSmmu + cb + kTcr2, tcr2For(p.pasize), "smmu bank TCR2: PASize, SEP upstream");
  ops.wr(kSmmu + cb + kTcr, kTcrVideo, "smmu bank TCR: T0SZ 32, 4 KiB, coherent WBWA ISH walks");
  ops.wr(kSmmu + cb + kTtbr0Lo, uint32_t(tablePa), "smmu bank TTBR0 low: our table");
  ops.wr(kSmmu + cb + kTtbr0Hi, ttbrHi(tablePa, p.asid), "smmu bank TTBR0 high: PA and own ASID");
  ops.wr(kSmmu + cb + kTtbr1Lo, 0, "smmu bank TTBR1 low: none");
  ops.wr(kSmmu + cb + kTtbr1Hi, ttbrHi(0, p.asid), "smmu bank TTBR1 high: own ASID, EPD1");
  ops.wr(kSmmu + cb + kContextIdr, 0, "smmu bank CONTEXTIDR");
  ops.wr(kSmmu + cb + kMair0, kMair0Video, "smmu bank MAIR0: Linux LPAE attrs (idx1 WB-RWA)");
  ops.wr(kSmmu + cb + kMair1, 0, "smmu bank MAIR1");
  const uint32_t fsr = ops.rd(kSmmu + cb + kFsr);
  ops.hw.note("smmu: stale FSR raw %08x fault-bits %08x format %u valid %u", fsr, fsr & kFsrFaults, (fsr >> 9) & 3,
              unsigned((fsr & kFsrFaults) != 0));
  if (fsr & kFsrSs) ops.wr(kSmmu + cb + kResume, 1, "smmu bank RESUME: terminate a stalled transaction");
  if (fsr & kFsrFaults) ops.wr(kSmmu + cb + kFsr, fsr & kFsrFaults, "smmu bank FSR: stale faults cleared");
  if (!tlbSync(ops, cb)) return "the bank's TLB sync did not finish";
  ops.wr(kSmmu + cb + kSctlr, kSctlrVideo, "smmu bank SCTLR: M TRE AFE CFRE, optional ASIDPNE");
  bool ok = true;
  auto check = [&](const char *word, uint32_t off, uint32_t want, uint32_t mask = 0xffffffffu) {
    ok = verify(ops, word, kSmmu + off, want, mask) && ok;   // Do not short-circuit the evidence.
  };
  check("SCTLR", cb + kSctlr, kSctlrVideo, kSctlrRequired);
  check("CBA2R", cba2rOffset(p.bank), kCba2rVa64);
  check("CBAR", cbarOffset(p.bank), kCbarStage1);
  check("TCR", cb + kTcr, kTcrVideo);
  check("TCR2", cb + kTcr2, tcr2For(p.pasize), kTcr2Fields);
  const uint32_t tcr2 = ops.rd(kSmmu + cb + kTcr2);
  ops.hw.note("smmu: TCR2 fields PASize %u SEP %u AS %u TBI %02x tolerated %02x", tcr2 & 7, (tcr2 >> 15) & 7,
              (tcr2 >> 4) & 1, tcr2 & kTcr2Tbi, kTcr2Tbi);
  check("TTBR0-lo", cb + kTtbr0Lo, uint32_t(tablePa));
  check("TTBR0-hi", cb + kTtbr0Hi, ttbrHi(tablePa, p.asid));
  check("TTBR1-lo", cb + kTtbr1Lo, 0);
  check("TTBR1-hi", cb + kTtbr1Hi, ttbrHi(0, p.asid));
  check("MAIR0", cb + kMair0, kMair0Video);
  check("MAIR1", cb + kMair1, 0);
  if (!ok) return "the S1 bank fields do not read back (see verify FAIL)";
  conflict = owners(p, ops, after);
  ops.hw.note("smmu: owners before-routes %016llx->%016llx ASID %u result %u", (unsigned long long)before,
              (unsigned long long)after, p.asid, unsigned(!conflict && before == after));
  if (conflict || before != after) return conflict ? conflict : "other SMMU owners changed during bank apply";
  // Recheck the selected groups immediately before publishing. Program and verify BOTH S2CRs before either SMR.
  for (unsigned k = 0; k < 2; ++k) {
    const unsigned g = p.group[k];
    if (ops.rd(kSmmu + smrOffset(g)) != p.smrFound[k] || ops.rd(kSmmu + s2crOffset(g)) != p.s2crFound[k])
      return "a selected group changed during bank apply";
  }
  for (unsigned k = 0; k < 2; ++k) {
    const unsigned g = p.group[k];
    done.group[k] = true;
    ops.wr(kSmmu + s2crOffset(g), p.bank, "smmu S2CR: translate through our bank");
    if (!verify(ops, "S2CR", kSmmu + s2crOffset(g), p.bank, kS2crFields))
      return "a stream's S2CR type/bank do not read back";
  }
  for (unsigned k = 0; k < 2; ++k) {
    const unsigned g = p.group[k];
    ops.hw.note("smmu: S2CR group %u TYPE/bank verified attributes want 00000000 got %08x", g,
                ops.rd(kSmmu + s2crOffset(g)) & kS2crAttrs);
    ops.wr(kSmmu + smrOffset(g), 0x80000000u | kStreams[k], "smmu SMR: valid, the video stream, mask 0");
    if (!verify(ops, "SMR", kSmmu + smrOffset(g), 0x80000000u | kStreams[k], 0xffffffffu))
      return "a stream's SMR does not read back";
  }
  if (!globalSync(ops)) return "the global TLB sync did not finish";
  return nullptr;
}

// Capability rules from this project's CameraSmmu.h. Never write an unsupported as-found word through trapped MMIO.
inline bool s2crRestorable(uint32_t v, unsigned banks)
{
  const unsigned type = (v >> 16) & 3u;
  return type == 1 || type == 2 || (type == 0 && (v & 0xffu) < banks);
}
inline bool cbarRestorable(uint32_t v, uint32_t idr0)
{
  const unsigned type = (v >> 16) & 3u;
  if (type == 1) return (idr0 & kIdr0S1ts) != 0;
  if (type == 3) return (idr0 & (1u << 28)) && (idr0 & kIdr0S1ts) && (idr0 & (1u << 29));
  return (idr0 & (1u << 29)) != 0;
}

// Caller has confirmed PAS stopped (or never began), with c5 buses/NoC still held. On any unconfirmed detach keep ownership
// flags set: no caller may free DMA or remove those dependencies. An invalid SMR plus M=0 is a legal free state.
template <class O>
bool teardown(const Plan &p, O &ops, Routed &done)
{
  if (!done.bank && !done.group[0] && !done.group[1]) return true;
  for (unsigned k = 0; k < 2; ++k) {
    if (!done.group[k]) continue;
    ops.wr(kSmmu + smrOffset(p.group[k]), p.smrFound[k] & ~0x80000000u, "smmu release SMR: invalid");
    if (!verify(ops, "release-SMR", kSmmu + smrOffset(p.group[k]), p.smrFound[k] & ~0x80000000u, 0xffffffffu)) return false;
  }
  // Do not bypass/fault-probe a live route. Only after BOTH matches are confirmed invalid may the S2CR change.
  for (unsigned k = 0; k < 2; ++k) {
    if (!done.group[k]) continue;
    const unsigned g = p.group[k];
    const bool restore = s2crRestorable(p.s2crFound[k], p.banks);
    const uint32_t want = restore ? p.s2crFound[k] : kS2crFault;
    ops.wr(kSmmu + s2crOffset(g), want, restore ? "smmu release S2CR: legal as found" : "smmu release S2CR: fault, illegal baseline discarded");
    const uint32_t got = ops.rd(kSmmu + s2crOffset(g));
    // Known Qualcomm FAULT emulation may leave the already accepted translation. Never accept an arbitrary/illegal value.
    const bool fallback = !restore && (got & (kS2crFields)) == p.bank;
    ops.hw.note("smmu: release group %u smr %08x S2CR found %08x want %08x got %08x fallback %u result %u", g,
                ops.rd(kSmmu + smrOffset(g)), p.s2crFound[k], want, got, unsigned(fallback), unsigned(got == want || fallback));
    if (got != want && !fallback) return false;
  }
  // A newly acquired external reference is a conflict, never permission to disable its bank.
  for (unsigned g = 0; g < p.groups; ++g) {
    const uint32_t smr = ops.rd(kSmmu + smrOffset(g));
    if ((smr & 0x80000000u) && (ops.rd(kSmmu + s2crOffset(g)) & kS2crFields) == p.bank) {
      ops.hw.note("smmu: release conflict group %u still references bank %u: DMA held", g, p.bank);
      return false;
    }
  }
  if (done.bank) {
    const uint32_t cb = p.cb();
    ops.wr(kSmmu + cb + kSctlr, 0, "smmu release SCTLR: translation off");
    if (!verify(ops, "release-SCTLR", kSmmu + cb + kSctlr, 0, kSctlrM)) return false;
    if (!tlbSync(ops, cb)) return false;
    const bool restore = cbarRestorable(p.cbarFound, p.idr0) && p.cba2rFound == kCba2rVa64;
    if (restore) {
      ops.wr(kSmmu + cbarOffset(p.bank), p.cbarFound, "smmu release CBAR: supported as found");
      ops.wr(kSmmu + cba2rOffset(p.bank), p.cba2rFound, "smmu release CBA2R: legal VA64 as found");
    }
    // A partial apply must also have left a legal S1 pair before being called clean.
    const uint32_t cbar = ops.rd(kSmmu + cbarOffset(p.bank)), cba2r = ops.rd(kSmmu + cba2rOffset(p.bank));
    const bool legal = cbar == (restore ? p.cbarFound : kCbarStage1) && cba2r == (restore ? p.cba2rFound : kCba2rVa64);
    ops.hw.note("smmu: release bank %u M0 1 CBAR %08x CBA2R %08x found %08x kept-S1 %u result %u", p.bank, cbar, cba2r,
                p.cbarFound, unsigned(!restore), unsigned(legal));
    if (!legal) return false;
  }
  if (!globalSync(ops)) return false;
  for (unsigned k = 0; k < 2; ++k)
    if (done.group[k] && (ops.rd(kSmmu + smrOffset(p.group[k])) & 0x80000000u)) return false;
  if (done.bank && (ops.rd(kSmmu + p.cb() + kSctlr) & kSctlrM)) return false;
  done.bank = done.group[0] = done.group[1] = false;
  ops.hw.note("smmu: release complete result 1 routes invalid bank M0 TLB complete");
  return true;
}

struct Fault {
  uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, cbfrsynra = 0;
};
template <class O>
Fault fault(const Plan &p, O &ops)
{
  Fault f;
  const uint32_t cb = p.cb();
  f.fsr = ops.rd(kSmmu + cb + kFsr);
  f.farLo = ops.rd(kSmmu + cb + kFarLo);
  f.farHi = ops.rd(kSmmu + cb + kFarHi);
  f.fsynr0 = ops.rd(kSmmu + cb + kFsynr0);
  f.cbfrsynra = ops.rd(kSmmu + 0x1400 + 4 * p.bank);
  return f;
}

}  // namespace vsmmu
}  // namespace sm8750video
