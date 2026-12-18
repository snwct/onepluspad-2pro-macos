// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Geometry vectors and dynamic SM8750 arena layouts for AVC, HEVC, VP9, and AV1.
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "VideoArena.h"
#include "VideoEncGeometry.h"
#include "VideoZeroCopy.h"
using namespace sm8750video;
using namespace sm8750video::session;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
struct Vector {
  uint32_t w, h, stride, rows, uv, raw, dpb, bin, comv4, comv16, non, line;
};
static constexpr Vector vectors[] = {
  {160,96,256,96,24576,36864,49152,5652480,35328,139776,249856,347904},
  {320,240,384,256,98304,147456,155648,5652480,172544,688640,557056,685824},
  {1280,720,1280,736,942080,1413120,1445888,5652480,1946112,7782912,1217536,2689280},
  {1920,1088,1920,1088,2088960,3133440,3153920,12533760,4311552,17244672,1217536,4054272},
};
static void verifyLayout(const Layout &l) {
  CHECK(l.bytes <= l.arenaBytes());
  uint32_t previousEnd = 0;
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    if (l.externalRaw && b.type == Raw) {
      CHECK(!b.capacity && !b.off && b.size == l.rawBytes() && b.port == 2 && !b.iova());
      continue;
    }
    CHECK(b.capacity && b.size == b.capacity && !(b.off & 16383));
    CHECK(b.off >= previousEnd);
    CHECK(l.mapped(b.off / 4096));
    CHECK(l.mapped((b.off + b.capacity - 1) / 4096));
    const uint32_t roundedEnd = b.off + ((b.capacity + 16383) & ~16383u);
    CHECK(!l.mapped(roundedEnd / 4096));
    CHECK(!l.mapped((roundedEnd + 16383) / 4096));
    previousEnd = roundedEnd + 16384;
  }
  CHECK(previousEnd == l.bytes);
  CHECK(!l.mapped(l.bytes / 4096));
  CHECK(!l.mapped(l.arenaBytes() / 4096));
  CHECK(!l.mapped(UINT32_MAX));
}
struct HevcVector {
  uint32_t w, h, depth, stride, rows, uv, raw, dpb, bin, motion, non, line;
};
static constexpr HevcVector hevcVectors[] = {
  {2,2,8,128,32,4096,8192,16384,5652480,512,453888,115712},
  {2,2,10,256,32,8192,12288,16384,5652480,512,453888,115712},
  {160,96,8,256,96,24576,36864,49152,5652480,15360,1568256,305152},
  {160,96,10,512,96,49152,73728,45056,5652480,15360,1568256,305152},
  {320,240,8,384,256,98304,147456,155648,5652480,76800,1636864,510976},
  {320,240,10,768,256,196608,294912,196608,5652480,76800,1636864,510976},
  {1920,1088,8,1920,1088,2088960,3133440,3153920,12533760,2088960,1668352,2920448},
  {1920,1088,10,3840,1088,4177920,6266880,4210688,12533760,2088960,1668352,2920448},
  {3840,2160,8,3840,2176,8355840,12533760,12591104,49766400,8294400,1766144,5956096},
  {3840,2160,10,7680,2176,16711680,25067520,16736256,49766400,8294400,1766144,5956096},
  {3840,2174,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2174,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
  {3840,2176,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2176,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
};
static void verifyArena(const Layout &l) {
  const unsigned pageCount = l.arenaBytes() / 4096;
  const unsigned tableCount = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> words(tableCount * 512), pages(pageCount), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = kXnuDramBase + 0x100000000ull + uint64_t((i * 149u) % pageCount) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + 0x1000000 + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x3000000));
  CHECK(buildArena(t, l, pages.data()));
  unsigned mapped = 0, unmapped = 0;
  for (unsigned i = 0; i < pageCount; ++i) {
    const bool present = l.mapped(i);
    mapped += present; unmapped += !present;
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096) == (present ? pages[i] : 0));
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096 + 4095) == (present ? pages[i] + 4095 : 0));
  }
  unsigned arenaSlots = 0, lastIdx = 0;
  for (unsigned i = 0; i < l.used; ++i)
    if (l.buf[i].capacity) { ++arenaSlots; lastIdx = i; }
  CHECK(mapped && arenaSlots && unmapped >= arenaSlots * 4);
  CHECK(vsmmu::walk(t, kArenaBase - 1) == kXnuDramBase + 0x3000fff);
  CHECK(!vsmmu::walk(t, kArenaBase + l.arenaBytes()));
  CHECK(!vsmmu::walk(t, uint32_t(kIovaLimit)));
  CHECK(t.usedPages <= t.pageCount);
  const unsigned last = (l.buf[lastIdx].off + l.buf[lastIdx].capacity - 1) / 4096;
  clearArena(t, l, l.arenaBytes());
  CHECK(!vsmmu::walk(t, kArenaBase + last * 4096));
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
  CHECK(buildArena(t, l, pages.data()));
  CHECK(vsmmu::walk(t, kArenaBase + last * 4096) == pages[last]);
  Layout shortened = l;
  shortened.used = lastIdx;
  CHECK(buildArena(t, shortened, pages.data()));
  CHECK(!vsmmu::walk(t, kArenaBase + last * 4096));
}
static void hevcTests() {
  CHECK(kArenaBase + kArenaBytes == kIovaLimit);
  CHECK(vsmmu::kTablePages == 4);
  CHECK(vsmmu::kMaxSessionTablePages == 1284);
  CHECK(vsmmu::tablePagesForRange(kIovaBase, uint64_t(kIovaBase) + kAvcArenaBytes + kUcRegionBytes) == 132);
  CHECK(vsmmu::tablePagesForRange(kIovaBase, kIovaLimit) == 771);
  for (const auto &v : hevcVectors) {
    Layout l;
    CHECK(l.initCodec(caps::CodecId::Hevc, v.w, v.h, v.depth));
    const auto &g = l.geo;
    CHECK(l.general && l.codec == caps::CodecId::Hevc && l.arenaLimit() == kArenaBytes);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152);
    CHECK(!(l.arenaBytes() & 2097151));
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.stride == v.stride && g.scanlines == v.rows && g.comvPerPicture == v.motion);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.motion * 4 + 512);
    CHECK(l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(l.find(Persist,0) && l.find(Persist,0)->capacity == 422144);
    verifyLayout(l);
    verifyArena(l);
  }
  const uint32_t invalid[][3] = {
    {0,96,8},{160,0,8},{161,96,8},{160,95,10},{8194,4352,10},{8192,4608,10},
    {160,96,0},{160,96,9},{160,96,12},{UINT32_MAX,UINT32_MAX,10},{3840,2176,UINT32_MAX},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(!l.initCodec(caps::CodecId::Hevc, v[0], v[1], v[2]));
    CHECK(!l.general && !l.used && !l.bytes && !l.geo.width);
  }
}
static void multiCodecDynamicTests() {
  // 4K H.264 fits with N=16 DPB, 4 linear RAW buffers (output_min_count), and PARTIAL queued.
  {
    Layout l;
    CHECK(l.initCodec(caps::CodecId::Avc, 3840, 2160, 8));
    CHECK(l.codec == caps::CodecId::Avc && l.dpbCount == 16 && l.rawCount == 4);
    CHECK(l.arenaBytes() > kAvcArenaBytes && l.arenaBytes() <= kArenaBytes);
    CHECK(l.find(Comv, 0) && l.find(NonComv, 0) && l.find(Partial, 0));
    verifyLayout(l);
    verifyArena(l);
  }
  // 4K HEVC Main10 (3840x2176 coded, minDpb=5) sizes to N=9 DPB (5+4), 4 RAW, saving ~170 MiB vs 16 DPB.
  {
    Layout l;
    CHECK(l.initCodec(caps::CodecId::Hevc, 3840, 2176, 10, 5));
    CHECK(l.codec == caps::CodecId::Hevc && l.dpbCount == 9 && l.rawCount == 4);
    CHECK(l.inputBytes() == 8388608u && l.persistBytes() == 422144u);
    CHECK(l.rawBytes() == 25067520u && l.dpbBytes() == 16818176u);
    CHECK(l.scratchSize(0, 9, 1) == 50135040u && l.scratchSize(1, 9, 1) == 75203072u &&
          l.scratchSize(2, 9, 1) == 1766144u && l.scratchSize(3, 9, 1) == 5960192u &&
          l.scratchSize(4, 9, 1) == 16818176u);
    CHECK(l.bytes == 427573248u && l.arenaBytes() == 427819008u && l.arenaBytes() <= kArenaBytes);
    CHECK(l.find(Partial, 0));
    verifyLayout(l);
  }
  // 1080p H.264 refs=16 (minDpb=16) sizes up to N=20 DPB (covers firmware N=18) inside 256 MiB;
  // low-minDpb streams floor wantDpb at 8 for 4-pipe headroom.
  {
    Layout l16, l4, l1;
    CHECK(l16.initCodec(caps::CodecId::Avc, 1920, 1088, 8, 16));
    CHECK(l16.dpbCount == 20 && l16.rawCount == 4 && l16.maxN() == 20 && l16.arenaBytes() <= kAvcArenaBytes);
    CHECK(l16.find(Dpb, 19) && !l16.find(Dpb, 20));
    verifyLayout(l16);
    verifyArena(l16);
    CHECK(l4.initCodec(caps::CodecId::Avc, 1920, 1088, 8, 4) && l4.dpbCount == 8 && l4.rawCount == 4);
    CHECK(l1.initCodec(caps::CodecId::Avc, 1920, 1088, 8, 1) && l1.dpbCount == 8 && l1.rawCount == 4);
    CHECK(l4.arenaBytes() < l16.arenaBytes());
  }
  // 8K10 HEVC near kArenaBytes (1532 MiB): floorDpb == capped lets DCI 8K10 (minDpb=6) fit at d=7
  // and UHD 8K10 (minDpb=7) fit at d=8 instead of failing unconditionally before PSC.
  {
    Layout dci8k, uhd8k;
    CHECK(dci8k.initCodec(caps::CodecId::Hevc, 8192, 4352, 10, 6));
    CHECK(dci8k.dpbCount == 7 && dci8k.rawCount == 4 && dci8k.arenaBytes() <= kArenaBytes);
    verifyLayout(dci8k);
    CHECK(uhd8k.initCodec(caps::CodecId::Hevc, 7680, 4320, 10, 7));
    CHECK(uhd8k.dpbCount == 8 && uhd8k.rawCount == 4 && uhd8k.arenaBytes() <= kArenaBytes);
    verifyLayout(uhd8k);
  }
  // VP9 Profile 0 (8-bit) and Profile 2 (10-bit) up to 4K: 16 DPB / 4 RAW, PARTIAL present, no COMV/NON_COMV.
  for (uint32_t depth : {8u, 10u}) {
    for (auto dim : {std::pair<uint32_t,uint32_t>{1920,1088}, {3840,2160}}) {
      Layout l;
      CHECK(l.initCodec(caps::CodecId::Vp9, dim.first, dim.second, depth));
      CHECK(l.codec == caps::CodecId::Vp9 && l.dpbCount == 16 && l.rawCount == 4);
      CHECK(l.inputBytes() == 14155776u);
      CHECK(l.persistBytes() == 9268992u); // hfi_buffer_persist_vp9d()
      CHECK(l.find(Bin, 0) && l.find(Line, 0) && l.find(Partial, 0));
      CHECK(!l.find(Comv, 0) && !l.find(NonComv, 0));
      verifyLayout(l);
      verifyArena(l);
    }
  }
  // AV1 Main (8-bit & 10-bit) up to 4K: 11 DPB / 4 RAW, COMV + PARTIAL (IBC), no NON_COMV.
  for (uint32_t depth : {8u, 10u}) {
    for (auto dim : {std::pair<uint32_t,uint32_t>{1920,1088}, {3840,2160}}) {
      Layout l;
      CHECK(l.initCodec(caps::CodecId::Av1, dim.first, dim.second, depth));
      CHECK(l.codec == caps::CodecId::Av1 && l.dpbCount == 11 && l.rawCount == 4);
      CHECK(l.persistBytes() == 1865728u); // hfi_buffer_persist_av1d(0,0,0)
      CHECK(l.find(Bin, 0) && l.find(Comv, 0) && l.find(Line, 0) && l.find(Partial, 0));
      CHECK(!l.find(NonComv, 0));
      verifyLayout(l);
      verifyArena(l);
    }
  }
  // Layouts exceeding kIovaLimit reject cleanly at prepare; verify L1[2]/L1[3] mapping up to kIovaLimit - 4096.
  {
    Layout lTooLarge;
    CHECK(!lTooLarge.initCodec(caps::CodecId::Hevc, 8192, 4352, 10, 16));
    CHECK(!lTooLarge.general && !lTooLarge.used);
    std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages);
    for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + 0x1000000 + uint64_t(i) * 4096;
    vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, vsmmu::kMaxSessionTablePages};
    CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x3000000));
    const uint32_t hiIova = uint32_t(kIovaLimit - 4096u);
    CHECK(vsmmu::map(t, hiIova, kXnuDramBase + 0x4000000));
    CHECK(vsmmu::walk(t, hiIova) == kXnuDramBase + 0x4000000);
    CHECK(!vsmmu::walk(t, uint32_t(kIovaLimit)));
    vsmmu::unmap(t, hiIova, 1);
    CHECK(!vsmmu::walk(t, hiIova));
  }
  // Zero-copy L1[1] window derivation for 4K10 and 8K10 (no guard pages, within [0x40000000, 0x80000000))
  // plus combined [kZeroCopyBase, kIovaLimit) page-table pool walk across L1[1], L1[2], L1[3].
  {
    Layout l4k, l8k;
    CHECK(l4k.initCodec(caps::CodecId::Hevc, 3840, 2160, 10));
    CHECK(l8k.initCodec(caps::CodecId::Hevc, 7680, 4320, 10));
    const auto w4k = zerocopy::deriveWindow(l4k.rawBytes());
    const auto w8k = zerocopy::deriveWindow(l8k.rawBytes());
    CHECK(w4k.stride == 25067520u && w4k.count == 42u);
    CHECK(w8k.stride == 99532800u && w8k.count == 10u);
    CHECK(w8k.stride > w4k.stride && w8k.count < w4k.count);
    CHECK(w4k.slotIova(1) - w4k.slotIova(0) == w4k.stride);
    CHECK(w8k.slotIova(1) - w8k.slotIova(0) == w8k.stride);
    CHECK(uint64_t(w4k.slotIova(w4k.count - 1)) + w4k.stride <= vsmmu::kZeroCopyEnd);
    CHECK(uint64_t(w8k.slotIova(w8k.count - 1)) + w8k.stride <= vsmmu::kZeroCopyEnd);
    CHECK(w4k.contains(w4k.slotIova(w4k.count - 1), l4k.rawBytes()));
    CHECK(w8k.contains(w8k.slotIova(w8k.count - 1), l8k.rawBytes()));
    CHECK(!w8k.contains(w8k.slotIova(w8k.count - 1) + 4096u, l8k.rawBytes()));

    static_assert(vsmmu::kMaxSessionTablePages == 1284u, "L1 + 3 L2 + 1280 L3 for [0x40000000, 0xe0000000)");
    std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages);
    for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + 0x1000000 + uint64_t(i) * 4096;
    vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, vsmmu::kMaxSessionTablePages};
    CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x3000000));
    CHECK(vsmmu::map(t, vsmmu::kZeroCopyBase, kXnuDramBase + 0x5000000));
    CHECK(vsmmu::map(t, vsmmu::kZeroCopyEnd - 4096u, kXnuDramBase + 0x5001000));
    CHECK(vsmmu::map(t, uint32_t(kIovaLimit - 4096u), kXnuDramBase + 0x5002000));
    CHECK(vsmmu::walk(t, vsmmu::kZeroCopyBase) == kXnuDramBase + 0x5000000);
    CHECK(vsmmu::walk(t, vsmmu::kZeroCopyEnd - 4096u) == kXnuDramBase + 0x5001000);
    CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
    CHECK(vsmmu::walk(t, uint32_t(kIovaLimit - 4096u)) == kXnuDramBase + 0x5002000);
  }
  // Verify pre-PSC set=0 scratch sizing uses 320x240 across all codecs and resolutions.
  for (auto id : {caps::CodecId::Avc, caps::CodecId::Hevc, caps::CodecId::Vp9, caps::CodecId::Av1}) {
    Layout l;
    CHECK(l.initCodec(id, 3840, 2160, 8));
    const unsigned minOut = caps::findById(id)->defaultMinOutput;
    CodecGeometry gDef;
    CHECK(gDef.configure(id, kDefaultWidth, kDefaultHeight, 8));
    for (unsigned i = 0; i < l.scratchCount(); ++i) {
      const Buffer *b0 = l.find(scratchType[i], 0);
      const Buffer *b1 = l.find(scratchType[i], 1);
      const uint32_t want0 = gDef.scratchBytes(i, minOut);
      const uint32_t want1 = l.geo.scratchBytes(i, l.dpbCount);
      if (want0) { CHECK(b0 && b0->capacity == want0 && l.scratchSize(i, minOut, 0) == want0); }
      else CHECK(!b0);
      if (want1) { CHECK(b1 && b1->capacity == want1 && l.scratchSize(i, l.dpbCount, 1) == want1); }
      else CHECK(!b1);
    }
  }
  // Single-owner external-RAW layouts omit linear RAW backing from the arena (-96 MiB on 4K10, -380 MiB on 8K10).
  {
    Layout arena4k, ext4k;
    CHECK(arena4k.initCodec(caps::CodecId::Hevc, 3840, 2176, 10, 5, false));
    CHECK(ext4k.initCodec(caps::CodecId::Hevc, 3840, 2176, 10, 5, true));
    CHECK(!arena4k.externalRaw && ext4k.externalRaw);
    CHECK(ext4k.dpbCount == 9 && ext4k.rawCount == 4 && ext4k.used == arena4k.used);
    const uint32_t rawSlotSpan4k = ((ext4k.rawBytes() + 16383u) & ~16383u) + 16384u;
    CHECK(arena4k.bytes - ext4k.bytes == 4u * rawSlotSpan4k);
    CHECK(arena4k.arenaBytes() - ext4k.arenaBytes() == 98566144u); // 408 MiB -> 314 MiB (-94 MiB rounded, 95.7 MiB raw)
    verifyLayout(ext4k);
    verifyArena(ext4k);
    unsigned extMapped = 0;
    for (unsigned i = 0; i < ext4k.arenaBytes() / 4096; ++i) extMapped += ext4k.mapped(i);
    CHECK(extMapped < arena4k.arenaBytes() / 4096 - 4u * (ext4k.rawBytes() / 4096));

    // 8K10 HEVC: at equal DPB count (minDpb=4 -> wantDpb=8) omits 380 MiB of linear RAW;
    // at minDpb=7 reaches full wantDpb=11 inside kArenaBytes instead of degrading to 8.
    Layout arena8k, ext8k, ext8kFull;
    CHECK(arena8k.initCodec(caps::CodecId::Hevc, 7680, 4320, 10, 4, false));
    CHECK(ext8k.initCodec(caps::CodecId::Hevc, 7680, 4320, 10, 4, true));
    CHECK(arena8k.dpbCount == 8 && ext8k.dpbCount == 8 && ext8k.rawCount == 4);
    const uint32_t rawSlotSpan8k = ((ext8k.rawBytes() + 16383u) & ~16383u) + 16384u;
    CHECK(arena8k.bytes - ext8k.bytes == 4u * rawSlotSpan8k);
    CHECK(arena8k.arenaBytes() - ext8k.arenaBytes() >= 378u * 1024u * 1024u);
    verifyLayout(ext8k);
    CHECK(ext8kFull.initCodec(caps::CodecId::Hevc, 7680, 4320, 10, 7, true));
    CHECK(ext8kFull.externalRaw && ext8kFull.dpbCount == 11 && ext8kFull.rawCount == 4 && ext8kFull.arenaBytes() <= kArenaBytes);
    verifyLayout(ext8kFull);

    // Every codec supports externalRaw=true and encoder layouts reset externalRaw=false.
    for (auto id : {caps::CodecId::Avc, caps::CodecId::Hevc, caps::CodecId::Vp9, caps::CodecId::Av1}) {
      Layout l;
      CHECK(l.initCodec(id, 1920, 1088, 8, 0, true));
      CHECK(l.externalRaw && l.rawCount == 4);
      verifyLayout(l);
      EncGeometry eg;
      CHECK(eg.configure(1920, 1080));
      CHECK(populateEncLayout(l, eg) && !l.externalRaw);
    }
  }
}
int main() {
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initCodec(caps::CodecId::Avc, v.w, v.h, 8));
    CHECK(l.general && l.maxN() == 16 && l.used == 33);
    CHECK(l.geo.width == v.w && l.geo.height == v.h);
    CHECK(l.geo.stride == v.stride && l.geo.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4);
    CHECK(l.scratchSize(1,16) == v.comv16 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(l.scratchSize(4,4) > 0);
    CHECK(l.find(Raw,3) && !l.find(Raw,4) && l.find(Dpb,15) && !l.find(Dpb,16) && l.find(Partial,0));
    verifyLayout(l);
    CHECK(l.arenaBytes() <= kAvcArenaBytes); // 1080p AVC fits < 256 MiB
  }
  Layout legacy;
  CHECK(legacy.init() && !legacy.general && legacy.used == 141);
  CHECK(legacy.maxN() == 64 && legacy.find(Partial,1));
  CHECK(legacy.rawBytes() == 147456 && legacy.dpbBytes() == 155648 && legacy.uvOffset() == 98304);
  verifyLayout(legacy);
  verifyArena(legacy);
  const uint32_t invalid[][2] = {{0,96},{160,0},{161,96},{160,95},{8194,4352},{8192,4608},{UINT32_MAX,UINT32_MAX}};
  for (const auto &v : invalid) {
    CHECK(!legacy.initCodec(caps::CodecId::Avc, v[0], v[1], 8));
    CHECK(!legacy.general && !legacy.used && !legacy.bytes && !legacy.geo.width);
  }
  hevcTests();
  multiCodecDynamicTests();
  std::printf("geometry: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
