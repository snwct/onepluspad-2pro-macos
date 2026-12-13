// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WifiHe.h"
#include "WifiLink.h"
#include "WifiWmi.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace sm8750wifi;

namespace {

void push32(std::vector<uint8_t> &out, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
}

void pushTlv(std::vector<uint8_t> &out, uint32_t tag, const std::vector<uint32_t> &words)
{
  push32(out, (uint32_t(words.size() * 4) & kWmiTlvLenMask) | ((tag & 0xffffu) << kWmiTlvTagShift));
  for (uint32_t w : words) push32(out, w);
}

void pushStructTlv(std::vector<uint8_t> &out, uint32_t tag, uint32_t payloadWords, const std::vector<uint32_t> &bodyWords)
{
  std::vector<uint32_t> words = bodyWords;
  words.resize(payloadWords, 0);
  pushTlv(out, tag, words);
}

void testServiceReady11ax()
{
  std::vector<uint8_t> ev;
  pushTlv(ev, kWmiTagServiceReadyEvent, std::vector<uint32_t>(32, 0));
  std::vector<uint32_t> bm(32, 0);
  bm[98 / 4] = 1u << (98 % 4);
  pushTlv(ev, kWmiTagArrayUint32, bm);

  WmiServiceReady r;
  assert(wmiParseServiceReady(r, ev.data(), uint32_t(ev.size())));
  assert(r.heBitmapSeen);
  assert(r.he);

  bm[98 / 4] = 0;
  std::vector<uint8_t> evOff;
  pushTlv(evOff, kWmiTagServiceReadyEvent, std::vector<uint32_t>(32, 0));
  pushTlv(evOff, kWmiTagArrayUint32, bm);
  WmiServiceReady rOff;
  assert(wmiParseServiceReady(rOff, evOff.data(), uint32_t(evOff.size())));
  assert(rOff.heBitmapSeen);
  assert(!rOff.he);
}

void testPpeBitOrder()
{
  // Non-symmetric PPET16/PPET8 triples to verify MSB-first ordering within each 3-bit code:
  // RU0 (bit 0..5): PPET16 = 0b100 (4), PPET8 = 0b001 (1) => bits emitted k=0..5: 1,0,0, 0,0,1
  // RU2 (bit 12..17): PPET16 = 0b011 (3), PPET8 = 0b110 (6) => bits emitted k=0..5: 0,1,1, 1,1,0
  // Header: last=0 (1 SS), ruMask=0x5 (RU0 + RU2) => hdr = 0x28.
  const uint32_t ppet[8] = {uint32_t(4u | (1u << 3)) | (uint32_t(3u | (6u << 3)) << 12)};
  uint8_t out[25] = {};
  const uint32_t len = wmiHeGenPpe(0, 0x5, ppet, out, sizeof out);
  assert(len == 3);
  assert((out[0] & 0x7fu) == 0x28u);
  // Expect emitted bit stream starting at bit 7:
  // bit 7..12 (RU0): 1, 0, 0, 0, 0, 1
  // bit 13..18 (RU2): 0, 1, 1, 1, 1, 0
  // Byte 0 bit 7 = 1 => 0x28 | 0x80 = 0xa8.
  // Byte 1 bits 0..7 = bits 8..15: 0,0,0,0,1 (bits 8..12), then 0,1,1 (bits 13..15) => 0b11010000 = 0xd0.
  // Byte 2 bits 0..2 = bits 16..18: 1,1,0 => 0b00000011 = 0x03.
  assert(out[0] == 0xa8u);
  assert(out[1] == 0xd0u);
  assert(out[2] == 0x03u);

  // Verify round-trip back to WMI packed format.
  uint32_t nssM1 = 9, mask = 0, round[8] = {};
  hePpeToWmi(out, len, nssM1, mask, round);
  assert(nssM1 == 0 && mask == 0x5u);
  // Check exact hePpeValue 6-bit LSB values match emitted bits: RU0={1,0,0,0,0,1} = 0b100001 = 0x21,
  // RU2={0,1,1,1,1,0} = 0b011110 = 0x1e.
  assert((round[0] & 0x3fu) == 0x21u);
  assert(((round[0] >> 12) & 0x3fu) == 0x1eu);
}

void testServiceReadyExt()
{
  // Build SERVICE_READY_EXT with TWO hw modes:
  // - mode 0 (SINGLE, rank 5), phyMap = 0x1 (1 MAC)
  // - mode 1 (DBS, rank 1 — higher priority!), phyMap = 0x7 (3 MACs: phy0=2G, phy1=5G, phy2=6G)
  std::vector<uint8_t> payload;
  pushTlv(payload, kWmiTagServiceReadyExtEvent, {0x11u, 0x22u});
  pushTlv(payload, kWmiTagSocMacPhyHwModeCaps, {2u, 0u});
  pushTlv(payload, kWmiTagSocHalRegCapabilities, {3u});

  std::vector<uint8_t> modes;
  pushStructTlv(modes, kWmiTagHwModeCapabilities, 3, {0u, 0x1u, 0x100u});  // SINGLE
  pushStructTlv(modes, kWmiTagHwModeCapabilities, 3, {1u, 0x7u, 0x200u});  // DBS
  push32(payload, uint32_t(modes.size()) | (uint32_t(kWmiTagArrayStruct) << kWmiTlvTagShift));
  payload.insert(payload.end(), modes.begin(), modes.end());

  auto makeMacRow = [](uint32_t mode, uint32_t pdev, uint32_t phy, uint32_t flags, uint32_t bands,
                       uint32_t maxBw5g, uint32_t low5g, uint32_t high5g, uint32_t nssRatio) {
    std::vector<uint32_t> w(59, 0);
    w[0] = mode;
    w[1] = pdev;
    w[2] = phy;
    w[3] = flags;
    w[4] = bands;
    w[14] = maxBw5g;
    w[16] = 0x339b79f2u;                     // vht_cap_info_5g (ath12k/wmi.h:2768)
    w[18] = 0x11223301u;                     // he_cap_info_5g
    w[19] = 0xfffa'fffau;                    // he_supp_mcs_5g (2-SS MCS0-11 <=80 & 160)
    w[20] = 0x3u;                            // tx_chain_mask_5g
    w[21] = 0x3u;                            // rx_chain_mask_5g
    w[25] = 0x00400000u | (kHePhyCap0Bw80 | kHePhyCap0Bw160);  // UL_MU_FULL_MU_MIMO + 80/160
    w[26] = 0x00800100u;                     // SU_BEAMFORMEE + SU_BEAMFORMER (for testing bit positions)
    w[27] = 0x80000000u;                     // PPE threshold present (phy[6] bit 7 -> wrong byte? phy[6] is word 26 bits 16..23)
    w[26] |= (0x80u << 16);                  // phy[6] bit 7 = word 26 byte 2
    w[38] = 1u;                              // ppet numss_m1 = 1 (2 streams)
    w[39] = 0x3u;                            // ppet ru_info = RU0 + RU1
    w[40] = 0x0003u | (0x0021u << 6);        // SS0
    w[41] = 0x001cu | (0x000eu << 6);        // SS1
    w[51] = 0x00004440u;                     // he_cap_info_5g_ext: mac[4] AMSDU_IN_AMPDU (0x40), mac[5] 0x44
    w[56] = low5g;
    w[57] = high5g;
    w[58] = nssRatio;
    return w;
  };

  std::vector<uint8_t> macs;
  // mode 0 row
  pushStructTlv(macs, kWmiTagMacPhyCapabilities, 59, makeMacRow(0, 0, 0, 1u << 5, 2, 2, 5180, 5825, 0x5));
  // mode 1 rows: phy0 = 2.4G only, phy1 = 5G (expected winner), phy2 = 6G pretending band=2
  pushStructTlv(macs, kWmiTagMacPhyCapabilities, 59, makeMacRow(1, 0, 0, 1u << 5, 1, 0, 0, 0, 0));
  pushStructTlv(macs, kWmiTagMacPhyCapabilities, 59, makeMacRow(1, 0, 1, 1u << 5, 2, 3, 5180, 5885, 0x5));  // ratio=1_NSS(2)<<1 | en(1) = 5
  pushStructTlv(macs, kWmiTagMacPhyCapabilities, 59, makeMacRow(1, 0, 2, 1u << 5, 2, 3, 5955, 7115, 0x5));
  push32(payload, uint32_t(macs.size()) | (uint32_t(kWmiTagArrayStruct) << kWmiTlvTagShift));
  payload.insert(payload.end(), macs.begin(), macs.end());

  std::vector<uint8_t> regs;
  pushStructTlv(regs, kWmiTagHalRegCapabilitiesExt, 10, {0u, 0, 0, 0x11, 0x22, 0x33, 0, 0, 2412, 2484});
  pushStructTlv(regs, kWmiTagHalRegCapabilitiesExt, 10, {1u, 0, 0, 0xaa, 0xbb, 0xcc, 0, 0, 5180, 5825});
  pushStructTlv(regs, kWmiTagHalRegCapabilitiesExt, 10, {2u, 0, 0, 0xdd, 0xee, 0xff, 0, 0, 5955, 7115});
  push32(payload, uint32_t(regs.size()) | (uint32_t(kWmiTagArrayStruct) << kWmiTlvTagShift));
  payload.insert(payload.end(), regs.begin(), regs.end());

  WmiServiceReady sr;
  const char *err = wmiParseServiceReadyExt(sr, payload.data(), uint32_t(payload.size()));
  assert(err == nullptr);
  assert(sr.hwMode == 1 && sr.phyMap == 0x7u && sr.hwModeConfig == 0x200u);
  assert(sr.regCapsSeen && sr.regCap1 == 0xaau && sr.regCap2 == 0xbbu && sr.regModes == 0xccu);
  assert(sr.heRadio.phyId == 1 && sr.heRadio.caps.seen);
  assert(sr.heRadio.vht5 == 0x339b79f2u);
  assert((sr.heRadio.caps.phy[0] & (kHePhyCap0Bw80 | kHePhyCap0Bw160)) == (kHePhyCap0Bw80 | kHePhyCap0Bw160));
  assert(sr.heRadio.caps.rx[0] == 0xfffau && sr.heRadio.caps.rx[1] == 0xfffau);
  assert(sr.heRadio.caps.mac[0] == 0x01u && sr.heRadio.caps.mac[1] == 0x00u && sr.heRadio.caps.mac[4] == 0x40u &&
         sr.heRadio.caps.mac[5] == 0x44u);
  assert(sr.heRadio.covers(5210, 80));
  assert(sr.heRadio.covers(5250, 160));
  assert(sr.heRadio.covers(5570, 160));   // 5500..5640 inside 5180..5825
  assert(sr.heRadio.halRange.low == 5180 && sr.heRadio.halRange.high == 5825);
  assert(!sr.heRadio.covers(5775, 160));  // exceeds halRange.high = 5825 (5775+70=5845)
  assert(sr.heRadio.caps.ppeBytes == 4);

  // Verify WMI_NSS_RATIO_1BY2_NSS (ratio=0 -> 1 stream at 160 MHz for 2-chain radio).
  assert(wmiHeWideNss(0x1u, 2) == 1u);
  assert(wmiHeWideNss(0x5u, 2) == 2u);
  assert(wmiHeWideNss(0x3u, 2) == 0u);  // 3/4 ratio unsupported
}

}  // namespace

int main()
{
  testServiceReady11ax();
  testPpeBitOrder();
  testServiceReadyExt();
  return 0;
}
