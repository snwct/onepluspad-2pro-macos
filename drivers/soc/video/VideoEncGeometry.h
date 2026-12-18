// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Clean-room SM8750 Iris VPU 3.5 (4-pipe) H.264/HEVC 8-bit NV12 encoder buffer geometry.
// Hardware sizing facts follow Linux drivers/media/platform/qcom/iris/iris_vpu_buffer.c
// and iris_vpu_buffer.h (VPU 3.3/3.5 iris_vpu33_buf_size, 4 pipes, B-frames disabled).
#pragma once
#include <stdint.h>
#include "VideoBuffers.h"

namespace sm8750video {
namespace session {

// HFI Gen2 persistent encoder buffer type (Linux iris_hfi_gen2_defines.h HFI_BUFFER_ARP).
constexpr uint32_t Arp = 9;

struct EncGeometry {
  static constexpr uint32_t kMinWidth = 128, kMinHeight = 128;
  // DCI 4K (4096x2160) encode envelope (Linux iris_platform_sm8750.c / VPU 3.5 256 MiB arena).
  static constexpr uint32_t kMaxWidth = 4096, kMaxHeight = 2160;
  static constexpr unsigned kPipes = 4, kInputSlots = 4, kOutputSlots = 4;
  static constexpr unsigned kNumRef = 1, kNumRecon = kNumRef + 1;
  static constexpr uint32_t kArpBytes = 204800; // Linux iris_vpu_buffer.h HFI_BUFFER_ARP_ENC
  static constexpr uint32_t kHdr10LutBytes = 8192; // SM8750 Iris VPU 3.5 HDR10_LUT_TBL_SIZE (2*1024*4) for HEVC Main10

  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0;
  uint32_t bitDepth = 8, stride = 0, scanlines = 0, uvOffset = 0;
  unsigned inputSlots = kInputSlots;
  uint32_t raw = 0, bitstream = 0, arp = 0;
  uint32_t bin = 0, comv = 0, nonComv = 0, line = 0, dpb = 0;
  bool stage1 = false, cq = false, hevc = false;

  static constexpr uint64_t align(uint64_t x, uint64_t n) { return (x + n - 1) / n * n; }
  static constexpr uint64_t ceil(uint64_t x, uint64_t n) { return (x + n - 1) / n; }

  bool configure(uint32_t w, uint32_t h, bool lowLatencyStage1 = false,
                 bool constantQuality = false, bool isHevc = false, uint32_t depth = 8)
  {
    *this = EncGeometry{};
    if (w < kMinWidth || h < kMinHeight || w > kMaxWidth || h > kMaxHeight || ((w | h) & 1) ||
        (depth != 8 && !(depth == 10 && isHevc)))
      return false;

    const uint64_t lcu = isHevc ? 32 : 16;
    const uint64_t wc = align(w, lcu), hc = align(h, lcu);
    const uint64_t yStride = align(uint64_t(w) * (depth == 10 ? 2 : 1), depth == 10 ? 256 : 128);
    const uint64_t yScan = align(h, 32);
    const uint64_t uvScan = align(ceil(h, 2), 16);
    const uint64_t yBytes = yStride * yScan;
    const uint64_t rawBytes = align(yBytes + yStride * uvScan, 4096);

    // Output BITSTREAM buffer sizing (Qualcomm hfi_buffer_iris33.h HFI_BUFFER_BITSTREAM_ENC).
    const uint64_t aw = align(w, 32), ah = align(h, 32);
    uint64_t bs = aw * ah * 3;
    if (aw * ah > 4096ull * 2176ull) bs >>= 3;
    else if (aw * ah > 1280ull * 720ull) bs >>= 2;
    if (constantQuality && bs < (aw * ah * 3) / 2) bs <<= 1;
    if (depth == 10) bs += (bs >> 2); // 10-bit +25% (hfi_buffer_iris33.h is_ten_bit)
    const uint64_t bsBytes = align(bs, 4096);

    // BIN scratch buffer (Linux iris_vpu_buffer.c hfi_buffer_bin_enc).
    const uint64_t mbs = (align(align(h, 32), 16) * align(align(w, 32), 16)) / 256;
    uint64_t bs0 = uint64_t(w) * uint64_t(h) * 3;
    if (mbs < 3680) bs0 <<= 1;
    else if (mbs <= 36864) bs0 >>= 2;
    else bs0 >>= 3;
    if (constantQuality) bs0 <<= 1;
    bs0 = align((bs0 * 5) / 4, 4096);
    const uint64_t totalStages = lowLatencyStage1 ? 1 : 3;
    const uint64_t binBase = lowLatencyStage1 ? align(wc * hc * 3, 256) : align((bs0 * 17) / 10, 256);
    const uint64_t perPipe = align(binBase / 2, 256) + 64 * (((uint64_t(w) + 32) * (uint64_t(h) + 32)) >> 10) + 384;
    const uint64_t binBytes = align(align(perPipe, 256) * kPipes, 256) * totalStages + 512;

    // COMV scratch buffer (Linux iris_vpu_buffer.c hfi_buffer_comv_enc, B-frames = 0).
    const uint64_t nl = ceil(w, lcu) * ceil(h, lcu);
    const uint64_t mbw = ceil(w, 16), mbh = ceil(h, 16);
    const uint64_t mvBytes = isHevc ? align(16 * (nl * 4 + 32), 256) * kNumRecon
                                    : align(48 * (nl + 32), 256) * kNumRecon;
    const uint64_t rcComv = align(((mbw + 7) >> 3) * 32 * mbh, 256) * 6;
    const uint64_t comvBytes = mvBytes + rcComv;

    // NON_COMV scratch buffer (Linux iris_vpu_buffer.c hfi_buffer_non_comv_enc + SM8750 Iris VPU 3.5 HDR10 LUT).
    // On SM8750 Iris VPU 3.5, HEVC Main10 requires an additional 8,192 B HDR10 LUT table in NON_COMV:
    // 1080p10 requires 353,792 B (vs 345,600 B 8-bit) and 4K10 requires 551,168 B (vs 542,976 B 8-bit).
    const uint64_t nmb = (hc / lcu) * ((wc + 8 * lcu) / lcu);
    const uint64_t rcUnit = 11 * (256 + 16 * (14 + (((hc >> (isHevc ? 5 : 4)) + 7) >> 3)));
    const uint64_t rcNon = align(align(rcUnit, 256) * kPipes, 512) * 6;
    const uint64_t nonComvBytes = align(256 + 16 * nl, 256) + 20480 + 6144 + rcNon +
      align(256 + 4 * nl, 256) + align(256 + (nl >> 3), 256) + 98304 + 2816 +
      2 * align(16 * ((nmb + 7) >> 3), 256) + align((((nl << 1) + 7) & ~7ull) * 3, 256) +
      (isHevc ? 256 : 0) + (isHevc && depth == 10 ? kHdr10LutBytes : 0);

    // LINE scratch buffer (Linux iris_vpu_buffer.c hfi_buffer_line_enc_vpu33).
    const uint64_t maxDim = wc > hc ? wc : hc;
    const uint64_t v4t = (((2 * maxDim + 3) >> 2) << 4) + 256;
    const uint64_t v4l = (((8192 + 3) >> 2) << 5) + 64;
    const uint64_t v2t = (((maxDim + 3) >> 2) << 4) + 256;
    const uint64_t v2l = (((2 * maxDim + 3) >> 2) << 5) + 64;
    const uint64_t vpssLine = align((v4l + v2l) * 8 + (v4t + v2t) * 2 + ((wc + 1) << 3) + (hc << 3) * 4, 256);
    // Iris v3.3/v3.5 AVC 8-bit line stores (linux-sm8750 iris_vpu_buffer.c,
    // hfi_buffer_line_enc_base). Each store has its own alignment before summation.
    const uint64_t aPipe = 256ull << (kPipes - 1);
    const uint64_t lineData = align(8 * wc + 1024, 256) + 2 * align(4 * wc + 512, 256);
    const uint64_t leftCtrl = align(80 * mbh + 512, 512) * kPipes;
    const uint64_t leftRecon = align(2 * hc + 256, aPipe);
    const uint64_t leftMetaY = align(256 + 64 * (hc / 64), 256) * kPipes;
    const uint64_t leftMetaUv = align(256 + 64 * (hc / 32), 256) * kPipes;
    const uint64_t leftFe = align(256 + 64 * mbh, aPipe) * kPipes;
    const uint64_t topFe = align(256 + 16 * mbw, 256);
    const uint64_t avcBaseLine = 2 * align(wc, 256) + lineData + leftCtrl + leftRecon +
      leftMetaY + leftMetaUv + align(2 * wc, 256) + leftFe + 2 * topFe + align(16 * (wc / 32), 256);
    const uint64_t baseLine = isHevc
      ? align((wc / 32) * 32, 256) + align((wc / 32) * 16, 256) +
        align((wc / 32) * 128, 256) * 2 + align((wc / 32) * 256, 256) * 2 +
        align((hc / 32) * 128, 256) * kPipes + align((hc / 32) * 32, 256) * kPipes +
        align((hc / 32) * 64, 256) * kPipes + align(wc * 4, 256) * 4
      : avcBaseLine;
    // 10-bit LINE buffer (Linux iris_vpu_buffer.c hfi_buffer_line_enc_vpu33, is_ten_bit=true):
    // 1080p10 requires 998,144 B (vs 980,224 B 8-bit) and 4K10 requires 1,448,448 B.
    const uint64_t tenBitBaseLine =
      align(10 * wc + 1024, 256) + align((10 * wc + 1024) >> 1, 256) * 2 +
      align(align(((hc + 32) / 32) * 4 * 16 + 512, 512) * kPipes, 256) +
      align(2 * 2 * hc + 256, aPipe) +
      align(64 * (wc >> 5), 256) +
      align(256 + 64 * (hc / 32), 256) * kPipes +
      align(256 + 64 * (hc / 16), 256) * kPipes +
      align(3 * wc, 256) +
      align(wc, 256) * 2 +
      align(256 + 64 * (hc >> 4), aPipe) * kPipes +
      align(256 + 16 * (wc >> 4), 256) +
      align(16 * (wc >> 5), 256);
    const uint64_t lineBytes = (depth == 10 ? tenBitBaseLine : baseLine) + vpssLine;

    // DPB / SCRATCH_2 reconstructed reference pool (Linux iris_vpu_buffer.c hfi_buffer_scratch2_enc).
    // 10-bit uses TP10 UBWC stride/32-aligned heights and matched Y/C metadata planes:
    // 1080p10 requires 16,879,616 B and 4K10 requires 67,407,872 B.
    const uint64_t ref10LumaStride = ceil(wc, 192) * 192;
    const uint64_t ref10Stride = align(4 * (ref10LumaStride / 3), 128);
    const uint64_t ref10Luma = align(align(hc, 32) * ref10Stride, 4096);
    const uint64_t ref10Chroma = align(align((hc + 1) >> 1, 32) * ref10Stride, 4096);
    const uint64_t ref10Meta = align(align(ceil(wc, 48), 64) * align(ceil(hc, 4), 16), 4096);
    const uint64_t refPic = depth == 10
      ? ref10Luma + ref10Chroma + 2 * ref10Meta
      : (align(h, 32) + align(h >> 1, 32)) * align(w, 128) +
        2 * align(align(ceil(w, 32), 64) * align(ceil(h, 8), 16), 4096);
    const uint64_t dpbBytes = refPic * (kNumRef + 3) + 4096;

    if (rawBytes > UINT32_MAX || bsBytes > UINT32_MAX || binBytes > UINT32_MAX ||
        comvBytes > UINT32_MAX || nonComvBytes > UINT32_MAX || lineBytes > UINT32_MAX ||
        dpbBytes > UINT32_MAX)
      return false;

    width = w;
    height = h;
    codedWidth = uint32_t(wc);
    codedHeight = uint32_t(hc);
    bitDepth = depth;
    inputSlots = (depth == 10 && uint64_t(w) * uint64_t(h) > 1920ull * 1080ull) ? 2u : kInputSlots;
    stride = uint32_t(yStride);
    scanlines = uint32_t(yScan);
    uvOffset = uint32_t(yBytes);
    raw = uint32_t(rawBytes);
    bitstream = uint32_t(bsBytes);
    arp = kArpBytes;
    bin = uint32_t(binBytes);
    comv = uint32_t(comvBytes);
    nonComv = uint32_t(nonComvBytes);
    line = uint32_t(lineBytes);
    dpb = uint32_t(dpbBytes);
    stage1 = lowLatencyStage1;
    cq = constantQuality;
    hevc = isHevc;
    return true;
  }
};

// Populate the shared SMMU Layout with 14 encoder slots (ARP + 5 internal + 4 RAW + 4 BITSTREAM),
// bounded strictly inside the 256 MiB per-session ceiling (kAvcArenaBytes).
inline bool populateEncLayout(Layout &layout, const EncGeometry &g)
{
  if (!g.width || !g.height) return false;
  layout.used = 0;
  layout.bytes = 0;
  layout.general = true;
  layout.externalRaw = false;
  layout.codec = caps::CodecId::Avc;
  layout.dpbCount = 0;
  layout.rawCount = 0;
  layout.geo = CodecGeometry{};
  layout.initGeo = CodecGeometry{};

  if (!layout.add(Arp, 0, g.arp, 0)) return false;
  if (!layout.add(Bin, 0, g.bin, 1)) return false;
  if (!layout.add(Comv, 0, g.comv, 1)) return false;
  if (!layout.add(NonComv, 0, g.nonComv, 1)) return false;
  if (!layout.add(Line, 0, g.line, 1)) return false;
  if (!layout.add(Dpb, 0, g.dpb, 1)) return false;
  for (unsigned i = 0; i < g.inputSlots; ++i)
    if (!layout.add(Raw, i, g.raw, 2)) return false;
  for (unsigned i = 0; i < EncGeometry::kOutputSlots; ++i)
    if (!layout.add(Bitstream, i, g.bitstream, 1)) return false;
  const uint32_t span = layout.arenaBytes();
  return layout.used == 6 + g.inputSlots + EncGeometry::kOutputSlots &&
         span != 0 && span <= kAvcArenaBytes;
}

} // namespace session
} // namespace sm8750video
