// SPDX-License-Identifier: BSD-2-Clause-Patent
// The composed location-9 white-point matrix (True Tone / Harmony and Night Shift) and
// independent brightness correction on 27.3, applied directly to active DSPP PCCs.
#pragma once
#include "DpuPcc.h"

namespace sm8750dpu::pcc {

// SM8750 DPU 12.0 wires LM0..3 to DSPP0..3 and leaves LM4..7 without a DSPP
// (linux-sm8750 erhai-v1.0.2 dpu_12_0_sm8750.h:142-224). Unlike Linux dpu_crtc.c:894-912,
// which skips mixers without a DSPP, require every active LM on the panel path to have one
// so white-point updates never tint only part of the panel.
inline bool validPanelDspps(const LivePath &p) { return p.ok && p.dspps != 0 && p.dspps == p.lms; }

class NightShift {
 public:
  enum class Input { invalid, blank, accepted };

  Input setMatrix(const uint64_t raw[9])
  {
    const Decoded d = decodeS3132(raw, false);
    if (!d.ok) return Input::invalid;
    bool blank = true, identityInput = true;
    for (unsigned k = 0; k < 9; ++k) {
      blank &= raw[k] == 0;
      identityInput &= raw[k] == (k % 4 == 0 ? 1ull << 32 : 0);
    }
    // M1 observed zero matrices around display blanking. A zero matrix would black out the panel.
    if (blank) return Input::blank;
    // Location 9 delivers CoreBrightness's composed white-point matrix (True Tone / Harmony
    // and Night Shift) relative to the display's identity white point. Apply it directly:
    // freezing the first boot-time matrix as a reference captures the login window's active
    // Harmony ramp and multiplies subsequent near-identity frames by inverse(warm), boosting
    // blue above 1.0 until exact identity snaps back to neutral.
    matrix_ = d.m;
    if (identityInput) correction_ = kOne;
    return Input::accepted;
  }

  void setCorrection(uint32_t gain) { correction_ = gain; }
  bool neutral() const { return isIdentity(matrix_) && correction_ == kOne; }

  Matrix corrected(const Matrix &base = identity()) const
  {
    // Each dot product has three terms with two inputs bounded by 4. Clamp to the PCC range after applying the gain.
    Matrix m = multiply(base, matrix_, 48 * kOne);
    for (auto &row : m.m)
      for (int32_t &q : row) {
        const int64_t scaled = int64_t(q) * correction_;
        const int64_t rounded = (scaled + (scaled >= 0 ? kOne / 2 : -kOne / 2)) / kOne;
        q = int32_t(rounded > 4 * kOne ? 4 * kOne : rounded < -4 * kOne ? -4 * kOne : rounded);
      }
    return m;
  }

 private:
  Matrix matrix_ = identity();
  uint32_t correction_ = kOne;
};

struct PanelPcc {
  unsigned dspps = 0;
  Program dspp[kDsppCount]{};
};

inline bool same(const PanelPcc &a, const PanelPcc &b)
{
  if (a.dspps != b.dspps) return false;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((a.dspps >> d) & 1u)) continue;
    if (a.dspp[d].enabled != b.dspp[d].enabled) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        if (a.dspp[d].words.w[o][i] != b.dspp[d].words.w[o][i]) return false;
  }
  return true;
}

template <class Io>
bool capturePanelPcc(Io &io, const LivePath &p, PanelPcc &base)
{
  if (!validPanelDspps(p)) return false;
  PanelPcc captured{};
  captured.dspps = p.dspps;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((p.dspps >> d) & 1u)) continue;
    Program &program = captured.dspp[d];
    program.enabled = io.rd(pccReg(d, 0)) & 1u;
    // Enabling PCC could activate offsets left in a bypassed block.
    if (!program.enabled && (io.rd(pccReg(d, 4)) || io.rd(pccReg(d, 8)) || io.rd(pccReg(d, 12)))) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        program.words.w[o][i] = io.rd(pccReg(d, kPccCoef[o][i])) & kPccWordMask;
  }
  base = captured;
  return true;
}

inline PanelPcc nightShiftPrograms(const PanelPcc &base, const NightShift &state)
{
  if (state.neutral()) return base;
  PanelPcc result{};
  result.dspps = base.dspps;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((base.dspps >> d) & 1u)) continue;
    Matrix baseMatrix = identity();
    if (base.dspp[d].enabled) {
      for (unsigned o = 0; o < 3; ++o)
        for (unsigned i = 0; i < 3; ++i)
          baseMatrix.m[o][i] = pccSignedQ15(base.dspp[d].words.w[o][i]) * 2;
    }
    result.dspp[d] = {pccWords(state.corrected(baseMatrix), true), true};
  }
  return result;
}

struct NightShiftApply {
  Apply result;
  bool attempted = false, restored = false;
};

template <class Io>
NightShiftApply updateNightShift(Io &io, const LivePath &path, const PanelPcc &wanted, PanelPcc &last, bool replay)
{
  NightShiftApply update;
  if (!validPanelDspps(path) || path.dspps != wanted.dspps || (!replay && same(wanted, last))) return update;
  update.attempted = true;
  update.result = applyPrograms(io, path, wanted.dspp);
  if (update.result.ok) last = wanted;
  else update.restored = applyPrograms(io, path, last.dspp).ok;
  return update;
}

}  // namespace sm8750dpu::pcc
