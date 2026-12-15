// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Authoritative SM8750 Iris VPU 3.5 decoder capability table derived from Linux
// drivers/media/platform/qcom/iris/ (iris_platform_sm8550.h, iris_platform_vpu3x.c,
// iris_platform_common.h, iris_hfi_gen2.c, iris_hfi_gen2_defines.h, iris_hfi_gen2_command.c).
#pragma once
#include <stdint.h>

namespace sm8750video { namespace caps {

enum class CodecId : uint8_t { Avc = 1, Hevc = 2, Vp9 = 3, Av1 = 4 };

// Platform instance & core capabilities for SM8750 (qcom,sm8750-iris):
//   iris_platform_sm8550.h:17-28 (sm8750_data.inst_caps in iris_platform_vpu3x.c:218)
//   iris_platform_common.h:25-26 (MAXIMUM_FPS, NUM_MBS_8K)
//   iris_platform_vpu3x.c:198-228 (num_vpp_pipe, max_session_count, core mbpf/mbps)
constexpr uint32_t kMinWidth = 96;
constexpr uint32_t kMaxWidth = 8192;
constexpr uint32_t kMinHeight = 96;
constexpr uint32_t kMaxHeight = 8192;
constexpr uint32_t kMaxMbpf = 139264;       // (8192 * 4352) / 256 (NUM_MBS_8K)
constexpr uint32_t kNumVppPipes = 4;

constexpr uint32_t kCodecCount = 4;

struct CodecCaps {
  CodecId id;
  uint32_t fourcc;
  uint32_t configAtom;
  uint32_t hfiCodec;       // iris_hfi_gen2_defines.h:201-208
  uint32_t maxLevel;       // VT/bitstream level scale (AVC level_idc, HEVC general_level_idc, VP9 level, AV1 seq_level_idx)
  uint32_t maxBitDepth;
  uint32_t codecAlign;     // iris_hfi_gen2_command.c:186
  uint32_t defaultMinOutput; // output_min_count() in iris_vpu_buffer.c:2373-2392
  uint8_t profileCount;
  uint32_t profiles[4];
  const char *profileStrs[4];
  const char *fourccStr;
  const char *configAtomStr;
  const char *vtName;
  const char *vtId;
  const char *shortName;
};

// Single capability table driving VT inventory, dcap, admission, and buffer sizing.
// Sources: iris_hfi_gen2.c:902-1183 (inst_fw_cap_sm8550_dec), iris_vpu_buffer.c:2373-2393, 2583-2594.
constexpr CodecCaps kCodecs[kCodecCount] = {
  {
    CodecId::Avc,
    0x61766331u, // 'avc1'
    0x61766343u, // 'avcC'
    1u,          // HFI_CODEC_DECODE_AVC
    62u,         // H.264 Level 6.2 (V4L2_MPEG_VIDEO_H264_LEVEL_6_2 = 19)
    8u,
    16u,
    4u,          // output_min_count() for AVC (iris_vpu_buffer.c:2375)
    3u,
    {66u, 77u, 100u, 0u},
    {"66", "77", "100", ""},
    "avc1",
    "avcC",
    "Sm8750Video native AVC",
    "org.erhai.sm8750video.decoder.avc",
    "avc",
  },
  {
    CodecId::Hevc,
    0x68766331u, // 'hvc1'
    0x68766343u, // 'hvcC'
    3u,          // HFI_CODEC_DECODE_HEVC
    186u,        // HEVC Level 6.2 (V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2 = 12)
    10u,
    32u,
    4u,          // output_min_count() for HEVC (iris_vpu_buffer.c:2375)
    3u,
    {1u, 2u, 3u, 0u},
    {"1", "2", "3", ""},
    "hvc1",
    "hvcC",
    "Sm8750Video native HEVC Main Main10",
    "org.erhai.sm8750video.decoder.hevc",
    "hevc",
  },
  {
    CodecId::Vp9,
    0x76703039u, // 'vp09'
    0x76706343u, // 'vpcC'
    5u,          // HFI_CODEC_DECODE_VP9
    60u,         // VP9 Level 6.0 (V4L2_MPEG_VIDEO_VP9_LEVEL_6_0 = 11)
    10u,
    16u,
    9u,          // output_min_count() for VP9 (iris_vpu_buffer.c:2387-2388)
    2u,
    {0u, 2u, 0u, 0u},
    {"0", "2", "", ""},
    "vp09",
    "vpcC",
    "Sm8750Video native VP9",
    "org.erhai.sm8750video.decoder.vp9",
    "vp9",
  },
  {
    CodecId::Av1,
    0x61763031u, // 'av01'
    0x61763143u, // 'av1C'
    7u,          // HFI_CODEC_DECODE_AV1
    17u,         // AV1 Level 6.1 (V4L2_MPEG_VIDEO_AV1_LEVEL_6_1 = 17)
    10u,
    16u,
    11u,         // output_min_count() for AV1 (iris_vpu_buffer.c:2389-2390)
    1u,
    {0u, 0u, 0u, 0u},
    {"0", "", "", ""},
    "av01",
    "av1C",
    "Sm8750Video native AV1 Main",
    "org.erhai.sm8750video.decoder.av1",
    "av1",
  },
};

inline const CodecCaps *findById(CodecId id) {
  for (uint32_t i = 0; i < kCodecCount; ++i)
    if (kCodecs[i].id == id) return &kCodecs[i];
  return nullptr;
}

inline const CodecCaps *findByFourcc(uint32_t fourcc) {
  for (uint32_t i = 0; i < kCodecCount; ++i)
    if (kCodecs[i].fourcc == fourcc) return &kCodecs[i];
  return nullptr;
}

inline uint32_t codedAlignUp(uint32_t value, uint32_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

inline bool dimensionsSupported(uint32_t width, uint32_t height) {
  if (width < kMinWidth || height < kMinHeight || width > kMaxWidth || height > kMaxHeight || ((width | height) & 1u))
    return false;
  const uint64_t mbw = (uint64_t(width) + 15u) / 16u;
  const uint64_t mbh = (uint64_t(height) + 15u) / 16u;
  return mbw * mbh <= kMaxMbpf;
}

inline bool codedDimensionsSupported(uint32_t width, uint32_t height) {
  if (!width || !height || width > kMaxWidth || height > kMaxHeight) return false;
  const uint64_t mbw = (uint64_t(width) + 15u) / 16u;
  const uint64_t mbh = (uint64_t(height) + 15u) / 16u;
  return mbw * mbh <= kMaxMbpf;
}

inline bool is10BitPixelFormatSupported(CodecId id, uint32_t bitDepth) {
  const CodecCaps *c = findById(id);
  return c && (bitDepth == 8 || (bitDepth == 10 && c->maxBitDepth >= 10));
}

} }
