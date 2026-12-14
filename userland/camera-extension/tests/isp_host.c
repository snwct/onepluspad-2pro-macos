// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for ErhaiCameraIsp.h (RAW10 unpack, 5x5 Malvar-He-Cutler demosaic,
// row-normalized 3x3 CCM, filmic tone LUT, warm-preserving AWB, 180-deg flip, 420v/BGRA, bounds).
#include "ErhaiCameraIsp.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static void pack_raw10_row(uint8_t *dst, const uint16_t *px, uint32_t width)
{
  for (uint32_t x = 0; x < width; x += 4u) {
    uint8_t *g = dst + (size_t)(x / 4u) * 5u;
    g[0] = (uint8_t)(px[x + 0] >> 2);
    g[1] = (uint8_t)(px[x + 1] >> 2);
    g[2] = (uint8_t)(px[x + 2] >> 2);
    g[3] = (uint8_t)(px[x + 3] >> 2);
    g[4] = (uint8_t)((px[x + 0] & 3u) | ((px[x + 1] & 3u) << 2) |
                     ((px[x + 2] & 3u) << 4) | ((px[x + 3] & 3u) << 6));
  }
}

static void fill_bggr_color(uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride,
                            uint16_t rVal, uint16_t gVal, uint16_t bVal)
{
  uint16_t *row = (uint16_t *)malloc((size_t)w * sizeof(uint16_t));
  assert(row != NULL);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      // BGGR: (0,0)=B, (0,1)=G, (1,0)=G, (1,1)=R
      if ((y & 1u) == 0u)
        row[x] = (x & 1u) == 0u ? bVal : gVal;
      else
        row[x] = (x & 1u) == 0u ? gVal : rVal;
    }
    pack_raw10_row(raw + (size_t)y * stride, row, w);
  }
  free(row);
}

static void test_ccm_and_tone_lut_invariants(void)
{
  // Every CCM row must sum strictly to 256 so neutral gray has zero color shift.
  assert(ERHAI_CCM_RR + ERHAI_CCM_RG + ERHAI_CCM_RB == 256);
  assert(ERHAI_CCM_GR + ERHAI_CCM_GG + ERHAI_CCM_GB == 256);
  assert(ERHAI_CCM_BR + ERHAI_CCM_BG + ERHAI_CCM_BB == 256);

  const uint8_t *lut = erhaiIspToneLut4096();
  assert(lut[0] == 0);
  assert(lut[4095] == 255);
  for (unsigned i = 1; i < 4096u; ++i) {
    assert(lut[i] >= lut[i - 1u]);
  }

  // Every adaptive CCM level (including out-of-range inputs clamped to 256) must preserve exact row sum == 256.
  for (uint32_t nl = 0; nl <= 256u; nl += 32u) {
    ErhaiIspCcm m = erhaiIspBuildCcm(nl);
    assert(m.rr + m.rg + m.rb == 256);
    assert(m.gr + m.gg + m.gb == 256);
    assert(m.br + m.bg + m.bb == 256);
  }
  const ErhaiIspCcm mMax = erhaiIspBuildCcm(256u);
  const ErhaiIspCcm mClamped = erhaiIspBuildCcm(500u);
  assert(mClamped.rr == mMax.rr && mClamped.rg == mMax.rg && mClamped.rb == mMax.rb);
  assert(mClamped.gr == mMax.gr && mClamped.gg == mMax.gg && mClamped.gb == mMax.gb);
  assert(mClamped.br == mMax.br && mClamped.bg == mMax.bg && mClamped.bb == mMax.bb);

  // BT.709 video-range Cb/Cr conversion must map neutral gray (R == G == B) to exact 128/128.
  {
    uint16_t lin[16 * 16];
    for (size_t i = 0; i < 256; ++i) lin[i] = 400u;
    uint8_t yBuf[8 * 8] = {0};
    uint8_t uvBuf[8 * 4] = {0};
    ErhaiIspRenderJob job = {
        lin, lut, yBuf, uvBuf, 8u, 8u,
        16u, 16u, 0u, 0u, 16u, 16u,
        8u, 8u, 3u,
        3215u, 3215u, 3215u, erhaiIspBuildCcm(0u),
        1u, 1, 0,
    };
    erhaiIspRenderBlocks(&job, 0u, 4u);
    assert(uvBuf[0] == 128u && uvBuf[1] == 128u);
    assert(uvBuf[2 * 8 + 4] == 128u && uvBuf[2 * 8 + 5] == 128u);
  }

  // Exact neutral invariance through erhaiIspShadePixel with equal gains.
  for (uint32_t v = 0; v <= 959u; v += 37u) {
    uint8_t r8 = 0, g8 = 0, b8 = 0;
    erhaiIspShadePixel(v, v, v, 3215u, 3215u, 3215u, lut, &r8, &g8, &b8);
    assert(r8 == g8 && g8 == b8);
  }

  // Highlight clip protection: saturated sensor white under strong indoor AWB gains
  // must stay near-white (no magenta dip on G).
  uint8_t hr = 0, hg = 0, hb = 0;
  erhaiIspShadePixel(959u, 959u, 959u, 5200u, 3900u, 7800u, lut, &hr, &hg, &hb);
  assert(hr == 255u && hb == 255u && hg >= 245u);

  // CCM improves channel separation for a desaturated raw skin/red tone (R=500, G=350, B=260).
  uint8_t sr = 0, sg = 0, sb = 0;
  erhaiIspShadePixel(500u, 350u, 260u, 3215u, 3215u, 3215u, lut, &sr, &sg, &sb);
  assert(sr > sg + 25u && sg > sb + 25u);
}

static void test_malvar_demosaic_invariants(void)
{
  const uint32_t w = 16, h = 16;
  uint16_t lin[16 * 16];
  for (size_t i = 0; i < 256; ++i) lin[i] = 420u;
  for (uint32_t bayer = 0; bayer < 4u; ++bayer) {
    for (uint32_t y = 2; y <= h - 3u; ++y) {
      for (uint32_t x = 2; x <= w - 3u; ++x) {
        uint32_t r = 0, g = 0, b = 0;
        erhaiIspSampleRgb(lin, w, x, y, bayer, &r, &g, &b);
        assert(r == 420u && g == 420u && b == 420u);
      }
    }
  }
}

static void test_bggr_rotation_and_colors(void)
{
  const uint32_t sw = 160, sh = 120, stride = (sw / 4u) * 5u;
  const size_t rawBytes = (size_t)stride * sh;
  uint8_t *raw = (uint8_t *)calloc(1, rawBytes);
  uint16_t *lin = (uint16_t *)calloc((size_t)sw * sh, sizeof(uint16_t));
  assert(raw && lin);

  uint16_t *row = (uint16_t *)malloc((size_t)sw * sizeof(uint16_t));
  assert(row);
  for (uint32_t y = 0; y < sh; ++y) {
    for (uint32_t x = 0; x < sw; ++x) {
      const int br = (y >= sh / 2u && x >= sw / 2u);
      uint16_t v = 164;
      if (br) {
        if ((y & 1u) == 1u && (x & 1u) == 1u) v = 700;      // R in BGGR
        else if ((y & 1u) == 0u && (x & 1u) == 0u) v = 164; // B in BGGR
        else v = 400;                                       // G in BGGR
      }
      row[x] = v;
    }
    pack_raw10_row(raw + (size_t)y * stride, row, sw);
  }
  free(row);

  const uint32_t dw = 80, dh = 60;
  uint8_t *bgra = (uint8_t *)calloc((size_t)dw * dh * 4u, 1);
  assert(bgra);
  ErhaiIspAwbState awb = {0};
  int rc = erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u /* BGGR */, 64u, 1 /* rotate180 */,
                          lin, (size_t)sw * sh, &awb, 0 /* BGRA */, bgra, (size_t)dw * 4u, NULL, 0, dw, dh);
  assert(rc == 0);

  // Top-left pixel (10, 10) corresponds to bottom-right of raw -> bright and R > G > B!
  const uint8_t *tl = bgra + ((size_t)10 * dw + 10) * 4u;
  // Bottom-right pixel (70, 50) corresponds to top-left of raw -> dark neutral!
  const uint8_t *br = bgra + ((size_t)50 * dw + 70) * 4u;
  assert(tl[3] == 255 && br[3] == 255);
  assert(tl[2] > tl[0] + 60); // R > B in BGRA (enhanced by CCM)
  assert(tl[2] > br[2] + 50); // Top-left brighter than bottom-right (180 deg rotation confirmed)

  free(raw);
  free(lin);
  free(bgra);
}

static void test_warm_awb_and_sc820cs_420v_bounds(void)
{
  const uint32_t sw = 1632, sh = 1224, stride = 2048;
  const size_t rawBytes = (size_t)stride * sh;
  uint8_t *raw = (uint8_t *)calloc(1, rawBytes);
  uint16_t *lin = (uint16_t *)calloc((size_t)sw * sh, sizeof(uint16_t));
  assert(raw && lin);

  // 1) Flat neutral gray: Cb/Cr remain cleanly neutral (within warm-bias tolerance).
  fill_bggr_color(raw, sw, sh, stride, 364, 364, 364);
  const uint32_t dw = 1280, dh = 720;
  uint8_t *yPlane = (uint8_t *)calloc((size_t)dw * dh, 1);
  uint8_t *uvPlane = (uint8_t *)calloc((size_t)dw * (dh / 2u), 1);
  assert(yPlane && uvPlane);

  ErhaiIspAwbState awb = {0};
  int rc = erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u, 64u, 1,
                          lin, (size_t)sw * sh, &awb, 1 /* 420v */,
                          yPlane, dw, uvPlane, dw, dw, dh);
  assert(rc == 0);
  const uint8_t midY = yPlane[(dh / 2u) * dw + (dw / 2u)];
  const uint8_t midCb = uvPlane[(dh / 4u) * dw + (dw / 2u)];
  const uint8_t midCr = uvPlane[(dh / 4u) * dw + (dw / 2u) + 1u];
  assert(midY >= 100 && midY <= 220);
  assert(midCb >= 122 && midCb <= 134);
  assert(midCr >= 122 && midCr <= 134);

  // 2) Warm indoor scene (R=464, G=364, B=214 -> raw 400/300/150 above black):
  // AWB strongly corrects blue upward while retaining gentle warm ambience.
  fill_bggr_color(raw, sw, sh, stride, 464, 364, 214);
  ErhaiIspAwbState warmAwb = {0};
  rc = erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u, 64u, 1,
                      lin, (size_t)sw * sh, &warmAwb, 1,
                      yPlane, dw, uvPlane, dw, dw, dh);
  assert(rc == 0);
  assert(warmAwb.gainB > 1.5f && warmAwb.gainB < 2.0f); // corrected upward, but not over-cooled to 2.0
  assert(warmAwb.gainR > 0.70f && warmAwb.gainR < 0.90f);

  // 3) Bounds rejections
  assert(erhaiIspRender(raw, rawBytes - 1, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb, 1, yPlane, dw, uvPlane, dw, dw, dh) != 0);
  assert(erhaiIspRender(raw, rawBytes, sw, sh, stride, 4u, 64u, 1, lin, (size_t)sw * sh, &awb, 1, yPlane, dw, uvPlane, dw, dw, dh) != 0);
  assert(erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u, 1023u, 1, lin, (size_t)sw * sh, &awb, 1, yPlane, dw, uvPlane, dw, dw, dh) != 0);
  assert(erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh - 1, &awb, 1, yPlane, dw, uvPlane, dw, dw, dh) != 0);
  assert(erhaiIspRender(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb, 1, yPlane, dw, NULL, dw, dw, dh) != 0);

  free(raw);
  free(lin);
  free(yPlane);
  free(uvPlane);
}

static uint32_t lcg_next(uint32_t *state)
{
  *state = (*state * 1664525u) + 1013904223u;
  return *state >> 16;
}

static void fill_noisy_bggr_with_edge(uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride,
                                      uint32_t *rng, int flipRight)
{
  uint16_t *row = (uint16_t *)malloc((size_t)w * sizeof(uint16_t));
  assert(row);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      // Left half: dim gray with high-ISO shot noise; right half: sharp bright block (or dark when flipped).
      int base = (x < w / 2u) ? 184 : (flipRight ? 184 : 620);
      int noise = (int)(lcg_next(rng) % 111u) - 55; // +-55 raw counts (~ISO 1600 shot noise)
      int v = base + noise;
      if (v < 64) v = 64;
      if (v > 1023) v = 1023;
      row[x] = (uint16_t)v;
    }
    pack_raw10_row(raw + (size_t)y * stride, row, w);
  }
  free(row);
}

static double plane_variance(const uint8_t *p, uint32_t stride, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
  double sum = 0.0, sum2 = 0.0;
  size_t n = 0;
  for (uint32_t y = y0; y < y1; ++y) {
    for (uint32_t x = x0; x < x1; ++x) {
      double v = (double)p[(size_t)y * stride + x];
      sum += v;
      sum2 += v * v;
      ++n;
    }
  }
  double mean = sum / (double)n;
  return (sum2 / (double)n) - mean * mean;
}

static void test_denoise_2d_3d_edge_and_motion(void)
{
  const uint32_t sw = 160, sh = 120, stride = (sw / 4u) * 5u;
  const size_t rawBytes = (size_t)stride * sh;
  uint8_t *raw = (uint8_t *)calloc(1, rawBytes);
  uint16_t *lin = (uint16_t *)calloc((size_t)sw * sh, sizeof(uint16_t));
  const uint32_t dw = 128, dh = 96;
  uint8_t *yNoDn = (uint8_t *)calloc((size_t)dw * dh, 1);
  uint8_t *uvNoDn = (uint8_t *)calloc((size_t)dw * (dh / 2u), 1);
  uint8_t *yDn = (uint8_t *)calloc((size_t)dw * dh, 1);
  uint8_t *uvDn = (uint8_t *)calloc((size_t)dw * (dh / 2u), 1);
  assert(raw && lin && yNoDn && uvNoDn && yDn && uvDn);

  uint32_t rng = 0x12345678u;
  fill_noisy_bggr_with_edge(raw, sw, sh, stride, &rng, 0);

  // Baseline without denoise at 16x gain
  ErhaiIspAwbState awb0 = {0};
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb0, 16.0f, NULL,
                          1, yNoDn, dw, uvNoDn, dw, dw, dh) == 0);
  // Note: rotate180 flips raw left (dim noisy) -> output right half [dw/2+8 .. dw-8].
  const double varRaw = plane_variance(yNoDn, dw, dw / 2u + 8u, dw - 8u, 8u, dh - 8u);

  // With 2D+3D denoise over 6 noisy frames of the same static scene
  ErhaiIspAwbState awb1 = {0};
  ErhaiIspDenoiseBuf dn = {0};
  double varF1 = 0.0, varF6 = 0.0;
  for (int f = 0; f < 6; ++f) {
    fill_noisy_bggr_with_edge(raw, sw, sh, stride, &rng, 0);
    assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb1, 16.0f, &dn,
                            1, yDn, dw, uvDn, dw, dw, dh) == 0);
    double v = plane_variance(yDn, dw, dw / 2u + 8u, dw - 8u, 8u, dh - 8u);
    if (f == 0) varF1 = v;
    if (f == 5) varF6 = v;
  }
  printf("denoise variance: raw=%.2f frame1_2d=%.2f frame6_3d=%.2f\n", varRaw, varF1, varF6);
  assert(varRaw > 15.0);
  assert(varF1 < varRaw * 0.45); // 2D spatial denoise cuts variance >2x on frame 1
  assert(varF6 < varF1 * 0.85);  // ghost-free 3DNR cuts static variance further without lag

  // Sharp vertical edge at x = dw/2 must remain crisp (bright left vs dim right after 180 flip).
  const uint8_t brightSide = yDn[(dh / 2u) * dw + (dw / 2u - 3u)];
  const uint8_t darkSide = yDn[(dh / 2u) * dw + (dw / 2u + 3u)];
  assert(brightSide > darkSide + 60u);

  // Motion test 1 (high contrast): suddenly darken bright half -> immediate transition, zero ghosting.
  fill_noisy_bggr_with_edge(raw, sw, sh, stride, &rng, 1);
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb1, 16.0f, &dn,
                          1, yDn, dw, uvDn, dw, dw, dh) == 0);
  const uint8_t movedLeft = yDn[(dh / 2u) * dw + 16u];
  const uint8_t staticRight = yDn[(dh / 2u) * dw + (dw - 16u)];
  assert(erhaiIspAbsI32((int32_t)movedLeft - (int32_t)staticRight) < 16);

  // Motion test 2 (dim-room low contrast, ~+18 luma shift): moving hand/face must NOT ghost!
  fill_bggr_color(raw, sw, sh, stride, 164, 164, 164); // dim flat Y
  ErhaiIspAwbState awbLow = {0};
  erhaiIspDenoiseReset(&dn);
  for (int f = 0; f < 4; ++f) {
    assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awbLow, 16.0f, &dn,
                            1, yDn, dw, uvDn, dw, dw, dh) == 0);
  }
  // Now shift the frame slightly brighter by only +35 raw counts (~+16 Y counts in sRGB)
  fill_bggr_color(raw, sw, sh, stride, 199, 199, 199);
  ErhaiIspAwbState awbRef = awbLow;
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awbRef, 16.0f, NULL,
                          1, yNoDn, dw, uvNoDn, dw, dw, dh) == 0);
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awbLow, 16.0f, &dn,
                          1, yDn, dw, uvDn, dw, dw, dh) == 0);
  const uint8_t refY = yNoDn[(dh / 2u) * dw + (dw / 2u)];
  const uint8_t dnY = yDn[(dh / 2u) * dw + (dw / 2u)];
  printf("low-contrast motion: refY=%u dnY=%u delta=%d\n", refY, dnY, erhaiIspAbsI32((int32_t)refY - (int32_t)dnY));
  assert(erhaiIspAbsI32((int32_t)refY - (int32_t)dnY) <= 2);

  // Format switch (resize + BGRA + back to 420v) must reallocate/reset cleanly under ASan.
  uint8_t *bgra = (uint8_t *)calloc(80u * 60u * 4u, 1);
  assert(bgra);
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb1, 16.0f, &dn,
                          0, bgra, 80u * 4u, NULL, 0, 80u, 60u) == 0);
  assert(dn.prevValid == 0);
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 1, lin, (size_t)sw * sh, &awb1, 16.0f, &dn,
                          1, yDn, dw, uvDn, dw, dw, dh) == 0);
  assert(dn.prevValid == 1);

  erhaiIspDenoiseFree(&dn);
  free(bgra);
  free(raw);
  free(lin);
  free(yNoDn);
  free(uvNoDn);
  free(yDn);
  free(uvDn);
}

static void test_edge_cases_strides_and_sanitization(void)
{
  const uint32_t sw = 160, sh = 120, stride = (sw / 4u) * 5u;
  const size_t rawBytes = (size_t)stride * sh;
  uint8_t *raw = (uint8_t *)calloc(1, rawBytes);
  uint16_t *lin = (uint16_t *)calloc((size_t)sw * sh, sizeof(uint16_t));
  assert(raw && lin);
  fill_bggr_color(raw, sw, sh, stride, 364, 364, 364);

  // 1) Non-finite sensorGain and corrupted AWB state must be sanitized cleanly without NaN propagation.
  const uint32_t dw = 32, dh = 24;
  const size_t padStride = dw + 16u;
  uint8_t *yPad = (uint8_t *)malloc(padStride * dh);
  uint8_t *uvPad = (uint8_t *)malloc(padStride * (dh / 2u));
  assert(yPad && uvPad);
  memset(yPad, 0xA5, padStride * dh);
  memset(uvPad, 0x5A, padStride * (dh / 2u));

  ErhaiIspAwbState badAwb = {NAN, -1.0f, INFINITY, 1};
  ErhaiIspDenoiseBuf dn = {0};
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 0 /* rotate180=0 */,
                          lin, (size_t)sw * sh, &badAwb, NAN, &dn, 1,
                          yPad, padStride, uvPad, padStride, dw, dh) == 0);
  assert(isfinite(badAwb.gainR) && badAwb.gainR > 0.0f);
  assert(isfinite(badAwb.gainB) && badAwb.gainB > 0.0f);
  assert(isfinite(badAwb.digital) && badAwb.digital > 0.0f);
  // Padding bytes past dstW must remain untouched.
  for (uint32_t y = 0; y < dh; ++y) {
    assert(yPad[(size_t)y * padStride + dw] == 0xA5);
  }
  for (uint32_t y = 0; y < dh / 2u; ++y) {
    assert(uvPad[(size_t)y * padStride + dw] == 0x5A);
  }

  // 2) Padded stride with denoise enabled (high gain), huge finite AWB clamp, and minimum 4x4 output geometry.
  ErhaiIspAwbState hugeAwb = {1e30f, 1e30f, 1e30f, 1};
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 0,
                          lin, (size_t)sw * sh, &hugeAwb, 16.0f, &dn, 1,
                          yPad, padStride, uvPad, padStride, dw, dh) == 0);
  assert(hugeAwb.gainR <= 16.0f && hugeAwb.gainB <= 16.0f && hugeAwb.digital <= 16.0f);
  for (uint32_t y = 0; y < dh; ++y) {
    assert(yPad[(size_t)y * padStride + dw] == 0xA5);
  }
  for (uint32_t y = 0; y < dh / 2u; ++y) {
    assert(uvPad[(size_t)y * padStride + dw] == 0x5A);
  }

  uint8_t yMin[4 * 4] = {0};
  uint8_t uvMin[4 * 2] = {0};
  assert(erhaiIspRenderEx(raw, rawBytes, sw, sh, stride, 3u, 64u, 0,
                          lin, (size_t)sw * sh, &badAwb, 16.0f, &dn, 1,
                          yMin, 4u, uvMin, 4u, 4u, 4u) == 0);
  assert(yMin[0] >= 16u && yMin[0] <= 235u);

  erhaiIspDenoiseFree(&dn);
  free(yPad);
  free(uvPad);
  free(raw);
  free(lin);
}

int main(void)
{
  test_ccm_and_tone_lut_invariants();
  test_malvar_demosaic_invariants();
  test_bggr_rotation_and_colors();
  test_warm_awb_and_sc820cs_420v_bounds();
  test_denoise_2d_3d_edge_and_motion();
  test_edge_cases_strides_and_sanitization();
  puts("erhai-camera-isp-host: PASS");
  return 0;
}
