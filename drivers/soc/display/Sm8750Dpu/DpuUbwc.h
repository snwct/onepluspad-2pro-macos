// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 MDSS / DPU 12.0 UBWC 5.0 constants and BGRA8888 layout geometry.
// Hardware reference: yzddmr6/linux-sm8750 main @ e87020348141:
//   drivers/soc/qcom/ubwc_config.c:83-86,171 (ubwc_5_0_hbb16: UBWC_5_0, highest_bank_bit=16)
//   include/linux/soc/qcom/ubwc.h:35-120 (swizzle=6, bank_spread=1, macrotile_mode=1, version_tag=4)
//   drivers/gpu/drm/msm/msm_mdss.c:214-239 & registers/display/mdss.xml:22-35 (MDSS_UBWC_*)
//   drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp.c:18,85-88,250-371,450-510 (SSPP UBWC 5.0)
//   drivers/gpu/drm/msm/disp/dpu1/dpu_hw_util.c:537-556 (CDP_CNTL)
//   drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_12_0_sm8750.h:446-455 & dpu_hw_catalog.c:750-752 (QoS macrotile)
//   drivers/gpu/drm/msm/disp/dpu1/dpu_formats.c:119-140,313-325 (RGB8888 UBWC plane sizes/addresses)
#pragma once
#include <stdint.h>

namespace sm8750dpu {
namespace ubwc {

// MDSS global UBWC 5.0 registers (offsets from kMdss = 0x0ae00000; mdss.xml:22-35, msm_mdss.c:214-239).
constexpr uint32_t kMdssDecHwVersion = 0x058;
constexpr uint32_t kMdssStatic = 0x144;
constexpr uint32_t kMdssCtrl2 = 0x150;
constexpr uint32_t kMdssPredMode = 0x154;

// SM8750 UBWC 5.0 (HBB=16 -> hbb=3, swizzle=6, bank_spread=1, min_acc_len=0 (32B), macrotile_mode=1).
constexpr uint32_t kHighestBankBit = 16;
constexpr uint32_t kHbbEncoded = kHighestBankBit - 13;                                       // 3
constexpr uint32_t kMdssStaticValue = 6u | (1u << 3) | (kHbbEncoded << 4) | (1u << 12);      // 0x0000103e
constexpr uint32_t kMdssCtrl2Value = 4u;                                                      // qcom_ubwc_version_tag(UBWC_5_0)
constexpr uint32_t kMdssPredModeValue = 1u;                                                   // UBWC >= 4.0

// SSPP per-pipe UBWC 5.0 register encodings (dpu_hw_sspp.c:18,85-88,251-255,315-326,370).
constexpr uint32_t kFetchConfigReset = 0x00000087u;
constexpr uint32_t kFetchConfigUbwc = kFetchConfigReset | (kHbbEncoded << 18);                // 0x000c0087
constexpr uint32_t kStaticCtrlRgb8 = (1u << 30) | (1u << 31);                                 // 0xc0000000
constexpr uint32_t kSrcFormatFrameShift = 30;
constexpr uint32_t kSrcFormatFrameMask = 3u << kSrcFormatFrameShift;
constexpr uint32_t kSrcFormatUbwc = 2u << kSrcFormatFrameShift;                               // MDP_FETCH_UBWC = 2
// DPU 12.0 UBWC RGB8888 hardware natively unpacks ABGR8888 (C2_R_Cr, C0_G_Y, C1_B_Cb, C3_ALPHA), matching Adreno 830
// UBWC 5.0 COLOR_SWAP=WZYX (Linux mdp_format.c:570-585, dpu_hw_sspp.c:290).
constexpr uint32_t kUnpackRgba8 = (3u << 24) | (1u << 16) | (0u << 8) | 2u;                   // 0x03010002
constexpr uint32_t kOpModeBwcEn = 1u << 0;                                                    // MDSS_MDP_OP_BWC_EN
constexpr uint32_t kOpModeBwcMask = 7u << 0;                                                  // BWC_EN + lossless (0 << 1)
constexpr uint32_t kErrorClearBit = 1u << 31;                                                 // SSPP_UBWC_ERROR_STATUS clear
constexpr uint32_t kErrorStatusMask = 0x7fffffffu;

// SSPP CDP and QoS CREQ LUT for UBWC / macrotile (dpu_hw_util.c:537-556, dpu_hw_catalog.c:750-752).
constexpr uint32_t kCdpLinear = (1u << 3) | (1u << 0);                                        // 0x09
constexpr uint32_t kCdpUbwc = (1u << 3) | (1u << 2) | (1u << 1) | (1u << 0);                  // 0x0f
constexpr uint32_t kCreqMacrotile0 = 0x44556677u;                                             // sc7180_qos_macrotile low
constexpr uint32_t kCreqMacrotile1 = 0x00112233u;                                             // sc7180_qos_macrotile high

// RGB8888 (4 B/px) UBWC 5.0 tile & alignment constants (dpu_formats.c:11,119-140).
constexpr uint32_t kTileWidth = 16;
constexpr uint32_t kTileHeight = 4;
constexpr uint32_t kPixelPitchAlign = 256;
constexpr uint32_t kPixelHeightAlign = 16;
constexpr uint32_t kFlagPitchAlign = 64;
constexpr uint32_t kFlagHeightAlign = 16;
constexpr uint32_t kPlaneSizeAlign = 4096;

struct Layout {
  bool ok = false;
  uint32_t pixelPitch = 0;
  uint32_t flagPitch = 0;
  uint32_t pixelOffset = 0;   // == flagSize (flag plane sits at offset 0, pixel plane follows)
  uint32_t pixelSize = 0;
  uint32_t totalBytes = 0;
};

constexpr uint32_t alignUp(uint32_t v, uint32_t a) { return ((v + a - 1u) / a) * a; }
constexpr uint32_t ceilDiv(uint32_t v, uint32_t d) { return (v + d - 1u) / d; }

// Exact RGB8888 UBWC 5.0 plane layout (matches dpu_formats.c:119-140 and Mesa fd6_layout.c).
constexpr Layout layoutBgra8(uint32_t width, uint32_t height)
{
  Layout l{};
  if (!width || !height || width > 8192 || height > 8192) return l;
  const uint64_t rawRow = uint64_t(width) * 4ull;
  const uint64_t pxPitch = ((rawRow + kPixelPitchAlign - 1ull) / kPixelPitchAlign) * kPixelPitchAlign;
  if (pxPitch > 0xffffu) return l;
  const uint64_t pxLines = ((uint64_t(height) + kPixelHeightAlign - 1ull) / kPixelHeightAlign) * kPixelHeightAlign;
  const uint64_t pxSize = ((pxPitch * pxLines + kPlaneSizeAlign - 1ull) / kPlaneSizeAlign) * kPlaneSizeAlign;

  const uint32_t flPitch = alignUp(ceilDiv(width, kTileWidth), kFlagPitchAlign);
  const uint32_t flLines = alignUp(ceilDiv(height, kTileHeight), kFlagHeightAlign);
  const uint64_t flSize = ((uint64_t(flPitch) * flLines + kPlaneSizeAlign - 1ull) / kPlaneSizeAlign) * kPlaneSizeAlign;

  if (flSize > UINT32_MAX || pxSize > UINT32_MAX || flSize + pxSize > UINT32_MAX) return l;
  l.ok = true;
  l.pixelPitch = uint32_t(pxPitch);
  l.flagPitch = flPitch;
  l.pixelOffset = uint32_t(flSize);
  l.pixelSize = uint32_t(pxSize);
  l.totalBytes = uint32_t(flSize + pxSize);
  return l;
}

// Each pipe scanning a UBWC surface must be solo (no multirect), use base address offset 0
// (cropping via SRC_XY), and align its ROI to the 16x4 RGB8888 UBWC block grid.
constexpr bool pipeEligible(bool multirect, uint32_t addrOffset, uint32_t srcX, uint32_t srcY,
                            uint32_t srcW, uint32_t srcH)
{
  return !multirect && addrOffset == 0 && srcW > 0 && srcH > 0 &&
         (srcX % kTileWidth) == 0 && (srcW % kTileWidth) == 0 &&
         (srcY % kTileHeight) == 0 && (srcH % kTileHeight) == 0;
}

constexpr bool isMdssUbwcReg(uint64_t pa, uint64_t mdssBase)
{
  return pa == mdssBase + kMdssStatic || pa == mdssBase + kMdssCtrl2 || pa == mdssBase + kMdssPredMode;
}

}  // namespace ubwc
}  // namespace sm8750dpu
