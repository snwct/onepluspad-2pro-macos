// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Host admission only: synthetic syntax is not a firmware decode fixture.
#include "../vt/Sm8750VideoCodec.h"
#include <assert.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>
#include "HEVCFixture.h"
using namespace hevcfixture;
namespace h = sm8750video::hevc;
namespace c = sm8750video::codec;
static Bytes readFile(const char *path) { std::ifstream in(path, std::ios::binary); assert(in); return Bytes(std::istreambuf_iterator<char>(in), {}); }
static void unit() {
  for (unsigned depth : {8u, 10u}) for (bool wave : {false, true}) {
    Fixture f(depth, wave); c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
    assert(cfg.valid() && cfg.isHevc() && cfg.depth == depth && cfg.s.width == 1920 && cfg.s.height == 1080 && cfg.s.maxDpb == 6 && cfg.s.maxReorder == 2);
    assert(cfg.hfiProfile() == (depth == 10 ? 2u : 0u) && cfg.hfiLevel() == 5 && !cfg.hfiTier());
    assert(cfg.pixelFormat() == (depth == 10 ? 0x78343230u : 0x34323076u) && cfg.format() == 0x68766331u);
    c::Config same; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), same) && cfg.same(same));
    Bytes temporalVps = f.vps, temporalSps = f.sps, temporalPps = f.pps;
    temporalVps[1] = temporalSps[1] = temporalPps[1] = 2;
    h::Vps v; h::Sps s; h::Pps p;
    assert(!h::vps(temporalVps.data(), temporalVps.size(), v));
    assert(!h::sps(temporalSps.data(), temporalSps.size(), cfg.hevc.v, s));
    assert(!h::pps(temporalPps.data(), temporalPps.size(), cfg.hevc.s, p));
    for (unsigned size = 0; size < f.hvcc.size(); ++size) { c::Config bad; assert(!c::parseHevc(f.hvcc.data(), size, bad) && !bad.valid()); }
    for (unsigned at : {0u, 13u, 15u, 16u, 17u, 18u, 21u, 22u, 23u}) {
      Bytes bad = f.hvcc; bad[at] ^= at == 23 ? 0x40 : at == 21 ? 1 : 0x80; c::Config out; assert(!c::parseHevc(bad.data(), bad.size(), out));
    }
    for (unsigned kind : {0u, 1u, 2u}) {
      Bytes au; append(au, f.slice(kind == 2 ? 19 : 1, kind)); c::Picture picture;
      assert(c::accessUnit(au.data(), au.size(), cfg, &picture) && picture.idr == (kind == 2));
      Bytes normalized(h::MaxAu); const uint32_t size = c::normalize(au.data(), au.size(), normalized.data(), normalized.size(), cfg, true);
      assert(size == au.size() + cfg.parameterBytes() && c::normalized(normalized.data(), size, cfg));
      assert(!c::normalize(au.data(), au.size(), normalized.data(), size - 1, cfg, true));
      Bytes bad = au; bad[4] |= 0x80; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[5] = 0; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[5] |= 8; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[3] = 255; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad.push_back(0); assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; append(bad, Bytes{80, 1, 0x80}); assert(c::accessUnit(bad.data(), bad.size(), cfg)); // suffix SEI
      // In-band parameter sets (identical or updated) pass through to firmware.
      Bytes updatedSps = f.sps; updatedSps.back() ^= 1;
      bad.clear(); append(bad, updatedSps); bad.insert(bad.end(), au.begin(), au.end());
      assert(c::accessUnit(bad.data(), bad.size(), cfg));
      bad.clear(); append(bad, Bytes{78, 1, 5, 1, 0, 0x80}); bad.insert(bad.end(), au.begin(), au.end()); assert(c::accessUnit(bad.data(), bad.size(), cfg)); // opaque prefix SEI
      Bytes noVcl; append(noVcl, f.vps); append(noVcl, f.sps); append(noVcl, f.pps);
      assert(!c::accessUnit(noVcl.data(), noVcl.size(), cfg));
    }
  }
  for (auto size : {std::pair<unsigned, unsigned>{3848, 2160}, {3840, 2184}, {3840, 2176}, {7680, 4320}}) {
    Fixture f(10, true, size.first, size.second); c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  }
  for (auto badSize : {std::pair<unsigned, unsigned>{8192, 4608}, {1920, 1081}, {80, 96}}) {
    Fixture f(10, true, badSize.first, badSize.second); c::Config cfg; assert(!c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  }
  Fixture f; c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  Bytes emptySlice; append(emptySlice, Bytes{38, 1});
  assert(!c::accessUnit(emptySlice.data(), emptySlice.size(), cfg));
  Bytes excessive(h::MaxAu + 1); assert(!c::accessUnit(excessive.data(), excessive.size(), cfg));
  Bytes many;
  for (unsigned i = 0; i < 64; ++i) append(many, Bytes{78, 1, 5, 1, 0, 0x80});
  append(many, f.slice()); assert(c::accessUnit(many.data(), many.size(), cfg));
  // Mutations cover every bit of independently constructed parameter/slice
  // syntax. Accepted variants must still satisfy the allocation and complete
  // normalization contract; ASan/UBSan watch every rejected parse as well.
  for (size_t bit = 0; bit < f.hvcc.size() * 8; ++bit) {
    Bytes bytes = f.hvcc; bytes[bit / 8] ^= 1u << (bit & 7); c::Config candidate;
    if (c::parseHevc(bytes.data(), bytes.size(), candidate)) {
      assert(candidate.valid() && (candidate.depth == 8 || candidate.depth == 10));
      assert(sm8750video::caps::dimensionsSupported(candidate.s.width, candidate.s.height) &&
             sm8750video::caps::codedDimensionsSupported(candidate.s.codedWidth, candidate.s.codedHeight) &&
             candidate.s.maxDpb <= h::MaxDpb);
    } else assert(!candidate.valid());
  }
  Bytes original; append(original, f.slice(1, 0));
  for (size_t bit = 0; bit < original.size() * 8; ++bit) {
    Bytes bytes = original; bytes[bit / 8] ^= 1u << (bit & 7);
    Bytes output(bytes.size() + cfg.parameterBytes() + 16, 0xa5); const uint32_t cap = output.size() - 16;
    const bool valid = c::accessUnit(bytes.data(), bytes.size(), cfg);
    const uint32_t written = c::normalize(bytes.data(), bytes.size(), output.data(), cap, cfg, true);
    assert(bool(written) == valid); if (valid) assert(c::normalized(output.data(), written, cfg));
    for (size_t i = cap; i < output.size(); ++i) assert(output[i] == 0xa5);
  }
  const uint8_t illegal[][7] = {{2,1,0,0,0,0x80,0x80},{2,1,0,0,1,0x80,0x80},{2,1,0,0,3,4,0x80},{2,1,0,0,3,0x80,0x80}};
  for (const auto &nal : illegal) assert(!h::ebsp(nal, sizeof(nal)));
  const uint8_t valid[] = {2,1,0,0,3,0,0x80}; assert(h::ebsp(valid, sizeof(valid)));
  const uint8_t overflow[] = {0,0,3,0,0,3,0,0,3,0}; h::Bits bits{overflow, sizeof(overflow)}; bits.ue(); assert(!bits.good);
  assert(h::level(183) == 11 && h::level(186) == 12 && h::level(189) == UINT32_MAX);
  std::cout << "HEVC_UNIT_PASS main8=1 main10=1 WPP_B_RPS=1 malformed_rejected=1 config_bytes=" << sizeof(c::Config) << "\n";
}
static void corpus(const char *configPath, const char *samplesPath) {
  const Bytes hvcc = readFile(configPath), samples = readFile(samplesPath); c::Config cfg;
  assert(c::parseHevc(hvcc.data(), hvcc.size(), cfg));
  Bytes out(h::MaxAu); uint32_t count = 0, idrs = 0, maxAu = 0, tids = 0, types = 0; size_t at = 0;
  while (at < samples.size()) {
    assert(samples.size() - at >= 4); const uint32_t size = uint32_t(samples[at]) << 24 | uint32_t(samples[at + 1]) << 16 | uint32_t(samples[at + 2]) << 8 | samples[at + 3]; at += 4;
    assert(size <= samples.size() - at); c::Picture p;
    if (!c::accessUnit(samples.data() + at, size, cfg, &p)) { std::cerr << "rejected AU " << count << " bytes=" << size << "\n"; std::abort(); }
    const uint32_t written = c::normalize(samples.data() + at, size, out.data(), out.size(), cfg, true);
    assert(written == size + cfg.parameterBytes() && c::normalized(out.data(), written, cfg));
    const uint32_t without = c::normalize(samples.data() + at, size, out.data(), out.size(), cfg, false);
    assert(without == size && c::normalized(out.data(), without, cfg));
    size_t source = at; uint32_t dest = 0;
    while (source < at + size) {
      const uint32_t length = uint32_t(samples[source]) << 24 | uint32_t(samples[source + 1]) << 16 | uint32_t(samples[source + 2]) << 8 | samples[source + 3]; source += 4;
      assert(!out[dest] && !out[dest + 1] && !out[dest + 2] && out[dest + 3] == 1 && !memcmp(samples.data() + source, out.data() + dest + 4, length));
      source += length; dest += length + 4;
    }
    if (!count) assert(p.idr); ++count; if (p.idr) ++idrs; tids |= 1u << p.temporalId; types |= 1u << p.nalType;
    if (size > maxAu) maxAu = size; at += size;
  }
  std::cout << "HEVC_CORPUS_PASS samples=" << count << " idrs=" << idrs << " max_au=" << maxAu << " temporal_mask=" << tids << " nal_mask=" << types
    << " width=" << cfg.s.width << " height=" << cfg.s.height << " depth=" << cfg.depth << " profile=" << cfg.s.profile << " level=" << cfg.s.level
    << " tier=" << cfg.hfiTier() << " RPS=" << cfg.hevc.s.numRps << " WPP=" << cfg.hevc.p.wpp << " dpb=" << cfg.s.maxDpb << " reorder=" << cfg.s.maxReorder << "\n";
}
static void x265Tests() {
  Fixture f; c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  const auto buildSei = [](uint8_t nal1, uint8_t payloadType, const Bytes &payload, bool badTrail = false) {
    Bytes nal{78, nal1, payloadType};
    size_t left = payload.size();
    while (left >= 255) { nal.push_back(255); left -= 255; }
    nal.push_back(uint8_t(left));
    nal.insert(nal.end(), payload.begin(), payload.end());
    nal.push_back(badTrail ? 0xc0 : 0x80);
    return nal;
  };
  const auto withArray = [](const Bytes &base, uint8_t arrayType, const Bytes &nal, uint16_t count = 1) {
    Bytes out = base; out[22] = uint8_t(out[22] + 1);
    out.push_back(arrayType); out.push_back(uint8_t(count >> 8)); out.push_back(uint8_t(count & 255));
    out.push_back(uint8_t(nal.size() >> 8)); out.push_back(uint8_t(nal.size() & 255));
    out.insert(out.end(), nal.begin(), nal.end());
    return out;
  };
  const Bytes uuid{0x2c, 0xa2, 0xde, 0x09, 0xb5, 0x17, 0x47, 0xdb, 0xbb, 0x55, 0xa4, 0xfe, 0x7f, 0xc2, 0xfc, 0x4e};
  // Exact 2,437-byte x265 hvcC sample from bigshezhang PR #86.
  {
    const std::string hdr = "x265 (build 210)[macOS][clang 16][64 bit] 8bit - H.265/HEVC codec - options: ";
    Bytes payload2437 = uuid; payload2437.insert(payload2437.end(), hdr.begin(), hdr.end());
    Bytes hvcc2437;
    while ((hvcc2437 = withArray(f.hvcc, 39, buildSei(1, 5, payload2437))).size() < 2437) payload2437.push_back('a');
    assert(hvcc2437.size() == 2437);
    c::Config parsed2437; assert(c::parseHevc(hvcc2437.data(), hvcc2437.size(), parsed2437));
    assert(parsed2437.same(cfg) && parsed2437.parameterBytes() == cfg.parameterBytes());
    assert(parsed2437.s.width == 1920 && parsed2437.s.height == 1080 && parsed2437.depth == 8);
    assert(parsed2437.hfiProfile() == cfg.hfiProfile() && parsed2437.hfiLevel() == cfg.hfiLevel());
    for (size_t cut = 0; cut < hvcc2437.size(); ++cut) {
      c::Config bad; assert(!c::parseHevc(hvcc2437.data(), cut, bad) && !bad.valid());
    }
  }
  // Declarative SEI array exceeding old 3 * MaxParameter + 256 cap succeeds; per-NALU bounds still apply.
  {
    const std::string info = "x265 (build 210)[Linux][GCC 13.2.0][64 bit] 10bit - H.265/HEVC codec - " + std::string(3 * h::MaxParameter + 512, 'a');
    Bytes payload = uuid; payload.insert(payload.end(), info.begin(), info.end());
    const Bytes large = withArray(f.hvcc, 39, buildSei(1, 5, payload));
    assert(large.size() > 3 * h::MaxParameter + 256);
    c::Config parsedLarge; assert(c::parseHevc(large.data(), large.size(), parsedLarge));
    assert(parsedLarge.same(cfg) && parsedLarge.parameterBytes() == cfg.parameterBytes());
  }
  // Oversized VPS/SPS/PPS (> MaxParameter) still rejected.
  {
    Bytes hugeSps = f.sps;
    hugeSps.resize(h::MaxParameter + 1, 0);
    Bytes badHvcc(f.hvcc.begin(), f.hvcc.begin() + 23);
    badHvcc[22] = 3;
    auto pushSet = [&](uint8_t type, const Bytes &nal) {
      badHvcc.push_back(type); badHvcc.push_back(0); badHvcc.push_back(1);
      badHvcc.push_back(uint8_t(nal.size() >> 8)); badHvcc.push_back(uint8_t(nal.size() & 255));
      badHvcc.insert(badHvcc.end(), nal.begin(), nal.end());
    };
    pushSet(32, f.vps);
    pushSet(33, hugeSps);
    pushSet(34, f.pps);
    c::Config bad;
    assert(!c::parseHevc(badHvcc.data(), badHvcc.size(), bad) && !bad.valid());
  }
}
static void iso14496Tests() {
  // ISO/IEC 14496-15 §8.3.3.1.2 hvcC byte 21: Apple VideoToolbox (0x0b), unknown layers (0x03/0x07),
  // 0 < numTemporalLayers < sps.subLayers, and rejection of hvSubLayers > sps.subLayers or false nested.
  Fixture f;
  {
    Bytes apple = f.hvcc; apple[21] = 0x0b;
    c::Config out; assert(c::parseHevc(apple.data(), apple.size(), out) && out.valid());
    Bytes unknown = f.hvcc; unknown[21] = 0x03;
    assert(c::parseHevc(unknown.data(), unknown.size(), out) && out.valid());
    Bytes unknownNested = f.hvcc; unknownNested[21] = 0x07;
    assert(c::parseHevc(unknownNested.data(), unknownNested.size(), out) && out.valid());
    Bytes badLayers = f.hvcc; badLayers[21] = 0x17;
    assert(!c::parseHevc(badLayers.data(), badLayers.size(), out));
    // 2-sublayer non-nested SPS: hvSubLayers=1 (0x0b) accepted, hvSubLayers=0/nested=1 (0x07) rejected.
    Writer v2; v2.put(0, 4); v2.put(3, 2); v2.put(0, 6); v2.put(1, 3); v2.put(0, 1); v2.put(0xffff, 16);
    ptl(v2, 8, 120); v2.put(0, 1); v2.put(0, 1); for (int k = 0; k < 7; ++k) v2.put(0, 2);
    ordering(v2); v2.put(0, 6); v2.ue(0); v2.put(0, 1); v2.put(0, 1); v2.end();
    const Bytes vps2 = v2.nal(32);
    Writer s2; s2.put(0, 4); s2.put(1, 3); s2.put(0, 1);
    ptl(s2, 8, 120); s2.put(0, 1); s2.put(0, 1); for (int k = 0; k < 7; ++k) s2.put(0, 2);
    s2.ue(0); s2.ue(1); s2.ue(1920); s2.ue(1080); s2.put(0, 1);
    s2.ue(0); s2.ue(0); s2.ue(4); ordering(s2); s2.ue(0); s2.ue(3); s2.ue(0); s2.ue(3); s2.ue(0); s2.ue(0);
    s2.put(0, 1); s2.put(1, 1); s2.put(0, 1); s2.put(0, 1); s2.ue(1); s2.ue(1); s2.ue(0); s2.ue(0); s2.put(1, 1);
    s2.put(0, 1); s2.put(0, 1); s2.put(1, 1); s2.put(0, 1); s2.put(0, 1); s2.end();
    const Bytes sps2 = s2.nal(33);
    Bytes hv2 = {1, 1, 0x40, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 120, 0xf0, 0, 0xfc, 0xfd, 0xf8, 0xf8, 0, 0, 0x0b, 3};
    for (const auto &n : {vps2, sps2, f.pps}) {
      hv2.push_back(0x80 | (n[0] >> 1)); hv2.push_back(0); hv2.push_back(1);
      hv2.push_back(uint8_t(n.size() >> 8)); hv2.push_back(uint8_t(n.size()));
      hv2.insert(hv2.end(), n.begin(), n.end());
    }
    assert(c::parseHevc(hv2.data(), hv2.size(), out) && out.valid() && out.hevc.s.subLayers == 2 && !out.hevc.s.nested);
    hv2[21] = 0x07;
    assert(!c::parseHevc(hv2.data(), hv2.size(), out));
    hv2[21] = 0x1b; // hvSubLayers=3 > sps.subLayers=2
    assert(!c::parseHevc(hv2.data(), hv2.size(), out));
  }
  // HEVC Main Still Picture (profile=3, HFI enum 1, H.265 Annex A.3.4 maxDpb=1/reorder=0):
  // 8-bit with bit 36 (general_one_picture_only_constraint_flag, 0xb010) accepted when compat[2]==1
  // (0x70000000), rejected when compat[2]==0 (0x50000000) per H.265 §7.3.3, and 10-bit rejected.
  struct StillCase { unsigned bits; uint32_t compat; bool expectOk; };
  for (const auto &sc : {
      StillCase{8u, 0x70000000u, true},
      StillCase{8u, 0x50000000u, false},
      StillCase{10u, 0x70000000u, false},
  }) {
    auto writeStillPtl = [&](Writer &w, uint32_t compat) {
      w.put(0, 2); w.put(0, 1); w.put(3, 5); w.put(compat, 32);
      w.put(0xb010, 16); w.put(0, 32); w.put(90, 8);
    };
    auto stillOrdering = [&](Writer &w) { w.put(0, 1); w.ue(0); w.ue(0); w.ue(0); };
    Writer v; v.put(0, 4); v.put(3, 2); v.put(0, 6); v.put(0, 3); v.put(1, 1); v.put(0xffff, 16); writeStillPtl(v, sc.compat);
    stillOrdering(v); v.put(0, 6); v.ue(0); v.put(0, 1); v.put(0, 1); v.end();
    const Bytes vps = v.nal(32);
    Writer s; s.put(0, 4); s.put(0, 3); s.put(1, 1); writeStillPtl(s, sc.compat); s.ue(0); s.ue(1); s.ue(1920); s.ue(1080); s.put(0, 1);
    s.ue(sc.bits - 8); s.ue(sc.bits - 8); s.ue(4); stillOrdering(s); s.ue(0); s.ue(3); s.ue(0); s.ue(3); s.ue(0); s.ue(0);
    s.put(0, 1); s.put(1, 1); s.put(0, 1); s.put(0, 1); s.ue(0);
    s.put(0, 1); s.put(0, 1); s.put(1, 1);
    // VUI present with aspect_ratio_info_present_flag=1, aspect_ratio_idc=0 (Unspecified, H.265 Table E.1).
    s.put(1, 1); s.put(1, 1); s.put(0, 8);
    s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1);
    s.put(0, 1); s.end();
    const Bytes sps = s.nal(33);
    Bytes hvcc = {1, 3, uint8_t(sc.compat >> 24), 0, 0, 0, 0xb0, 0x10, 0, 0, 0, 0, 90,
      0xf0, 0, 0xfc, 0xfd, uint8_t(0xf8 + sc.bits - 8), uint8_t(0xf8 + sc.bits - 8), 0, 0, 0x0b, 3};
    for (const auto &n : {vps, sps, f.pps}) {
      hvcc.push_back(0x80 | (n[0] >> 1)); hvcc.push_back(0); hvcc.push_back(1);
      hvcc.push_back(uint8_t(n.size() >> 8)); hvcc.push_back(uint8_t(n.size()));
      hvcc.insert(hvcc.end(), n.begin(), n.end());
    }
    c::Config out;
    if (sc.expectOk) {
      assert(c::parseHevc(hvcc.data(), hvcc.size(), out) && out.valid() && out.s.profile == 3 && out.hfiProfile() == 1);
      assert(out.s.maxDpb == 1 && out.s.maxReorder == 0);
    } else {
      assert(!c::parseHevc(hvcc.data(), hvcc.size(), out));
    }
  }
  // AVC SPS VUI with aspect_ratio_idc == 0 (Unspecified, H.264 Table E-1) accepted.
  {
    Writer s;
    s.put(100, 8); s.put(0, 8); s.put(40, 8); s.ue(0);
    s.ue(1); s.ue(0); s.ue(0); s.put(0, 1); s.put(0, 1); // High 4:2:0 8-bit
    s.ue(0); s.ue(0); s.ue(0); s.ue(2); s.put(0, 1);
    s.ue(119); s.ue(67); s.put(1, 1); s.put(1, 1); s.put(0, 1); // 1920x1088 progressive
    s.put(1, 1); // vui_parameters_present_flag
    s.put(1, 1); s.put(0, 8); // aspect_ratio_info_present=1, aspect_ratio_idc=0
    s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1); s.put(0, 1);
    s.end();
    const Bytes nal = [&]() {
      Bytes out{0x67}; unsigned zeros = 0;
      for (uint8_t v : s.data) { if (zeros >= 2 && v <= 3) { out.push_back(3); zeros = 0; } out.push_back(v); zeros = v ? 0 : zeros + 1; }
      return out;
    }();
    sm8750video::avc::Sps parsed;
    assert(sm8750video::avc::sps(nal.data(), nal.size(), parsed) && parsed.width == 1920 && parsed.height == 1088);
  }
}
int main(int argc, char **argv) { unit(); x265Tests(); iso14496Tests(); if (argc == 3) corpus(argv[1], argv[2]); else assert(argc == 1); }
