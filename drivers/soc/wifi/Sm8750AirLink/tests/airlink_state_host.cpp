// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Sm8750AirLinkState.h (ASan + UBSan, zero IOKit dependencies).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "Sm8750AirLinkState.h"

namespace {

using namespace sm8750_airlink;

void testControllerHelpers()
{
  // Version data (IOC 43/44): 392 B, string at +6, u16 string_len at +4
  apple80211_version_data ver{};
  assert(!fillVersionData(nullptr, "Sm8750AirLink 1.0"));
  assert(!fillVersionData(&ver, nullptr));
  assert(!fillVersionData(&ver, ""));
  char tooLong[385];
  memset(tooLong, 'A', sizeof(tooLong) - 1);
  tooLong[sizeof(tooLong) - 1] = '\0';
  assert(!fillVersionData(&ver, tooLong));

  assert(fillVersionData(&ver, "Sm8750AirLink 1.0"));
  assert(ver.version == 1u);
  assert(ver.string_len == 17u);
  assert(strcmp(ver.string, "Sm8750AirLink 1.0") == 0);

  // Card capabilities (IOC 12): 0x1c B, bits 2, 3, 14, 29, 32, 46, 47
  apple80211_capability_data cap{};
  assert(!fillCardCapabilities(nullptr, true));
  assert(!fillCardCapabilities(&cap, false));
  assert(fillCardCapabilities(&cap, true));
  assert(cap.version == 1u);
  assert((cap.capabilities[0] & (1u << 2)) != 0u);   // AES = 2
  assert((cap.capabilities[0] & (1u << 3)) != 0u);   // AES_CCM = 3
  assert((cap.capabilities[1] & (1u << 6)) != 0u);   // WPA2 = 14
  assert((cap.capabilities[3] & (1u << 5)) != 0u);   // DUAL_BAND = 29
  assert((cap.capabilities[4] & (1u << 0)) != 0u);   // AWDL = 32
  assert((cap.capabilities[5] & (1u << 6)) != 0u);   // SCAN_DONE_EVENT = 46
  assert((cap.capabilities[5] & (1u << 7)) != 0u);   // PEER_COUNTRY_CODE = 47

  // Country code (IOC 51): valid uppercase alpha2 or US fallback
  apple80211_country_code_data cc{};
  assert(!fillCountryCode(nullptr, "JP"));
  assert(fillCountryCode(&cc, "JP"));
  assert(cc.version == 1u && cc.cc[0] == 'J' && cc.cc[1] == 'P' && cc.cc[2] == 0u);
  assert(fillCountryCode(&cc, "00"));
  assert(cc.version == 1u && cc.cc[0] == 'U' && cc.cc[1] == 'S' && cc.cc[2] == 0u);
  assert(fillCountryCode(&cc, nullptr));
  assert(cc.cc[0] == 'U' && cc.cc[1] == 'S');

  // Command allowlist
  assert(isCommandAllowed(12));   // CARD_CAPABILITIES
  assert(isCommandAllowed(19));   // POWER
  assert(isCommandAllowed(51));   // COUNTRY_CODE
  assert(isCommandAllowed(94));   // VIRTUAL_IF_CREATE
  assert(isCommandAllowed(117));  // AWDL_SYNC_ENABLED
  assert(isCommandAllowed(151));  // AWDL_SYNC_FRAME_TEMPLATE
  assert(isCommandAllowed(207));  // CHANNELS_INFO
  assert(isCommandAllowed(254));  // HW_SUPPORTED_CHANNELS
  assert(isCommandAllowed(341));  // AWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES
  assert(isCommandAllowed(379));  // COUNTRY_CHANNELS_INFO
  assert(isCommandAllowed(458));  // SIB_COEX_STATUS
  assert(isCommandAllowed(570));  // HE_CAPABILITY
  assert(isCommandAllowed(607));  // AGGRESSIVE_EDCA
  assert(!isCommandAllowed(20));  // ASSOCIATE (STA-only, prohibited on Sm8750AirLink)
  assert(!isCommandAllowed(-1));
  assert(!isCommandAllowed(9999));
}

void testCapabilitiesAndChannelsInfo()
{
  // HT capability (IOC 154, 32 B)
  uint8_t ht[32]{};
  assert(!fillHtCapability(nullptr, 32u, true));
  assert(!fillHtCapability(ht, 31u, true));
  assert(!fillHtCapability(ht, 32u, false));
  assert(fillHtCapability(ht, sizeof(ht), true));
  uint32_t ver = 0;
  loadU32(ht, 0u, ver);
  assert(ver == 1u);
  assert(ht[0x04] == 0x2du && ht[0x05] == 0x1au);
  assert(ht[0x06] == 0xefu && ht[0x07] == 0x01u);
  assert(ht[0x08] == 0x17u && ht[0x09] == 0xffu && ht[0x0a] == 0xffu);

  // VHT capability (IOC 214, 18 B)
  uint8_t vht[18]{};
  assert(!fillVhtCapability(nullptr, 18u, true));
  assert(!fillVhtCapability(vht, 17u, true));
  assert(!fillVhtCapability(vht, 18u, false));
  assert(fillVhtCapability(vht, sizeof(vht), true));
  loadU32(vht, 0u, ver);
  assert(ver == 1u);
  assert(vht[0x04] == 0xbfu && vht[0x05] == 0x0cu);
  uint32_t vhtInfo = 0;
  loadU32(vht, 0x06u, vhtInfo);
  assert(vhtInfo == 0x038071b2u);
  uint16_t rxMap = 0, txMap = 0;
  memcpy(&rxMap, vht + 0x0a, sizeof(rxMap));
  memcpy(&txMap, vht + 0x0e, sizeof(txMap));
  assert(rxMap == 0xfffau && txMap == 0xfffau);

  // SIB coex status (IOC 458, 8 B)
  uint8_t sib[8];
  memset(sib, 0xff, sizeof(sib));
  assert(!fillSibCoexStatus(nullptr, 8u));
  assert(!fillSibCoexStatus(sib, 7u));
  assert(fillSibCoexStatus(sib, sizeof(sib)));
  for (uint8_t b : sib) assert(b == 0u);

  // CHANNELS_INFO (IOC 207, 0x2720 B SoA): verify stride-1 chanNum[i] (guards against old i*0x190 bug)
  static uint8_t chBuf[kChannelsInfoBytes];
  assert(!fillChannelsInfo(nullptr, kChannelsInfoBytes));
  assert(!fillChannelsInfo(chBuf, kChannelsInfoBytes - 1u));
  assert(fillChannelsInfo(chBuf, sizeof(chBuf)));

  loadU32(chBuf, kChanOffVersion, ver);
  assert(ver == 1u);
  uint16_t count = 0;
  memcpy(&count, chBuf + kChanOffCount, sizeof(count));
  assert(count == 20u);

  for (size_t i = 0; i < count; ++i) {
    const uint8_t expectedCh = kActiveChannels[i];
    assert(expectedCh != 12u && expectedCh != 13u);  // Strictly FCC non-DFS
    assert(chBuf[kChanOffNum + i] == expectedCh);
    uint16_t spec = 0;
    memcpy(&spec, chBuf + kChanOffSpec + i * sizeof(uint16_t), sizeof(spec));
    assert(spec == encodeChanSpec(expectedCh));
    const bool wide = (expectedCh >= 36u && expectedCh <= 48u) || (expectedCh >= 149u && expectedCh <= 161u);
    assert(chBuf[kChanOffSupport40 + i] == (wide ? 1u : 0u));
    assert(chBuf[kChanOffSupport80 + i] == (wide ? 1u : 0u));
    assert(chBuf[kChanOffIndoor + i] == 0u);
    assert(chBuf[kChanOffRadarDfs + i] == 0u);
    assert(chBuf[kChanOffPassive + i] == 0u);
    assert(chBuf[kChanOffIs6GHz + i] == 0u);
    uint32_t bitmap = 0u;
    loadU32(chBuf, kChanOffBitmap + i * sizeof(uint32_t), bitmap);
    assert((bitmap & kAppleChanFlagActive) != 0u);
    assert((bitmap & (expectedCh <= 14u ? kAppleChanFlag2GHz : kAppleChanFlag5GHz)) != 0u);
  }
  assert(channelToFreqMhz(6u) == 2437u);
  assert(channelToFreqMhz(44u) == 5220u);
  assert(channelToFreqMhz(149u) == 5745u);
  assert(channelToFreqMhz(0u) == 0u);
  assert(channelToFreqMhz(200u) == 0u);

  // Shadow Infra helpers: getCHANNEL (IOC 4), getOP_MODE (IOC 15), getSUPPORTED_CHANNELS (IOC 27)
  uint8_t chData[16]{};
  sm8750_wifi_sta_state sta{};
  assert(!fillInfraChannelData(nullptr, 16u, sta));
  assert(!fillInfraChannelData(chData, 15u, sta));
  assert(fillInfraChannelData(chData, sizeof(chData), sta));
  uint32_t outVer = 0, outChVer = 0, outCh = 99, outFlags = 99;
  loadU32(chData, 0u, outVer);
  loadU32(chData, 4u, outChVer);
  loadU32(chData, 8u, outCh);
  loadU32(chData, 12u, outFlags);
  assert(outVer == 1u && outChVer == 1u && outCh == 0u && outFlags == 0u);

  sta.associated = 1u;
  sta.channel = 36u;
  sta.bw_mhz = 80u;
  assert(fillInfraChannelData(chData, sizeof(chData), sta));
  loadU32(chData, 8u, outCh);
  loadU32(chData, 12u, outFlags);
  assert(outCh == 36u);
  assert(outFlags == (kAppleChanFlag5GHz | kAppleChanFlagActive | kAppleChanFlag80MHz));

  uint8_t opMode[8]{};
  assert(!fillOpModeData(nullptr, 8u));
  assert(!fillOpModeData(opMode, 7u));
  assert(fillOpModeData(opMode, sizeof(opMode)));
  uint32_t omVer = 0, omVal = 0;
  loadU32(opMode, 0u, omVer);
  loadU32(opMode, 4u, omVal);
  assert(omVer == 1u && omVal == 1u);

  uint8_t supBuf[kSupportedChannelsMinBytes]{};
  assert(!fillSupportedChannels(nullptr, sizeof(supBuf)));
  assert(!fillSupportedChannels(supBuf, sizeof(supBuf) - 1u));
  assert(fillSupportedChannels(supBuf, sizeof(supBuf)));
  uint32_t supVer = 0, supCount = 0;
  loadU32(supBuf, 0u, supVer);
  loadU32(supBuf, 4u, supCount);
  assert(supVer == 1u && supCount == 20u);
  uint32_t ch44 = 0, fl44 = 0;
  loadU32(supBuf, 8u + 13u * 12u + 4u, ch44);
  loadU32(supBuf, 8u + 13u * 12u + 8u, fl44);
  assert(ch44 == 44u && (fl44 & kAppleChanFlag5GHz) && (fl44 & kAppleChanFlag80MHz));
}

void testAwdlControlIoctlsAndSyncTemplate()
{
  State s{};

  // Null argument rejection increments nullArgs
  assert(!handleSetBssid(s, nullptr));
  assert(!handleGetElectionId(s, nullptr));
  assert(!handleSetElectionId(s, nullptr));
  assert(!handleSetSyncEnabled(s, nullptr));
  assert(!handleGetPeerCacheMaxSize(s, nullptr));
  assert(!handleSetSyncFrameTemplate(s, nullptr));
  assert(s.nullArgs == 6u);

  // IOC 125: BSSID
  AwdlBssidWire bssidReq{1u, {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
  assert(handleSetBssid(s, &bssidReq));
  assert(s.bssidNz == 1u && s.bssidSet == 1u);
  assert(memcmp(s.awdlBssid, kDefaultAwdlBssid, 6u) == 0);

  // IOC 117: SYNC_ENABLED (offset +0x08)
  AwdlSyncEnabledWire senSet{1u, 0u, 1u}, senGet{};
  assert(handleSetSyncEnabled(s, &senSet));
  assert(handleGetSyncEnabled(s, &senGet));
  assert(senGet.version == 1u && senGet.reserved == 0u && senGet.enabled == 1u);

  // IOC 118: EXTENSION_STATE_MACHINE_PARAMETERS
  AwdlExtensionParamsWire extSet{1u, {10u, 20u, 30u, 40u}}, extGet{};
  assert(handleSetExtensionParams(s, &extSet));
  assert(handleGetExtensionParams(s, &extGet));
  assert(extGet.version == 1u && extGet.params[0] == 10u && extGet.params[3] == 40u);

  // IOC 122: ELECTION_ID
  AwdlElectionIdWire eidSet{1u, 0x12345678u}, eidGet{};
  assert(handleSetElectionId(s, &eidSet));
  assert(handleGetElectionId(s, &eidGet));
  assert(eidGet.version == 1u && eidGet.election_id == 0x12345678u);

  // IOC 126: ELECTION_METRIC
  AwdlElectionMetricWire metSet{1u, 60u, 1u, {}}, metGet{};
  assert(handleSetElectionMetric(s, &metSet));
  assert(handleGetElectionMetric(s, &metGet));
  assert(metGet.version == 1u && metGet.metric == 60u && metGet.set_flag == 1u);

  // IOC 130: PEER_CACHE_MAXIMUM_SIZE == 8
  AwdlPeerCacheMaxWire pcMax{};
  assert(handleGetPeerCacheMaxSize(s, &pcMax));
  assert(pcMax.version == 1u && pcMax.max_peers == 8u);

  // IOC 132 & 205: MASTER_CHANNEL & SECONDARY_MASTER_CHANNEL
  AwdlChannelU32Wire chSet{1u, 149u}, chGet{}, secSet{1u, 44u}, secGet{};
  assert(handleSetMasterChannel(s, &chSet));
  assert(handleGetMasterChannel(s, &chGet));
  assert(chGet.version == 1u && chGet.channel == 149u);
  assert(handleSetSecondaryMasterChannel(s, &secSet));
  assert(handleGetSecondaryMasterChannel(s, &secGet));
  assert(secGet.version == 1u && secGet.channel == 44u);

  // IOC 134: SYNC_STATE
  AwdlSyncStateWire stSet{1u, 2u, {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, {}, 0x07u}, stGet{};
  assert(handleSetSyncState(s, &stSet));
  assert(handleGetSyncState(s, &stGet));
  assert(stGet.version == 1u && stGet.state == 2u && stGet.flags == 0x07u);
  assert(memcmp(stGet.bssid, stSet.bssid, 6u) == 0);

  // IOC 135: ELECTION_RSSI_THRESHOLDS
  AwdlRssiThresholdsWire rssiSet{1u, {}}, rssiGet{};
  for (uint8_t i = 0; i < 16u; ++i) rssiSet.thresholds[i] = uint8_t(0xa0u + i);
  assert(handleSetElectionRssiThresholds(s, &rssiSet));
  assert(handleGetElectionRssiThresholds(s, &rssiGet));
  assert(rssiGet.version == 1u && memcmp(rssiGet.thresholds, rssiSet.thresholds, 16u) == 0);

  // IOC 136: PRESENCE_MODE
  AwdlPresenceModeWire presSet{1u, 4u}, presGet{};
  assert(handleSetPresenceMode(s, &presSet));
  assert(handleGetPresenceMode(s, &presGet));
  assert(presGet.version == 1u && presGet.mode == 4u);

  // IOC 208, 213, 220, 341
  AwdlAfTxModeWire aftxSet{1u, 2u}, aftxGet{};
  assert(handleSetAfTxMode(s, &aftxSet) && handleGetAfTxMode(s, &aftxGet));
  assert(aftxGet.mode == 2u);

  AwdlMinRateWire mrSet{1u, 12u, {}}, mrGet{};
  assert(handleSetMinRate(s, &mrSet) && handleGetMinRate(s, &mrGet));
  assert(mrGet.min_rate == 12u);

  AwdlEncryptWire encSet{1u, 3u}, encGet{};
  assert(handleSetEncryptionType(s, &encSet) && handleGetEncryptionType(s, &encGet));
  assert(encGet.type == 3u);

  AwdlCapWire capOut{0u, 0u, 0xffu, {}};
  assert(handleGetSecondaryPayloadCaps(s, &capOut));
  assert(capOut.version == 1u && capOut.length == 8u && capOut.awdl_cap == 0u);

  // IOC 151: SYNC_FRAME_TEMPLATE validation: reject null/0/oversized raw TLV tails (> 2048 - 122),
  // accept max raw TLV tail (1926 B) and full 802.11 Action frame (2048 B), and verify buildAwdlActionFrame() succeeds.
  constexpr uint32_t kMaxRawTpl = kMaxSyncTemplateBytes - kAwdlActionCoreBytes;
  static uint8_t tplBuf[kMaxSyncTemplateBytes + 1u];
  for (size_t i = 0; i < sizeof(tplBuf); ++i) tplBuf[i] = static_cast<uint8_t>((i & 0x7fu) | 0x01u);
  AwdlSyncFrameTemplateWire tplNull{1u, 64u, nullptr};
  AwdlSyncFrameTemplateWire tplZero{1u, 0u, tplBuf};
  AwdlSyncFrameTemplateWire tplOver{1u, kMaxSyncTemplateBytes + 1u, tplBuf};
  AwdlSyncFrameTemplateWire tplOverRaw{1u, kMaxRawTpl + 1u, tplBuf};
  AwdlSyncFrameTemplateWire tplMaxRaw{1u, kMaxRawTpl, tplBuf};
  assert(!handleSetSyncFrameTemplate(s, &tplNull));
  assert(!handleSetSyncFrameTemplate(s, &tplZero));
  assert(!handleSetSyncFrameTemplate(s, &tplOver));
  assert(!handleSetSyncFrameTemplate(s, &tplOverRaw));
  assert(s.tplInvalid == 4u && s.syncTemplateLen == 0u);
  assert(handleSetSyncFrameTemplate(s, &tplMaxRaw));
  assert(s.tplSet == 1u && s.syncTemplateLen == kMaxRawTpl);
  assert(memcmp(s.syncTemplate, tplBuf, kMaxRawTpl) == 0);
  uint8_t builtTpl[kMaxSyncTemplateBytes]{};
  const uint8_t testSelfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  assert(buildAwdlActionFrame(s, testSelfMac, kBroadcastMac, kAwdlSubtypePsf,
                              s.syncTemplate, s.syncTemplateLen, builtTpl, sizeof(builtTpl)) == kMaxSyncTemplateBytes);
  // Full pre-built 802.11 AWDL Action frame up to 2048 B is accepted and passes through unchanged.
  static uint8_t fullTpl[kMaxSyncTemplateBytes]{};
  fullTpl[0] = 0xd0u;
  fullTpl[24] = 0x7fu;
  fullTpl[25] = 0x00u; fullTpl[26] = 0x17u; fullTpl[27] = 0xf2u; fullTpl[28] = 0x08u;
  fullTpl[kMaxSyncTemplateBytes - 1u] = 0x5au;
  AwdlSyncFrameTemplateWire tplMaxFull{1u, kMaxSyncTemplateBytes, fullTpl};
  assert(handleSetSyncFrameTemplate(s, &tplMaxFull));
  assert(s.tplSet == 2u && s.syncTemplateLen == kMaxSyncTemplateBytes);
  assert(buildAwdlActionFrame(s, testSelfMac, kBroadcastMac, kAwdlSubtypePsf,
                              s.syncTemplate, s.syncTemplateLen, builtTpl, sizeof(builtTpl)) == kMaxSyncTemplateBytes);
  assert(builtTpl[kMaxSyncTemplateBytes - 1u] == 0x5au);

  // Radio config generation
  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  sm8750_wifi_awdl_config cfg{};
  buildRadioConfig(s, selfMac, true, cfg);
  assert(cfg.enabled == 1u);
  assert(cfg.master_channel == 149u);
  assert(cfg.secondary_channel == 44u);
  assert(cfg.sync_enabled == 1u);
  assert(cfg.presence_mode == 4u);
  assert(cfg.bw_mhz == 80u);
  assert(memcmp(cfg.self_mac, selfMac, 6u) == 0);
  assert(memcmp(cfg.bssid, kDefaultAwdlBssid, 6u) == 0);

  // Retiring / inactive forces enabled=0
  buildRadioConfig(s, selfMac, false, cfg);
  assert(cfg.enabled == 0u);

  // IOC 128: full 400-byte apple80211_awdl_sync_channel_sequence round-trip
  uint8_t chanSeqIn[kChanSeqBytes]{};
  uint8_t chanSeqOut[kChanSeqBytes]{};
  memset(chanSeqOut, 0xcc, sizeof(chanSeqOut));
  assert(!handleSetChanSeq(s, nullptr));
  assert(!handleGetChanSeq(s, nullptr));
  // Before SET: GET returns zeroed body with version=1
  assert(handleGetChanSeq(s, chanSeqOut));
  uint32_t cseqVer = 0u;
  loadU32(chanSeqOut, 0x00u, cseqVer);
  assert(cseqVer == 1u && chanSeqOut[0x04u] == 0u && chanSeqOut[kChanSeqBytes - 1u] == 0u);
  // After SET: GET echoes full 400 bytes with version forced to 1
  for (size_t i = 0; i < kChanSeqBytes; ++i) chanSeqIn[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xffu);
  storeU32(chanSeqIn, 0x00u, 99u);
  chanSeqIn[0x05u] = 16u;  // 16-slot channel sequence length (count byte at +0x05) checked by IO80211AWDLPeerManager
  assert(handleSetChanSeq(s, chanSeqIn));
  memset(chanSeqOut, 0, sizeof(chanSeqOut));
  assert(handleGetChanSeq(s, chanSeqOut));
  loadU32(chanSeqOut, 0x00u, cseqVer);
  assert(cseqVer == 1u);
  assert(chanSeqOut[0x05u] == 16u);
  assert(memcmp(chanSeqOut + 4u, chanSeqIn + 4u, kChanSeqBytes - 4u) == 0);

  // IOC 155: apple80211_awdl_election_params (0x38 B) round-trip
  uint8_t epIn[kElectionParamsWireBytes]{};
  uint8_t epOut[kElectionParamsWireBytes]{};
  const uint8_t topMaster[6] = {0x02, 0x33, 0x44, 0x55, 0x66, 0x77};
  epIn[0x10u] = 0x01u;
  storeU16(epIn, 0x12u, 0x1234u);
  epIn[0x14u] = 0x02u;
  memcpy(epIn + 0x16u, topMaster, 6u);
  storeU32(epIn, 0x1cu, 0x00000100u);
  storeU32(epIn, 0x20u, 0x00000080u);
  assert(handleSetElectionParams(s, epIn) && handleGetElectionParams(s, epOut));
  assert(epOut[0x10u] == 0x01u && epOut[0x14u] == 0x02u);
  assert(memcmp(epOut + 0x16u, topMaster, 6u) == 0);
  uint32_t epTop = 0, epSelf = 0;
  loadU32(epOut, 0x1cu, epTop);
  loadU32(epOut, 0x20u, epSelf);
  assert(epTop == 0x100u && epSelf == 0x80u);

  // Full 802.11 AWDL PSF frame assembly from host TLV tail (IOC 151)
  uint8_t tlvTail[114]{};
  tlvTail[0] = 0x06u;  // ServiceParams TLV
  uint8_t fullPsf[SM8750_WIFI_AWDL_MAX_TEMPLATE]{};
  const uint32_t psfLen = buildAwdlActionFrame(s, selfMac, kBroadcastMac, kAwdlSubtypePsf,
                                               tlvTail, sizeof(tlvTail), fullPsf, sizeof(fullPsf));
  assert(psfLen == kAwdlActionCoreBytes + sizeof(tlvTail));
  assert(fullPsf[0] == 0xd0u && memcmp(fullPsf + 4u, kBroadcastMac, 6u) == 0);
  assert(memcmp(fullPsf + 10u, selfMac, 6u) == 0 && memcmp(fullPsf + 16u, kDefaultAwdlBssid, 6u) == 0);
  assert(fullPsf[24] == 0x7fu && fullPsf[25] == 0x00u && fullPsf[26] == 0x17u && fullPsf[27] == 0xf2u &&
         fullPsf[28] == 0x08u && fullPsf[29] == 0x10u && fullPsf[30] == kAwdlSubtypePsf);
  // TLV 0x04 SyncParams: type=0x04, len=55, awExtLen=16, presenceMode=4, chanSeq count=15 enc=0
  assert(fullPsf[40] == 0x04u && fullPsf[41] == 55u && fullPsf[42] == 0u);
  assert(fullPsf[40 + 0x03u] == 149u && fullPsf[40 + 0x0eu] == 16u && fullPsf[40 + 0x1eu] == 4u);
  assert(fullPsf[40 + 0x24u] == 15u && fullPsf[40 + 0x25u] == 0u && fullPsf[40 + 0x2au] == 149u);
  // TLV 0x05 ElectionParams v1
  assert(fullPsf[40 + kAwdlSyncParamsTlvBytes] == 0x05u && fullPsf[40 + kAwdlSyncParamsTlvBytes + 1u] == 21u);
  assert(memcmp(fullPsf + 40 + kAwdlSyncParamsTlvBytes + 8u, topMaster, 6u) == 0);
  assert(fullPsf[kAwdlActionCoreBytes] == 0x06u);

  // IOC 149: apple80211_awdl_oob_request parsing + MIF framing (including ~1.5 KiB AirDrop MIFs & negative bounds)
  uint8_t oobWire[kOobRequestWireBytes]{};
  const uint8_t peerDst[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
  const uint8_t *tailPtr = tlvTail;
  memcpy(oobWire + 0x04u, peerDst, 6u);
  storeU16(oobWire, 0x28u, static_cast<uint16_t>(sizeof(tlvTail)));
  memcpy(oobWire + 0x30u, &tailPtr, sizeof(tailPtr));
  uint8_t parsedDst[6]{};
  const uint8_t *parsedPayload = nullptr;
  uint16_t parsedLen = 0u;
  assert(handleSetOobRequest(s, oobWire, parsedDst, parsedPayload, parsedLen));
  assert(memcmp(parsedDst, peerDst, 6u) == 0 && parsedPayload == tlvTail && parsedLen == sizeof(tlvTail));
  const uint32_t mifLen = buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif,
                                               parsedPayload, parsedLen, fullPsf, sizeof(fullPsf));
  assert(mifLen == kAwdlActionCoreBytes + sizeof(tlvTail) && fullPsf[30] == kAwdlSubtypeMif);
  assert(memcmp(fullPsf + 4u, peerDst, 6u) == 0);

  // Large 1500 B AirDrop MIF tail accepted; negative bounds rejected; pass-through & presenceMode 0x100.
  static uint8_t bigMifTail[SM8750_WIFI_AWDL_MAX_ACTION + 1u]{};
  bigMifTail[0] = 0x02u;  // ServiceResponse TLV
  const uint8_t *bigPtr = bigMifTail;
  AwdlOobRequestWire oobStruct{};
  memcpy(oobStruct.dst_mac, peerDst, 6u);
  oobStruct.payload_len = 1500u;
  oobStruct.payload = bigPtr;
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen) && parsedLen == 1500u);
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, parsedPayload, parsedLen, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes + 1500u);
  // Exact max raw tail succeeds; +1 fails.
  oobStruct.payload_len = static_cast<uint16_t>(SM8750_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes);
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload_len = static_cast<uint16_t>(SM8750_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes + 1u);
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  // Null arg, zero MAC, null payload ptr, zero length all rejected.
  assert(!handleSetOobRequest(s, nullptr, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload_len = 32u;
  oobStruct.payload = nullptr;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload = bigPtr;
  oobStruct.payload_len = 0u;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  memset(oobStruct.dst_mac, 0, 6u);
  oobStruct.payload_len = 32u;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  // Pass-through full 802.11 AWDL Action frame up to SM8750_WIFI_AWDL_MAX_ACTION (2048 B).
  uint8_t fullIn[SM8750_WIFI_AWDL_MAX_ACTION]{};
  fullIn[0] = 0xd0u;
  fullIn[24] = 0x7fu; fullIn[25] = 0x00u; fullIn[26] = 0x17u; fullIn[27] = 0xf2u; fullIn[28] = 0x08u;
  memcpy(oobStruct.dst_mac, peerDst, 6u);
  oobStruct.payload = fullIn;
  oobStruct.payload_len = SM8750_WIFI_AWDL_MAX_ACTION;
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, fullIn, sizeof(fullIn), fullPsf, sizeof(fullPsf)) ==
         sizeof(fullIn));
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, fullIn, sizeof(fullIn), fullPsf, 64u) == 0u);
  // presenceMode == 0x100 must clamp to non-zero 4 (never 0) and channel/masterAddr fallbacks must work.
  State fb{};
  fb.presenceMode = 0x100u;
  fb.masterChannel = 0u;
  fb.secondaryMasterChannel = 44u;
  assert(buildAwdlActionFrame(fb, selfMac, kBroadcastMac, kAwdlSubtypePsf, nullptr, 0u, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes);
  assert(fullPsf[40 + 0x1eu] == 4u && fullPsf[40 + 0x06u] == 44u);
  assert(memcmp(fullPsf + 40 + 0x18u, selfMac, 6u) == 0);
  fb.secondaryMasterChannel = 0u;
  assert(buildAwdlActionFrame(fb, selfMac, kBroadcastMac, kAwdlSubtypePsf, nullptr, 0u, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes);
  assert(fullPsf[40 + 0x06u] == 149u);

  // Opaque handlers validate non-null and set version=1 on GET
  uint32_t opaqueBuf[4]{};
  assert(!handleSetSyncParams(s, nullptr) && handleSetSyncParams(s, opaqueBuf));
  assert(!handleGetSyncParams(s, nullptr) && handleGetSyncParams(s, opaqueBuf) && opaqueBuf[0] == 1u);
  assert(handleSetPeerTrafficReg(s, opaqueBuf) && handleSetPeerCacheControl(s, opaqueBuf));
  assert(handleSetP2pCoexProtection(s, opaqueBuf) && handleSetPsfDwell(s, opaqueBuf));
  assert(handleSetAwdlAdvertisers(s, opaqueBuf));

  // IOC 225 (OOB_AUTO_REQUEST): stores periodic MIF TLV tail, clears on len=0, rejects bad pointers/sizes
  AwdlOobRequestWire mifReq{};
  const uint8_t mifTail[12] = {0x17, 0x03, 0x00, 0x01, 0x02, 0x03, 0x02, 0x03, 0x00, 0xaa, 0xbb, 0xcc};
  memcpy(mifReq.dst_mac, kBroadcastMac, 6u);
  mifReq.payload_len = sizeof(mifTail);
  mifReq.payload = mifTail;
  assert(!handleSetOobAutoRequest(s, nullptr));
  assert(handleSetOobAutoRequest(s, &mifReq));
  assert(s.mifTemplateLen == sizeof(mifTail) && memcmp(s.mifTemplate, mifTail, sizeof(mifTail)) == 0);
  assert(memcmp(s.mifDstMac, kBroadcastMac, 6u) == 0);
  uint8_t builtMif[256]{};
  const uint32_t builtMifLen = buildAwdlActionFrame(s, selfMac, s.mifDstMac, kAwdlSubtypeMif, s.mifTemplate,
                                                    s.mifTemplateLen, builtMif, sizeof(builtMif));
  assert(builtMifLen == kAwdlActionCoreBytes + sizeof(mifTail));
  assert(builtMif[30] == kAwdlSubtypeMif);
  assert(memcmp(builtMif + kAwdlActionCoreBytes, mifTail, sizeof(mifTail)) == 0);
  // Null payload with non-zero length rejected without clobbering stored MIF
  AwdlOobRequestWire badMif = mifReq;
  badMif.payload = nullptr;
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // Oversized len > SM8750_WIFI_AWDL_MAX_ACTION must be rejected before dereferencing payload.
  badMif.payload = reinterpret_cast<const uint8_t *>(0x1000u);
  badMif.payload_len = static_cast<uint16_t>(SM8750_WIFI_AWDL_MAX_ACTION + 1u);
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // Oversized tail rejected
  badMif.payload = mifTail;
  badMif.payload_len = static_cast<uint16_t>(SM8750_WIFI_AWDL_MAX_ACTION);
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // len=0 clears periodic MIF cleanly
  AwdlOobRequestWire clearMif{};
  assert(handleSetOobAutoRequest(s, &clearMif) && s.mifTemplateLen == 0u);
}

void testPeerCacheCap()
{
  PeerCache cache{};
  const uint8_t zero[6]{};
  const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
  assert(!cache.add(zero));
  assert(!cache.add(mcast));
  assert(cache.count == 0u);

  // Insert 8 distinct unicast peers -> all succeed
  for (uint8_t i = 0; i < 8u; ++i) {
    uint8_t mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, i};
    bool inserted = false;
    assert(cache.add(mac, &inserted));
    assert(inserted);
    assert(cache.contains(mac));
    // Re-adding existing peer refreshes recency without increasing count or setting inserted
    assert(cache.add(mac, &inserted));
    assert(!inserted);
  }
  assert(cache.count == 8u);

  // Refresh peer 0 so peer 1 is LRU; 9th distinct peer must evict peer 1 (not saturate cache permanently).
  const uint8_t first[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x00};
  const uint8_t second[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
  assert(cache.add(first));
  const uint8_t ninth[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x08};
  bool inserted = false;
  assert(cache.add(ninth, &inserted) && inserted);
  assert(cache.contains(ninth) && cache.contains(first) && !cache.contains(second));
  assert(cache.count == 8u);

  // Remove one peer -> count drops to 7
  const uint8_t third[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
  assert(cache.remove(third));
  assert(!cache.remove(third));
  assert(cache.count == 7u);

  cache.clear();
  assert(cache.count == 0u && !cache.contains(ninth));
}

void testEthernetAndActionRxHelpers()
{
  // Ethernet TX parse at exact MTU 1500
  const uint8_t dst[6] = {0x02, 0x01, 0x02, 0x03, 0x04, 0x05};
  const uint8_t src[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x50};
  uint8_t payload[kMaxPayloadBytes];
  for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = static_cast<uint8_t>((i * 7u) & 0xffu);

  uint8_t eth[kMaxEthFrameBytes]{};
  memcpy(eth + 0u, dst, 6u);
  memcpy(eth + 6u, src, 6u);
  eth[12u] = 0x86u;
  eth[13u] = 0xddu;
  memcpy(eth + kEthHdrBytes, payload, kMaxPayloadBytes);
  const uint32_t ethLen = kMaxEthFrameBytes;

  uint8_t parsedDst[6]{};
  uint16_t etype = 0;
  const uint8_t *parsedPayload = nullptr;
  uint32_t parsedLen = 0;
  assert(!parseEthernetTx(eth, 13u, parsedDst, etype, parsedPayload, parsedLen));
  assert(!parseEthernetTx(eth, kMaxEthFrameBytes + 1u, parsedDst, etype, parsedPayload, parsedLen));
  assert(parseEthernetTx(eth, ethLen, parsedDst, etype, parsedPayload, parsedLen));
  assert(memcmp(parsedDst, dst, 6u) == 0);
  assert(etype == 0x86ddu);
  assert(parsedLen == kMaxPayloadBytes);
  assert(memcmp(parsedPayload, payload, kMaxPayloadBytes) == 0);

  // ActionRxRing + 72-byte apple80211_act_frm_hdr offsets
  auto *ring = new ActionRxRing{};
  uint8_t frame[kDot11MgmtHdrBytes + 64u]{};
  frame[0] = 0xd0u;
  memcpy(frame + 4u, dst, 6u);   // Addr1 = dstMac
  memcpy(frame + 10u, src, 6u);  // Addr2 = srcMac
  frame[24] = 0x7fu; frame[25] = 0x00u; frame[26] = 0x17u; frame[27] = 0xf2u; frame[28] = 0x08u;

  // Reject too-short and non-action frames
  assert(!ring->push(frame, 39u, 149u, -42, 1000u, 2000u));
  frame[0] = 0x80u;
  assert(!ring->push(frame, sizeof(frame), 149u, -42, 1000u, 2000u));
  frame[0] = 0xd0u;

  // Push valid frame and inspect exact 72-byte header offsets
  assert(ring->push(frame, sizeof(frame), 149u, -42, 0x1122334455667788ULL, 0x8877665544332211ULL));
  ActionRxSlot out{};
  assert(ring->pop(out));
  assert(out.bodyLen == 64u);
  assert(out.body[0] == 0x7fu && out.body[3] == 0xf2u);
  assert(memcmp(out.actHdr + 0x00u, src, 6u) == 0);
  assert(memcmp(out.actHdr + 0x06u, dst, 6u) == 0);
  uint32_t gotCh = 0;
  uint64_t gotFwTs = 0, gotHostTs = 0;
  int32_t gotRssi = 0;
  loadU32(out.actHdr, 0x10u, gotCh);
  memcpy(&gotFwTs, out.actHdr + 0x18u, sizeof(gotFwTs));
  memcpy(&gotHostTs, out.actHdr + 0x20u, sizeof(gotHostTs));
  memcpy(&gotRssi, out.actHdr + 0x2cu, sizeof(gotRssi));
  assert(gotCh == 149u);
  assert(gotFwTs == 0x1122334455667788ULL);
  assert(gotHostTs == 0x8877665544332211ULL);
  assert(gotRssi == -42);

  // Fill ring to 32 slots; 33rd must drop cleanly
  for (uint32_t i = 0; i < ActionRxRing::kSlots; ++i) {
    assert(ring->push(frame, sizeof(frame), 149u, -40, i, i));
  }
  assert(!ring->push(frame, sizeof(frame), 149u, -40, 99u, 99u));
  assert(ring->dropFull == 1u);
  delete ring;

  // Summary formatting never leaks raw MAC/BSSID
  State st{};
  char summary[160]{};
  const size_t n = formatSummary(st, summary, sizeof(summary));
  assert(n > 0u && n < sizeof(summary));

  // Operating channel selection: prefer 5 GHz from channel sequence, then 5 GHz master/secondary
  State cs{};
  cs.masterChannel = 6u;
  cs.secondaryMasterChannel = 149u;
  assert(selectOperatingChannel(cs) == 149u);
  uint8_t seqWire[kChanSeqBytes]{};
  storeU32(seqWire, 0x00u, 1u);
  seqWire[0x05u] = 16u;
  for (unsigned i = 0u; i < 16u; ++i) {
    const uint32_t ch = (i == 8u) ? 6u : (0xd000u | 44u);  // chanspec encoding: low byte = 44
    storeU32(seqWire, 0x0cu + i * 12u + 4u, ch);
  }
  assert(handleSetChanSeq(cs, seqWire));
  assert(selectOperatingChannel(cs) == 44u);
  sm8750_wifi_awdl_config rcfg{};
  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  cs.syncEnabled = 1u;
  buildRadioConfig(cs, selfMac, true, rcfg);
  assert(rcfg.master_channel == 44u && rcfg.bw_mhz == 80u);
  // All-2.4 GHz sequence falls back cleanly to 2.4 GHz
  for (unsigned i = 0u; i < 16u; ++i) storeU32(seqWire, 0x0cu + i * 12u + 4u, 6u);
  assert(handleSetChanSeq(cs, seqWire));
  assert(selectOperatingChannel(cs) == 6u);
  buildRadioConfig(cs, selfMac, true, rcfg);
  assert(rcfg.master_channel == 6u && rcfg.bw_mhz == 20u);
  assert(rcfg.chanseq_awdl_slots == 16u && rcfg.chanseq_total_slots == 16u);
}

void testChanSeqVerbatimAndQuota()
{
  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  const uint8_t tlvTail[8] = {0x06u, 0x05u, 0x00u, 1, 2, 3, 4, 5};
  uint8_t frame[SM8750_WIFI_AWDL_MAX_TEMPLATE]{};

  // 1. Live macOS 26C62 IOC 128 pattern on 5 GHz: enc=1 in IOC struct, plain apple80211_channel numbers
  //    (6 0 149 0 0 0 0 0 6 0 149 0 0 0 0 0) with APPLE80211_C_FLAG_* in +8 -> wire emits simple enc=0,
  //    keeping slot 0 non-zero (Apple updateAwdlChanSeq rejects 0 in slot 0) and zeroing unreachable off-channel
  //    slots (slot 8 = Ch 6 -> 0) so peers only transmit on operating channel 149 (slots 2 & 10).
  State s{};
  s.syncEnabled = 1u;
  s.masterChannel = 6u;
  s.secondaryMasterChannel = 149u;
  uint8_t seq0[kChanSeqBytes]{};
  storeU32(seq0, 0x00u, 1u);
  seq0[0x05u] = 16u;    // length
  seq0[0x06u] = 1u;     // macOS IOC encoding tag
  seq0[0x07u] = 3u;     // step_count = 3 (4 EAWs)
  seq0[0x08u] = 0u;     // duplicate_count = 0
  seq0[0x09u] = 0xffu;  // fill_channel = repeat current (0xffff on wire)
  const uint8_t pattern0[16] = {6, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0};
  const uint8_t expected0[16] = {6, 0, 149, 0, 0, 0, 0, 0, 0, 0, 149, 0, 0, 0, 0, 0};
  const uint32_t flags0[16] = {0xa, 0, 0x10, 0, 0, 0, 0, 0, 0x8, 0, 0x10, 0, 0, 0, 0, 0};
  for (unsigned i = 0u; i < 16u; ++i) {
    storeU32(seq0, 0x0cu + i * 12u + 0u, 1u);
    storeU32(seq0, 0x0cu + i * 12u + 4u, pattern0[i]);
    storeU32(seq0, 0x0cu + i * 12u + 8u, flags0[i]);
  }
  assert(handleSetChanSeq(s, seq0));
  assert(chanSeqValid(s));
  assert(selectOperatingChannel(s) == 149u);
  sm8750_wifi_awdl_config cfg{};
  buildRadioConfig(s, selfMac, true, cfg);
  assert(cfg.master_channel == 149u && cfg.chanseq_awdl_slots == 2u && cfg.chanseq_total_slots == 16u);
  assert(cfg.chanseq_slot_aws == 4u && cfg.chanseq_op_mask == ((1u << 2u) | (1u << 10u)));
  const uint32_t len0 = buildAwdlActionFrame(s, selfMac, kBroadcastMac, kAwdlSubtypePsf,
                                             tlvTail, sizeof(tlvTail), frame, sizeof(frame));
  assert(len0 == kAwdlActionCoreBytes + sizeof(tlvTail));
  assert(frame[40] == 0x04u && frame[41] == 55u && frame[42] == 0u);
  assert(frame[40 + 0x24u] == 15u && frame[40 + 0x25u] == 0u && frame[40 + 0x26u] == 0u && frame[40 + 0x27u] == 3u);
  assert(frame[40 + 0x28u] == 0xffu && frame[40 + 0x29u] == 0xffu);
  for (unsigned i = 0u; i < 16u; ++i) assert(frame[40 + 0x2au + i] == expected0[i]);
  assert(frame[40 + 58u] == 0x05u);
  assert(memcmp(frame + kAwdlActionCoreBytes, tlvTail, sizeof(tlvTail)) == 0);

  // 2. Non-16 slot length (len=8), non-zero duplicate_count, and fill_channel=0 preserved verbatim.
  uint8_t seq1[kChanSeqBytes]{};
  storeU32(seq1, 0x00u, 1u);
  seq1[0x05u] = 8u;
  seq1[0x06u] = 0u;
  seq1[0x07u] = 3u;
  seq1[0x08u] = 1u;   // duplicate_count = 1
  seq1[0x09u] = 0u;   // fill_channel = 0
  const uint8_t pattern1[8] = {149, 149, 0, 149, 149, 0, 149, 0};
  for (unsigned i = 0u; i < 8u; ++i) storeU32(seq1, 0x0cu + i * 12u + 4u, pattern1[i]);
  assert(handleSetChanSeq(s, seq1));
  buildRadioConfig(s, selfMac, true, cfg);
  assert(cfg.master_channel == 149u && cfg.chanseq_awdl_slots == 5u && cfg.chanseq_total_slots == 8u);
  assert(cfg.chanseq_slot_aws == 8u && cfg.chanseq_op_mask == 0x5bu);
  const uint32_t len1 = buildAwdlActionFrame(s, selfMac, kBroadcastMac, kAwdlSubtypeMif,
                                             tlvTail, sizeof(tlvTail), frame, sizeof(frame));
  assert(len1 == kMinAwdlActionBytes + (3u + 39u + 8u) + kAwdlElectionV1TlvBytes + sizeof(tlvTail));
  assert(frame[40] == 0x04u && frame[41] == 47u && frame[42] == 0u);
  assert(frame[40 + 0x24u] == 7u && frame[40 + 0x25u] == 0u && frame[40 + 0x26u] == 1u && frame[40 + 0x27u] == 3u);
  assert(frame[40 + 0x28u] == 0u && frame[40 + 0x29u] == 0u);
  for (unsigned i = 0u; i < 8u; ++i) assert(frame[40 + 0x2au + i] == pattern1[i]);
  assert(frame[40 + 50u] == 0x05u);
  assert(memcmp(frame + 40u + 50u + kAwdlElectionV1TlvBytes, tlvTail, sizeof(tlvTail)) == 0);
}

void testDatapathEventTransitions()
{
  // After configureIfnet() before enable(): no queues or link.
  DatapathAction act = planDatapathSync(false, true, false, false);
  assert(!act.enableQueues && !act.disableQueues && !act.reportLinkUp && !act.reportLinkDown);

  // enable() fires before radio is ready: enable queues only, hold link down until radio ready.
  act = planDatapathSync(true, false, false, false);
  assert(act.enableQueues && !act.disableQueues && !act.reportLinkUp && !act.reportLinkDown);

  // Radio becomes ready after enable(): keep queues enabled and report link up.
  act = planDatapathSync(true, true, true, false);
  assert(!act.enableQueues && !act.disableQueues && act.reportLinkUp && !act.reportLinkDown);

  // enable() fires when radio is already ready: enable queues and report link up in one transition.
  act = planDatapathSync(true, true, false, false);
  assert(act.enableQueues && !act.disableQueues && act.reportLinkUp && !act.reportLinkDown);

  // Steady-state re-entry: complete no-op.
  act = planDatapathSync(true, true, true, true);
  assert(!act.enableQueues && !act.disableQueues && !act.reportLinkUp && !act.reportLinkDown);

  // Radio drops (e.g. s2idle suspend) while interface remains enabled: report link down, keep queues enabled.
  act = planDatapathSync(true, false, true, true);
  assert(!act.enableQueues && !act.disableQueues && !act.reportLinkUp && act.reportLinkDown);

  // Radio resumes while interface remained enabled: report link back up.
  act = planDatapathSync(true, true, true, false);
  assert(!act.enableQueues && !act.disableQueues && act.reportLinkUp && !act.reportLinkDown);

  // disable() fires while enabled and link up: disable queues and report link down.
  act = planDatapathSync(false, true, true, true);
  assert(!act.enableQueues && act.disableQueues && !act.reportLinkUp && act.reportLinkDown);

  // Duplicate disable() when already torn down: no-op.
  act = planDatapathSync(false, true, false, false);
  assert(!act.enableQueues && !act.disableQueues && !act.reportLinkUp && !act.reportLinkDown);

  // Exhaustive invariant check across all 16 reachable post-BSD-attach boolean combinations.
  for (unsigned mask = 0u; mask < 16u; ++mask) {
    const bool ifaceEnabled = (mask & 1u) != 0u;
    const bool radioReady = (mask & 2u) != 0u;
    const bool queuesEnabled = (mask & 4u) != 0u;
    const bool linkUp = (mask & 8u) != 0u;
    act = planDatapathSync(ifaceEnabled, radioReady, queuesEnabled, linkUp);
    assert(!(act.enableQueues && act.disableQueues));
    assert(!(act.reportLinkUp && act.reportLinkDown));
    const bool nextQueues = (queuesEnabled || act.enableQueues) && !act.disableQueues;
    const bool nextLink = (linkUp || act.reportLinkUp) && !act.reportLinkDown;
    assert(nextQueues == ifaceEnabled);
    assert(nextLink == (ifaceEnabled && radioReady));
  }
}

}  // namespace

int main()
{
  testControllerHelpers();
  testCapabilitiesAndChannelsInfo();
  testAwdlControlIoctlsAndSyncTemplate();
  testPeerCacheCap();
  testEthernetAndActionRxHelpers();
  testChanSeqVerbatimAndQuota();
  testDatapathEventTransitions();
  printf("airlink_state_host: PASS\n");
  return 0;
}
