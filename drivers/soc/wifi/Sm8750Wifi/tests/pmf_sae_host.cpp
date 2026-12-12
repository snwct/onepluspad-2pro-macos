// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PMF (802.11w), BIP-CMAC-128 (WifiBip.h), PSK-SHA256, protected management frames
// (WifiDot11.h / WifiSta.h), and host-software IGTK key tracking (WifiNet.h).
#include <cstdio>
#include <cstring>
#include <vector>
#include "WifiAssoc.h"
#include "WifiBip.h"
#include "WifiDot11.h"
#include "WifiNet.h"
#include "WifiSta.h"
#include "WifiWmi.h"

using namespace sm8750wifi;

static int failures;
#define CHECK(c)                                                                       \
  do {                                                                                 \
    if (!(c)) {                                                                        \
      std::printf("pmf_sae_host: FAILED %s (line %d)\n", #c, __LINE__);                \
      ++failures;                                                                      \
    }                                                                                  \
  } while (0)

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};
static const uint8_t kBcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static void testRfc4493Cmac()
{
  // RFC 4493 Section 4 test vectors (key 2b7e151628aed2a6abf7158809cf4f3c).
  const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                           0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
  const uint8_t msg[64] = {
      0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
      0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
      0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11, 0xe5, 0xfb, 0xc1, 0x19, 0x1a, 0x0a, 0x52, 0xef,
      0xf6, 0x9f, 0x24, 0x45, 0xdf, 0x4f, 0x9b, 0x17, 0xad, 0x2b, 0x41, 0x7b, 0xe6, 0x6c, 0x37, 0x10,
  };
  const uint8_t exp0[16] = {0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28,
                            0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46};
  const uint8_t exp16[16] = {0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44,
                             0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c};
  const uint8_t exp40[16] = {0xdf, 0xa6, 0x67, 0x47, 0xde, 0x9a, 0xe6, 0x30,
                             0x30, 0xca, 0x32, 0x61, 0x14, 0x97, 0xc8, 0x27};
  const uint8_t exp64[16] = {0x51, 0xf0, 0xbe, 0xbf, 0x7e, 0x3b, 0x9d, 0x92,
                             0xfc, 0x49, 0x74, 0x17, 0x79, 0x36, 0x3c, 0xfe};
  uint8_t tag[16] = {};
  bipCmac(key, msg, 0, tag);
  CHECK(std::memcmp(tag, exp0, 16) == 0);
  bipCmac(key, msg, 16, tag);
  CHECK(std::memcmp(tag, exp16, 16) == 0);
  bipCmac(key, msg, 40, tag);
  CHECK(std::memcmp(tag, exp40, 16) == 0);
  bipCmac(key, msg, 64, tag);
  CHECK(std::memcmp(tag, exp64, 16) == 0);
}

static std::vector<uint8_t> buildBipDeauth(const uint8_t igtk[16], uint8_t keyId, uint64_t ipn, uint16_t reason,
                                           uint8_t fc1 = 0)
{
  std::vector<uint8_t> f(kDot11HeaderBytes + 2 + kBipMmieBytes, 0);
  f[0] = kDot11Deauth;
  f[1] = fc1;
  std::memcpy(f.data() + 4, kBcast, 6);
  std::memcpy(f.data() + 10, kAp, 6);
  std::memcpy(f.data() + 16, kAp, 6);
  f[24] = uint8_t(reason);
  f[25] = uint8_t(reason >> 8);
  uint8_t *mmie = f.data() + 26;
  mmie[0] = 76;
  mmie[1] = 16;
  mmie[2] = keyId;
  mmie[3] = 0;
  for (unsigned i = 0; i < kBipIpnBytes; ++i) mmie[4 + i] = uint8_t(ipn >> (8 * i));
  // Compute BIP AAD || body (with zeroed MIC) using bipCmac.
  std::vector<uint8_t> buf(20 + 2 + kBipMmieBytes, 0);
  buf[0] = f[0];
  buf[1] = uint8_t(f[1] & ~0x38u);
  std::memcpy(buf.data() + 2, f.data() + 4, 18);
  std::memcpy(buf.data() + 20, f.data() + 24, 2 + kBipMmieBytes - kBipMicBytes);
  uint8_t tag[16] = {};
  bipCmac(igtk, buf.data(), uint32_t(buf.size()), tag);
  std::memcpy(mmie + 10, tag, kBipMicBytes);
  return f;
}

static std::vector<uint8_t> buildProtectedDeauth(uint64_t pn, uint16_t reason, uint8_t subtype = kDot11Deauth,
                                                 bool extIv = true, uint8_t rsvd = 0)
{
  std::vector<uint8_t> f(kDot11HeaderBytes + kCcmpHdrBytes + 2 + kCcmpMicBytes, 0);
  f[0] = subtype;
  f[1] = 0x40u;
  std::memcpy(f.data() + 4, kOwn, 6);
  std::memcpy(f.data() + 10, kAp, 6);
  std::memcpy(f.data() + 16, kAp, 6);
  dot11CcmpWriteIv(f.data() + kDot11HeaderBytes, pn);
  f[kDot11HeaderBytes + 2] = rsvd;
  if (!extIv) f[kDot11HeaderBytes + 3] &= ~kCcmpExtIv;
  f[kDot11HeaderBytes + kCcmpHdrBytes] = uint8_t(reason);
  f[kDot11HeaderBytes + kCcmpHdrBytes + 1] = uint8_t(reason >> 8);
  return f;
}

static void testBipAndMmie()
{
  const uint8_t igtk[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                            0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
  auto f = buildBipDeauth(igtk, 4, 0x000001020304ull, 6, 0x08u);   // Retry bit set: masked in BIP AAD
  uint8_t keyId = 0;
  const uint8_t *mic = nullptr, *ipn = nullptr;
  CHECK(bipParseMmie(f.data(), uint32_t(f.size()), keyId, mic, ipn));
  CHECK(keyId == 4 && mic == f.data() + f.size() - 8 && ipn == f.data() + 30);
  CHECK(bipMicOk(igtk, f.data(), uint32_t(f.size()), mic));

  // Retry / PwrMgmt / MoreData bits are masked by IEEE 802.11-2020 §12.5.4.3.2
  f[1] = 0x38u;
  CHECK(bipMicOk(igtk, f.data(), uint32_t(f.size()), mic));
  f[1] = 0x08u;

  // Tampering reason, MIC, or A2 breaks verification
  auto bad = f;
  bad[24] ^= 1;
  CHECK(!bipMicOk(igtk, bad.data(), uint32_t(bad.size()), bad.data() + bad.size() - 8));
  bad = f;
  bad.back() ^= 0x80;
  CHECK(!bipMicOk(igtk, bad.data(), uint32_t(bad.size()), bad.data() + bad.size() - 8));
  bad = f;
  bad[10] ^= 1;
  CHECK(!bipMicOk(igtk, bad.data(), uint32_t(bad.size()), bad.data() + bad.size() - 8));

  // Bad MMIE fields
  bad = f;
  bad[26] = 75;   // wrong element ID
  CHECK(!bipParseMmie(bad.data(), uint32_t(bad.size()), keyId, mic, ipn));
  bad = f;
  bad[28] = 3;   // keyId not 4 or 5
  CHECK(!bipParseMmie(bad.data(), uint32_t(bad.size()), keyId, mic, ipn));
  bad = f;
  bad[29] = 1;   // high byte of LE16 keyId nonzero
  CHECK(!bipParseMmie(bad.data(), uint32_t(bad.size()), keyId, mic, ipn));
  CHECK(!bipParseMmie(f.data(), kBipFrameMin - 1, keyId, mic, ipn));

  // Strict 48-bit LE IPN comparison
  const uint8_t ipn1[6] = {1, 0, 0, 0, 0, 0};
  const uint8_t ipn2[6] = {2, 0, 0, 0, 0, 0};
  const uint8_t ipnHi[6] = {0, 0, 0, 0, 0, 1};
  CHECK(bipIpnNewer(ipn2, ipn1));
  CHECK(!bipIpnNewer(ipn1, ipn1));
  CHECK(!bipIpnNewer(ipn1, ipn2));
  CHECK(bipIpnNewer(ipnHi, ipn2));
}

static void testRsnMgmtCipherParse()
{
  // Omitted Group Management Cipher Suite defaults to BIP-CMAC-128 (6)
  {
    const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0};
    ScanSecurity s;
    wmiParseRsn(s, body, sizeof body);
    CHECK(s.rsn && !s.truncated && s.mgmtCipher == kRsnMgmtCipherBipCmac128 &&
          s.rsnCaps == (kRsnCapMfpCapable | kRsnCapMfpRequired));
  }
  // Explicit BIP-CMAC-128 (00-0F-AC:6) after 1 PMKID
  {
    std::vector<uint8_t> body = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                                 1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0, 1, 0};
    body.insert(body.end(), 16, 0xaa);
    body.insert(body.end(), {0x00, 0x0f, 0xac, 6});
    ScanSecurity s;
    wmiParseRsn(s, body.data(), uint32_t(body.size()));
    CHECK(!s.truncated && s.mgmtCipher == kRsnMgmtCipherBipCmac128);
  }
  // Explicit BIP-GMAC-256 (00-0F-AC:12)
  {
    const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0, 0, 0, 0x00, 0x0f, 0xac, 12};
    ScanSecurity s;
    wmiParseRsn(s, body, sizeof body);
    CHECK(!s.truncated && s.mgmtCipher == 12);
  }
  // Explicit 00-0F-AC:0 must map to 0xff (never alias default 6)
  {
    const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0, 0, 0, 0x00, 0x0f, 0xac, 0};
    ScanSecurity s;
    wmiParseRsn(s, body, sizeof body);
    CHECK(!s.truncated && s.mgmtCipher == 0xff);
  }
  // Non-00-0F-AC OUI and truncated Group Mgmt Cipher Suite map to 0xff
  {
    const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0, 0, 0, 0x00, 0x50, 0xf2, 6};
    ScanSecurity s;
    wmiParseRsn(s, body, sizeof body);
    CHECK(!s.truncated && s.mgmtCipher == 0xff);
  }
  {
    const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0, 0, 0, 0x00, 0x0f};
    ScanSecurity s;
    wmiParseRsn(s, body, sizeof body);
    CHECK(s.truncated && s.mgmtCipher == 0xff);
  }
}

static void testProtectedDeauthAndPmfGate()
{
  // Unicast PMF Deauth: dot11Classify must skip 8-byte CCMP IV (PN0..PN1 != reason!) and read f[32..33]
  const auto pd = buildProtectedDeauth(0x0000112233445566ull & 0xffffffffffffull, 7, kDot11Deauth);
  Dot11Answer a = dot11Classify(pd.data(), uint32_t(pd.size()), kOwn, kAp);
  CHECK(a.kind == kDot11AnsDeauth && a.toUs && a.fromBssid && a.protectedFrame);
  CHECK(a.reason == 7 && a.pn == 0x112233445566ull);

  // Truncated (<42B) or bad CCMP IV rejected
  CHECK(dot11Classify(pd.data(), 41, kOwn, kAp).kind == kDot11AnsNone);
  const auto noExtIv = buildProtectedDeauth(1, 7, kDot11Deauth, false, 0);
  CHECK(dot11Classify(noExtIv.data(), uint32_t(noExtIv.size()), kOwn, kAp).kind == kDot11AnsNone);
  const auto badRsvd = buildProtectedDeauth(1, 7, kDot11Deauth, true, 1);
  CHECK(dot11Classify(badRsvd.data(), uint32_t(badRsvd.size()), kOwn, kAp).kind == kDot11AnsNone);

  // Protected TX Deauth builder
  uint8_t out[64] = {};
  std::memset(out, 0xee, sizeof out);
  uint64_t txPn = 0x123456789ab0ull;
  const uint32_t n = dot11BuildDeauth(out, sizeof out, kOwn, kAp, 9, kDot11ReasonLeaving, true, &txPn);
  CHECK(n == 42 && txPn == 0x123456789ab1ull);
  CHECK(out[0] == kDot11Deauth && out[1] == 0x40u);
  uint64_t readPn = 0;
  CHECK(dot11CcmpReadPn(out + 24, readPn) && readPn == 0x123456789ab1ull);
  CHECK(uint16_t(out[32] | (out[33] << 8)) == kDot11ReasonLeaving);
  for (uint32_t i = 34; i < 42; ++i) CHECK(out[i] == 0);
  CHECK(dot11BuildDeauth(out, 41, kOwn, kAp, 9, kDot11ReasonLeaving, true, &txPn) == 0);
  CHECK(dot11BuildDeauth(out, sizeof out, kOwn, kAp, 9, kDot11ReasonLeaving, true, nullptr) == 0);

  // Sta PMF gate: unicast before/after PTK, broadcast before/after IGTK, replay, and key wipe
  Sta s;
  s.rsn = true;
  s.akm = kRsnAkmPskSha256;
  s.assocAnswered = true;
  s.assocStatus = kDot11StatusSuccess;

  // Before PTK install: unprotected unicast Deauth allowed (bad password during 4-way); protected rejected
  std::vector<uint8_t> plainUni(26, 0);
  plainUni[0] = kDot11Deauth;
  std::memcpy(plainUni.data() + 4, kOwn, 6);
  std::memcpy(plainUni.data() + 10, kAp, 6);
  std::memcpy(plainUni.data() + 16, kAp, 6);
  plainUni[24] = 15;
  Dot11Answer pu = dot11Classify(plainUni.data(), uint32_t(plainUni.size()), kOwn, kAp);
  CHECK(staPmfEndAllowed(s, plainUni.data(), uint32_t(plainUni.size()), pu));
  CHECK(!staPmfEndAllowed(s, pd.data(), uint32_t(pd.size()), a));

  // Before IGTK install (while associated): unprotected broadcast Deauth MUST be dropped!
  std::vector<uint8_t> plainBc = plainUni;
  std::memcpy(plainBc.data() + 4, kBcast, 6);
  Dot11Answer pb = dot11Classify(plainBc.data(), uint32_t(plainBc.size()), kOwn, kAp);
  CHECK(!staPmfEndAllowed(s, plainBc.data(), uint32_t(plainBc.size()), pb));

  // After PTK install: unprotected unicast rejected, PN == 0 rejected, protected unicast accepted with strict PN replay
  s.pmf.txProtected = true;
  CHECK(!staPmfEndAllowed(s, plainUni.data(), uint32_t(plainUni.size()), pu));
  const auto pd0 = buildProtectedDeauth(0, 4);
  Dot11Answer a0 = dot11Classify(pd0.data(), uint32_t(pd0.size()), kOwn, kAp);
  CHECK(!staPmfEndAllowed(s, pd0.data(), uint32_t(pd0.size()), a0) && !s.pmf.rxMgmtPnSet);
  const auto pd10 = buildProtectedDeauth(10, 4);
  Dot11Answer a10 = dot11Classify(pd10.data(), uint32_t(pd10.size()), kOwn, kAp);
  CHECK(staPmfEndAllowed(s, pd10.data(), uint32_t(pd10.size()), a10));
  CHECK(!staPmfEndAllowed(s, pd10.data(), uint32_t(pd10.size()), a10));   // equal PN replay dropped
  const auto pd9 = buildProtectedDeauth(9, 4);
  Dot11Answer a9 = dot11Classify(pd9.data(), uint32_t(pd9.size()), kOwn, kAp);
  CHECK(!staPmfEndAllowed(s, pd9.data(), uint32_t(pd9.size()), a9));     // older PN dropped
  const auto pd11 = buildProtectedDeauth(11, 2, kDot11Disassoc);
  Dot11Answer a11 = dot11Classify(pd11.data(), uint32_t(pd11.size()), kOwn, kAp);
  CHECK(staPmfEndAllowed(s, pd11.data(), uint32_t(pd11.size()), a11) && a11.reason == 2);

  // After IGTK arm with rsc = 5: IPN <= 5 rejected, IPN == 6 accepted, replay == 6 rejected, wrong keyId rejected
  const uint8_t igtk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  CHECK(staPmfArm(s, 4, igtk, 5));
  auto bc5 = buildBipDeauth(igtk, 4, 5, 6);
  CHECK(!staPmfEndAllowed(s, bc5.data(), uint32_t(bc5.size()), dot11Classify(bc5.data(), uint32_t(bc5.size()), kOwn, kAp)));
  auto bcWrongId = buildBipDeauth(igtk, 5, 6, 6);
  CHECK(!staPmfEndAllowed(s, bcWrongId.data(), uint32_t(bcWrongId.size()),
                          dot11Classify(bcWrongId.data(), uint32_t(bcWrongId.size()), kOwn, kAp)));
  auto bc6 = buildBipDeauth(igtk, 4, 6, 6);
  CHECK(staPmfEndAllowed(s, bc6.data(), uint32_t(bc6.size()), dot11Classify(bc6.data(), uint32_t(bc6.size()), kOwn, kAp)));
  CHECK(!staPmfEndAllowed(s, bc6.data(), uint32_t(bc6.size()), dot11Classify(bc6.data(), uint32_t(bc6.size()), kOwn, kAp)));

  // Reset wipes IGTK key bytes
  staPmfReset(s);
  CHECK(!s.pmf.have && !s.pmf.txProtected && !s.pmf.rxMgmtPnSet);
  for (uint8_t b : s.pmf.key) CHECK(b == 0);
}

static void testSecurityFitsPmf()
{
  auto makeNet = [](uint32_t akm, uint16_t caps, uint8_t group, uint8_t mgmt) {
    Sta s;
    s.security = 1;   // WPA2-PSK
    s.choice.net.capability = kDot11CapEss | kDot11CapPrivacy;
    s.choice.net.security.rsn = true;
    s.choice.net.security.pairwise = 1u << kRsnCipherCcmp;
    s.choice.net.security.groupCipher = group;
    s.choice.net.security.akm = akm;
    s.choice.net.security.rsnCaps = caps;
    s.choice.net.security.mgmtCipher = mgmt;
    return s;
  };
  // WPA2+PMF Required with AKM 6 -> selects AKM 6 + MFPC|MFPR
  {
    Sta s = makeNet(1u << kRsnAkmPskSha256, kRsnCapMfpCapable | kRsnCapMfpRequired, kRsnCipherCcmp,
                    kRsnMgmtCipherBipCmac128);
    CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPskSha256 && staPmfActive(s));
    CHECK(staOwnRsnCaps(s) == (kRsnCapMfpCapable | kRsnCapMfpRequired));
  }
  // WPA2+PMF Capable with both AKM 2 and AKM 6 -> prefers AKM 6 + MFPC (MFPR=0)
  {
    Sta s = makeNet((1u << kRsnAkmPsk) | (1u << kRsnAkmPskSha256), kRsnCapMfpCapable, kRsnCipherCcmp,
                    kRsnMgmtCipherBipCmac128);
    CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPskSha256 && staPmfActive(s));
    CHECK(staOwnRsnCaps(s) == kRsnCapMfpCapable);
    uint8_t rsn[64] = {};
    const uint32_t n = netRsnElement(rsn, sizeof rsn, s.groupCipher, s.pairwise, s.akm, staOwnRsnCaps(s));
    CHECK(n == 22 && rsn[19] == kRsnAkmPskSha256 && uint16_t(rsn[20] | (rsn[21] << 8)) == kRsnCapMfpCapable);
  }
  // AKM 2 only with MFPR=1 -> rejected
  {
    Sta s = makeNet(1u << kRsnAkmPsk, kRsnCapMfpCapable | kRsnCapMfpRequired, kRsnCipherCcmp, kRsnMgmtCipherBipCmac128);
    CHECK(!stadetail::securityFits(s));
  }
  // AKM 6 + MFPR=1 + unsupported Group Mgmt Cipher (BIP-GMAC-256) -> rejected
  {
    Sta s = makeNet(1u << kRsnAkmPskSha256, kRsnCapMfpCapable | kRsnCapMfpRequired, kRsnCipherCcmp, 12);
    CHECK(!stadetail::securityFits(s));
  }
  // AKM 2 + AKM 6 + MFPC=1 + unsupported Group Mgmt Cipher -> falls back to AKM 2 without PMF
  {
    Sta s = makeNet((1u << kRsnAkmPsk) | (1u << kRsnAkmPskSha256), kRsnCapMfpCapable, kRsnCipherCcmp, 12);
    CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPsk && !staPmfActive(s) && staOwnRsnCaps(s) == 0);
  }
}

static void testHostSwIgtkKeys()
{
  // Wire parsing of cipher-7 IGTK
  auto buildKeyMsg = [](const sm8750_wifi_8021x_key &k, uint32_t seq) {
    std::vector<uint8_t> m(8 + sizeof k, 0);
    const uint16_t type = SM8750_WIFI_8021X_KEY, len = uint16_t(m.size());
    std::memcpy(m.data(), &type, 2);
    std::memcpy(m.data() + 2, &len, 2);
    std::memcpy(m.data() + 4, &seq, 4);
    std::memcpy(m.data() + 8, &k, sizeof k);
    return m;
  };
  sm8750_wifi_8021x_key igtk = {};
  igtk.generation = 7;
  igtk.group = 1;
  igtk.index = 4;
  igtk.cipher = kWmiCipherCmac;
  igtk.key_len = 16;
  igtk.rsc = 0x000000000001ull;
  std::memset(igtk.key, 0x5a, 16);

  auto m = buildKeyMsg(igtk, 10);
  NetRequest r = netParseRequest(m.data(), uint32_t(m.size()));
  CHECK(r.kind == kNetReqKey && netKeysIsIgtk(r.key) && r.key.index == 4);
  netWipeRequest(r);

  igtk.index = 5;
  m = buildKeyMsg(igtk, 11);
  CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqKey);

  // Invalid IGTK shapes rejected and wiped
  sm8750_wifi_8021x_key bad = igtk;
  bad.group = 0;
  m = buildKeyMsg(bad, 12);
  CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
  bad = igtk;
  bad.index = 3;
  m = buildKeyMsg(bad, 13);
  CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
  bad = igtk;
  bad.index = 6;
  m = buildKeyMsg(bad, 14);
  CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
  bad = igtk;
  bad.key_len = 32;
  m = buildKeyMsg(bad, 15);
  CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);

  // NetKeys ordering: IGTK held until pairwiseDone, never returned by netKeysNext, never masks GTK failure
  NetKeys k;
  sm8750_wifi_8021x_key ptk = {}, gtk = {};
  ptk.cipher = kRsnCipherCcmp;
  ptk.key_len = 16;
  ptk.key[0] = 0x11;
  gtk.group = 1;
  gtk.index = 1;
  gtk.cipher = kRsnCipherCcmp;
  gtk.key_len = 16;
  gtk.key[0] = 0x22;

  CHECK(netKeysOffer(k, igtk, 3));
  CHECK(!netKeysOffer(k, igtk, 4));   // EBUSY while IGTK waiting
  CHECK(netKeysOffer(k, gtk, 2));
  CHECK(netKeysOffer(k, ptk, 1));

  uint32_t seq = 0;
  sm8750_wifi_8021x_key out = {};
  CHECK(!netKeysTakeIgtk(k, out, seq));   // held until pairwiseDone
  const sm8750_wifi_8021x_key *next = netKeysNext(k, &seq);
  CHECK(next && !next->group && seq == 1);
  netKeysSent(k, false, 100, 0, kAp);
  CHECK(netKeysMatches(k, 0, 0, kAp));
  CHECK(!netKeysMatches(k, 1, 0, kAp));
  CHECK(!netKeysMatches(k, 0, 1, kAp));
  CHECK(!netKeysMatches(k, 0, 0, kOwn));
  CHECK(netKeysDone(k, true) == 1 && k.pairwiseDone);

  // Now IGTK can be installed in host software without touching firmware
  CHECK(netKeysTakeIgtk(k, out, seq) && seq == 3 && out.index == 5 && out.key[0] == 0x5a);
  for (uint8_t b : k.igtk.key) CHECK(b == 0);   // wiped on dequeue
  netKeysIgtkDone(k, true);
  CHECK(k.igtkDone && !netKeysReady(k, true));   // GTK not installed yet!

  // GTK dispatched and fails -> netKeysReady stays false, keyFailed is true (IGTK did NOT mask GTK failure!)
  next = netKeysNext(k, &seq);
  CHECK(next && next->group && next->index == 1 && seq == 2);
  netKeysSent(k, true, 200, 0, kAp);
  CHECK(netKeysMatches(k, 0, 1, kAp));
  CHECK(netKeysDone(k, false) == 2 && !k.groupDone && k.keyFailed && !netKeysReady(k, true));

  // Retry GTK succeeds -> netKeysReady(k, true) becomes true
  CHECK(netKeysOffer(k, gtk, 5));
  CHECK(netKeysNext(k, &seq) && seq == 5);
  netKeysSent(k, true, 300, 0, kAp);
  // Client disconnect mid-flight orphans seq while keeping inFlight + pairwiseDone
  netKeysClientDisconnect(k);
  CHECK(k.inFlight && k.inFlightSeq == 0 && k.pairwiseDone && k.igtkDone);
  CHECK(netKeysDone(k, true) == 0 && k.groupDone && netKeysReady(k, true));

  // Non-PMF IGTK rejection wipes key and increments refused
  NetKeys k2;
  CHECK(netKeysOffer(k2, igtk, 9));
  CHECK(netKeysRejectIgtk(k2, seq) && seq == 9 && k2.refused == 1 && !k2.igtkWaiting);
  for (uint8_t b : k2.igtk.key) CHECK(b == 0);
}

static void testStaProtectedTeardown()
{
  Sta s;
  uint8_t deauthBuf[128] = {};
  s.env.ownMac = kOwn;
  s.env.frame[kStaFrameDeauth] = StaDma{deauthBuf, 0x10000000ull, sizeof deauthBuf};
  std::memcpy(s.bssid, kAp, 6);
  s.options.vdevId = 0;
  s.options.flags = kStaFlagDeauth;
  s.options.stepMs = 1000;
  s.options.paceMs = 0;
  s.rsn = true;
  s.akm = kRsnAkmPskSha256;
  s.vdevUp = true;
  s.pmf.txProtected = true;
  const uint8_t igtk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  CHECK(staPmfArm(s, 4, igtk, 5));
  s.step = kStaTeardown;
  s.tdPhase = 0;

  staRun(s, 1000);
  CHECK(s.deauthSent && s.outLength > 0);
  CHECK(s.lastFrameCheck == kStaFrameCheckAll);   // Protected flag (0x40) passes kStaChkFlags
  CHECK(s.pmf.txMgmtPn == 1);
  CHECK(deauthBuf[0] == kDot11Deauth && deauthBuf[1] == 0x40u);
  uint64_t pn = 0;
  CHECK(dot11CcmpReadPn(deauthBuf + 24, pn) && pn == 1);
  CHECK(uint16_t(deauthBuf[32] | (deauthBuf[33] << 8)) == kDot11ReasonLeaving);

  // Completing teardown into kStaDone wipes IGTK and PMF state.
  s.outLength = 0;
  s.tdPhase = 6;
  staRun(s, 2000);
  CHECK(s.step == kStaDone && !s.pmf.have && !s.pmf.txProtected);
  for (uint8_t b : s.pmf.key) CHECK(b == 0);

  // Non-teardown fail() directly into kStaStopped also wipes IGTK and PMF state.
  Sta s2;
  s2.rsn = true;
  s2.akm = kRsnAkmPskSha256;
  CHECK(staPmfArm(s2, 4, igtk, 9));
  stadetail::fail(s2, kStaErrSecurity, 3000);
  CHECK(s2.step == kStaStopped && !s2.pmf.have);
  for (uint8_t b : s2.pmf.key) CHECK(b == 0);
}

int main()
{
  testRfc4493Cmac();
  testBipAndMmie();
  testRsnMgmtCipherParse();
  testProtectedDeauthAndPmfGate();
  testSecurityFitsPmf();
  testHostSwIgtkKeys();
  testStaProtectedTeardown();
  if (failures) {
    std::printf("pmf_sae_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("pmf_sae_host: all checks passed\n");
  return 0;
}
