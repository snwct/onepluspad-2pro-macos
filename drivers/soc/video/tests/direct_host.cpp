// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Host tests for direct zero-copy IOSurface decode: PixelBuffer attributes,
// CoreVideo layout admission, 9 explicit refusal reasons, and SMMU L1[1] pinning,
// LRU eviction, busy/full backpressure, and TLB quarantine lifecycle.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../VideoZeroCopy.h"
#include "../VideoBringup.h"
#include "../vt/Sm8750VideoVTContract.h"

using namespace sm8750video;
namespace zc = sm8750video::zerocopy;
namespace vt = sm8750video::vtcontract;

static int failures = 0;
#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

static bool containsBytes(const uint8_t *hay, uint32_t hayLen, const char *needle)
{
  const size_t nlen = std::strlen(needle);
  if (!nlen || hayLen < nlen) return false;
  for (uint32_t i = 0; i <= hayLen - nlen; ++i) {
    if (std::memcmp(hay + i, needle, nlen) == 0) return true;
  }
  return false;
}

static uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

static native::Layout makeLinearLayout(uint32_t w, uint32_t h, uint32_t codedW, uint32_t codedH,
                                       uint32_t depth, uint32_t codec = vtwire::cc("hvc1"))
{
  const bool ten = (depth == 10);
  const uint32_t bprAlign = ten ? 256u : 128u;
  const uint32_t sampleBytes = ten ? 2u : 1u;
  native::Layout l;
  l.width = w;
  l.height = h;
  l.codedWidth = codedW;
  l.codedHeight = codedH;
  l.cropLeft = 0;
  l.cropTop = 0;
  l.stride = alignUp(codedW * sampleBytes, bprAlign);
  l.scanlines = alignUp(codedH, 32u);
  l.yOffset = 0;
  l.uvOffset = l.stride * l.scanlines;
  const uint64_t pic = uint64_t(l.stride) * l.scanlines + uint64_t(l.stride) * (l.scanlines / 2u);
  l.bytes = uint32_t((pic + 4095ull) & ~4095ull);
  l.codec = codec;
  l.bitdepth = depth;
  l.format = vtwire::cc(ten ? "x420" : "420v");
  l.rawCount = 4;
  return l;
}

static vt::Surface makeMatchingSurface(const native::Layout &l, uint64_t p0Off = 0, uint64_t size = 0)
{
  vt::Surface s;
  s.id = 0x1234;
  s.format = l.format;
  s.planes = 2;
  s.plane[0] = {l.codedWidth, l.codedHeight, p0Off, l.stride, 0};
  s.plane[1] = {l.codedWidth / 2u, l.codedHeight / 2u, p0Off + l.uvOffset, l.stride, 0};
  s.size = size ? size : (p0Off + l.bytes);
  return s;
}

static void attributeTests()
{
  struct Case {
    uint32_t w, h, cw, ch, depth, bpr, extB, extR;
  };
  const Case cases[] = {
      {320, 240, 320, 240, 8, 128, 16, 0},
      {1280, 720, 1280, 720, 8, 128, 16, 0},
      {1920, 1080, 1920, 1088, 8, 128, 8, 0},
      {1920, 1080, 1920, 1088, 10, 256, 8, 0},
      {2560, 1440, 2560, 1440, 10, 256, 0, 0},
      {3840, 2160, 3840, 2160, 8, 128, 16, 0},
      {3840, 2160, 3840, 2160, 10, 256, 16, 0},
      {7680, 4320, 7680, 4320, 10, 256, 0, 0},
      {1280, 720, 1344, 768, 8, 128, 48, 64},
      {1920, 1080, 1920, 1120, 10, 256, 40, 0},
  };
  for (const auto &c : cases) {
    const auto a = zc::directAttributes(c.w, c.h, c.cw, c.ch, c.depth);
    CHECK(a.bytesPerRowAlignment == c.bpr);
    CHECK(a.planeAlignment == 4096u);
    CHECK(a.extendedPixelsBottom == c.extB);
    CHECK(a.extendedPixelsRight == c.extR);
  }

  vtwire::Plist plist;
  const int root = vt::pixelBufferAttributes(plist, 1280, 720, 1344, 768, vtwire::cc("420v"), 8);
  uint8_t plistBuf[512] = {};
  const uint32_t plistLen = root >= 0 ? plist.write(root, plistBuf, sizeof plistBuf) : 0;
  CHECK(root >= 0 && plist.ok() && plistLen > 41);
  CHECK(containsBytes(plistBuf, plistLen, "BytesPerRowAlignment"));
  CHECK(containsBytes(plistBuf, plistLen, "PlaneAlignment"));
  CHECK(containsBytes(plistBuf, plistLen, "ExtendedPixelsBottom"));
  CHECK(containsBytes(plistBuf, plistLen, "ExtendedPixelsRight"));

  vtwire::Plist plistNoExt;
  const int root2 = vt::pixelBufferAttributes(plistNoExt, 2560, 1440, 2560, 1440, vtwire::cc("x420"), 10);
  uint8_t plistBuf2[512] = {};
  const uint32_t plistLen2 = root2 >= 0 ? plistNoExt.write(root2, plistBuf2, sizeof plistBuf2) : 0;
  CHECK(root2 >= 0 && plistNoExt.ok() && plistLen2 > 41);
  CHECK(!containsBytes(plistBuf2, plistLen2, "ExtendedPixelsBottom"));
  CHECK(!containsBytes(plistBuf2, plistLen2, "ExtendedPixelsRight"));

  // surface() must accept padded coded width/height within directAttributes envelope, and reject excessive padding.
  const native::Layout padL = makeLinearLayout(1280, 720, 1344, 768, 8);
  vt::Surface padS = makeMatchingSurface(padL);
  CHECK(vt::surface(padS, 1280, 720, vtwire::cc("420v")));
  padS.plane[0].width = 1280 + 130;
  padS.plane[1].width = padS.plane[0].width / 2u;
  CHECK(!vt::surface(padS, 1280, 720, vtwire::cc("420v")));

  vt::Surface badH = makeMatchingSurface(padL);
  badH.plane[0].height = ((720u + 95u) & ~31u) + 2u;
  badH.plane[1].height = badH.plane[0].height / 2u;
  CHECK(!vt::surface(badH, 1280, 720, vtwire::cc("420v")));
}

static void planTests()
{
  const struct {
    uint32_t w, h, cw, ch, depth, codec, expectedStride, expectedUv, expectedBytes;
  } valids[] = {
      {1920, 1080, 1920, 1088, 8, vtwire::cc("avc1"), 1920, 2088960, 3133440},
      {3840, 2160, 3840, 2160, 8, vtwire::cc("avc1"), 3840, 8355840, 12533760},
      {3840, 2160, 3840, 2160, 10, vtwire::cc("hvc1"), 7680, 16711680, 25067520},
      {7680, 4320, 7680, 4320, 10, vtwire::cc("hvc1"), 15360, 66355200, 99532800},
      {1280, 720, 1344, 768, 8, vtwire::cc("vp09"), 1408, 1081344, 1622016},
  };
  for (const auto &v : valids) {
    const native::Layout l = makeLinearLayout(v.w, v.h, v.cw, v.ch, v.depth, v.codec);
    CHECK(l.stride == v.expectedStride && l.uvOffset == v.expectedUv && l.bytes == v.expectedBytes);
    const vt::Surface s = makeMatchingSurface(l, 4096);
    const auto p = vt::zeroCopyPlan(l, s, 4096, vsmmu::kZeroCopyBytes);
    CHECK(p.ok() && p.refused == nullptr && p.offset == 8192 && p.pages == l.bytes / 4096u);
    CHECK(vt::zeroCopyCompatible(l, s, 4096, vsmmu::kZeroCopyBytes));
  }

  // Test all 9 explicit zeroCopyPlan refusal reasons.
  const native::Layout baseL = makeLinearLayout(3840, 2160, 3840, 2160, 10);
  const vt::Surface baseS = makeMatchingSurface(baseL);
  auto checkRefused = [](const native::Layout &l, const vt::Surface &s, uint64_t allocOff,
                         uint32_t winBytes, const char *want) {
    const auto p = vt::zeroCopyPlan(l, s, allocOff, winBytes);
    CHECK(!p.ok() && p.refused && std::strcmp(p.refused, want) == 0);
  };

  // 1. "format"
  {
    vt::Surface s = baseS;
    s.format = vtwire::cc("420v");
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "format");
    vt::Surface nl = baseS;
    nl.plane[0].nonlinear = 1;
    checkRefused(baseL, nl, 0, vsmmu::kZeroCopyBytes, "format");
  }
  // 2. "crop-origin"
  {
    native::Layout l = baseL;
    l.cropLeft = 2;
    checkRefused(l, baseS, 0, vsmmu::kZeroCopyBytes, "crop-origin");
    l = baseL;
    l.cropTop = 2;
    checkRefused(l, baseS, 0, vsmmu::kZeroCopyBytes, "crop-origin");
  }
  // 3. "geometry"
  {
    native::Layout l = baseL;
    l.bytes = 0;
    checkRefused(l, baseS, 0, vsmmu::kZeroCopyBytes, "geometry");
    checkRefused(baseL, baseS, 0, baseL.bytes - 4096u, "geometry");
  }
  // 4. "alloc-offset-unaligned"
  checkRefused(baseL, baseS, 512, vsmmu::kZeroCopyBytes, "alloc-offset-unaligned");
  // 5. "plane-0-not-on-4KiB"
  {
    vt::Surface s = baseS;
    s.plane[0].offset = 64;
    s.plane[1].offset = 64 + baseL.uvOffset;
    s.size += 64;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "plane-0-not-on-4KiB");
  }
  // 6. "stride"
  {
    vt::Surface s = baseS;
    s.plane[0].stride += 256;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
    s = baseS;
    s.plane[1].stride += 256;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
  }
  // 7. "uv-offset"
  {
    vt::Surface s = baseS;
    s.plane[1].offset += 4096;
    s.size += 4096;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "uv-offset");
  }
  // 8. "short"
  {
    vt::Surface s = baseS;
    s.size -= 4096;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "short");
  }
  // 9. "partial-last-frame": 128x96 NV12 -> picture=18432 (4.5 pages), l.bytes=20480 (5 pages).
  {
    const native::Layout l = makeLinearLayout(128, 96, 128, 96, 8, vtwire::cc("avc1"));
    const uint64_t pic = uint64_t(l.stride) * l.scanlines + uint64_t(l.stride) * (l.scanlines / 2u);
    CHECK(pic == 18432 && l.bytes == 20480);
    const vt::Surface s = makeMatchingSurface(l, 0, pic);
    checkRefused(l, s, 0, vsmmu::kZeroCopyBytes, "partial-last-frame");
  }
}

struct MiniHw {
  uint32_t tlbStatus = 0;
  bool tlbStuck = false;
  unsigned bankSyncs = 0;
  unsigned globalSyncs = 0;
  unsigned barriers = 0;
  std::vector<uint32_t> syncAddrs;

  uint32_t rd(uint64_t addr) const
  {
    const uint32_t reg = uint32_t(addr - kSmmu) & 0xfffu;
    if (reg == vsmmu::kTlbStatus || reg == vsmmu::kTlbGstatus) return tlbStuck ? 1u : 0u;
    return 0;
  }
  void wr(uint64_t addr, uint32_t v)
  {
    const uint32_t off = uint32_t(addr - kSmmu);
    if (off == vsmmu::kTlbGsync) {
      ++globalSyncs;
    } else if ((off & 0xfffu) == vsmmu::kTlbSync) {
      ++bankSyncs;
      syncAddrs.push_back(off);
    }
    (void)v;
  }
  void delayUs(unsigned) {}
  void sleepMs(unsigned) {}
  uint64_t nowUs() const { return 1000; }
  void barrier() { ++barriers; }
  void note(const char *, ...) {}
  void stage(int, const char *) {}
  uint32_t mmWordsArr[SM8750_MM_CLIENTS] = {};
  uint32_t mmLockWord = 0;
  bool drv2Take(uint32_t *w = nullptr) { (void)w; return true; }
  void drv2Give() {}
  uint32_t *mmWords() { return mmWordsArr; }
  volatile uint32_t *mmLock() { return &mmLockWord; }
  int scmAuth(uint32_t, const void *, uint64_t) { return 0; }
  int scmMemSetup(uint32_t, uint64_t, uint64_t) { return 0; }
  int scmPasInit(uint32_t) { return 0; }
  int scmPasShutdown(uint32_t) { return 0; }
  int scmMpVideoVar(uint64_t, uint64_t) { return 0; }
  int scmRemoteState(uint32_t) { return 0; }
  const uint8_t *firmware(uint32_t *bytes)
  {
    if (bytes) *bytes = 0;
    return nullptr;
  }
  const uint8_t *cmdDb(uint32_t *bytes)
  {
    if (bytes) *bytes = 0;
    return nullptr;
  }
  bool dmaAlloc(Dma &) { return false; }
  void dmaFree(Dma &) {}
  bool dmaAllocArena(const Dma &, Arena &, uint32_t) { return false; }
  void dmaFreeArena(Arena &) {}
  void *lockSmmu() { return this; }
  void unlockSmmu(void *) {}
};

struct PinHandle {
  bool released = false;
  uint32_t walkAtRelease = 0;
  unsigned syncsAtRelease = 0;
};

static void smmuAndLifecycleTests()
{
  MiniHw hw;
  Bringup<MiniHw> b(hw);
  b.opt.level = 6;
  b.firstHfi = true;
  b.dmaHeld = true;
  b.pst.on = b.pst.railsUp = b.pst.busOn = b.pst.axi0 = b.pst.axi1 = b.pst.rcg = true;
  b.pst.ctrlGdsc = b.pst.ctrlFreerun = b.pst.ctrlClk = true;
  b.pst.codecGdsc = b.pst.codecFreerun = b.pst.codecClk = true;
  b.plan.pages = 128;
  b.plan.bank = 80;
  b.routed.bank = true;

  std::vector<uint64_t> tableMem(vsmmu::kMaxSessionTablePages * 512u, 0);
  b.tables.cpu = tableMem.data();
  b.tables.pa = 0x8e1000000ull;
  b.tables.pageCount = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> ucPages(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPages[i] = 0x900000000ull + uint64_t(i) * 4096ull;
  CHECK(vsmmu::build(b.tables, ucPages.data(), vsmmu::kUcPages, 0x8e0000000ull));

  constexpr unsigned kPages = 8;
  constexpr uint32_t kBufBytes = kPages * 4096u;
  Lease lease;
  lease.demand.mbpf = 1;
  CHECK(b.admit(lease) == kOk);
  CHECK(b.configureExternalBuffers(lease, kBufBytes, 3));
  CHECK(lease.extSlots.window.count == 3u);

  uint64_t pagesA[kPages], pagesB[kPages], pagesC[kPages], pagesD[kPages];
  for (unsigned i = 0; i < kPages; ++i) {
    pagesA[i] = 0x910000000ull + uint64_t(i) * 4096ull;
    pagesB[i] = 0x920000000ull + uint64_t(i) * 4096ull;
    pagesC[i] = 0x930000000ull + uint64_t(i) * 4096ull;
    pagesD[i] = 0x940000000ull + uint64_t(i) * 4096ull;
  }

  PinHandle pins[5];
  uint32_t inspectIova = 0;
  auto releaseCheck = [&](void *h) {
    auto *p = static_cast<PinHandle *>(h);
    p->released = true;
    p->syncsAtRelease = hw.bankSyncs;
    p->walkAtRelease = inspectIova ? uint32_t(vsmmu::walk(b.tables, inspectIova)) : 0u;
  };

  // 1. Pre-validation: unaligned or unmanaged page fails before table mutation, eviction, or quarantine.
  uint64_t badAlign[kPages];
  std::memcpy(badAlign, pagesA, sizeof pagesA);
  badAlign[3] |= 0x40ull;
  int badMd = 1;
  uint32_t outIova = 0;
  int outSlot = -1;
  bool owned = false;
  CHECK(b.importExternalBuffer(lease, &badMd, 0, kBufBytes, badAlign, kPages, &pins[4], &outIova, &outSlot,
                               releaseCheck, &owned) == kErrArgument);
  CHECK(!owned && !b.quarantineReason && hw.bankSyncs == 0 && lease.extSlots.activeCount() == 0);
  CHECK(vsmmu::walk(b.tables, vsmmu::kZeroCopyBase) == 0);

  uint64_t badRange[kPages];
  std::memcpy(badRange, pagesA, sizeof pagesA);
  badRange[5] = 0x80000000ull; // below dramBase() (kDramBase = 0x880000000)
  CHECK(b.importExternalBuffer(lease, &badMd, 0, kBufBytes, badRange, kPages, &pins[4], &outIova, &outSlot,
                               releaseCheck, &owned) == kErrArgument);
  CHECK(!owned && !b.quarantineReason && hw.bankSyncs == 0);

  // 2. Valid import -> maps all pages into L1[1], verified by vsmmu::walk().
  int mdA = 10, mdB = 20, mdC = 30, mdD = 40;
  uint32_t ioA = 0, ioB = 0, ioC = 0, ioD = 0;
  int slA = -1, slB = -1, slC = -1, slD = -1;
  CHECK(b.importExternalBuffer(lease, &mdA, 0, kBufBytes, pagesA, kPages, &pins[0], &ioA, &slA, releaseCheck, &owned) == kOk);
  CHECK(owned && slA == 0 && ioA == vsmmu::kZeroCopyBase && hw.globalSyncs == 0 && hw.bankSyncs == 1);
  for (unsigned i = 0; i < kPages; ++i)
    CHECK(vsmmu::walk(b.tables, ioA + 4096u * i + 123u) == pagesA[i] + 123u);

  // 3. Slot hit while inFlight -> returns 1 (busy); once released -> returns 0 with 0 TLB syncs.
  CHECK(b.tryExternalBufferHit(lease, &mdA, 0, kBufBytes, &outIova, &outSlot) == 1);
  CHECK(b.releaseExternalBufferInFlight(lease, slA));
  const unsigned syncsBeforeHit = hw.bankSyncs;
  CHECK(b.tryExternalBufferHit(lease, &mdA, 0, kBufBytes, &outIova, &outSlot) == kOk);
  CHECK(outIova == ioA && outSlot == slA && lease.extSlots.hits == 1 && hw.bankSyncs == syncsBeforeHit);

  // Fill slots 1 and 2; while all 3 are inFlight, bind 4th -> kErrNoMemory ("slots-full").
  CHECK(b.importExternalBuffer(lease, &mdB, 0, kBufBytes, pagesB, kPages, &pins[1], &ioB, &slB, releaseCheck, &owned) == kOk);
  CHECK(b.importExternalBuffer(lease, &mdC, 0, kBufBytes, pagesC, kPages, &pins[2], &ioC, &slC, releaseCheck, &owned) == kOk);
  CHECK(b.importExternalBuffer(lease, &mdD, 0, kBufBytes, pagesD, kPages, &pins[3], &ioD, &slD, releaseCheck, &owned) == kErrNoMemory);
  CHECK(!owned && !pins[0].released && !pins[1].released && !pins[2].released);

  // 4. Release slot 0 -> LRU evicts slot 0 strictly: unmap -> barrier -> per-bank tlbSync -> releaseHandle.
  CHECK(b.releaseExternalBufferInFlight(lease, slA));
  inspectIova = ioA;
  const unsigned syncsPreEvict = hw.bankSyncs;
  CHECK(b.importExternalBuffer(lease, &mdD, 0, kBufBytes, pagesD, kPages, &pins[3], &ioD, &slD, releaseCheck, &owned) == kOk);
  CHECK(owned && slD == slA && ioD == ioA && lease.extSlots.evictions == 1);
  CHECK(pins[0].released && pins[0].walkAtRelease == 0 && pins[0].syncsAtRelease == syncsPreEvict + 1);
  CHECK(hw.bankSyncs == syncsPreEvict + 2 && hw.globalSyncs == 0);
  for (unsigned i = 0; i < kPages; ++i) CHECK(vsmmu::walk(b.tables, ioD + 4096u * i) == pagesD[i]);

  // 5. TLB sync timeout during unbindAllExternalBuffers quarantines core and keeps handles pinned.
  hw.tlbStuck = true;
  CHECK(b.unbindAllExternalBuffers(lease, releaseCheck, true) == kErrSmmu);
  CHECK(b.quarantineReason == kErrSmmu && lease.extSlots.tlbFailures == 1 && lease.extSlots.leaked == 3);
  CHECK(!pins[1].released && !pins[2].released && !pins[3].released);

  // Subsequent import under quarantine returns kErrSmmu without unbinding pinned handles.
  CHECK(b.importExternalBuffer(lease, &badMd, 0, kBufBytes, pagesA, kPages, &pins[4], &outIova, &outSlot,
                               releaseCheck, &owned) == kErrSmmu);
  CHECK(!owned && !pins[4].released);

  // Clear quarantine in host mock and verify clean close restores all remaining handles and unmaps all L1[1] pages.
  hw.tlbStuck = false;
  b.quarantineReason = kOk;
  inspectIova = ioB;
  CHECK(b.unbindAllExternalBuffers(lease, releaseCheck, true) == kOk);
  CHECK(pins[1].released && pins[2].released && pins[3].released && pins[1].walkAtRelease == 0);
  CHECK(lease.extSlots.activeCount() == 0 && lease.extSlots.restored == 4 && hw.globalSyncs == 0);
  for (unsigned s = 0; s < 3; ++s) {
    const uint32_t sIova = vsmmu::kZeroCopyBase + s * kBufBytes;
    for (unsigned p = 0; p < kPages; ++p) CHECK(vsmmu::walk(b.tables, sIova + 4096u * p) == 0);
  }

  // 6. Install-time TLB sync failure quarantines core and keeps the newly mapped handle owned/pinned.
  b.configureExternalBuffers(lease, kBufBytes, 3);
  PinHandle qPin;
  const auto tlbFailures = lease.extSlots.tlbFailures;
  hw.tlbStuck = true;
  CHECK(b.importExternalBuffer(lease, &mdA, 0, kBufBytes, pagesA, kPages, &qPin, &outIova, &outSlot,
                               releaseCheck, &owned) == kErrSmmu);
  CHECK(owned && b.quarantineReason == kErrSmmu && lease.extSlots.tlbFailures == tlbFailures + 1 && !qPin.released);
  hw.tlbStuck = false;
  b.quarantineReason = kOk;
  CHECK(b.unbindAllExternalBuffers(lease, releaseCheck, true) == kOk);
  CHECK(qPin.released);

  // 7. Sleep/wake L1[1] guards: suspendResident refuses inFlight, quarantines on stuck TLB, and resumeResident rejects stale active slots.
  b.fst.loaded = true;
  b.configureExternalBuffers(lease, kBufBytes, 3);
  PinHandle sPin;
  CHECK(b.importExternalBuffer(lease, &mdA, 0, kBufBytes, pagesA, kPages, &sPin, &outIova, &outSlot,
                               releaseCheck, &owned) == kOk);
  CHECK(b.suspendResident(releaseCheck) == kErrPc && !b.residentCollapsed && !sPin.released);
  CHECK(b.releaseExternalBufferInFlight(lease, outSlot));
  hw.tlbStuck = true;
  CHECK(b.suspendResident(releaseCheck) == kErrSmmu && b.quarantineReason == kErrSmmu && !b.residentCollapsed && !sPin.released);
  hw.tlbStuck = false;
  b.quarantineReason = kOk;
  b.residentCollapsed = true;
  CHECK(b.resumeResident() == kErrSmmu && b.quarantineReason == kErrSmmu);
  b.residentCollapsed = false;
  b.quarantineReason = kOk;
  CHECK(b.unbindAllExternalBuffers(lease, releaseCheck, true) == kOk && sPin.released);
}

struct HostSlabBacking {
  struct SlabMem {
    std::vector<uint64_t> words;
    unsigned pages = 4;
  };
  uint64_t nextPa = 0x950000000ull;
  unsigned maxSlabs = 320;
  unsigned liveSlabs = 0;
  unsigned allocs = 0;
  unsigned frees = 0;
  unsigned pagesPerSlab = 4;
  uint64_t paStep = 4096ull;
  bool injectDuplicatePa = false;

  bool allocSlab(vsmmu::DemandSlab &out)
  {
    if (liveSlabs >= maxSlabs) return false;
    auto *m = new SlabMem;
    m->pages = pagesPerSlab;
    m->words.assign(size_t(pagesPerSlab) * 512u, 0ull);
    for (unsigned k = 0; k < pagesPerSlab; ++k) {
      out.pa[k] = injectDuplicatePa ? nextPa : (nextPa + k * paStep);
      out.cpu[k] = m->words.data() + size_t(k) * 512u;
    }
    nextPa += uint64_t(pagesPerSlab) * paStep;
    out.handle = m;
    out.count = uint8_t(pagesPerSlab);
    ++liveSlabs;
    ++allocs;
    return true;
  }
  void freeSlab(void *handle)
  {
    auto *m = static_cast<SlabMem *>(handle);
    if (!m) return;
    delete m;
    if (liveSlabs) --liveSlabs;
    ++frees;
  }
};

struct DemandArenaHw : MiniHw {
  std::vector<uint8_t> backing;
  std::vector<uint64_t> backingPages;
  uint64_t nextArenaPa = 0x9a0000000ull;

  bool dmaAllocArena(const Dma &, Arena &a, uint32_t bytes)
  {
    const unsigned n = bytes / 4096u;
    auto *owner = new std::pair<std::vector<uint8_t>, std::vector<uint64_t>>;
    owner->first.assign(bytes, 0);
    owner->second.resize(n);
    for (unsigned i = 0; i < n; ++i) owner->second[i] = nextArenaPa + 4096ull * i;
    nextArenaPa += uint64_t(n) * 4096ull;
    a.cpu = owner->first.data();
    a.pages = owner->second.data();
    a.bytes = bytes;
    a.owner = owner;
    return true;
  }
  void dmaFreeArena(Arena &a)
  {
    delete static_cast<std::pair<std::vector<uint8_t>, std::vector<uint64_t>> *>(a.owner);
    a = Arena{};
  }
};

static void demandSmmuTableTests()
{
  // 1. DemandPagePool: 4-page slab packing, defer/commit ordering, backward-shift hash delete, invalid slab rejection.
  {
    vsmmu::DemandPagePool<HostSlabBacking> pool;
    // Stride 4096 * 4096 forces identical hashSlot() across pages to stress backward-shift deletion.
    pool.backing.paStep = 4096ull * vsmmu::DemandPagePool<HostSlabBacking>::kHashCap;
    std::vector<uint64_t> pas;
    for (unsigned i = 0; i < 10; ++i) {
      uint64_t pa = 0;
      uint64_t *cpu = nullptr;
      CHECK(pool.alloc(pa, cpu) && cpu != nullptr && pool.cpuForPa(pa) == cpu);
      pas.push_back(pa);
    }
    CHECK(pool.activeSlabs == 3 && pool.activePages == 10 && pool.pendingPages == 0);
    // freeUnused of sub-pages 8 & 9 releases slab 2 immediately.
    pool.freeUnused(pas[8]);
    pool.freeUnused(pas[9]);
    CHECK(pool.activeSlabs == 2 && pool.activePages == 8 && pool.backing.liveSlabs == 2);
    // Defer half the pages in non-FIFO order; deferred pages must not be reused before commitFree.
    for (unsigned i = 0; i < 8; i += 2) pool.deferFree(pas[i]);
    CHECK(pool.activePages == 4 && pool.pendingPages == 4 && pool.activeSlabs == 2);
    for (unsigned i = 0; i < 8; i += 2) CHECK(pool.cpuForPa(pas[i]) == nullptr);
    for (unsigned i = 1; i < 8; i += 2) CHECK(pool.cpuForPa(pas[i]) != nullptr);
    uint64_t extraPa = 0;
    uint64_t *extraCpu = nullptr;
    CHECK(pool.alloc(extraPa, extraCpu));
    for (unsigned i = 0; i < 8; i += 2) CHECK(extraPa != pas[i]);
    pool.commitFree();
    CHECK(pool.pendingPages == 0);
    for (unsigned i = 1; i < 8; i += 2) CHECK(pool.cpuForPa(pas[i]) != nullptr);
    CHECK(pool.cpuForPa(extraPa) == extraCpu);
    // Duplicate-PA slab from backing must fail closed and free immediately.
    pool.backing.injectDuplicatePa = true;
    pool.freeAll();
    CHECK(pool.activeSlabs == 0 && pool.activePages == 0 && pool.backing.liveSlabs == 0);
    uint64_t badPa = 0;
    uint64_t *badCpu = nullptr;
    CHECK(!pool.alloc(badPa, badCpu) && pool.activeSlabs == 0 && pool.backing.liveSlabs == 0);
  }

  // 2. Concurrent two-lease arena + zero-copy demand L3 allocation, selective reclaim, and OOM rollback.
  DemandArenaHw hw;
  Bringup<DemandArenaHw> b(hw);
  b.opt.level = 6;
  b.firstHfi = true;
  b.fst.loaded = true;
  b.dmaHeld = true;
  b.pst.on = b.pst.railsUp = b.pst.busOn = b.pst.axi0 = b.pst.axi1 = b.pst.rcg = true;
  b.pst.ctrlGdsc = b.pst.ctrlFreerun = b.pst.ctrlClk = true;
  b.pst.codecGdsc = b.pst.codecFreerun = b.pst.codecClk = true;
  b.plan.pages = 128;
  b.plan.bank = 80;
  b.routed.bank = true;

  vsmmu::DemandPagePool<HostSlabBacking> pool;
  pool.backing.pagesPerSlab = 1; // 1 page/slab gives exact per-page OOM testing
  std::vector<uint64_t> staticTableMem(vsmmu::kTablePages * 512u, 0);
  b.tables.cpu = staticTableMem.data();
  b.tables.pa = 0x8e1000000ull;
  b.tables.pageCount = vsmmu::kTablePages;
  b.tables.ops = pool.pageOps();
  std::vector<uint64_t> ucPages(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPages[i] = 0x900000000ull + uint64_t(i) * 4096ull;
  CHECK(vsmmu::build(b.tables, ucPages.data(), vsmmu::kUcPages, 0x8e0000000ull));
  CHECK(b.tables.usedPages == vsmmu::kTablePages && b.tables.dynamicPages == 0 && pool.activeSlabs == 0);

  Lease leaseA, leaseB;
  leaseA.demand.mbpf = 1;
  leaseB.demand.mbpf = 1;
  CHECK(leaseA.layout.init() && leaseB.layout.init());
  CHECK(b.admit(leaseA) == kOk && b.admit(leaseB) == kOk);
  CHECK(b.prepareResidentSession(leaseA) == kOk);
  CHECK(b.prepareResidentSession(leaseB) == kOk);
  CHECK(leaseA.layout.iovaBase != leaseB.layout.iovaBase);
  CHECK(((leaseA.layout.iovaBase ^ leaseB.layout.iovaBase) & (vsmmu::kL2Span - 1u)) == 0);
  const unsigned dynAfterArenas = b.tables.dynamicPages;
  CHECK(dynAfterArenas > 0 && pool.activePages == dynAfterArenas && pool.pendingPages == 0);

  // Configure zero-copy windows for both leases; 4.0 MiB frame spans 2 dedicated L3 pages per slot.
  constexpr unsigned kBigPages = 1024; // 4.0 MiB
  constexpr uint32_t kBigBytes = kBigPages * 4096u;
  CHECK(b.configureExternalBuffers(leaseA, kBigBytes, 2));
  CHECK(b.configureExternalBuffers(leaseB, kBigBytes, 2));
  CHECK(leaseA.extSlots.window.base != leaseB.extSlots.window.base);
  std::vector<uint64_t> extA(kBigPages), extB(kBigPages), extSmall(8);
  for (unsigned i = 0; i < kBigPages; ++i) {
    extA[i] = 0x9c0000000ull + 4096ull * i;
    extB[i] = 0x9d0000000ull + 4096ull * i;
  }
  for (unsigned i = 0; i < 8; ++i) extSmall[i] = 0x9e0000000ull + 4096ull * i;

  int mdA = 1, mdB = 2, mdC = 3;
  PinHandle pinA, pinB, pinC;
  auto relFn = [](void *h) { static_cast<PinHandle *>(h)->released = true; };
  uint32_t ioA = 0, ioB = 0, ioC = 0;
  int slA = -1, slB = -1, slC = -1;
  bool owned = false;
  CHECK(b.importExternalBuffer(leaseA, &mdA, 0, kBigBytes, extA.data(), kBigPages, &pinA, &ioA, &slA, relFn, &owned) == kOk);
  CHECK(owned && b.tables.dynamicPages > dynAfterArenas);
  CHECK(b.importExternalBuffer(leaseB, &mdB, 0, kBigBytes, extB.data(), kBigPages, &pinB, &ioB, &slB, relFn, &owned) == kOk);
  CHECK(owned);
  for (unsigned i = 0; i < kBigPages; ++i) {
    CHECK(vsmmu::walk(b.tables, ioA + 4096u * i) == extA[i]);
    CHECK(vsmmu::walk(b.tables, ioB + 4096u * i) == extB[i]);
  }

  // Mid-importExternalBuffer OOM: cap slabs so slot 1 of leaseA allocates 1st L3 (512 pages) and OOMs on 2nd L3.
  const unsigned dynBeforeOom = b.tables.dynamicPages;
  const unsigned syncsBeforeOom = hw.bankSyncs;
  pool.backing.maxSlabs = pool.backing.liveSlabs + 1u;
  CHECK(b.importExternalBuffer(leaseA, &mdC, 0, kBigBytes, extA.data(), kBigPages, &pinC, &ioC, &slC, relFn, &owned) == kErrNoMemory);
  CHECK(!owned && !pinC.released && b.quarantineReason == 0);
  CHECK(b.tables.dynamicPages == dynBeforeOom && pool.activePages == dynBeforeOom && pool.pendingPages == 0);
  CHECK(hw.bankSyncs == syncsBeforeOom + 1u);
  const uint32_t failedSlotIova = leaseA.extSlots.window.slotIova(1);
  CHECK(vsmmu::walk(b.tables, failedSlotIova) == 0);
  pool.backing.maxSlabs = 320;

  // Release Lease A completely -> only Lease A's arena & ZC L3 pages are freed; Lease B & UC stay intact.
  CHECK(b.unbindAllExternalBuffers(leaseA, relFn, true) == kOk && pinA.released);
  CHECK(b.releaseResidentSession(leaseA) == kOk);
  CHECK(b.tables.dynamicPages < dynBeforeOom && pool.pendingPages == 0);
  CHECK(vsmmu::walk(b.tables, ioA) == 0);
  for (unsigned i = 0; i < kBigPages; ++i) CHECK(vsmmu::walk(b.tables, ioB + 4096u * i) == extB[i]);
  CHECK(vsmmu::walk(b.tables, leaseB.layout.iovaBase) == leaseB.arena.pages[0]);
  CHECK(vsmmu::walk(b.tables, kIovaBase) == ucPages[0]);

  // Shared L3 within one lease: two 32 KiB slots share one 2 MiB L3; unbinding slot 0 keeps L3 live until slot 1 unbinds.
  {
    Lease leaseSmall;
    leaseSmall.demand.mbpf = 1;
    CHECK(b.admit(leaseSmall) == kOk && b.configureExternalBuffers(leaseSmall, 8u * 4096u, 2));
    const unsigned dynBeforeSmall = b.tables.dynamicPages;
    int sm0 = 101, sm1 = 102;
    PinHandle sp0, sp1;
    uint32_t sio0 = 0, sio1 = 0;
    int ssl0 = -1, ssl1 = -1;
    CHECK(b.importExternalBuffer(leaseSmall, &sm0, 0, 8u * 4096u, extSmall.data(), 8, &sp0, &sio0, &ssl0, relFn, &owned) == kOk);
    CHECK(b.importExternalBuffer(leaseSmall, &sm1, 0, 8u * 4096u, extSmall.data(), 8, &sp1, &sio1, &ssl1, relFn, &owned) == kOk);
    CHECK(b.tables.dynamicPages == dynBeforeSmall + 1u);
    CHECK(b.releaseExternalBufferInFlight(leaseSmall, ssl0));
    CHECK(b.unbindExternalBuffer(leaseSmall, ssl0, relFn) == kOk && sp0.released);
    // Shared L3 must stay allocated while slot 1 is still active.
    CHECK(b.tables.dynamicPages == dynBeforeSmall + 1u);
    CHECK(vsmmu::walk(b.tables, sio0) == 0 && vsmmu::walk(b.tables, sio1) == extSmall[0]);
    CHECK(b.releaseExternalBufferInFlight(leaseSmall, ssl1));
    CHECK(b.unbindExternalBuffer(leaseSmall, ssl1, relFn) == kOk && sp1.released);
    CHECK(b.tables.dynamicPages == dynBeforeSmall && pool.pendingPages == 0);
    CHECK(b.releaseResidentSession(leaseSmall) == kOk);
  }

  // Mid-prepareResidentSession OOM: cap slabs to 1 page so Lease C's multi-L3 arena OOMs cleanly without quarantine.
  Lease leaseC;
  leaseC.demand.mbpf = 1;
  CHECK(leaseC.layout.init() && b.admit(leaseC) == kOk);
  const unsigned dynBeforeArenaOom = b.tables.dynamicPages;
  const unsigned syncsBeforeArenaOom = hw.bankSyncs;
  pool.backing.maxSlabs = pool.backing.liveSlabs + 1u;
  CHECK(b.prepareResidentSession(leaseC) == kErrNoMemory);
  CHECK(b.quarantineReason == 0 && leaseC.arena.cpu == nullptr);
  CHECK(b.tables.dynamicPages == dynBeforeArenaOom && pool.activePages == dynBeforeArenaOom && pool.pendingPages == 0);
  CHECK(hw.bankSyncs == syncsBeforeArenaOom + 1u);
  pool.backing.maxSlabs = 320;
  CHECK(b.releaseResidentSession(leaseC) == kOk);

  // Release Lease B -> all dynamic L3 pages reclaimed, only dynamic L2 page(s) remain until teardown.
  CHECK(b.unbindAllExternalBuffers(leaseB, relFn, true) == kOk && pinB.released);
  CHECK(b.releaseResidentSession(leaseB) == kOk);
  CHECK(b.tables.dynamicPages > 0 && b.tables.dynamicPages <= 2u && pool.activePages == b.tables.dynamicPages && pool.pendingPages == 0);
  // reset() must fail closed while dynamic tables are still attached so slabs cannot leak.
  CHECK(!vsmmu::reset(b.tables));

  // Full teardown detaches remaining dynamic L2 tables while keeping static UC tables valid.
  (void)vsmmu::detachSessionTables(b.tables);
  vsmmu::commitDeferredFrees(b.tables);
  CHECK(b.tables.dynamicPages == 0 && pool.activePages == 0 && pool.activeSlabs == 0 && pool.backing.liveSlabs == 0);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) CHECK(vsmmu::walk(b.tables, kIovaBase + 4096u * i) == ucPages[i]);
}

int main()
{
  attributeTests();
  planTests();
  smmuAndLifecycleTests();
  demandSmmuTableTests();
  if (failures) {
    std::printf("Sm8750Video direct zero-copy host tests: %d failed\n", failures);
    return 1;
  }
  std::puts("Sm8750Video direct zero-copy host tests: all passed");
  return 0;
}
