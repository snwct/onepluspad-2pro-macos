// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// Pen descriptor and report codec adapted for NT36536.
#ifndef PIANO_TOUCH_STYLUS_HID_MODEL_H
#define PIANO_TOUCH_STYLUS_HID_MODEL_H

#include "TouchRotation.h"
#include <stdint.h>
#include <stddef.h>

namespace pianotouch::stylus {
constexpr int32_t kPanelW=33920,kPanelH=24000;
inline uint16_t le16(const uint8_t *p){return p[0]|uint16_t(p[1])<<8;}
template<class T> constexpr T clamp(T x,T lo,T hi){return x<lo?lo:x>hi?hi:x;}

constexpr uint8_t kTip = 1u << 0, kBarrel = 1u << 1, kEraser = 1u << 2,
                  kInvert = 1u << 3, kInRange = 1u << 4;
constexpr uint8_t kFlags = kTip | kBarrel | kEraser | kInvert | kInRange;
constexpr uint8_t kPenReportId = 1;
constexpr size_t kPenReportBytes = 10;
constexpr int32_t kXMax = kPanelW - 1, kYMax = kPanelH - 1;
constexpr int32_t kPressureMax = 16384, kTiltMax = 60;

namespace detail {
constexpr uint8_t kDigitizer = 0x0d, kDesktop = 0x01, kPen = 0x02, kStylus = 0x20;
constexpr uint8_t kApplication = 1, kLogical = 2;
constexpr uint8_t kAbsolute = 0x02, kPadding = 0x03;
constexpr uint8_t kDegrees = 0x14;  // HID English Rotation, length exponent 1

struct Input {
  uint8_t page, usages[5], bits, count, unit;
  int32_t min, max;
};

// Input groups in wire order, starting immediately after the report ID.
constexpr Input kInputs[] = {
  {kDigitizer, {0x42, 0x44, 0x45, 0x3c, 0x32}, 1, 5, 0, 0, 1}, // tip, barrel, eraser, invert, range
  {kDigitizer, {}, 1, 3, 0, 0, 1},
  {kDesktop, {0x30}, 16, 1, 0, 0, kXMax},
  {kDesktop, {0x31}, 16, 1, 0, 0, kYMax},
  {kDigitizer, {0x30}, 16, 1, 0, 0, kPressureMax},
  {kDigitizer, {0x3d, 0x3e}, 8, 2, kDegrees, -kTiltMax, kTiltMax},
};
constexpr size_t kInputCount = sizeof(kInputs) / sizeof(kInputs[0]);
constexpr size_t kMaxDescriptorBytes = 256;

constexpr size_t reportBits()
{
  size_t bits = 8;  // report ID
  for (const auto &input : kInputs) bits += input.bits * input.count;
  return bits;
}
static_assert(reportBits() == kPenReportBytes * 8);

// Interpret the sign at the encoded width before narrowing.
constexpr int64_t signedValue(uint32_t v, unsigned bytes)
{
  const int64_t modulus = int64_t{1} << (bytes * 8);
  return v >= modulus / 2 ? v - modulus : v;
}
}  // namespace detail

struct PenDescriptor {
  uint8_t bytes[detail::kMaxDescriptorBytes] = {};
  size_t length = 0;
};

constexpr PenDescriptor makePenDescriptor()
{
  using namespace detail;
  PenDescriptor d;
  auto item = [&](uint8_t tag, int32_t value, unsigned size = 1) {
    d.bytes[d.length++] = uint8_t(tag | size);
    for (unsigned i = 0; i < (size == 3 ? 4 : size); ++i) d.bytes[d.length++] = uint8_t(uint32_t(value) >> (8 * i));
  };
  item(0x04, kDigitizer);
  item(0x08, kPen);
  item(0xa0, kApplication);
  item(0x84, kPenReportId);
  item(0x08, kStylus);
  item(0xa0, kLogical);
  uint8_t page = kDigitizer;
  for (const auto &input : kInputs) {
    if (page != input.page) {
      page = input.page;
      item(0x04, page);
    }
    const bool padding = input.usages[0] == 0;
    if (!padding)
      for (unsigned i = 0; i < input.count; ++i) item(0x08, input.usages[i]);
    item(0x14, input.min);
    item(0x24, input.max, input.max > 32767 ? 3 : input.max > 127 ? 2 : 1);
    item(0x64, input.unit);
    item(0x74, input.bits);
    item(0x94, input.count);
    item(0x80, padding ? kPadding : kAbsolute);
  }
  item(0xc0, 0, 0);
  item(0xc0, 0, 0);
  return d;
}

// Verify the Pen/Stylus short-item schema and the layout consumed by the codec.
// Equivalent item widths are accepted. Additional reports, fields and collections
// are outside this descriptor's contract.
constexpr bool validatePenDescriptor(const uint8_t *data, size_t len)
{
  using namespace detail;
  if (!data || len > kMaxDescriptorBytes) return false;
  uint32_t page = 0, size = 0, count = 0, unit = 0, id = 0;
  struct Usage { uint32_t page, id; };
  Usage usages[5] = {};
  size_t used = 0, group = 0;
  int64_t min = 0, max = 0;
  unsigned depth = 0;
  for (size_t i = 0; i < len;) {
    const uint8_t prefix = data[i++];
    const unsigned bytes = (prefix & 3) == 3 ? 4 : prefix & 3;
    if (bytes > len - i) return false;
    const uint8_t tag = prefix & 0xfc;
    if (tag == 0xc0) {
      if (bytes || used || !depth || group != kInputCount) return false;
      if (--depth == 0) return i == len;
      continue;
    }
    if (!bytes) return false;
    uint32_t v = 0;
    for (unsigned b = 0; b < bytes; ++b) v |= uint32_t(data[i++]) << (8 * b);
    switch (tag) {
    case 0x04: page = v; break;
    case 0x14: min = signedValue(v, bytes); break;
    case 0x24: max = min < 0 ? signedValue(v, bytes) : v; break;
    case 0x64: unit = v; break;
    case 0x74: size = v; break;
    case 0x84:
      if (id || v != kPenReportId) return false;
      id = v;
      break;
    case 0x94: count = v; break;
    case 0x08:
      if (used == sizeof(usages) / sizeof(usages[0])) return false;
      // A four-byte Usage item carries its own page.
      usages[used++] = bytes == 4 ? Usage{v >> 16, v & 0xffff} : Usage{page, v};
      break;
    case 0xa0:
      if (group || depth >= 2 || used != 1 || usages[0].page != kDigitizer) return false;
      if (depth == 0 && (v != kApplication || usages[0].id != kPen)) return false;
      if (depth == 1 && (v != kLogical || usages[0].id != kStylus)) return false;
      ++depth;
      used = 0;
      break;
    case 0x80: {
      if (depth != 2 || !id || group == kInputCount) return false;
      const Input &input = kInputs[group++];
      const bool padding = input.usages[0] == 0;
      if (size != input.bits || count != input.count || min != input.min || max != input.max ||
          unit != input.unit || used != (padding ? 0 : count) || v != (padding ? kPadding : kAbsolute)) return false;
      for (size_t u = 0; u < used; ++u)
        if (usages[u].page != input.page || usages[u].id != input.usages[u]) return false;
      used = 0;
      break;
    }
    default: return false;
    }
  }
  return false;
}

constexpr PenDescriptor kPenDescriptor = makePenDescriptor();
static_assert(validatePenDescriptor(kPenDescriptor.bytes, kPenDescriptor.length));

struct PenAxes {
  uint8_t flags = 0;
  int32_t pressure = 0, tiltX = 0, tiltY = 0;
};

struct PanelPoint { int32_t x = 0, y = 0; };

struct PenSample {
  PanelPoint point;
  PenAxes axes;
};

namespace detail {
constexpr bool validAxes(const PenAxes &a)
{
  if (a.flags & ~kFlags) return false;
  if (!(a.flags & kInRange)) return !a.flags && !a.pressure && !a.tiltX && !a.tiltY;
  return a.pressure >= 0 && a.pressure <= kPressureMax &&
         ((a.flags & (kTip | kEraser)) || a.pressure == 0) &&
         a.tiltX >= -kTiltMax && a.tiltX <= kTiltMax && a.tiltY >= -kTiltMax && a.tiltY <= kTiltMax;
}

inline PenAxes decodeAxes(uint8_t flags, const uint8_t *data)
{
  return {flags, le16(data), int32_t(signedValue(data[2], 1)), int32_t(signedValue(data[3], 1))};
}

inline void put16(uint8_t *out, int32_t value)
{
  out[0] = uint8_t(value);
  out[1] = uint8_t(uint32_t(value) >> 8);
}
}  // namespace detail

// Clamp in panel space, then rotate clockwise as PianoTouch does. Scale the
// rotated desktop onto the descriptor's fixed logical bounds, rounding to the
// nearest integer. The signed tilt components follow the same clockwise transform.
inline PenSample mapPen(PenSample sample, uint32_t degrees)
{
  const PatPoint p = pat_rotate(degrees, sample.point.x, sample.point.y, kPanelW, kPanelH);
  const int32_t xmax = p.width - 1, ymax = p.height - 1;
  sample.point = {int32_t((int64_t(p.x) * kXMax + xmax / 2) / xmax),
                  int32_t((int64_t(p.y) * kYMax + ymax / 2) / ymax)};
  PenAxes &a = sample.axes;
  a.flags &= kFlags;
  if (!(a.flags & kInRange)) {
    a = {};
    return sample;  // keep the last position in a release
  }
  a.pressure = (a.flags & (kTip | kEraser)) ? clamp(a.pressure, int32_t{0}, kPressureMax) : 0;
  const int32_t tx = clamp(a.tiltX, -kTiltMax, kTiltMax);
  const int32_t ty = clamp(a.tiltY, -kTiltMax, kTiltMax);
  switch (degrees) {
  case 90:  a.tiltX = -ty; a.tiltY = tx; break;
  case 180: a.tiltX = -tx; a.tiltY = -ty; break;
  case 270: a.tiltX = ty; a.tiltY = -tx; break;
  default:  a.tiltX = tx; a.tiltY = ty; break;
  }
  return sample;
}

// USB report: ID, five switch bits with zero padding, X/Y/pressure LE16,
// and signed 8-bit X/Y tilt. Capacity may include room for following reports.
inline bool packPenReport(PenSample sample, uint32_t degrees, uint8_t *out, size_t capacity)
{
  if (!out || capacity < kPenReportBytes) return false;
  sample = mapPen(sample, degrees);
  out[0] = kPenReportId;
  out[1] = sample.axes.flags;
  detail::put16(out + 2, sample.point.x);
  detail::put16(out + 4, sample.point.y);
  detail::put16(out + 6, sample.axes.pressure);
  out[8] = uint8_t(sample.axes.tiltX);
  out[9] = uint8_t(sample.axes.tiltY);
  return true;
}

inline bool decodePenReport(const uint8_t *data, size_t len, PenSample &out)
{
  // The decoded position is in descriptor coordinates after rotation.
  if (!data || len != kPenReportBytes || data[0] != kPenReportId) return false;
  const PenSample p{{le16(data + 2), le16(data + 4)}, detail::decodeAxes(data[1], data + 6)};
  if (p.point.x > kXMax || p.point.y > kYMax || !detail::validAxes(p.axes)) return false;
  out = p;
  return true;
}


// NT36536 landscape sensor axes to the displayed panel; fingers use (y, width-1-x).
inline PenSample mapSensorPen(PenSample sample,uint32_t degrees){
    const int x=clamp(sample.point.x,0,kPanelH-1),tx=sample.axes.tiltX;
    sample.point={clamp(sample.point.y,0,kPanelW-1),kPanelH-1-x};
    sample.axes.tiltX=sample.axes.tiltY;sample.axes.tiltY=-tx;
    return mapPen(sample,degrees);
}

// SPI read() strips the address slot: Linux point_data[66] is payload[65].
// The 14-byte pen block contains 13 data bytes and its additive checksum.
inline bool checksum(const uint8_t *p,unsigned n){uint8_t sum=0;while(n--)sum+=*p++;return sum==0;}
enum class PenDecode : uint8_t { Ignore, Sample, Release };
struct NtPen {
    PenSample last{};

    PenDecode decodeFrame(const uint8_t *payload, size_t length, PenSample &sample) {
        if (length != 120) return PenDecode::Ignore;
        const uint8_t *p = payload + 65;
        if (p[0] == 0xff) {
            sample = last;
            sample.axes = {};
            return PenDecode::Release;
        }
        // Per yzddmr6/linux-sm8750@e87020348141 drivers/input/touchscreen/nt36536/nt36536.c:1008-1046,
        // only format ID 0x01 carries pen coordinates while 0xf0 (Pen ID), 0x00 and unknown IDs leave
        // the active stroke unchanged. Also ignore frames that fail the existing 14-byte pen checksum.
        if (p[0] != 1 || !checksum(p, 14)) return PenDecode::Ignore;
        auto be = [](const uint8_t *v) { return int32_t(v[0]) * 256 + v[1]; };
        sample.point = {be(p + 1), be(p + 3)};
        const int pressure = clamp(be(p + 5), 0, kPressureMax);
        const int distance = be(p + 9);
        sample.axes = {uint8_t((pressure ? kTip : 0) | ((pressure || distance) ? kInRange : 0) |
                               ((p[11] & 1) ? kBarrel : 0) | ((p[11] & 2) ? kEraser : 0)),
                       pressure, int8_t(p[7]), int8_t(p[8])};
        if (!(sample.axes.flags & kInRange)) {
            sample = last;
            sample.axes = {};
            return PenDecode::Release;
        }
        last = sample;
        return PenDecode::Sample;
    }
};

constexpr uint8_t kPenTypeOff = 0;
constexpr uint8_t kPenTypeMax = 6;

// Extended 0x7f pen-scan sub-commands from stock ColorOS 17 OPD2413_11.F.33
// oplus_bsp_tp_nt36536_noflash.ko nvt_enable_pen_mode (0x7874..0x793c):
// 0=0x11 (off), 1=0x10 (default/4857), 2=0x12 (4D45), 3=0x13 (4D45.03 / OnePlus Pencil Pro),
// 4=0x15 (5357.01), 5=0x18 (4D45.04), 6=0x19 (4D45.05).
constexpr uint8_t penScanSubcmd(uint8_t penType) {
    switch (penType) {
    case 0: return 0x11;
    case 1: return 0x10;
    case 2: return 0x12;
    case 3: return 0x13;
    case 4: return 0x15;
    case 5: return 0x18;
    case 6: return 0x19;
    default: return 0;
    }
}

// Mirrors nvt_ext_cmd (yzddmr6/linux-sm8750@e87020348141 nt36536.c:1257-1290): 5 x 20 ms polls.
template<class Write,class Read,class Sleep>
bool scanModeCommand(uint8_t penType,Write write,Read read,Sleep sleep){
    const uint8_t sub=penScanSubcmd(penType);
    if(!sub)return false;
    uint8_t state=0;
    for(unsigned i=0;i<5;++i){
        if(state!=0x7f)write(uint16_t(0x7f)|(uint16_t(sub)<<8));
        sleep(20);state=read();if(!state)return true;
    }
    return false;
}
} // namespace pianotouch::stylus
#endif
