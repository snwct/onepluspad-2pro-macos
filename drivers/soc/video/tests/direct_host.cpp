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

static bool containsBplistInteger(const uint8_t *hay, uint32_t hayLen, uint64_t value)
{
  uint8_t needle[9] = {0x13};
  for (unsigned i = 0; i < 8; ++i)
    needle[1 + i] = uint8_t(value >> (56u - 8u * i));
  if (hayLen < sizeof needle) return false;
  for (uint32_t i = 0; i <= hayLen - sizeof needle; ++i)
    if (std::memcmp(hay + i, needle, sizeof needle) == 0) return true;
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

  const auto a480 = zc::directAttributes(854, 480, 864, 480, 8);
  CHECK(a480.pictureBytes == 645120u && a480.allocationBytes == 647168u);
  vtwire::Plist plist480;
  const int root480 = vt::pixelBufferAttributes(plist480, 854, 480, 864, 480, vtwire::cc("420v"), 8);
  uint8_t plistBuf480[768] = {};
  const uint32_t plistLen480 = root480 >= 0 ? plist480.write(root480, plistBuf480, sizeof plistBuf480) : 0;
  CHECK(root480 >= 0 && plist480.ok() && containsBytes(plistBuf480, plistLen480, "IOSurfaceAllocSize"));
  CHECK(containsBplistInteger(plistBuf480, plistLen480, 647168u));
  const auto a720 = zc::directAttributes(1280, 720, 1280, 720, 8);
  CHECK(a720.pictureBytes == a720.allocationBytes && a720.pictureBytes != 0);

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

  // Test the explicit zeroCopyPlan refusal reasons.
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
  // 4. "raw-size-mismatch"
  {
    native::Layout l = makeLinearLayout(854, 480, 864, 480, 8, vtwire::cc("avc1"));
    const vt::Surface s = makeMatchingSurface(l);
    l.bytes = 645120u;
    checkRefused(l, s, 0, vsmmu::kZeroCopyBytes, "raw-size-mismatch");
  }
  // 5. "alloc-offset-unaligned"
  checkRefused(baseL, baseS, 512, vsmmu::kZeroCopyBytes, "alloc-offset-unaligned");
  // 6. "plane-0-not-on-4KiB"
  {
    vt::Surface s = baseS;
    s.plane[0].offset = 64;
    s.plane[1].offset = 64 + baseL.uvOffset;
    s.size += 64;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "plane-0-not-on-4KiB");
  }
  // 7. "stride"
  {
    vt::Surface s = baseS;
    s.plane[0].stride += 256;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
    s = baseS;
    s.plane[1].stride += 256;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
  }
  // 8. "uv-offset"
  {
    vt::Surface s = baseS;
    s.plane[1].offset += 4096;
    s.size += 4096;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "uv-offset");
  }
  // 9. "short"
  {
    vt::Surface s = baseS;
    s.size -= 4096;
    checkRefused(baseL, s, 0, vsmmu::kZeroCopyBytes, "short");
  }
  // 10. "partial-last-frame": 128x96 NV12 -> picture=18432 (4.5 pages), l.bytes=20480 (5 pages).
  {
    const native::Layout l = makeLinearLayout(128, 96, 128, 96, 8, vtwire::cc("avc1"));
    const uint64_t pic = uint64_t(l.stride) * l.scanlines + uint64_t(l.stride) * (l.scanlines / 2u);
    CHECK(pic == 18432 && l.bytes == 20480);
    const vt::Surface s = makeMatchingSurface(l, 0, pic);
    checkRefused(l, s, 0, vsmmu::kZeroCopyBytes, "partial-last-frame");
  }
  // 11. 854x480 NV12 needs the full 158-page RAW allocation, even though its
  // active picture ends 2048 bytes before the last page.
  {
    const native::Layout l = makeLinearLayout(854, 480, 864, 480, 8, vtwire::cc("avc1"));
    const uint64_t picture = uint64_t(l.stride) * l.scanlines + uint64_t(l.stride) * (l.scanlines / 2u);
    CHECK(picture == 645120u && l.bytes == 647168u);
    vt::Surface s = makeMatchingSurface(l, 0, 645120u);
    checkRefused(l, s, 0, vsmmu::kZeroCopyBytes, "partial-last-frame");
    s.size = 647167u;
    checkRefused(l, s, 0, vsmmu::kZeroCopyBytes, "partial-last-frame");
    s.size = 647168u;
    const auto p = vt::zeroCopyPlan(l, s, 0, vsmmu::kZeroCopyBytes);
    CHECK(p.ok() && p.pages == 158u);
  }
  // 12. The final IOVA addition must not wrap.
  {
    vt::Surface s = baseS;
    s.plane[0].offset = 4096;
    s.plane[1].offset = 4096 + baseL.uvOffset;
    s.size = 4096 + baseL.bytes;
    checkRefused(baseL, s, UINT64_MAX - 4095ull, vsmmu::kZeroCopyBytes, "offset-overflow");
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

int main()
{
  attributeTests();
  planTests();
  smmuAndLifecycleTests();
  if (failures) {
    std::printf("Sm8750Video direct zero-copy host tests: %d failed\n", failures);
    return 1;
  }
  std::puts("Sm8750Video direct zero-copy host tests: all passed");
  return 0;
}
