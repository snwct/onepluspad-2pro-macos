// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable WCN7860 multi-role AWDL radio state machine & bounded mailbox (zero IOKit dependencies).
// Runs exclusively on Sm8750Wifi's ladder thread via callbacks (`AwdlBridgeIo`), managing:
//   - Disjoint AWDL VDEV (vdev_id = 1) concurrently with STA (vdev_id = 0),
//   - Disjoint 16-bit mgmt/data TX desc_id namespaces (0x8001..0xbffe, 0xc001..0xfffe) & 8-slot DMA pool,
//   - Periodic PSF/MIF sync template transmission with live PhyTxTime/TargetTxTime stamping,
//   - STA-mode 6-slot WMI Data TX (WCN7860 WMI_VDEV_TYPE_STA single-peer AWDL VDEV),
//   - Deterministic VDEV 1 bringup, channel switch, per-radio HTT RX filter management, and teardown
//     (VDEV_DOWN -> VDEV_STOP -> VDEV_STOPPED -> PEER_FLUSH_TIDS -> PEER_DELETE -> VDEV_DELETE -> DELETE_RESP).
#pragma once
#include <stdint.h>
#include "Sm8750WifiRadio.h"
#include "WifiAssoc.h"
#include "WifiAwdlFrame.h"
#include "WifiDp.h"
#include "WifiHtt.h"
#include "WifiHw.h"
#include "WifiWmi.h"

namespace sm8750wifi {

constexpr uint32_t kAwdlVdevId = 1;
// WCN7860 WMI_MGMT_TX_SEND echoes the low 16 bits of desc_id in WMI_MGMT_TX_COMPLETION_EVENTID (ath12k wmi.c).
// Keep AWDL Action (0x8001..0xbffe) and AWDL Data-over-WMI (0xc001..0xfffe) strictly disjoint
// from STA (1..0x7fff) while avoiding the 0x0000 and 0xffff sentinels.
constexpr uint32_t kAwdlMgmtDescBase = 0x8000u;
constexpr uint32_t kAwdlDataDescBase = 0xc000u;
constexpr uint32_t kAwdlDescSpan = 0x3ffeu;  // 1..0x3ffe (16382 IDs; never 0x0000 or 0xffff)
// 8 total WMI TX DMA buffers fit WCN7860's 2-credit WMI HTC endpoint without stalling STA control WMI:
// 2 action slots cover concurrent PSF + MIF; 6 data slots keep WMI data TX pipelined.
constexpr uint32_t kAwdlActionSlotCount = 2;
constexpr uint32_t kAwdlDataSlotCount = 6;
constexpr uint32_t kAwdlMgmtBufCount = kAwdlActionSlotCount + kAwdlDataSlotCount;
constexpr uint32_t kAwdlMgmtBufBytes = 2048;  // Holds full-MTU 1540 B AWDL Data or <=2048 B MIF
constexpr uint32_t kAwdlTxSrcWmiData = 7u;    // Synthetic source tag in last_tx_data_reason for WMI Data TX
constexpr uint32_t kAwdlTxReasonTimeout = 0xfffeu;
// Queue capacities matched to WifiPeerTable::kMaxPeers (16) and Sm8750Wifi kDpTxBuffers/8 (128).
constexpr uint32_t kAwdlActionQueueCap = 16;
constexpr uint32_t kAwdlDataQueueCap = 128;
constexpr uint32_t kAwdlPeerCmdQueueCap = 16;
// The sync template's period when Sm8750AirLink gives none (1 TU = 1024 us).
constexpr uint32_t kAwdlDefaultSyncIntervalMs = SM8750_WIFI_AWDL_PSF_INTERVAL_TU * 1024u / 1000u;
// Bounded WMI step and mgmt TX timeouts derived from Linux ath12k WMI_TIMEOUT_HZ (3000 ms):
// half-timeout (1500 ms) per non-blocking AWDL bringup step, one-third (1000 ms) per WMI mgmt/data TX slot.
constexpr uint32_t kAwdlStepTimeoutMs = 1500;
constexpr uint32_t kAwdlMgmtSlotTimeoutMs = 1000;
// Apple AWDL 16-slot channel sequence (16 TU = 16.384 ms per AW slot; peer off-channel gaps up to 6 slots = 98.3 ms):
// retry unicast NO_ACK up to 3 times at 35 ms spacing (105 ms span > 98.3 ms max off-channel gap).
constexpr uint32_t kAwdlDataMaxRetries = 3u;
constexpr uint32_t kAwdlDataRetryDelayMs = 35u;
// Bounded bringup failure ceiling matching kAssocFrameTries (3) in WifiHw.h and 1 s initial retry backoff
// matching kRestartBackoffMs[0] (1000 ms) in Sm8750Wifi.cpp.
constexpr uint32_t kAwdlMaxBringupFailures = 3u;
constexpr uint32_t kAwdlBackoffMs = 1000u;
// Reorder queue DMA pool for AWDL BSSID peer (TID 0 QoS = 512 B + TID 16 non-QoS = 128 B = 640 B per bringup).
// Cycle across 4 distinct slots so WCN7860 REO cache never reuses an address across teardown/re-bringup (boot 10s).
constexpr uint32_t kAwdlReoqBytes = kReoQueueQosBytes + kReoQueueNonQosBytes;
constexpr uint32_t kAwdlReoqSlots = 4u;
constexpr uint8_t kAwdlRxFilterAllRadios = (1u << kRxRadios) - 1u;

inline bool awdlIsMgmtDesc(uint32_t descId)
{
  return (descId & 0xffff0000u) == 0u && descId >= (kAwdlMgmtDescBase + 1u) &&
         descId <= (kAwdlMgmtDescBase + kAwdlDescSpan);
}
inline bool awdlIsDataDesc(uint32_t descId)
{
  return (descId & 0xffff0000u) == 0u && descId >= (kAwdlDataDescBase + 1u) &&
         descId <= (kAwdlDataDescBase + kAwdlDescSpan);
}

inline uint32_t awdlFreqOfChannel(uint32_t ch)
{
  if (ch >= 1 && ch <= 13) return 2407u + 5u * ch;
  if (ch == 14) return 2484u;
  if (ch >= 32 && ch <= 177) return 5000u + 5u * ch;
  return 0;
}

inline uint32_t awdlCenter80OfChannel(uint32_t ch)
{
  if (ch >= 36 && ch <= 48) return 5210u;
  if (ch >= 52 && ch <= 64) return 5290u;
  if (ch >= 100 && ch <= 112) return 5530u;
  if (ch >= 116 && ch <= 128) return 5610u;
  if (ch >= 132 && ch <= 144) return 5690u;
  if (ch >= 149 && ch <= 161) return 5775u;
  return 0;
}

enum class AwdlState : uint8_t {
  Off = 0,
  CreatingVdev,
  CreatingBssPeer,
  WaitingBssMap,
  StartingVdev,
  WaitingStartResp,
  FinishingUp,
  Running,
  SwitchingDown,
  WaitingSwitchStop,
  WaitingSwitchStart,
  MccPaused,
  TeardownPeers,
  TeardownVdevStop,
  WaitingTeardownStop,
  TeardownBssPeer,
  TeardownVdevDelete,
  WaitingTeardownDelete,
};

struct AwdlDmaBuf {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t bytes = 0;
};

struct AwdlMgmtSlot {
  AwdlDmaBuf dma;
  bool busy = false;
  bool orphaned = false;   // Timed out while firmware may still hold DMA; reclaimed only on late completion or VDEV_STOPPED
  bool retryWait = false;  // Completed with NO_ACK; DMA owned by host awaiting retryAtMs
  uint8_t retriesLeft = 0;
  uint16_t frameLen = 0;
  uint32_t descId = 0;
  uint64_t sentAtMs = 0;
  uint64_t retryAtMs = 0;
};

struct AwdlActionItem {
  uint32_t freqMhz = 0;
  uint16_t length = 0;
  uint8_t frame[SM8750_WIFI_AWDL_MAX_ACTION] = {};
};

struct AwdlDataItem {
  uint8_t dstMac[6] = {};
  uint16_t etherType = 0;
  uint16_t length = 0;
  uint8_t payload[SM8750_WIFI_AWDL_MAX_PAYLOAD] = {};
};

struct AwdlPeerCmd {
  bool add = false;
  uint8_t mac[6] = {};
  uint32_t flags = 0;
};

struct AwdlMccState {
  uint32_t staFreq = 0, quotaStaFreq = 0, quotaAwdlFreq = 0, latencyAwdlFreq = 0, cmdsSent = 0, pauses = 0;
  uint32_t unicastDataPkts = 0, lastDataPkts = 0;
  uint64_t lastDataHostUs = 0;
  uint8_t appliedStaQuota = 0, dataHoldCycles = 0, pendingDataCycles = 0;
  bool adaptiveOcsSupported = false, adaptiveOcsDisabled = false, pausingForChanSeq = false, hasDataAw = false;
  void clearQuotaApplied() { appliedStaQuota = 0; quotaStaFreq = quotaAwdlFreq = 0; }
  void clearApplied() { clearQuotaApplied(); latencyAwdlFreq = 0; }
};

struct AwdlBridgeIo {
  void *ctx = nullptr;
  int (*sendWmi)(void *ctx, const uint8_t *buf, uint32_t len) = nullptr;
  void (*onChannelChanged)(void *ctx, uint32_t freqMhz, uint8_t ch, uint8_t bwMhz) = nullptr;
  void (*onPeerState)(void *ctx, const uint8_t mac[6], bool active) = nullptr;
  void (*onRxAction)(void *ctx, const sm8750_wifi_awdl_rx_action *meta, const uint8_t *frame, uint32_t len) = nullptr;
  void (*onRxData)(void *ctx, const sm8750_wifi_awdl_rx_data *meta, const uint8_t *payload, uint32_t len) = nullptr;
  bool (*setRxFilter)(void *ctx, uint32_t radio, bool awdlRx) = nullptr;
};

struct WifiAwdlBridge {
  // Desired configuration (updated by mailbox under gAwdlTxLock, consumed by ladder).
  bool desiredEnabled = false;
  bool configDirty = false;
  bool radioReady = false;
  bool shuttingDown = false;
  uint32_t desiredFreq = 5745;
  uint8_t desiredChannel = 149;
  uint8_t desiredBwMhz = 80;
  uint8_t desiredChanSeqAwdlSlots = 0, desiredChanSeqTotalSlots = 0, desiredChanSeqSlotAws = 0;
  uint32_t desiredChanSeqOpMask = 0;
  uint32_t desiredSyncEnabled = 0;
  uint32_t desiredPresenceMode = 0;
  uint8_t desiredSelfMac[6] = {};
  uint8_t desiredBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

  // Periodic sync template (PSF, subtype 0x00) and Master Indication template (MIF, subtype 0x03).
  uint8_t syncTemplate[SM8750_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t syncTemplateLen = 0;
  uint32_t syncIntervalMs = kAwdlDefaultSyncIntervalMs;
  uint64_t nextSyncTxMs = 0;
  uint8_t mifTemplate[SM8750_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t mifTemplateLen = 0;
  uint32_t mifIntervalMs = kAwdlDefaultSyncIntervalMs;
  uint64_t nextMifTxMs = 0;

  // Live ladder-owned state.
  AwdlState state = AwdlState::Off;
  uint8_t subStep = 0;
  uint64_t stateEnteredMs = 0;
  uint32_t activeVdevType = kWmiVdevTypeStation;
  uint32_t activeFreq = 0;
  uint8_t activeChannel = 0;
  uint8_t activeBwMhz = 20;
  uint32_t chains = 2;
  uint32_t pdevId = kWmiPdevIdSoc;
  uint8_t activeSelfMac[6] = {};
  uint8_t activeBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
  uint16_t dataSeq = 0;
  uint16_t mgmtSeq = 0;
  uint32_t mgmtDescSeq = 0;
  uint32_t dataDescSeq = 0;
  uint32_t mgmtInFlight = 0;
  uint32_t dataWmiInFlight = 0;
  uint32_t mgmtComplCount = 0;
  uint32_t dataWmiComplCount = 0;
  uint32_t lastMgmtTxLen = 0;
  uint32_t lastMgmtTxFreq = 0;
  bool bssPeerCreated = false;
  bool vdevCreated = false;
  bool vdevStarted = false;
  bool vdevUp = false;
  bool vdevStopConfirmed = true;
  bool vdevDeletePending = false;
  bool vdevDeleteStuck = false;  // Latched until resetRadioPass() if firmware never confirmed VDEV_DELETE
  uint8_t rxFilterMask = 0;  // Bit r = 1 while radio r has HTT MD/MO AWDL RX selection active
  // An AWDL action frame of another station came since the bring-up. Those need no selection (WMI_MGMT_RX) and precede
  // any data a peer sends; the selection also takes en0's unicast frames past the reorder unit, so it waits for one.
  bool peerHeard = false;
  bool startRespSeen = false;
  uint32_t startRespStatus = 0;
  bool stopEvtSeen = false;
  bool deleteRespSeen = false;
  uint32_t seenHttPeerEvents = 0;
  uint32_t bringupFailures = 0;
  uint64_t bringupBackoffUntilMs = 0;
  uint64_t lastStepMs = 0;
  uint32_t shutdownStepTimeoutMs = kAwdlStepTimeoutMs;
  uint32_t rxAmsduSubframes = 0;
  uint32_t txDataRetries = 0;
  AwdlMccState mcc;

  // HW TSF calibration anchor (updated from WmiMgmtRx words 13-14 when non-zero).
  bool hwTsfValid = false;
  uint64_t anchorHwTsf = 0;
  uint64_t anchorHostUs = 0;
  bool peerSyncValid = false;
  uint64_t peerSyncAwUs = 0, peerSyncHostUs = 0;

  // DMA resources allocated out of gArena per radio pass.
  AwdlMgmtSlot mgmtSlots[kAwdlMgmtBufCount];
  AwdlDmaBuf reoqDma;
  uint32_t reoqSlotIdx = 0;
  bool dmaReady = false;

  // Peer lifecycle table (BSSID peer owned by AWDL VDEV 1).
  WifiPeerTable peers;

  // Bounded rings (heap-owned inside WifiAwdlBridge).
  AwdlActionItem actionQ[kAwdlActionQueueCap];
  uint32_t actionHead = 0, actionCount = 0;
  AwdlDataItem dataQ[kAwdlDataQueueCap];
  uint32_t dataHead = 0, dataCount = 0;
  AwdlPeerCmd peerCmdQ[kAwdlPeerCmdQueueCap];
  uint32_t peerCmdHead = 0, peerCmdCount = 0;

  // Scratch buffers (kept inside heap object so ladder's 16 KiB stack stays tiny).
  uint8_t wmiScratch[1024] = {};
  uint8_t txScratch[kAwdlMgmtBufBytes] = {};
  static_assert(sizeof(txScratch) >= SM8750_WIFI_AWDL_MAX_TEMPLATE && sizeof(txScratch) >= kAwdlMaxNativeWifiFrameBytes,
                "txScratch must hold max MIF/PSF template and max Native-WiFi AWDL data frame");

  sm8750_wifi_awdl_stats stats = {};

  void resetRadioPass()
  {
    radioReady = false;
    shuttingDown = false;
    state = AwdlState::Off;
    subStep = 0;
    stateEnteredMs = 0;
    activeFreq = 0;
    activeChannel = 0;
    activeBwMhz = 20;
    mgmtInFlight = 0;
    dataWmiInFlight = 0;
    mgmtComplCount = 0;
    dataWmiComplCount = 0;
    lastMgmtTxLen = 0;
    lastMgmtTxFreq = 0;
    bssPeerCreated = false;
    vdevCreated = false;
    vdevStarted = false;
    vdevUp = false;
    vdevStopConfirmed = true;
    vdevDeletePending = false;
    vdevDeleteStuck = false;
    rxFilterMask = 0;
    peerHeard = false;
    startRespSeen = false;
    stopEvtSeen = false;
    deleteRespSeen = false;
    seenHttPeerEvents = 0;
    bringupFailures = 0;
    bringupBackoffUntilMs = 0;
    lastStepMs = 0;
    shutdownStepTimeoutMs = kAwdlStepTimeoutMs;
    hwTsfValid = false;
    anchorHwTsf = 0;
    anchorHostUs = 0;
    peerSyncValid = false;
    peerSyncAwUs = 0;
    peerSyncHostUs = 0;
    dmaReady = false;
    reoqDma = {};
    reoqSlotIdx = 0;
    for (uint32_t i = 0; i < kAwdlMgmtBufCount; ++i) mgmtSlots[i] = AwdlMgmtSlot{};
    dropQueued();
    peers.reset();
    const uint32_t savedStaFreq = mcc.staFreq;
    mcc = {};
    mcc.staFreq = savedStaFreq;
    stats.vdev_up = 0;
    stats.freq_mhz = 0;
    stats.peers_active = 0;
  }

  bool initDma(Arena &arena)
  {
    reoqDma = {};
    for (uint32_t i = 0; i < kAwdlMgmtBufCount; ++i) {
      mgmtSlots[i] = AwdlMgmtSlot{};
      mgmtSlots[i].dma.va = arenaAlloc(arena, kAwdlMgmtBufBytes, &mgmtSlots[i].dma.bus);
      mgmtSlots[i].dma.bytes = kAwdlMgmtBufBytes;
      if (!mgmtSlots[i].dma.va) return false;
    }
    reoqDma.va = arenaAlloc(arena, kAwdlReoqBytes * kAwdlReoqSlots, &reoqDma.bus);
    reoqDma.bytes = kAwdlReoqBytes * kAwdlReoqSlots;
    reoqSlotIdx = 0;
    if (!reoqDma.va) return false;
    dmaReady = true;
    return true;
  }

  void setRadioReady(bool ready, uint32_t radioChains, uint32_t radioPdevId, bool adaptiveOcsSupported = false)
  {
    if (!ready) {
      resetRadioPass();
      return;
    }
    radioReady = true;
    shuttingDown = false;
    chains = radioChains ? radioChains : 1u;
    pdevId = radioPdevId;
    mcc.adaptiveOcsSupported = adaptiveOcsSupported;
    if (desiredEnabled) configDirty = true;
  }

  void setStaChannel(uint32_t freqMhz) { mcc.staFreq = freqMhz; }

  bool isCrossChannelMcc() const
  {
    if (!mcc.staFreq || !activeFreq || mcc.staFreq == activeFreq) return false;
    return (mcc.staFreq >= 4900u) == (activeFreq >= 4900u);
  }

  uint8_t desiredStaQuotaPct() const
  {
    if (!desiredChanSeqTotalSlots) return 0u;
    const uint32_t total = desiredChanSeqTotalSlots;
    const uint32_t awdl = desiredChanSeqAwdlSlots <= total ? desiredChanSeqAwdlSlots : total;
    const uint32_t pct = (100u * (total - awdl) + total / 2u) / total;
    return uint8_t(pct < kWmiMccMinQuota ? kWmiMccMinQuota : (pct > kWmiMccMaxQuota ? kWmiMccMaxQuota : pct));
  }

  // ---- Producer side (called under gAwdlTxLock) ----
  void setDesiredConfig(const sm8750_wifi_awdl_config &cfg)
  {
    desiredEnabled = cfg.enabled != 0;
    desiredSyncEnabled = cfg.sync_enabled;
    desiredPresenceMode = cfg.presence_mode;
    const uint32_t ch = (cfg.master_channel >= 36u && awdlFreqOfChannel(cfg.master_channel))
                            ? cfg.master_channel
                            : ((cfg.secondary_channel >= 36u && awdlFreqOfChannel(cfg.secondary_channel))
                                   ? cfg.secondary_channel
                                   : (cfg.master_channel ? cfg.master_channel
                                                         : (cfg.secondary_channel ? cfg.secondary_channel : 149u)));
    const uint32_t freq = awdlFreqOfChannel(ch);
    if (freq) {
      desiredChannel = uint8_t(ch);
      desiredFreq = freq;
    }
    desiredBwMhz = (cfg.bw_mhz == 80 || cfg.bw_mhz == 40 || cfg.bw_mhz == 20)
                       ? cfg.bw_mhz
                       : uint8_t(desiredFreq >= 4900 && awdlCenter80OfChannel(desiredChannel) ? 80 : 20);
    desiredChanSeqTotalSlots = cfg.chanseq_total_slots <= 32u ? cfg.chanseq_total_slots : 0u;
    desiredChanSeqAwdlSlots =
        cfg.chanseq_awdl_slots <= desiredChanSeqTotalSlots ? cfg.chanseq_awdl_slots : desiredChanSeqTotalSlots;
    desiredChanSeqSlotAws = desiredChanSeqTotalSlots ? cfg.chanseq_slot_aws : 0u;
    desiredChanSeqOpMask = desiredChanSeqTotalSlots ? cfg.chanseq_op_mask : 0u;
    uint8_t macOr = 0;
    for (unsigned i = 0; i < 6; ++i) macOr |= cfg.self_mac[i];
    if (macOr) macCopy(desiredSelfMac, cfg.self_mac);
    uint8_t bssOr = 0;
    for (unsigned i = 0; i < 6; ++i) bssOr |= cfg.bssid[i];
    if (bssOr) macCopy(desiredBssid, cfg.bssid);
    else macCopy(desiredBssid, kAwdlDefaultBssid);
    configDirty = true;
    bringupFailures = 0;
    bringupBackoffUntilMs = 0;
  }

  void setSyncTemplate(const uint8_t *frame, uint32_t len, uint32_t intervalMs)
  {
    if (!frame || !len) {
      syncTemplateLen = 0;
      return;
    }
    if (len > SM8750_WIFI_AWDL_MAX_TEMPLATE) len = SM8750_WIFI_AWDL_MAX_TEMPLATE;
    __builtin_memcpy(syncTemplate, frame, len);
    syncTemplateLen = len;
    syncIntervalMs = (intervalMs >= 16u && intervalMs <= 1000u) ? intervalMs : kAwdlDefaultSyncIntervalMs;
  }

  void setMifTemplate(const uint8_t *frame, uint32_t len, uint32_t intervalMs)
  {
    if (!frame || !len) {
      mifTemplateLen = 0;
      return;
    }
    if (len > SM8750_WIFI_AWDL_MAX_TEMPLATE) len = SM8750_WIFI_AWDL_MAX_TEMPLATE;
    __builtin_memcpy(mifTemplate, frame, len);
    mifTemplateLen = len;
    mifIntervalMs = (intervalMs >= 16u && intervalMs <= 1000u) ? intervalMs : kAwdlDefaultSyncIntervalMs;
    nextMifTxMs = 0;  // Emit fresh DNS-SD / ServiceResponse MIF on the next ladder turn
  }

  bool enqueueAction(const uint8_t *frame, uint32_t len, uint32_t freqMhz)
  {
    if (!frame || len < 24 || len > SM8750_WIFI_AWDL_MAX_ACTION || actionCount >= kAwdlActionQueueCap) return false;
    AwdlActionItem &it = actionQ[(actionHead + actionCount) % kAwdlActionQueueCap];
    it.freqMhz = freqMhz;
    it.length = uint16_t(len);
    __builtin_memcpy(it.frame, frame, len);
    ++actionCount;
    return true;
  }

  bool enqueueData(const uint8_t dstMac[6], uint16_t etherType, const uint8_t *payload, uint32_t len)
  {
    if (!dstMac || len > SM8750_WIFI_AWDL_MAX_PAYLOAD || (len && !payload)) return false;
    if (dataCount >= kAwdlDataQueueCap) {
      ++stats.tx_data_drop;
      return false;
    }
    AwdlDataItem &it = dataQ[(dataHead + dataCount) % kAwdlDataQueueCap];
    macCopy(it.dstMac, dstMac);
    it.etherType = etherType;
    it.length = uint16_t(len);
    if (len) __builtin_memcpy(it.payload, payload, len);
    ++dataCount;
    return true;
  }

  bool enqueuePeerCmd(bool add, const uint8_t mac[6], uint32_t flags)
  {
    if (!mac || peerCmdCount >= kAwdlPeerCmdQueueCap) return false;
    AwdlPeerCmd &c = peerCmdQ[(peerCmdHead + peerCmdCount) % kAwdlPeerCmdQueueCap];
    c.add = add;
    macCopy(c.mac, mac);
    c.flags = flags;
    ++peerCmdCount;
    return true;
  }

  // ---- Ladder-side queries & event hooks ----
  bool rxActive() const { return state == AwdlState::Running && vdevUp; }
  bool rxFilterDirty() const { return rxFilterMask != 0u; }
  // Off is left for a bring-up, now or after the back-off.
  bool bringupDue() const
  {
    return radioReady && dmaReady && desiredEnabled && !shuttingDown && !vdevDeleteStuck &&
           bringupFailures < kAwdlMaxBringupFailures;
  }
  // The queues say nothing here: only a running vdev empties them, and step() drops them when none is coming.
  bool needsFastWake() const
  {
    return state != AwdlState::Off || bringupDue() || rxFilterMask != 0u || mcc.adaptiveOcsDisabled ||
           mgmtInFlight > 0 || dataWmiInFlight > 0;
  }

  AwdlRxFilter rxFilter() const
  {
    AwdlRxFilter f;
    f.enabled = rxActive();
    macCopy(f.selfMac, activeSelfMac);
    macCopy(f.bssid, activeBssid);
    return f;
  }

  uint64_t currentTsfUs(uint64_t hostUs) const
  {
    if (!hwTsfValid) return hostUs;
    return anchorHwTsf + (hostUs >= anchorHostUs ? (hostUs - anchorHostUs) : 0ull);
  }

  uint64_t currentAwUs(uint64_t hostUs) const
  {
    if (!peerSyncValid) return currentTsfUs(hostUs);
    return peerSyncAwUs + (hostUs >= peerSyncHostUs ? (hostUs - peerSyncHostUs) : 0ull);
  }

  bool chanSeqDataActive(uint64_t hostUs) const
  {
    if (!mcc.hasDataAw || !desiredChanSeqTotalSlots || !desiredChanSeqSlotAws) return false;
    const uint64_t cycleUs = uint64_t(desiredChanSeqTotalSlots) * uint64_t(desiredChanSeqSlotAws) * 16384ull;
    const uint64_t holdUs = cycleUs * uint64_t(mcc.dataHoldCycles ? mcc.dataHoldCycles : 1u);
    return hostUs >= mcc.lastDataHostUs && (hostUs - mcc.lastDataHostUs) < holdUs;
  }

  void observePeerSyncTlv(const uint8_t *tlvs, uint32_t tlvLen, uint64_t hostUs)
  {
    for (uint32_t off = 0u; off + 3u <= tlvLen;) {
      const uint16_t len = uint16_t(tlvs[off + 1u]) | (uint16_t(tlvs[off + 2u]) << 8);
      if (off + 3u + uint32_t(len) > tlvLen) break;
      if (tlvs[off] == 0x04u && len >= 39u) {
        const uint8_t *v = tlvs + off + 3u;
        if ((uint16_t(v[0x05u]) | (uint16_t(v[0x06u]) << 8)) == 16u) {
          const uint16_t rem = uint16_t(v[0x0fu]) | (uint16_t(v[0x10u]) << 8);
          const uint16_t nextSeq = uint16_t(v[0x1du]) | (uint16_t(v[0x1eu]) << 8);
          peerSyncAwUs = (uint64_t(uint16_t(nextSeq - 1u)) << 14) + uint64_t(16u - (rem <= 16u ? rem : 16u)) * 1024u;
          peerSyncHostUs = hostUs;
          peerSyncValid = true;
        }
        break;
      }
      off += 3u + uint32_t(len);
    }
  }

  void observeHwTsf(uint64_t rxTsf, uint64_t hostUs)
  {
    if (!rxTsf) return;
    hwTsfValid = true;
    anchorHwTsf = rxTsf;
    anchorHostUs = hostUs;
    stats.hw_tsf_seen = 1;
    stats.last_rx_tsf = rxTsf;
  }

  void observePpduTs(uint64_t ppduTs)
  {
    if (ppduTs) stats.last_ppdu_ts = ppduTs;
  }

  void onHttPeerEvent(const HttPeerMap &ev)
  {
    if (ev.unmapped) {
      peers.onPeerUnmap(uint16_t(ev.peerId), ev.mac);
      refreshPeerCount();
      return;
    }
    if (ev.vdevId != kAwdlVdevId) return;
    const int idx = peers.findByVdevMac(kAwdlVdevId, ev.mac);
    if (idx >= 0) {
      peers.onPeerMap(kAwdlVdevId, ev.mac, uint16_t(ev.peerId), uint16_t(ev.hwPeerId), uint16_t(ev.astHash),
                      ev.hasSearch);
      refreshPeerCount();
    }
  }

  // Returns true if this WMI event belonged exclusively to AWDL (vdev 1, AWDL descId, or AWDL Action RX).
  bool onWmiEvent(uint32_t id, const uint8_t *payload, uint32_t length, uint64_t hostUs,
                  const AwdlBridgeIo *io = nullptr, uint64_t nowMs = 0)
  {
    const uint64_t eventNowMs = nowMs ? nowMs : lastStepMs;
    if (id == kWmiEvtMgmtTxCompletion) {
      MgmtTxComplete c;
      if (assocParseMgmtTxComplete(c, payload, length)) {
        if (awdlIsDataDesc(c.descId)) {
          ++dataWmiComplCount;
          stats.last_tx_data_reason = (kAwdlTxSrcWmiData << 16) | (c.status & 0xffffu);
          for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i) {
            AwdlMgmtSlot &s = mgmtSlots[i];
            if (s.busy && !s.retryWait && (s.descId & 0xffffu) == (c.descId & 0xffffu)) {
              const bool wasOrphaned = s.orphaned;
              if (!wasOrphaned && dataWmiInFlight > 0) --dataWmiInFlight;
              const bool retryable =
                  (c.status == kWmiMgmtTxStatusNoAck || c.status == kWmiMgmtTxStatusDiscard);
              if (!wasOrphaned && retryable && s.retriesLeft > 0 &&
                  state == AwdlState::Running && s.dma.va && s.frameLen >= 24u && s.frameLen <= kAwdlMgmtBufBytes) {
                // Firmware released DMA ownership on transient NO_ACK (3) or MCC channel-switch DISCARD (1);
                // hold slot for bounded unicast retry across the peer AW / MCC off-channel gap.
                s.orphaned = false;
                s.retryWait = true;
                s.descId = 0;
                --s.retriesLeft;
                s.retryAtMs = eventNowMs + kAwdlDataRetryDelayMs;
              } else {
                s.busy = false;
                s.orphaned = false;
                s.retryWait = false;
                s.retriesLeft = 0;
                s.frameLen = 0;
                s.descId = 0;
                s.retryAtMs = 0;
                if (!wasOrphaned) {
                  if (c.status == kWmiMgmtTxStatusOk) ++stats.tx_data_tqm_ok;
                  else ++stats.tx_data_tqm_err;
                }
              }
              break;
            }
          }
          return true;
        }
        if (awdlIsMgmtDesc(c.descId)) {
          stats.last_tx_act_status = c.status;
          ++mgmtComplCount;
          for (uint32_t i = 0; i < kAwdlActionSlotCount; ++i) {
            if (mgmtSlots[i].busy && (mgmtSlots[i].descId & 0xffffu) == (c.descId & 0xffffu)) {
              const bool wasOrphaned = mgmtSlots[i].orphaned;
              mgmtSlots[i].busy = false;
              mgmtSlots[i].orphaned = false;
              if (!wasOrphaned) {
                if (mgmtInFlight > 0) --mgmtInFlight;
                if (c.status == kWmiMgmtTxStatusOk) ++stats.tx_action_ok;
                else ++stats.tx_action_err;
              }
              break;
            }
          }
          return true;
        }
      }
      return false;
    }
    // Isolate VDEV 1 BMISS roam / peer assoc conf / peer kickout so en0 (vdev 0) is never affected.
    if (id == kWmiEvtRoam) {
      RoamEvent r;
      if (assocParseRoam(r, payload, length) && r.vdevId == kAwdlVdevId) return true;
      return false;
    }
    if (id == kWmiEvtPeerAssocConf) {
      PeerAssocConf pc;
      if (assocParsePeerAssocConf(pc, payload, length) && pc.vdevId == kAwdlVdevId) return true;
      return false;
    }
    if (id == kWmiEvtPeerStaKickout) {
      PeerKickout k;
      if (assocParseKickout(k, payload, length) &&
          (peers.findByVdevMac(kAwdlVdevId, k.peer) >= 0 ||
           ((vdevCreated || state != AwdlState::Off) && macEquals(k.peer, activeBssid)))) {
        return true;
      }
      return false;
    }
    if (id == kWmiEvtVdevStartResp) {
      VdevStartResp r;
      if (assocParseVdevStartResp(r, payload, length) && r.vdevId == kAwdlVdevId) {
        startRespSeen = true;
        startRespStatus = r.status;
        return true;
      }
      return false;
    }
    if (id == kWmiEvtVdevStopped) {
      uint32_t vdev = 0;
      if (assocParseVdevStopped(vdev, payload, length) && vdev == kAwdlVdevId) {
        stopEvtSeen = true;
        vdevStopConfirmed = true;
        reclaimAllMgmtSlots();
        return true;
      }
      return false;
    }
    if (id == kWmiEvtVdevDeleteResp) {
      uint32_t sz = 0;
      const uint8_t *ev = wmiFind(payload, length, kWmiTagVdevDeleteRespEvent, &sz);
      if (ev && sz >= 4 && wmiGet(ev, 0) == kAwdlVdevId) {
        deleteRespSeen = true;
        return true;
      }
      return false;
    }
    if (id == kWmiEvtPeerDeleteResp) {
      uint32_t vdev = 0;
      uint8_t mac[6] = {};
      if (assocParsePeerDeleteResp(vdev, mac, payload, length) && vdev == kAwdlVdevId) {
        peers.onPeerDeleteResp(vdev, mac);
        refreshPeerCount();
        return true;
      }
      return false;
    }
    if (id == kWmiEvtMgmtRx) {
      if (!rxActive()) return false;
      WmiMgmtRx rx;
      if (wmiParseMgmtRx(rx, payload, length)) {
        if (rx.status & kWmiRxStatusBad) return false;
        if (rx.hasTsf && rx.rxTsf) observeHwTsf(rx.rxTsf, hostUs);
        AwdlActionFrame av;
        if (awdlParseActionFrame(rx.frame, rx.bytes, av)) {
          if (macEquals(av.srcMac, activeSelfMac)) return true;
          ++stats.rx_action;
          peerHeard = true;
          if (!macIsMulticast(rx.frame + 4)) noteUnicastActivity(1u);
          if (rx.bytes > 40u) observePeerSyncTlv(rx.frame + 40u, rx.bytes - 40u, hostUs);
          if (io && io->onRxAction) {
            sm8750_wifi_awdl_rx_action meta{};
            meta.freq_mhz = rx.freq;
            meta.channel = uint8_t(rx.channel);
            meta.rssi_dbm = rx.signalDbm ? rx.signalDbm : rx.rssi;
            meta.rate_kbps = rx.rate;
            meta.tsf_delta = rx.tsfDelta;
            meta.rx_tsf = rx.hasTsf ? rx.rxTsf : currentTsfUs(hostUs);
            meta.host_ts_us = hostUs;
            meta.has_hw_tsf = rx.hasTsf ? 1u : 0u;
            io->onRxAction(io->ctx, &meta, rx.frame, rx.bytes);
          }
          return true;
        }
      }
    }
    return false;
  }

  // Classifies a received data-path MSDU (or raw/native-wifi A-MSDU) and delivers AWDL frames via io.onRxData.
  // Returns true if the frame belonged to AWDL and must NOT be passed to en0.
  bool onRxData(const AwdlBridgeIo &io, const DpRxMeta &meta, const uint8_t *frame, uint32_t length)
  {
    if (meta.ppduTs) observePpduTs(meta.ppduTs);
    if (!rxActive()) return false;
    return awdlForEachRxData(meta, frame, length, rxFilter(), [&](const AwdlRxData &view) {
      if (macEquals(view.srcMac, activeSelfMac)) return;
      ++stats.rx_data;
      if (!macIsMulticast(view.dstMac)) noteUnicastActivity(uint8_t(kAwdlDataMaxRetries + 1u));
      if (view.strippedRfc1042) ++stats.rx_rfc1042_stripped;
      if (view.fromAmsdu) ++rxAmsduSubframes;
      if (io.onRxData) {
        sm8750_wifi_awdl_rx_data dmeta{};
        macCopy(dmeta.dst_mac, view.dstMac);
        macCopy(dmeta.src_mac, view.srcMac);
        dmeta.awdl_seq = view.awdlSeq;
        dmeta.ether_type = view.etherType;
        dmeta.ppdu_ts = meta.ppduTs;
        dmeta.stripped_rfc1042 = view.strippedRfc1042 ? 1u : 0u;
        dmeta.decap_format = uint8_t(meta.decap);
        io.onRxData(io.ctx, &dmeta, view.payload, view.payloadLen);
      }
    });
  }

  void beginShutdown(uint64_t nowMs, uint32_t stepTimeoutMs = kAwdlStepTimeoutMs)
  {
    const uint32_t cap = stepTimeoutMs ? stepTimeoutMs : kAwdlStepTimeoutMs;
    shutdownStepTimeoutMs = (shuttingDown && shutdownStepTimeoutMs < cap) ? shutdownStepTimeoutMs : cap;
    shuttingDown = true;
    desiredEnabled = false;
    if (state != AwdlState::Off && state < AwdlState::TeardownPeers) enterState(AwdlState::TeardownPeers, nowMs);
  }

  // ---- Main ladder step (non-blocking, bounded work per call) ----
  void step(const AwdlBridgeIo &io, uint64_t nowMs, uint64_t hostUs, const HttRx *htt)
  {
    lastStepMs = nowMs;
    if (state == AwdlState::Off && !bringupDue()) dropQueued();   // awdl0 may be up, and send, with AWDL off
    if (!radioReady || !dmaReady || !io.sendWmi) return;

    // 1. Drain any new HTT peer map/unmap events into our deterministic peer table.
    if (htt) {
      const uint32_t cur = htt->peerEvents;
      const uint32_t backlog = cur - seenHttPeerEvents;
      const uint32_t take = backlog < kHttPeerMapsKept ? backlog : kHttPeerMapsKept;
      const uint32_t startIdx = cur - take;
      for (uint32_t i = 0; i < take; ++i) {
        onHttPeerEvent(htt->peer[(startIdx + i) % kHttPeerMapsKept]);
      }
      seenHttPeerEvents = cur;
    }

    // 2. Quarantine timed-out mgmt/data WMI TX slots without overwriting DMA until firmware confirms
    //    late completion or WMI_VDEV_STOPPED (never reuse a DMA buffer firmware may still read).
    for (uint32_t i = 0; i < kAwdlActionSlotCount; ++i) {
      if (mgmtSlots[i].busy && !mgmtSlots[i].orphaned && nowMs >= mgmtSlots[i].sentAtMs + kAwdlMgmtSlotTimeoutMs) {
        mgmtSlots[i].orphaned = true;
        if (mgmtInFlight > 0) --mgmtInFlight;
        ++stats.tx_action_timeout;
        ++stats.tx_action_err;
      }
    }
    for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i) {
      if (mgmtSlots[i].busy && !mgmtSlots[i].orphaned && !mgmtSlots[i].retryWait &&
          nowMs >= mgmtSlots[i].sentAtMs + kAwdlMgmtSlotTimeoutMs) {
        mgmtSlots[i].orphaned = true;
        if (dataWmiInFlight > 0) --dataWmiInFlight;
        ++stats.tx_data_tqm_err;
        stats.last_tx_data_reason = (kAwdlTxSrcWmiData << 16) | kAwdlTxReasonTimeout;
      }
    }

    // 3. Drive VDEV & peer lifecycle state machine.
    switch (state) {
    case AwdlState::Off: {
      // Retry restoring FP-only HTT RX filters and firmware Adaptive OCS if teardown hit WMI backpressure.
      if (rxFilterMask != 0u) syncRxFilter(io, false);
      if (mcc.adaptiveOcsDisabled) { (void)sendAdaptiveOcs(io, true); return; }
      if (!bringupDue() || nowMs < bringupBackoffUntilMs) return;
      uint8_t macOr = 0;
      for (unsigned i = 0; i < 6; ++i) macOr |= desiredSelfMac[i];
      if (!macOr) return;
      macCopy(activeSelfMac, desiredSelfMac);
      macCopy(activeBssid, desiredBssid);
      activeFreq = desiredFreq;
      activeChannel = desiredChannel;
      activeBwMhz = desiredBwMhz;
      activeVdevType = kWmiVdevTypeStation;
      configDirty = false;
      enterState(AwdlState::CreatingVdev, nowMs);
      break;
    }

    case AwdlState::CreatingVdev: {
      if (subStep == 0) {
        WmiWriter w;
        const uint32_t n = wmiBuildVdevCreateTyped(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeVdevType,
                                                   kWmiVdevSubtypeNone, activeSelfMac, pdevId, chains);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownVdevDelete, nowMs);
          return;
        }
        vdevCreated = true;
        stats.vdev_type = activeVdevType;
        subStep = 1;
        stateEnteredMs = nowMs;
        return;
      }
      if (!stepVdevParams(io)) {
        if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownVdevDelete, nowMs);
        return;
      }
      enterState(AwdlState::CreatingBssPeer, nowMs);
      break;
    }

    case AwdlState::CreatingBssPeer: {
      const int idx = peers.beginCreate(kAwdlVdevId, activeBssid);
      if (idx < 0) {
        failBringup(AwdlState::TeardownVdevDelete, nowMs);
        return;
      }
      WmiWriter w;
      const uint32_t n = assocBuildPeerCreate(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
        peers.slots[idx] = PeerSlot{};
        if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownVdevDelete, nowMs);
        return;
      }
      bssPeerCreated = true;
      enterState(AwdlState::WaitingBssMap, nowMs);
      break;
    }

    case AwdlState::WaitingBssMap: {
      const int idx = peers.findByVdevMac(kAwdlVdevId, activeBssid);
      const bool mapped = idx >= 0 && peers.slots[idx].state == PeerState::Active;
      if (!mapped) {
        if (!stepTimedOut(nowMs)) return;
        failBringup(AwdlState::TeardownBssPeer, nowMs);
        return;
      }
      enterState(AwdlState::StartingVdev, nowMs);
      break;
    }

    case AwdlState::StartingVdev: {
      if (!stepBssPeerDataSetup(io)) {
        if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownBssPeer, nowMs);
        return;
      }
      startRespSeen = false;
      startRespStatus = 0;
      if (!sendVdevStart(io, activeFreq, activeChannel, activeBwMhz, false)) {
        if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownBssPeer, nowMs);
        return;
      }
      vdevStarted = true;
      vdevStopConfirmed = false;
      enterState(AwdlState::WaitingStartResp, nowMs);
      break;
    }

    case AwdlState::WaitingStartResp: {
      if (!startRespSeen) {
        if (!stepTimedOut(nowMs)) return;
        stats.last_start_status = kAwdlTxReasonTimeout;
        failBringup(AwdlState::TeardownPeers, nowMs);
        return;
      }
      stats.last_start_status = startRespStatus;
      if (startRespStatus != kWmiVdevStartOk) {
        failBringup(AwdlState::TeardownPeers, nowMs);
        return;
      }
      bringupFailures = 0;
      enterState(AwdlState::FinishingUp, nowMs);
      break;
    }

    case AwdlState::FinishingUp: {
      if (subStep == 0) {
        if (!sendPeerAssoc(io, activeBssid, 1u, activeFreq, activeChannel, activeBwMhz)) {
          if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownPeers, nowMs);
          return;
        }
        subStep = 1;
        stateEnteredMs = nowMs;
        return;
      }
      if (subStep == 1) {
        WmiWriter w;
        const uint32_t n = assocBuildVdevUp(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, 1u, activeBssid);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownPeers, nowMs);
          return;
        }
        subStep = 2;
        stateEnteredMs = nowMs;
        return;
      }
      WmiWriter w;
      const uint32_t n =
          assocBuildPeerSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid, kWmiPeerParamAuthorize, 1u);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
        if (stepTimedOut(nowMs)) failBringup(AwdlState::TeardownPeers, nowMs);
        return;
      }
      vdevUp = true;
      stats.vdev_up = 1;
      stats.freq_mhz = activeFreq;
      refreshPeerCount();
      nextSyncTxMs = nowMs;
      nextMifTxMs = nowMs;
      enterState(AwdlState::Running, nowMs);
      if (io.onChannelChanged) io.onChannelChanged(io.ctx, activeFreq, activeChannel, activeBwMhz);
      break;
    }

    case AwdlState::Running: {
      if (!desiredEnabled || shuttingDown) {
        enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      if (peerHeard && rxFilterMask != kAwdlRxFilterAllRadios) syncRxFilter(io, true);
      if (configDirty) {
        configDirty = false;
        const bool macOrBssChanged = !macEquals(activeSelfMac, desiredSelfMac) || !macEquals(activeBssid, desiredBssid);
        if (macOrBssChanged) {
          enterState(AwdlState::TeardownPeers, nowMs);
          return;
        }
        if (desiredFreq != activeFreq || desiredBwMhz != activeBwMhz) {
          activeFreq = desiredFreq;
          activeChannel = desiredChannel;
          activeBwMhz = desiredBwMhz;
          enterState(AwdlState::SwitchingDown, nowMs);
          return;
        }
      }
      touchUnicastData(hostUs);
      // At most one WMI command per ladder turn so we never exhaust the 2-credit HTC endpoint.
      bool wmiUsed = stepMccPolicy(io, hostUs);
      if (!wmiUsed) wmiUsed = processPeerCommands(io);
      if (!wmiUsed) wmiUsed = drainActions(io, nowMs, hostUs);
      if (!wmiUsed) wmiUsed = maybeSendMifTemplate(io, nowMs, hostUs);
      if (!wmiUsed) wmiUsed = maybeSendSyncTemplate(io, nowMs, hostUs);
      drainData(io, nowMs, wmiUsed);
      touchUnicastData(hostUs);
      if (!wmiUsed && isCrossChannelMcc() && !chanSeqSlotActive(hostUs) && !chanSeqDataActive(hostUs) &&
          !hasPendingTxWork()) {
        mcc.pausingForChanSeq = true;
        enterState(AwdlState::SwitchingDown, nowMs);
      }
      break;
    }

    case AwdlState::SwitchingDown: {
      WmiWriter w;
      if (subStep == 0) {
        const uint32_t n = assocBuildVdevDown(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) enterState(AwdlState::TeardownPeers, nowMs);
          return;
        }
        vdevUp = false;
        stats.vdev_up = 0;
        subStep = 1;
        stateEnteredMs = nowMs;
        return;
      }
      stopEvtSeen = false;
      const uint32_t n = assocBuildVdevStop(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
        if (stepTimedOut(nowMs)) enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      enterState(AwdlState::WaitingSwitchStop, nowMs);
      break;
    }

    case AwdlState::WaitingSwitchStop: {
      if (!stopEvtSeen) {
        if (!stepTimedOut(nowMs)) return;
        enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      if (mcc.pausingForChanSeq) {
        mcc.pausingForChanSeq = false; vdevStarted = false; mcc.clearQuotaApplied(); ++mcc.pauses;
        enterState(AwdlState::MccPaused, nowMs);
        break;
      }
      startRespSeen = false;
      startRespStatus = 0;
      if (!sendVdevStart(io, activeFreq, activeChannel, activeBwMhz, false)) {
        if (stepTimedOut(nowMs)) enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      vdevStopConfirmed = false;
      ++stats.vdev_restarts;
      enterState(AwdlState::WaitingSwitchStart, nowMs);
      break;
    }

    case AwdlState::MccPaused: {
      if (!desiredEnabled || shuttingDown) { enterState(AwdlState::TeardownPeers, nowMs); return; }
      if (configDirty) {
        configDirty = false;
        if (!macEquals(activeSelfMac, desiredSelfMac) || !macEquals(activeBssid, desiredBssid)) {
          enterState(AwdlState::TeardownPeers, nowMs);
          return;
        }
        activeFreq = desiredFreq; activeChannel = desiredChannel; activeBwMhz = desiredBwMhz;
      }
      if (processPeerCommands(io)) return;
      if (!isCrossChannelMcc() || chanSeqSlotActive(hostUs) || actionCount > 0 || dataCount > 0) {
        startRespSeen = false; startRespStatus = 0;
        if (!sendVdevStart(io, activeFreq, activeChannel, activeBwMhz, false)) return;
        vdevStarted = true; vdevStopConfirmed = false; ++stats.vdev_restarts;
        enterState(AwdlState::WaitingSwitchStart, nowMs);
      }
      break;
    }

    case AwdlState::WaitingSwitchStart: {
      if (!startRespSeen) {
        if (!stepTimedOut(nowMs)) return;
        stats.last_start_status = kAwdlTxReasonTimeout;
        enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      stats.last_start_status = startRespStatus;
      if (startRespStatus != kWmiVdevStartOk) {
        enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      WmiWriter w;
      const uint32_t n = assocBuildVdevUp(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, 1u, activeBssid);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
        if (stepTimedOut(nowMs)) enterState(AwdlState::TeardownPeers, nowMs);
        return;
      }
      vdevUp = true;
      stats.vdev_up = 1;
      stats.freq_mhz = activeFreq;
      enterState(AwdlState::Running, nowMs);
      if (io.onChannelChanged) io.onChannelChanged(io.ctx, activeFreq, activeChannel, activeBwMhz);
      break;
    }

    case AwdlState::TeardownPeers: {
      if (mcc.latencyAwdlFreq && (sendChanLatency(io, mcc.latencyAwdlFreq, 0u) || !stepTimedOut(nowMs))) return;
      if (mcc.adaptiveOcsDisabled && !sendAdaptiveOcs(io, true) && !stepTimedOut(nowMs)) return;
      mcc.pausingForChanSeq = false;
      mcc.clearApplied();
      enterState(AwdlState::TeardownVdevStop, nowMs);
      break;
    }

    case AwdlState::TeardownVdevStop: {
      WmiWriter w;
      if (vdevUp) {
        const uint32_t n = assocBuildVdevDown(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) {
            // Even if VDEV_DOWN could not be sent, still attempt VDEV_STOP before tearing down peers.
            vdevUp = false;
            stats.vdev_up = 0;
            stateEnteredMs = nowMs;
          }
          return;
        }
        vdevUp = false;
        stats.vdev_up = 0;
        stateEnteredMs = nowMs;
        return;
      }
      if (vdevStarted) {
        stopEvtSeen = false;
        const uint32_t n = assocBuildVdevStop(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) {
            vdevStarted = false;
            enterState(AwdlState::TeardownBssPeer, nowMs);
          }
          return;
        }
        vdevStarted = false;
        enterState(AwdlState::WaitingTeardownStop, nowMs);
      } else {
        enterState(AwdlState::TeardownBssPeer, nowMs);
      }
      break;
    }

    case AwdlState::WaitingTeardownStop: {
      if (!stopEvtSeen && !stepTimedOut(nowMs)) return;
      enterState(AwdlState::TeardownBssPeer, nowMs);
      break;
    }

    case AwdlState::TeardownBssPeer: {
      const int idx = peers.findByVdevMac(kAwdlVdevId, activeBssid);
      if (idx >= 0) {
        bool wmiUsed = false;
        if (peers.slots[idx].state == PeerState::Active || peers.slots[idx].state == PeerState::Creating) {
          WmiWriter w;
          const uint32_t n = assocBuildPeerFlushTids(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid);
          if (n && io.sendWmi(io.ctx, wmiScratch, n) == 1) {
            (void)peers.beginFlush(kAwdlVdevId, activeBssid);
            wmiUsed = true;
          }
        }
        if (!wmiUsed) (void)pumpPendingPeerDeletes(io);
        if (peers.slots[idx].state != PeerState::Free && !stepTimedOut(nowMs)) return;
      }
      bssPeerCreated = false;
      enterState(AwdlState::TeardownVdevDelete, nowMs);
      break;
    }

    case AwdlState::TeardownVdevDelete: {
      if (vdevCreated) {
        deleteRespSeen = false;
        vdevDeletePending = true;
        WmiWriter w;
        const uint32_t n = wmiBuildVdevDelete(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
        if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) {
          if (stepTimedOut(nowMs)) finishTeardown(io, nowMs, false);
          return;
        }
        vdevCreated = false;
        enterState(AwdlState::WaitingTeardownDelete, nowMs);
      } else {
        finishTeardown(io, nowMs, true);
      }
      break;
    }

    case AwdlState::WaitingTeardownDelete: {
      if (!deleteRespSeen && !stepTimedOut(nowMs)) return;
      finishTeardown(io, nowMs, deleteRespSeen);
      break;
    }
    }
  }

 private:
  bool stepTimedOut(uint64_t nowMs) const
  {
    const uint32_t limit =
        (shuttingDown && state >= AwdlState::TeardownPeers) ? shutdownStepTimeoutMs : kAwdlStepTimeoutMs;
    return nowMs >= stateEnteredMs + limit;
  }

  void dropQueued()
  {
    stats.tx_action_err += actionCount;
    stats.tx_data_drop += dataCount;
    actionCount = dataCount = peerCmdCount = 0;
  }

  void failBringup(AwdlState teardownState, uint64_t nowMs)
  {
    ++bringupFailures;
    bringupBackoffUntilMs = nowMs + kAwdlBackoffMs;
    enterState(teardownState, nowMs);
  }

  void syncRxFilter(const AwdlBridgeIo &io, bool wantAwdl)
  {
    if (!io.setRxFilter) return;
    for (uint32_t r = 0; r < kRxRadios; ++r) {
      const uint8_t bit = uint8_t(1u << r);
      const bool isOn = (rxFilterMask & bit) != 0u;
      if (isOn == wantAwdl) continue;
      if (io.setRxFilter(io.ctx, r, wantAwdl)) {
        if (wantAwdl) rxFilterMask |= bit;
        else rxFilterMask &= uint8_t(~bit);
      }
    }
  }

  void cancelRetryWaitSlots()
  {
    for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i) {
      AwdlMgmtSlot &s = mgmtSlots[i];
      if (s.busy && s.retryWait) {
        s.busy = false;
        s.orphaned = false;
        s.retryWait = false;
        s.retriesLeft = 0;
        s.frameLen = 0;
        s.descId = 0;
        s.retryAtMs = 0;
        ++stats.tx_data_tqm_err;
      }
    }
  }

  void enterState(AwdlState s, uint64_t nowMs)
  {
    if (state == AwdlState::Running && s != AwdlState::Running) cancelRetryWaitSlots();
    state = s;
    subStep = 0;
    stateEnteredMs = nowMs;
  }

  void reclaimAllMgmtSlots()
  {
    for (uint32_t i = 0; i < kAwdlMgmtBufCount; ++i) {
      mgmtSlots[i].busy = false;
      mgmtSlots[i].orphaned = false;
      mgmtSlots[i].retryWait = false;
      mgmtSlots[i].retriesLeft = 0;
      mgmtSlots[i].frameLen = 0;
      mgmtSlots[i].descId = 0;
      mgmtSlots[i].retryAtMs = 0;
    }
    mgmtInFlight = 0;
    dataWmiInFlight = 0;
  }

  void finishTeardown(const AwdlBridgeIo &io, uint64_t nowMs, bool deleteConfirmed)
  {
    syncRxFilter(io, false);
    if (vdevDeletePending && !deleteConfirmed) {
      // Never issue a duplicate WMI_VDEV_CREATE for vdev 1 if firmware did not confirm delete;
      // latch bringup disabled (even across setDesiredConfig) until resetRadioPass().
      vdevDeleteStuck = true;
      bringupFailures = kAwdlMaxBringupFailures;
    }
    vdevDeletePending = false;
    vdevStarted = false;
    vdevCreated = false;
    bssPeerCreated = false;
    peers.reset();
    // Only reclaim DMA slots when firmware confirmed WMI_VDEV_STOPPED (or VDEV never started).
    // If stop timed out, keep busy slots quarantined until radio power-cycle resetRadioPass().
    if (vdevStopConfirmed) reclaimAllMgmtSlots();
    activeFreq = 0;
    activeChannel = 0;
    vdevUp = false;
    peerHeard = false;
    peerSyncValid = false;
    mcc.pausingForChanSeq = false;
    mcc.hasDataAw = false;
    mcc.dataHoldCycles = mcc.pendingDataCycles = 0;
    mcc.clearApplied();
    stats.vdev_up = 0;
    stats.freq_mhz = 0;
    stats.peers_active = 0;
    ++stats.teardowns;
    enterState(AwdlState::Off, nowMs);
  }

  void refreshPeerCount()
  {
    uint32_t n = 0;
    for (uint32_t i = 0; i < WifiPeerTable::kMaxPeers; ++i)
      if (peers.slots[i].state == PeerState::Active && peers.slots[i].vdevId == kAwdlVdevId) ++n;
    stats.peers_active = n;
  }

  // Sends one VDEV param WMI command per call; returns true only after all params are sent.
  bool stepVdevParams(const AwdlBridgeIo &io)
  {
    if (subStep >= 9u) return true;
    WmiWriter w;
    uint32_t n = 0;
    switch (subStep) {
    case 1:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamTxEncapType,
                                 kWmiTxRxNativeWifi);
      break;
    case 2:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamRxDecapType,
                                 kWmiTxRxNativeWifi);
      break;
    case 3:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamNss, chains);
      break;
    case 4:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamDropUnencry, 0u);
      break;
    case 5:
      // Disable beacon-miss kickouts on the peer-to-peer AWDL STA VDEV (ath12k wmi.h max uint8 threshold = 250).
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamBmissCountMax, 250u);
      break;
    case 6:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamBmissFirstBcnt, 250u);
      break;
    case 7:
      n = assocBuildVdevSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, kWmiVdevParamBmissFinalBcnt, 250u);
      break;
    case 8:
      n = assocBuildPowersaveOff(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId);
      break;
    default:
      return true;
    }
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    ++subStep;
    return false;
  }

  // Sends one BSSID peer data setup WMI command per call; returns true once all setup commands are sent.
  bool stepBssPeerDataSetup(const AwdlBridgeIo &io)
  {
    WmiWriter w;
    if (subStep == 0) {
      const uint32_t n = assocBuildPeerSetParam(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid,
                                                kWmiPeerParamDefaultRouting, kDpRxHashEnable | (kDpReoDestRing << 1));
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
      subStep = (reoqDma.va && reoqDma.bytes >= kAwdlReoqBytes) ? 1u : 3u;
      return false;
    }
    const uint32_t slotCount = reoqDma.bytes / kAwdlReoqBytes;
    const uint32_t off = (slotCount ? (reoqSlotIdx % slotCount) : 0u) * kAwdlReoqBytes;
    if (subStep == 1) {
      reoQueueInit(reoqDma.va + off, 0, 1, 0);
      dmaWmb();
      const uint32_t n =
          assocBuildReorderQueueSetup(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid, 0, reoqDma.bus + off, 1);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
      subStep = 2;
      return false;
    }
    if (subStep == 2) {
      reoQueueInit(reoqDma.va + off + kReoQueueQosBytes, kStaNonQosTid, 1, 0);
      dmaWmb();
      const uint32_t n = assocBuildReorderQueueSetup(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, activeBssid,
                                                     kStaNonQosTid, reoqDma.bus + off + kReoQueueQosBytes, 1);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
      if (slotCount) reoqSlotIdx = (reoqSlotIdx + 1u) % slotCount;
      subStep = 3;
      return false;
    }
    return true;
  }

  bool sendVdevStart(const AwdlBridgeIo &io, uint32_t freqMhz, uint8_t ch, uint8_t bwMhz, bool restart)
  {
    VdevStart st;
    st.vdevId = kAwdlVdevId;
    st.freq = freqMhz;
    st.beaconIntervalTu = 100;   // Standard 100 TU cadence so WCN7860 MCC balances vdev 1 alongside en0 (vdev 0)
    st.dtimPeriod = 1;
    st.txStreams = chains;
    st.rxStreams = chains;
    st.maxPowerDbm = 20;         // Conservative 20 dBm FCC/ETSI 2.4/5 GHz cap (WifiAssoc.h VdevStart)
    const bool is5g = freqMhz >= 4900;
    const uint32_t c80 = is5g && bwMhz >= 80 ? awdlCenter80OfChannel(ch) : 0u;
    if (is5g && c80) {
      st.mode = kWmiModeVht80;
      st.centerFreq = c80;
      st.allowHt = true;
      st.allowVht = true;
    } else if (is5g) {
      st.mode = kWmiModeVht20;
      st.centerFreq = freqMhz;
      st.allowHt = true;
      st.allowVht = true;
    } else {
      st.mode = kWmiModeHt20G;
      st.centerFreq = freqMhz;
      st.allowHt = true;
    }
    WmiWriter w;
    const uint32_t n = assocBuildVdevStartEx(w, wmiScratch, sizeof wmiScratch, st, restart);
    return n && io.sendWmi(io.ctx, wmiScratch, n) == 1;
  }

  bool sendPeerAssoc(const AwdlBridgeIo &io, const uint8_t mac[6], uint32_t aid, uint32_t freqMhz, uint8_t ch,
                     uint8_t bwMhz)
  {
    PeerAssoc pa;
    pa.vdevId = kAwdlVdevId;
    macCopy(pa.peer, mac);
    pa.aid = aid;
    pa.listenInterval = kAssocListenInterval;  // Match STA listen interval (WifiAssoc.h)
    pa.capability = kDot11CapShortSlot;
    pa.nss = chains >= 2 ? 2u : 1u;
    pa.qos = true;
    pa.needPtk4Way = false;
    pa.newAssoc = true;
    pa.maxMpdu = 65535u;
    pa.rateCaps = pa.nss >= 2 ? kWmiRcDs : 0u;
    const bool is5g = freqMhz >= 4900;
    static constexpr uint8_t kRates5g[8] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    static constexpr uint8_t kRates2g[8] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x18, 0x30, 0x6c};
    for (unsigned i = 0; i < 8; ++i) pa.legacyRates[i] = is5g ? kRates5g[i] : kRates2g[i];
    pa.legacyRateCount = 8;
    const uint32_t c80 = is5g && bwMhz >= 80 ? awdlCenter80OfChannel(ch) : 0u;
    if (is5g && c80) {
      pa.phyMode = kWmiModeVht80;
      pa.htFlags = kWmiPeerFlagHt | kWmiPeerFlag40 | kWmiPeerFlagVht | kWmiPeerFlag80 | kWmiPeerFlagLdpc |
                   kWmiPeerFlagSpatialMux;
      pa.rateCaps |= kWmiRcHt | kWmiRcCw40 | kWmiRcSgi;
      pa.htCaps = kDot11HtCapLdpc | kDot11HtCap40 | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20 | kDot11HtCapSgi40;
      pa.htRateCount = pa.nss >= 2 ? 16u : 8u;
      for (uint32_t i = 0; i < pa.htRateCount; ++i) pa.htRates[i] = uint8_t(i);
      pa.vht = true;
      pa.vhtCaps = kDot11VhtCapRxLdpc | kDot11VhtCapSgi80 | kDot11VhtCapRxStbc1 | (3u << kDot11VhtCapAmpduShift);
      pa.vhtRxMcs = pa.nss >= 2 ? 0xfffau : 0xfffeu;
      pa.vhtTxMcs = pa.vhtRxMcs;
    } else if (is5g) {
      pa.phyMode = kWmiModeHt20;
      pa.htFlags = kWmiPeerFlagHt | kWmiPeerFlagLdpc | kWmiPeerFlagSpatialMux;
      pa.rateCaps |= kWmiRcHt | kWmiRcSgi;
      pa.htCaps = kDot11HtCapLdpc | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20;
      pa.htRateCount = pa.nss >= 2 ? 16u : 8u;
      for (uint32_t i = 0; i < pa.htRateCount; ++i) pa.htRates[i] = uint8_t(i);
    } else {
      pa.phyMode = kWmiModeHt20G;
      pa.htFlags = kWmiPeerFlagHt | kWmiPeerFlagSpatialMux;
      pa.rateCaps |= kWmiRcHt | kWmiRcSgi;
      pa.htCaps = kDot11HtCapSmPsDisabled | kDot11HtCapSgi20;
      pa.htRateCount = pa.nss >= 2 ? 16u : 8u;
      for (uint32_t i = 0; i < pa.htRateCount; ++i) pa.htRates[i] = uint8_t(i);
    }
    WmiWriter w;
    const uint32_t n = assocBuildPeerAssoc(w, wmiScratch, sizeof wmiScratch, pa);
    return n && io.sendWmi(io.ctx, wmiScratch, n) == 1;
  }

  // WCN7860 firmware strictly allows only the single BSS peer on a WMI_VDEV_TYPE_STA VDEV;
  // creating a second peer triggers a Q6 firmware assert. Reflect peer state directly to Sm8750AirLink.
  bool processPeerCommands(const AwdlBridgeIo &io)
  {
    while (peerCmdCount > 0) {
      const AwdlPeerCmd c = peerCmdQ[peerCmdHead];
      if (!macEquals(c.mac, activeBssid) && io.onPeerState) io.onPeerState(io.ctx, c.mac, c.add);
      peerCmdHead = (peerCmdHead + 1) % kAwdlPeerCmdQueueCap;
      --peerCmdCount;
    }
    return false;
  }

  bool pumpPendingPeerDeletes(const AwdlBridgeIo &io)
  {
    for (uint32_t i = 0; i < WifiPeerTable::kMaxPeers; ++i) {
      if (!peers.readyForDelete(int(i))) continue;
      const uint8_t mac[6] = {peers.slots[i].mac[0], peers.slots[i].mac[1], peers.slots[i].mac[2],
                              peers.slots[i].mac[3], peers.slots[i].mac[4], peers.slots[i].mac[5]};
      WmiWriter w;
      const uint32_t n = assocBuildPeerDelete(w, wmiScratch, sizeof wmiScratch, kAwdlVdevId, mac);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
      peers.beginDelete(int(i));
      if (!macEquals(mac, activeBssid) && io.onPeerState) io.onPeerState(io.ctx, mac, false);
      return true;
    }
    return false;
  }

  int allocActionSlot()
  {
    for (uint32_t i = 0; i < kAwdlActionSlotCount; ++i)
      if (!mgmtSlots[i].busy && mgmtSlots[i].dma.va) return int(i);
    return -1;
  }

  int allocDataSlot()
  {
    for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i)
      if (!mgmtSlots[i].busy && mgmtSlots[i].dma.va) return int(i);
    return -1;
  }

  bool submitMgmtFrame(const AwdlBridgeIo &io, const uint8_t *frame, uint32_t len, uint32_t freqMhz, uint64_t nowMs)
  {
    if (!frame || len < 24 || len > kAwdlMgmtBufBytes) return false;
    const int slot = allocActionSlot();
    if (slot < 0) return false;
    AwdlMgmtSlot &s = mgmtSlots[slot];
    __builtin_memcpy(s.dma.va, frame, len);
    dmaWmb();
    const uint32_t nextSeq = (mgmtDescSeq % kAwdlDescSpan) + 1u;
    const uint32_t descId = kAwdlMgmtDescBase | nextSeq;
    MgmtTx tx;
    tx.vdevId = kAwdlVdevId;
    tx.descId = descId;
    // WMI_MGMT_TX_SEND chanfreq=0 transmits on the VDEV's operating channel (matching WifiSta/ADDBA).
    tx.freq = (freqMhz && freqMhz != activeFreq) ? freqMhz : 0u;
    tx.bus = s.dma.bus;
    tx.frame = s.dma.va;
    tx.bytes = len;
    WmiWriter w;
    const uint32_t n = assocBuildMgmtTx(w, wmiScratch, sizeof wmiScratch, tx);
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    mgmtDescSeq = nextSeq;
    lastMgmtTxLen = len;
    lastMgmtTxFreq = tx.freq;
    s.busy = true;
    s.orphaned = false;
    s.descId = descId;
    s.sentAtMs = nowMs;
    ++mgmtInFlight;
    return true;
  }

  bool submitDataMgmtFrame(const AwdlBridgeIo &io, const uint8_t *frame, uint32_t len, uint64_t nowMs)
  {
    if (!frame || len < 24 || len > kAwdlMgmtBufBytes) return false;
    const int slot = allocDataSlot();
    if (slot < 0) return false;
    AwdlMgmtSlot &s = mgmtSlots[slot];
    __builtin_memcpy(s.dma.va, frame, len);
    dmaWmb();
    const uint32_t nextSeq = (dataDescSeq % kAwdlDescSpan) + 1u;
    const uint32_t descId = kAwdlDataDescBase | nextSeq;
    MgmtTx tx;
    tx.vdevId = kAwdlVdevId;
    tx.descId = descId;
    tx.freq = 0u;
    tx.bus = s.dma.bus;
    tx.frame = s.dma.va;
    tx.bytes = len;
    WmiWriter w;
    const uint32_t n = assocBuildMgmtTx(w, wmiScratch, sizeof wmiScratch, tx);
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    dataDescSeq = nextSeq;
    s.busy = true;
    s.orphaned = false;
    s.retryWait = false;
    s.frameLen = uint16_t(len);
    s.retriesLeft = macIsMulticast(frame + 4) ? 0u : kAwdlDataMaxRetries;
    s.descId = descId;
    s.sentAtMs = nowMs;
    s.retryAtMs = 0;
    ++dataWmiInFlight;
    return true;
  }

  bool resubmitDataSlot(const AwdlBridgeIo &io, uint32_t slotIdx, uint64_t nowMs)
  {
    AwdlMgmtSlot &s = mgmtSlots[slotIdx];
    if (!s.busy || !s.retryWait || !s.dma.va || s.frameLen < 24u || s.frameLen > kAwdlMgmtBufBytes) return false;
    s.dma.va[1] |= 0x08u;  // IEEE 802.11 Frame Control Retry bit
    dmaWmb();
    const uint32_t nextSeq = (dataDescSeq % kAwdlDescSpan) + 1u;
    const uint32_t descId = kAwdlDataDescBase | nextSeq;
    MgmtTx tx;
    tx.vdevId = kAwdlVdevId;
    tx.descId = descId;
    tx.freq = 0u;
    tx.bus = s.dma.bus;
    tx.frame = s.dma.va;
    tx.bytes = s.frameLen;
    WmiWriter w;
    const uint32_t n = assocBuildMgmtTx(w, wmiScratch, sizeof wmiScratch, tx);
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    dataDescSeq = nextSeq;
    s.retryWait = false;
    s.orphaned = false;
    s.descId = descId;
    s.sentAtMs = nowMs;
    s.retryAtMs = 0;
    ++dataWmiInFlight;
    ++txDataRetries;
    return true;
  }

  // Stamp 802.11 SeqCtrl, AWDL PhyTxTime/TargetTxTime, and live SyncParams TLV 0x04 timing fields.
  // Caller commits mgmtSeq = seqNum only after submitMgmtFrame succeeds.
  void stampAwdlActionTiming(uint8_t *frame, uint32_t len, uint16_t seqNum, uint64_t hostUs)
  {
    if (len < 40 || (frame[0] & 0xfcu) != 0xd0u || frame[24] != kAwdlActionCategoryVendor || frame[25] != 0x00u ||
        frame[26] != 0x17u || frame[27] != 0xf2u || frame[28] != kAwdlActionType) {
      return;
    }
    const uint16_t seqCtrl = uint16_t((seqNum & 0x0fffu) << 4);
    frame[22] = uint8_t(seqCtrl & 0xffu);
    frame[23] = uint8_t((seqCtrl >> 8) & 0xffu);
    const uint32_t tsf32 = uint32_t(currentTsfUs(hostUs) & 0xffffffffu);
    for (unsigned b = 0; b < 4; ++b) {
      frame[32 + b] = uint8_t(tsf32 >> (8 * b));
      frame[36 + b] = uint8_t(tsf32 >> (8 * b));
    }
    // If TLV 0x04 (SyncParams, value len >= 39 B) sits at offset 40, phase-lock remainingAwLen and nextAwSeq.
    if (len >= 40u + 0x2au && frame[40] == 0x04u) {
      const uint16_t tlvLen = uint16_t(frame[41]) | (uint16_t(frame[42]) << 8);
      if (tlvLen >= 39u && 40u + 3u + uint32_t(tlvLen) <= len) {
        const uint32_t awUs32 = uint32_t(currentAwUs(hostUs) & 0xffffffffu);
        const uint32_t awNum = awUs32 >> 14;  // 16 TU = 16384 us per AW
        const uint16_t remTu = uint16_t((16384u - (awUs32 & 0x3fffu)) >> 10);
        const uint16_t nextAwSeq = uint16_t((awNum + 1u) & 0xffffu);
        frame[40 + 0x04] = uint8_t(remTu & 0xffu);
        frame[40 + 0x05] = uint8_t((remTu >> 8) & 0xffu);
        frame[40 + 0x12] = uint8_t(remTu & 0xffu);
        frame[40 + 0x13] = uint8_t((remTu >> 8) & 0xffu);
        frame[40 + 0x20] = uint8_t(nextAwSeq & 0xffu);
        frame[40 + 0x21] = uint8_t((nextAwSeq >> 8) & 0xffu);
        if (chanSeqDataActive(hostUs) && activeChannel != 0u && frame[40 + 0x25] == 0u) {
          const uint32_t count = uint32_t(frame[40 + 0x24]) + 1u;
          if (count <= 32u && 40u + 0x2au + count <= len) {
            for (uint32_t i = 0u; i < count; ++i) frame[40 + 0x2au + i] = activeChannel;
          }
        }
      }
    }
  }

  void noteUnicastActivity(uint8_t cycles)
  {
    ++mcc.unicastDataPkts;
    if (cycles > mcc.pendingDataCycles) mcc.pendingDataCycles = cycles;
  }

  void touchUnicastData(uint64_t hostUs)
  {
    if (mcc.unicastDataPkts == mcc.lastDataPkts) return;
    mcc.lastDataPkts = mcc.unicastDataPkts;
    const uint8_t req = mcc.pendingDataCycles ? mcc.pendingDataCycles : 1u;
    if (!chanSeqDataActive(hostUs) || req >= mcc.dataHoldCycles) mcc.dataHoldCycles = req;
    mcc.pendingDataCycles = 0;
    mcc.lastDataHostUs = hostUs;
    mcc.hasDataAw = true;
  }

  bool sendAdaptiveOcs(const AwdlBridgeIo &io, bool enable)
  {
    WmiWriter w;
    const uint32_t n = assocBuildResmgrAdaptiveOcs(w, wmiScratch, sizeof wmiScratch, enable, pdevId);
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    mcc.adaptiveOcsDisabled = !enable; ++mcc.cmdsSent; return true;
  }

  bool sendChanLatency(const AwdlBridgeIo &io, uint32_t freqMhz, uint32_t ms)
  {
    WmiWriter w;
    const uint32_t n = assocBuildResmgrChanLatency(w, wmiScratch, sizeof wmiScratch, freqMhz, ms);
    if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
    mcc.latencyAwdlFreq = ms ? freqMhz : 0u; ++mcc.cmdsSent; return true;
  }

  bool chanSeqSlotActive(uint64_t hostUs) const
  {
    if (!desiredChanSeqTotalSlots || !desiredChanSeqSlotAws || !desiredChanSeqOpMask) return true;
    const uint32_t awNum = uint32_t((currentAwUs(hostUs) >> 14) & 0xffffffffu);
    return ((desiredChanSeqOpMask >> ((awNum / desiredChanSeqSlotAws) % desiredChanSeqTotalSlots)) & 1u) != 0u;
  }

  bool hasPendingTxWork() const
  {
    if (actionCount || dataCount || mgmtInFlight || dataWmiInFlight) return true;
    for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i)
      if (mgmtSlots[i].busy && mgmtSlots[i].retryWait) return true;
    return false;
  }

  bool chanSeqSchedulePaused() const
  {
    return desiredChanSeqTotalSlots != 0u && desiredChanSeqSlotAws != 0u && desiredChanSeqOpMask != 0u &&
           desiredChanSeqAwdlSlots < desiredChanSeqTotalSlots;
  }

  bool stepMccPolicy(const AwdlBridgeIo &io, uint64_t hostUs)
  {
    if (!isCrossChannelMcc()) {
      if (mcc.latencyAwdlFreq) return sendChanLatency(io, mcc.latencyAwdlFreq, 0u);
      mcc.clearApplied();
      return mcc.adaptiveOcsDisabled ? sendAdaptiveOcs(io, true) : false;
    }
    const bool activeSlot = chanSeqDataActive(hostUs) || chanSeqSchedulePaused();
    const uint8_t wantQuota = activeSlot ? uint8_t(kWmiMccMinQuota) : desiredStaQuotaPct();
    if (!wantQuota) return false;
    if (mcc.adaptiveOcsSupported && !mcc.adaptiveOcsDisabled) return sendAdaptiveOcs(io, false);
    if (mcc.appliedStaQuota != wantQuota || mcc.quotaStaFreq != mcc.staFreq || mcc.quotaAwdlFreq != activeFreq) {
      WmiWriter w;
      const uint32_t n = assocBuildResmgrChanTimeQuota(w, wmiScratch, sizeof wmiScratch, mcc.staFreq, wantQuota, activeFreq);
      if (!n || io.sendWmi(io.ctx, wmiScratch, n) != 1) return false;
      mcc.appliedStaQuota = wantQuota; mcc.quotaStaFreq = mcc.staFreq; mcc.quotaAwdlFreq = activeFreq;
      ++mcc.cmdsSent; return true;
    }
    const uint32_t wantLatFreq = activeSlot ? activeFreq : 0u;
    if (mcc.latencyAwdlFreq != wantLatFreq) {
      return mcc.latencyAwdlFreq ? sendChanLatency(io, mcc.latencyAwdlFreq, 0u)
                                 : sendChanLatency(io, wantLatFreq, kWmiMccMinLatencyMs);
    }
    return false;
  }

  bool drainActions(const AwdlBridgeIo &io, uint64_t nowMs, uint64_t hostUs)
  {
    if (actionCount == 0) return false;
    AwdlActionItem &it = actionQ[actionHead];
    const uint16_t nextSeq = uint16_t(mgmtSeq + 1u);
    stampAwdlActionTiming(it.frame, it.length, nextSeq, hostUs);
    if (!submitMgmtFrame(io, it.frame, it.length, it.freqMhz, nowMs)) return false;
    if (!macIsMulticast(it.frame + 4)) noteUnicastActivity(1u);
    mgmtSeq = nextSeq;
    actionHead = (actionHead + 1) % kAwdlActionQueueCap;
    --actionCount;
    return true;
  }

  bool maybeSendMifTemplate(const AwdlBridgeIo &io, uint64_t nowMs, uint64_t hostUs)
  {
    if (!desiredSyncEnabled || mifTemplateLen < 40 || nowMs < nextMifTxMs) return false;
    if (mifTemplateLen > kAwdlMgmtBufBytes || mifTemplateLen > sizeof txScratch) return false;
    __builtin_memcpy(txScratch, mifTemplate, mifTemplateLen);
    macCopy(txScratch + 10, activeSelfMac);
    macCopy(txScratch + 16, activeBssid);
    const uint16_t nextSeq = uint16_t(mgmtSeq + 1u);
    stampAwdlActionTiming(txScratch, mifTemplateLen, nextSeq, hostUs);
    if (!submitMgmtFrame(io, txScratch, mifTemplateLen, activeFreq, nowMs)) return false;
    mgmtSeq = nextSeq;
    nextMifTxMs = nowMs + mifIntervalMs;
    if (nextSyncTxMs <= nowMs) nextSyncTxMs = nowMs + (mifIntervalMs / 2u);
    return true;
  }

  bool maybeSendSyncTemplate(const AwdlBridgeIo &io, uint64_t nowMs, uint64_t hostUs)
  {
    if (!desiredSyncEnabled || syncTemplateLen < 40 || nowMs < nextSyncTxMs) return false;
    if (syncTemplateLen > kAwdlMgmtBufBytes || syncTemplateLen > sizeof txScratch) return false;
    __builtin_memcpy(txScratch, syncTemplate, syncTemplateLen);
    macCopy(txScratch + 10, activeSelfMac);
    macCopy(txScratch + 16, activeBssid);
    const uint16_t nextSeq = uint16_t(mgmtSeq + 1u);
    stampAwdlActionTiming(txScratch, syncTemplateLen, nextSeq, hostUs);
    if (!submitMgmtFrame(io, txScratch, syncTemplateLen, activeFreq, nowMs)) return false;
    mgmtSeq = nextSeq;
    nextSyncTxMs = nowMs + syncIntervalMs;
    return true;
  }

  void drainData(const AwdlBridgeIo &io, uint64_t nowMs, bool wmiUsed)
  {
    // On WMI_VDEV_TYPE_STA, WCN7860 has only the single BSSID peer in AST, so route AWDL Data
    // over the dedicated 6-slot WMI Data TX pool (at most one WMI command per ladder turn).
    if (wmiUsed) return;
    // Prioritize bounded NO_ACK retries due for retransmission before pulling new queued frames.
    for (uint32_t i = kAwdlActionSlotCount; i < kAwdlMgmtBufCount; ++i) {
      if (mgmtSlots[i].busy && mgmtSlots[i].retryWait && nowMs >= mgmtSlots[i].retryAtMs) {
        (void)resubmitDataSlot(io, i, nowMs);
        return;
      }
    }
    if (dataCount == 0) return;
    while (dataCount > 0) {
      const AwdlDataItem &it = dataQ[dataHead];
      const uint16_t nextSeq = uint16_t(dataSeq + 1u);
      const uint32_t flen = awdlBuildNativeWifiData(txScratch, sizeof txScratch, it.dstMac, activeSelfMac, activeBssid,
                                                    nextSeq, it.etherType, it.payload, it.length);
      if (!flen || flen > kAwdlMgmtBufBytes) {
        dataHead = (dataHead + 1) % kAwdlDataQueueCap;
        --dataCount;
        ++stats.tx_data_drop;
        continue;
      }
      if (!submitDataMgmtFrame(io, txScratch, flen, nowMs)) break;
      dataSeq = nextSeq;
      ++stats.tx_data_ok;
      if (!macIsMulticast(it.dstMac)) noteUnicastActivity(uint8_t(kAwdlDataMaxRetries + 1u));
      dataHead = (dataHead + 1) % kAwdlDataQueueCap;
      --dataCount;
      break;
    }
  }
};

}  // namespace sm8750wifi
