// SPDX-License-Identifier: BSD-2-Clause-Patent
// Concrete IO80211AWDLProtocol implementation for awdl0 (macOS 27.3 / 26C5035r).
#include "Sm8750AirLinkInterface.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <LogLine.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/kpi_interface.h>
#include <string.h>
#include <sys/kpi_mbuf.h>

namespace {

// 304-byte opaque IOSkywalkEthernetInterface::RegistrationInfo buffer (26C5035r).
struct alignas(8) SkywalkRegistrationInfo {
  uint8_t bytes[0x130];
};
static_assert(sizeof(SkywalkRegistrationInfo) == 0x130u, "26C5035r RegistrationInfo size");

// Verified 26C5035r non-virtual exported symbols from IOSkywalkFamily and IO80211Family.
extern "C" IOReturn appleDeferBSD(IOSkywalkNetworkInterface *, bool)
    __asm__("__ZN25IOSkywalkNetworkInterface14deferBSDAttachEb");
extern "C" void *appleBSDInterface(const IOSkywalkNetworkInterface *)
    __asm__("__ZNK25IOSkywalkNetworkInterface15getBSDInterfaceEv");
extern "C" bool appleInterfaceIsEnabled(IOSkywalkNetworkInterface *)
    __asm__("__ZN25IOSkywalkNetworkInterface9isEnabledEv");
extern "C" IOReturn appleReportLinkStatus(IOSkywalkNetworkInterface *, uint32_t, uint32_t)
    __asm__("__ZN25IOSkywalkNetworkInterface16reportLinkStatusEjj");
extern "C" IOReturn appleReportLinkQuality(IOSkywalkNetworkInterface *, uint32_t)
    __asm__("__ZN25IOSkywalkNetworkInterface17reportLinkQualityEj");
extern "C" bool appleInitRegistration(IOSkywalkEthernetInterface *, SkywalkRegistrationInfo *, uint32_t, size_t)
    __asm__("__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm");
extern "C" IOReturn appleRegisterEthernet(IOSkywalkEthernetInterface *, const SkywalkRegistrationInfo *,
                                          IOSkywalkPacketQueue **, uint32_t,
                                          IOSkywalkPacketBufferPool *, IOSkywalkPacketBufferPool *, uint32_t)
    __asm__("__ZN26IOSkywalkEthernetInterface25registerEthernetInterfaceEPKNS_16RegistrationInfoEPP20IOSkywalkPacketQueuejP25IOSkywalkPacketBufferPoolS7_j");
extern "C" IOReturn appleDeregisterEthernet(IOSkywalkEthernetInterface *, uint32_t)
    __asm__("__ZN26IOSkywalkEthernetInterface27deregisterEthernetInterfaceEj");
extern "C" void appleBpfTapInput(IO80211VirtualInterface *, mbuf_t, unsigned int, void *, unsigned long)
    __asm__("__ZN23IO80211VirtualInterface11bpfTapInputEP6__mbufjPvm");
extern "C" void appleLoadCardCapabilities(IO80211Controller *, IO80211SkywalkInterface *)
    __asm__("__ZN17IO80211Controller20loadCardCapabilitiesEP23IO80211SkywalkInterface");

constexpr uint32_t kIfnetFamilyEthernet = 2u;   // IFNET_FAMILY_ETHERNET
constexpr uint32_t kLqmGood = 100u;             // IFNET_LQM_THRESH_GOOD
// BSD attach/link-state watcher: 100 ms fast tick (matching Sm8750Wifi WifiLink.h settleMs = 100),
// stepping down to 1000 ms (1 s steady-state watchdog).
constexpr uint32_t kBsdPollFastMs = 100u;
constexpr uint32_t kBsdPollSlowMs = 1000u;
// 100 fast ticks x 100 ms = 10 s attach window matching Sm8750Wifi WifiLink.h settleMs x 100.
constexpr uint32_t kFastBsdAttachPolls = 100u;

// Static-lifetime BSD interface name prefix referenced by RegistrationInfo +0x30.
const char kAwdlPrefix[] = "awdl";

constexpr uint32_t kDisableOffloadCaps =
    IFCAP_HWCSUM | IFCAP_TSO | IFCAP_CSUM_PARTIAL | IFCAP_CSUM_ZERO_INVERT;

void configureAwdlIfnet(ifnet_t ifp)
{
  if (!ifp) return;
  if (ifnet_mtu(ifp) != sm8750_airlink::kMaxPayloadBytes) {
    ifnet_set_mtu(ifp, sm8750_airlink::kMaxPayloadBytes);
  }
  // AWDL frames traverse Sm8750Wifi's WMI/Native-WiFi path without hardware TSO or partial
  // checksum offload; clear inherited offload flags (including flags applied when Skywalk
  // netif/flowswitch attaches) so XNU segments at MTU 1500 and computes full software TCP/UDP
  // checksums while preserving IFCAP_CHANNEL_IO.
  if (ifnet_offload(ifp) != 0) {
    ifnet_set_offload(ifp, 0);
  }
  const uint32_t en = ifnet_capabilities_enabled(ifp) & kDisableOffloadCaps;
  if (en != 0u) {
    ifnet_set_capabilities_enabled(ifp, 0u, en);
  }
  const uint32_t sup = ifnet_capabilities_supported(ifp) & kDisableOffloadCaps;
  if (sup != 0u) {
    ifnet_set_capabilities_supported(ifp, 0u, sup);
  }
}

}  // namespace

OSDefineMetaClassAndStructors(Sm8750AirLinkInterface, IO80211AWDLProtocol)

void Sm8750AirLinkInterface::free()
{
  queues_.close();
  releaseRxResources();
  IO80211VirtualInterface::free();
}

// Slots 445/446: expose Skywalk packet pools so IO80211VirtualInterface::allocBpfResources()
// succeeds instead of hitting the stock nullptr default on IO80211SkywalkInterface.
IOSkywalkPacketBufferPool *Sm8750AirLinkInterface::getTxPacketPool()
{
  return queues_.txPool();
}

IOSkywalkPacketBufferPool *Sm8750AirLinkInterface::getRxPacketPool()
{
  return queues_.rxPool();
}

// Slot 492 (PAC 0x11b5): stock IO80211VirtualInterface::peerToPeerConfigureIfnet() only sets MTU
// 1500 when controller->metaCast("AppleBCMWLANCore") succeeds, defaulting all other controllers
// to MTU 1484 (breaking >1484 B IPv6/QUIC AirDrop frames). Force MTU 1500 right after stock init.
void Sm8750AirLinkInterface::configureIfnet()
{
  IO80211VirtualInterface::configureIfnet();
  configureAwdlIfnet(static_cast<ifnet_t>(appleBSDInterface(this)));
}

IOReturn Sm8750AirLinkInterface::failActivate(uint32_t stage, IOReturn status)
{
  erhai_log::logf("Sm8750AirLinkInterface: ", "activate failed at stage %u (0x%x)", stage, unsigned(status));
  setProperty("Sm8750AirLinkStage", stage, 32);
  retire();
  return status;
}

IOReturn Sm8750AirLinkInterface::activate(IOService *controller, IOWorkLoop *loop, const uint8_t macBytes[6])
{
  if (!controller || !controller->metaCast("IO80211Controller") || !loop ||
      !sm8750_airlink::isNonZeroMac(macBytes)) {
    return kIOReturnBadArgument;
  }

  memcpy(mac_.octet, macBytes, sizeof(mac_.octet));
  ether_addr mutableMac = mac_;
  if (!IO80211VirtualInterface::init(reinterpret_cast<IO80211Controller *>(controller),
                                     &mutableMac, sm8750_airlink::kAwdlRole, kAwdlPrefix)) {
    erhai_log::logf("Sm8750AirLinkInterface: ", "activate failed at stage 1 (super::init)");
    return kIOReturnError;
  }

  controller_ = controller;
  setName("Sm8750AirLinkInterface");
  if (!attach(controller)) return failActivate(2u, kIOReturnError);
  attached_ = true;

  const IOReturn deferRc = appleDeferBSD(this, true);
  if (deferRc != kIOReturnSuccess) return failActivate(3u, deferRc);

  SkywalkRegistrationInfo reg{};
  if (!appleInitRegistration(this, &reg, 1u, sizeof(reg))) return failActivate(4u, kIOReturnError);

  uint32_t family = 0u;
  memcpy(&family, reg.bytes + 0x08u, sizeof(family));
  if (family != kIfnetFamilyEthernet) return failActivate(4u, kIOReturnUnsupported);

  // Patch verified 26C5035r RegistrationInfo fields so wifip2pd claims awdl0:
  //   +0x0c subfamily = 3 (IFNET_SUBFAMILY_WIFI)
  //   +0x24/+0x28 active/current media = 0x80 (IFM_IEEE80211 | IFM_AUTO)
  //   +0x30 BSD prefix pointer = "awdl"
  const uint32_t subfamily = sm8750_airlink::kSubfamilyWifi;
  const uint32_t media = sm8750_airlink::kMediaWifiAuto;
  const char *prefixPtr = kAwdlPrefix;
  memcpy(reg.bytes + 0x0cu, &subfamily, sizeof(subfamily));
  memcpy(reg.bytes + 0x24u, &media, sizeof(media));
  memcpy(reg.bytes + 0x28u, &media, sizeof(media));
  memcpy(reg.bytes + 0x30u, &prefixPtr, sizeof(prefixPtr));

  const IOReturn qRc = queues_.open(this, loop, &Sm8750AirLinkInterface::onTxEthernet, this);
  if (qRc != kIOReturnSuccess) return failActivate(5u, qRc);

  IOSkywalkPacketQueue *qs[Sm8750SkywalkQueues::kQueues]{};
  queues_.registrationQueues(qs);
  const IOReturn regRc = appleRegisterEthernet(this, &reg, qs, Sm8750SkywalkQueues::kQueues,
                                               queues_.txPool(), queues_.rxPool(), 0u);
  if (regRc != kIOReturnSuccess) return failActivate(6u, regRc);
  registered_ = true;

  started_ = IO80211VirtualInterface::start(controller);
  if (!started_) return failActivate(7u, kIOReturnNotReady);

  // Populate IO80211Controller->_ivars+0xb38 card capabilities (kCapDualBand / kCapAwdl) before
  // BSD attach so IO80211AWDLPeerManager::configure() validates dual-band AWDL channels.
  appleLoadCardCapabilities(reinterpret_cast<IO80211Controller *>(controller), this);

  ether_addr readback{};
  const IOReturn addrRc = getHardwareAddress(&readback);
  if (addrRc != kIOReturnSuccess || memcmp(&readback, &mac_, sizeof(mac_)) != 0) {
    return failActivate(8u, addrRc != kIOReturnSuccess ? addrRc : kIOReturnIOError);
  }

  setProperty("IOBuiltin", true);

  loop_ = loop;
  loop_->retain();

  rxLock_ = IOLockAlloc();
  // Defer ActionRxRing (~66.4 KiB) until awdl0 queues or AWDL sync become active.
  rxRing_ = nullptr;
  rxWake_ = IOInterruptEventSource::interruptEventSource(this, &Sm8750AirLinkInterface::onRxDrain);
  bsdPollTimer_ = IOTimerEventSource::timerEventSource(this, &Sm8750AirLinkInterface::onBsdPoll);
  if (!rxLock_ || !rxWake_ || !bsdPollTimer_) {
    return failActivate(9u, kIOReturnNoMemory);
  }
  if (loop_->addEventSource(rxWake_) != kIOReturnSuccess) return failActivate(9u, kIOReturnNoMemory);
  rxWakeAdded_ = true;
  if (loop_->addEventSource(bsdPollTimer_) != kIOReturnSuccess) return failActivate(9u, kIOReturnNoMemory);
  bsdPollAdded_ = true;

  sm8750_wifi_awdl_ops ops{};
  ops.version = SM8750_WIFI_AWDL_VERSION;
  ops.radio_state = &Sm8750AirLinkInterface::onRadioState;
  ops.rx_action = &Sm8750AirLinkInterface::onActionRx;
  ops.rx_data = &Sm8750AirLinkInterface::onDataRx;
  ops.channel_changed = &Sm8750AirLinkInterface::onChannelChanged;
  ops.peer_state = &Sm8750AirLinkInterface::onPeerState;
  radioAttached_ = (sm8750_wifi_awdl_attach(&ops, this) == 0);
  if (radioAttached_) pushRadioConfig(true);

  const IOReturn bsdGo = appleDeferBSD(this, false);
  if (bsdGo != kIOReturnSuccess) return failActivate(10u, bsdGo);

  bsdPollTimer_->setTimeoutMS(kBsdPollFastMs);
  registerService();
  publishDiagnostics();
  erhai_log::logf("Sm8750AirLinkInterface: ", "awdl0 activated (radio=%u)", unsigned(radioAttached_));
  return kIOReturnSuccess;
}

bool Sm8750AirLinkInterface::ensureActionRxRing()
{
  if (!rxLock_) return false;
  IOLockLock(rxLock_);
  const bool already = (rxRing_ != nullptr);
  IOLockUnlock(rxLock_);
  if (already) return true;
  auto *fresh = static_cast<sm8750_airlink::ActionRxRing *>(IOMallocZeroData(sizeof(sm8750_airlink::ActionRxRing)));
  if (!fresh) {
    erhai_log::logf("Sm8750AirLinkInterface: ", "failed to allocate ActionRxRing (%zu bytes)",
                    sizeof(sm8750_airlink::ActionRxRing));
    return false;
  }
  IOLockLock(rxLock_);
  if (!rxRing_) {
    rxRing_ = fresh;
    fresh = nullptr;
  }
  IOLockUnlock(rxLock_);
  if (fresh) IOFreeData(fresh, sizeof(*fresh));
  return true;
}

void Sm8750AirLinkInterface::releaseActionRxRing()
{
  sm8750_airlink::ActionRxRing *old = nullptr;
  if (rxLock_) {
    IOLockLock(rxLock_);
    old = rxRing_;
    rxRing_ = nullptr;
    IOLockUnlock(rxLock_);
  } else {
    old = rxRing_;
    rxRing_ = nullptr;
  }
  if (old) IOFreeData(old, sizeof(*old));
}

void Sm8750AirLinkInterface::releaseRxResources()
{
  releaseActionRxRing();
  if (rxLock_) {
    IOLockFree(rxLock_);
    rxLock_ = nullptr;
  }
}

void Sm8750AirLinkInterface::retire()
{
  __atomic_store_n(&retiring_, true, __ATOMIC_RELEASE);

  if (radioAttached_) {
    pushRadioConfig(false);
    // Detach first so Sm8750Wifi's gAwdlCallLock drains all in-flight callbacks (onPeerState/onActionRx/
    // onChannelChanged) and disables VDEV 1 (flushing/deleting all peers) before touching state_.peers.
    sm8750_wifi_awdl_detach(this);
    radioAttached_ = false;
    if (rxLock_) {
      IOLockLock(rxLock_);
      state_.peers.clear();
      IOLockUnlock(rxLock_);
    } else {
      state_.peers.clear();
    }
  }

  if (bsdPollTimer_) {
    bsdPollTimer_->cancelTimeout();
    if (bsdPollAdded_ && loop_) loop_->removeEventSource(bsdPollTimer_);
    bsdPollAdded_ = false;
    bsdPollTimer_->release();
    bsdPollTimer_ = nullptr;
  }
  if (rxWake_) {
    if (rxWakeAdded_ && loop_) loop_->removeEventSource(rxWake_);
    rxWakeAdded_ = false;
    rxWake_->release();
    rxWake_ = nullptr;
  }

  releaseRxResources();
  queues_.quiesce();

  if (started_) {
    IO80211VirtualInterface::stop(controller_);
    started_ = false;
    registered_ = false;
  } else if (registered_) {
    appleDeregisterEthernet(this, 0u);
    registered_ = false;
  }

  queues_.close();

  if (controller_ && controller_->isOpen(this)) controller_->close(this);
  if (attached_ && controller_) {
    detach(controller_);
    attached_ = false;
  }
  if (loop_) {
    loop_->release();
    loop_ = nullptr;
  }
  controller_ = nullptr;
}

// Skywalk TX submission callback (runs on loop_). Must never wedge; return non-zero on drop
// and Sm8750SkywalkQueues::submit() always tail-drops and completes via txDone_.
int Sm8750AirLinkInterface::onTxEthernet(void *context, const uint8_t *frame, uint32_t length)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(context);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !self->radioAttached_ || !__atomic_load_n(&self->radioReady_, __ATOMIC_ACQUIRE)) {
    if (self) __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
    return -1;
  }

  uint8_t dstMac[6]{};
  uint16_t etherType = 0u;
  const uint8_t *payload = nullptr;
  uint32_t payloadLen = 0u;
  if (!sm8750_airlink::parseEthernetTx(frame, length, dstMac, etherType, payload, payloadLen)) {
    __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
    return -1;
  }

  const int rc = sm8750_wifi_awdl_send_data(dstMac, etherType, payload, payloadLen);
  if (rc == 0) {
    __atomic_fetch_add(&self->txDataOk_, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
  }
  return rc;
}

// Sm8750Wifi ladder callbacks: copy/flag and wake workLoop without blocking or re-entering Sm8750Wifi.
void Sm8750AirLinkInterface::onRadioState(void *ctx, int ready, const uint8_t *)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;
  __atomic_store_n(&self->radioReady_, ready != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&self->pendingRadioEvent_, ready ? 2u : 1u, __ATOMIC_RELEASE);
  if (self->rxWake_) self->rxWake_->interruptOccurred(nullptr, nullptr, 0);
}

void Sm8750AirLinkInterface::onActionRx(void *ctx, const sm8750_wifi_awdl_rx_action *meta,
                                       const uint8_t *frame, uint32_t length)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !meta || !frame || !self->rxLock_) {
    return;
  }
  const uint64_t fwTsUs = meta->has_hw_tsf ? meta->rx_tsf : meta->host_ts_us;
  IOLockLock(self->rxLock_);
  const bool pushed =
      self->rxRing_ != nullptr && self->rxRing_->push(frame, length, meta->channel, meta->rssi_dbm, fwTsUs, meta->host_ts_us);
  IOLockUnlock(self->rxLock_);
  if (pushed && self->rxWake_) self->rxWake_->interruptOccurred(nullptr, nullptr, 0);
}

void Sm8750AirLinkInterface::onDataRx(void *ctx, const sm8750_wifi_awdl_rx_data *meta,
                                     const uint8_t *payload, uint32_t length)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !meta || length > sm8750_airlink::kMaxPayloadBytes) {
    if (self) __atomic_fetch_add(&self->rxDataDrop_, 1u, __ATOMIC_RELAXED);
    return;
  }
  if (self->queues_.enqueueRxParts(meta->dst_mac, meta->src_mac, meta->ether_type, payload, length)) {
    __atomic_fetch_add(&self->rxDataOk_, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&self->rxDataDrop_, 1u, __ATOMIC_RELAXED);
  }
}

void Sm8750AirLinkInterface::onChannelChanged(void *ctx, uint32_t, uint8_t channel, uint8_t)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;
  if (channel != 0u) __atomic_store_n(&self->radioChannel_, uint32_t(channel), __ATOMIC_RELEASE);
}

void Sm8750AirLinkInterface::onPeerState(void *ctx, const uint8_t mac[6], int active)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) || !mac || !self->rxLock_) return;
  IOLockLock(self->rxLock_);
  if (active) {
    (void)self->state_.peers.add(mac);
  } else {
    (void)self->state_.peers.remove(mac);
  }
  IOLockUnlock(self->rxLock_);
}

// Runs on loop_: drains radio_state transitions (s2idle recovery) and queued Action RX frames.
void Sm8750AirLinkInterface::onRxDrain(OSObject *owner, IOInterruptEventSource *, int)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(owner);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;

  const uint32_t radioEv = __atomic_exchange_n(&self->pendingRadioEvent_, 0u, __ATOMIC_ACQ_REL);
  if (radioEv == 1u) {
    // Radio went down (e.g. s2idle suspend): clear transient peers and report link down.
    if (self->rxLock_) {
      IOLockLock(self->rxLock_);
      self->state_.peers.clear();
      IOLockUnlock(self->rxLock_);
    }
    if (self->linkReportedUp_) {
      (void)appleReportLinkStatus(self, IFM_AVALID, sm8750_airlink::kMediaWifiAuto);
      self->linkReportedUp_ = false;
    }
    self->publishDiagnostics();
  } else if (radioEv == 2u) {
    // Radio came back up (e.g. s2idle resume): re-push active config and saved PSF/MIF templates.
    if (self->radioAttached_) {
      self->pushRadioConfig(true);
      self->pushSyncFrame();
      self->pushMifFrame();
    }
    self->syncQueuesAndLink();
    self->publishDiagnostics();
  }

  if (!self->rxLock_) return;
  bool drained = false;
  for (;;) {
    IOLockLock(self->rxLock_);
    const bool got = self->rxRing_ != nullptr && self->rxRing_->pop(self->actionRxScratch_);
    IOLockUnlock(self->rxLock_);
    if (!got) break;
    drained = true;

    auto &slot = self->actionRxScratch_;
    // Register newly discovered unicast AWDL peer (<= 8 cap) with Sm8750Wifi.
    const uint8_t *srcMac = slot.actHdr + 0x00u;
    if (self->radioAttached_ && sm8750_airlink::isValidUnicastMac(srcMac) &&
        memcmp(srcMac, self->mac_.octet, 6u) != 0) {
      bool inserted = false;
      IOLockLock(self->rxLock_);
      (void)self->state_.peers.add(srcMac, &inserted);
      IOLockUnlock(self->rxLock_);
      if (inserted) (void)sm8750_wifi_awdl_add_peer(srcMac, 0u);
    }

    mbuf_t m = nullptr;
    unsigned int maxChunks = 2u;
    if (mbuf_allocpacket(MBUF_DONTWAIT, slot.bodyLen, &maxChunks, &m) == 0 && m) {
      if (mbuf_copyback(m, 0, slot.bodyLen, slot.body, MBUF_DONTWAIT) == 0) {
        appleBpfTapInput(self, m, sm8750_airlink::kBpfTapTypeAction, slot.actHdr, sm8750_airlink::kActFrmHdrBytes);
        ++self->rxInjected_;
      } else {
        ++self->rxMbufFail_;
      }
      mbuf_freem(m);
    } else {
      ++self->rxMbufFail_;
    }
  }

  if (drained && (!self->queuesEnabled_ || !self->linkReportedUp_)) {
    self->syncQueuesAndLink();
    self->publishDiagnostics();
  }
}

void Sm8750AirLinkInterface::onBsdPoll(OSObject *owner, IOTimerEventSource *timer)
{
  auto *self = static_cast<Sm8750AirLinkInterface *>(owner);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;

  if (self->bsdUp_) {
    if (self->queues_.hasPendingTransmit()) self->queues_.pokeTransmit();
    self->syncQueuesAndLink();
    self->publishDiagnostics();
    const bool settling = ((!self->queuesEnabled_ || !self->linkReportedUp_) && (++self->linkPolls_ < kFastBsdAttachPolls)) ||
                          self->queues_.hasPendingTransmit();
    timer->setTimeoutMS(settling ? kBsdPollFastMs : kBsdPollSlowMs);
    return;
  }

  ifnet_t foundIfp = nullptr;
  const bool found = (ifnet_find_by_name("awdl0", &foundIfp) == 0 && foundIfp != nullptr);
  const auto stockIfp = static_cast<ifnet_t>(appleBSDInterface(self));
  const bool matches = found && (foundIfp == stockIfp);

  if (matches) {
    self->bsdUp_ = true;
    configureAwdlIfnet(foundIfp);
    ifnet_release(foundIfp);
    self->setProperty("Sm8750AirLinkBSD", "awdl0-attached");
    self->syncQueuesAndLink();
    self->publishDiagnostics();
    timer->setTimeoutMS((!self->queuesEnabled_ || !self->linkReportedUp_) ? kBsdPollFastMs : kBsdPollSlowMs);
    return;
  }
  if (foundIfp) ifnet_release(foundIfp);

  const bool fast = (++self->bsdChecks_ < kFastBsdAttachPolls);
  if (!fast) {
    self->setProperty("Sm8750AirLinkBSD", !stockIfp ? "stock-client-waiting"
                                                   : !found ? "awdl0-not-registered" : "awdl0-object-mismatch");
  }
  (void)timer->setTimeoutMS(fast ? kBsdPollFastMs : kBsdPollSlowMs);
}

void Sm8750AirLinkInterface::syncQueuesAndLink()
{
  if (!bsdUp_ || __atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) return;

  ether_addr hw{};
  if (getHardwareAddress(&hw) == kIOReturnSuccess && sm8750_airlink::isNonZeroMac(hw.octet) &&
      memcmp(&hw, &mac_, sizeof(mac_)) != 0) {
    mac_ = hw;
    pushRadioConfig(true);
    pushSyncFrame();
    pushMifFrame();
  }

  const bool enabled = appleInterfaceIsEnabled(this);
  const bool radioOk = __atomic_load_n(&radioReady_, __ATOMIC_ACQUIRE);

  if (enabled && !queuesEnabled_) {
    if (ensureActionRxRing() && queues_.enableQueues()) {
      queuesEnabled_ = true;
    } else if (!sm8750_airlink::shouldKeepActionRxRing(false, state_.syncEnabled)) {
      releaseActionRxRing();
    }
  } else if (!enabled && queuesEnabled_) {
    queues_.disableQueues();
    queuesEnabled_ = false;
    if (!sm8750_airlink::shouldKeepActionRxRing(queuesEnabled_, state_.syncEnabled)) releaseActionRxRing();
    if (linkReportedUp_) {
      (void)appleReportLinkStatus(this, IFM_AVALID, sm8750_airlink::kMediaWifiAuto);
      linkReportedUp_ = false;
    }
  }

  // Re-check MTU and offload flags after Skywalk netif/flowswitch attach or queue enable;
  // configureAwdlIfnet() is a no-op once MTU=1500 and offload/TSO/CSUM bits are already clear.
  ifnet_t foundIfp = nullptr;
  if (ifnet_find_by_name("awdl0", &foundIfp) == 0 && foundIfp != nullptr) {
    if (foundIfp == static_cast<ifnet_t>(appleBSDInterface(this))) {
      configureAwdlIfnet(foundIfp);
    }
    ifnet_release(foundIfp);
  }

  if (enabled && queuesEnabled_ && radioOk && !linkReportedUp_) {
    const uint32_t link = IFM_AVALID | IFM_ACTIVE;
    if (appleReportLinkStatus(this, link, sm8750_airlink::kMediaWifiAuto) == kIOReturnSuccess) {
      linkReportedUp_ = true;
      (void)appleReportLinkQuality(this, kLqmGood);
    }
  } else if ((!enabled || !queuesEnabled_ || !radioOk) && linkReportedUp_) {
    (void)appleReportLinkStatus(this, IFM_AVALID, sm8750_airlink::kMediaWifiAuto);
    linkReportedUp_ = false;
  }
}

void Sm8750AirLinkInterface::pushRadioConfig(bool active)
{
  if (!radioAttached_) return;
  sm8750_wifi_awdl_config cfg{};
  sm8750_airlink::buildRadioConfig(state_, mac_.octet, active, cfg);
  if (sm8750_wifi_awdl_configure(&cfg) == 0) {
    ++radioCfgPushed_;
  }
}

void Sm8750AirLinkInterface::pushSyncFrame()
{
  if (!radioAttached_ || state_.syncTemplateLen == 0u) return;
  const uint32_t flen = sm8750_airlink::buildAwdlActionFrame(
      state_, mac_.octet, sm8750_airlink::kBroadcastMac, sm8750_airlink::kAwdlSubtypePsf,
      state_.syncTemplate, state_.syncTemplateLen, actionTxScratch_, sizeof(actionTxScratch_));
  if (flen > 0u && sm8750_wifi_awdl_set_sync_template(actionTxScratch_, flen,
                                                     sm8750_airlink::kDefaultPsfIntervalMs) == 0) {
    ++radioTplPushed_;
  }
}

void Sm8750AirLinkInterface::pushMifFrame()
{
  if (!radioAttached_) return;
  if (state_.mifTemplateLen == 0u) {
    (void)sm8750_wifi_awdl_set_mif_template(nullptr, 0u, 0u);
    return;
  }
  const uint32_t flen = sm8750_airlink::buildAwdlActionFrame(
      state_, mac_.octet, state_.mifDstMac, sm8750_airlink::kAwdlSubtypeMif,
      state_.mifTemplate, state_.mifTemplateLen, actionTxScratch_, sizeof(actionTxScratch_));
  if (flen > 0u && sm8750_wifi_awdl_set_mif_template(actionTxScratch_, flen,
                                                    sm8750_airlink::kDefaultPsfIntervalMs) == 0) {
    ++radioMifPushed_;
  }
}

void Sm8750AirLinkInterface::publishDiagnostics()
{
  char ctrlText[160]{};
  if (rxLock_) {
    IOLockLock(rxLock_);
    sm8750_airlink::formatSummary(state_, ctrlText, sizeof(ctrlText));
    IOLockUnlock(rxLock_);
  } else {
    sm8750_airlink::formatSummary(state_, ctrlText, sizeof(ctrlText));
  }
  setProperty("Sm8750AirLinkControl", ctrlText);

  const auto qst = queues_.statistics();
  char dpText[224]{};
  snprintf(dpText, sizeof(dpText),
           "bsd=%u q_en=%u lnk=%u radio=%u rch=%u cfg=%u tpl=%u mif=%u inj=%u mbuf_err=%u tx=%u/%u rx=%u/%u qtx=%u/%u qrx=%u/%u",
           unsigned(bsdUp_), unsigned(queuesEnabled_), unsigned(linkReportedUp_),
           unsigned(radioAttached_ && __atomic_load_n(&radioReady_, __ATOMIC_ACQUIRE)),
           __atomic_load_n(&radioChannel_, __ATOMIC_ACQUIRE),
           radioCfgPushed_, radioTplPushed_, radioMifPushed_, rxInjected_, rxMbufFail_,
           __atomic_load_n(&txDataOk_, __ATOMIC_RELAXED), __atomic_load_n(&txDataDrop_, __ATOMIC_RELAXED),
           __atomic_load_n(&rxDataOk_, __ATOMIC_RELAXED), __atomic_load_n(&rxDataDrop_, __ATOMIC_RELAXED),
           qst.txAccepted, qst.txDropped, qst.rxDelivered, qst.rxDropped);
  setProperty("Sm8750AirLinkDatapath", dpText);
}

// ---------------------------------------------------------------------- Slot 504: setMacAddress
IOReturn Sm8750AirLinkInterface::setMacAddress(ether_addr &addr)
{
  if (!sm8750_airlink::isNonZeroMac(addr.octet)) return kIOReturnBadArgument;
  // Keep IOSkywalkEthernetInterface's stored hardware address aligned so syncQueuesAndLink()
  // does not revert a direct setMacAddress() rotation back to a stale address.
  if (!syncingHwAddr_) {
    ether_addr hw{};
    if (getHardwareAddress(&hw) != kIOReturnSuccess || memcmp(&hw, &addr, sizeof(addr)) != 0) {
      syncingHwAddr_ = true;
      (void)setHardwareAddress(&addr);
      syncingHwAddr_ = false;
    }
  }
  if (memcmp(&addr, &mac_, sizeof(mac_)) == 0) return kIOReturnSuccess;
  mac_ = addr;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

// ---------------------------------------------------- Slots 521-584: IO80211AWDLProtocol pure virtuals
IOReturn Sm8750AirLinkInterface::getSSID(apple80211_ssid_data *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getCHANNEL(apple80211_channel_data *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getBSSID(apple80211_bssid_data *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getSTATE(apple80211_state_data *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::getAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *arg)
{ return sm8750_airlink::handleGetSyncParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *arg)
{ return sm8750_airlink::handleGetSyncEnabled(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(
    apple80211_awdl_extension_state_machine_parameter *arg)
{ return sm8750_airlink::handleGetExtensionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_ELECTION_ID(apple80211_awdl_election_id *arg)
{ return sm8750_airlink::handleGetElectionId(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *arg)
{ return sm8750_airlink::handleGetElectionMetric(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(
    apple80211_awdl_sync_channel_sequence *arg)
{ return sm8750_airlink::handleGetChanSeq(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getPEER_CACHE_MAXIMUM_SIZE(apple80211_peer_cache_maximum_size *arg)
{ return sm8750_airlink::handleGetPeerCacheMaxSize(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *arg)
{ return sm8750_airlink::handleGetMasterChannel(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_SYNC_STATE(apple80211_awdl_sync_state *arg)
{ return sm8750_airlink::handleGetSyncState(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *arg)
{ return sm8750_airlink::handleGetElectionRssiThresholds(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *arg)
{ return sm8750_airlink::handleGetPresenceMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *arg)
{ return sm8750_airlink::handleGetElectionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_DEVICE_CAPABILITIES(apple80211_awdl_device_capabilities *)
{ return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::getAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *arg)
{ return sm8750_airlink::handleGetSecondaryMasterChannel(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *arg)
{ return sm8750_airlink::handleGetAfTxMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_MIN_RATE(apple80211_awdl_min_rate *arg)
{ return sm8750_airlink::handleGetMinRate(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_ENCRYPTION_TYPE(apple80211_encrypt *arg)
{ return sm8750_airlink::handleGetEncryptionType(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getAWDL_DEV_STATS(apple80211_awdl_dev_stats *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::getAWDL_CCA(apple80211_awdl_cca *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::getAWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES(apple80211_awdl_cap *arg)
{ return sm8750_airlink::handleGetSecondaryPayloadCaps(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::getLLW_PARAMS(apple80211_llw_params *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::setSSID(apple80211_ssid_data *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setCHANNEL(apple80211_channel_data *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::setAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *arg)
{ return sm8750_airlink::handleSetSyncParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *arg)
{
  const auto res = sm8750_airlink::applySyncEnabledTransition(
      state_, arg, queuesEnabled_, [this]() { return ensureActionRxRing(); });
  if (res == sm8750_airlink::SyncTransitionResult::BadArg) return kIOReturnBadArgument;
  if (res == sm8750_airlink::SyncTransitionResult::NoMemory) return kIOReturnNoMemory;
  pushRadioConfig(true);
  if (!sm8750_airlink::shouldKeepActionRxRing(queuesEnabled_, state_.syncEnabled)) releaseActionRxRing();
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(
    apple80211_awdl_extension_state_machine_parameter *arg)
{ return sm8750_airlink::handleSetExtensionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_ELECTION_ID(apple80211_awdl_election_id *arg)
{
  if (!sm8750_airlink::handleSetElectionId(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_BSSID(apple80211_awdl_bssid *arg)
{
  if (!sm8750_airlink::handleSetBssid(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *arg)
{
  if (!sm8750_airlink::handleSetElectionMetric(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(
    apple80211_awdl_sync_channel_sequence *arg)
{
  const uint32_t prevCh = sm8750_airlink::selectOperatingChannel(state_);
  if (!sm8750_airlink::handleSetChanSeq(state_, arg)) return kIOReturnBadArgument;
  const uint32_t nextCh = sm8750_airlink::selectOperatingChannel(state_);
  pushSyncFrame();
  pushMifFrame();
  if (nextCh != prevCh) {
    pushRadioConfig(true);
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *arg)
{
  if (!sm8750_airlink::handleSetMasterChannel(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_SYNC_STATE(apple80211_awdl_sync_state *arg)
{
  if (!sm8750_airlink::handleSetSyncState(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *arg)
{ return sm8750_airlink::handleSetElectionRssiThresholds(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *arg)
{
  if (!sm8750_airlink::handleSetPresenceMode(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setPEER_CACHE_CONTROL(apple80211_peer_cache_control *arg)
{ return sm8750_airlink::handleSetPeerCacheControl(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_OOB_REQUEST(apple80211_awdl_oob_request *arg)
{
  uint8_t dstMac[6]{};
  const uint8_t *payload = nullptr;
  uint16_t payloadLen = 0u;
  if (!sm8750_airlink::handleSetOobRequest(state_, arg, dstMac, payload, payloadLen)) {
    return kIOReturnBadArgument;
  }
  if (radioAttached_) {
    const uint32_t flen = sm8750_airlink::buildAwdlActionFrame(
        state_, mac_.octet, dstMac, sm8750_airlink::kAwdlSubtypeMif,
        payload, payloadLen, actionTxScratch_, sizeof(actionTxScratch_));
    if (flen > 0u) {
      const uint32_t freqMhz = sm8750_airlink::channelToFreqMhz(sm8750_airlink::selectOperatingChannel(state_));
      (void)sm8750_wifi_awdl_send_action(actionTxScratch_, flen, freqMhz);
    }
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_SYNC_FRAME_TEMPLATE(apple80211_awdl_sync_frame_template *arg)
{
  if (!sm8750_airlink::handleSetSyncFrameTemplate(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *arg)
{
  if (!sm8750_airlink::handleSetElectionParams(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_PEER_TRAFFIC_REGISTRATION(apple80211_awdl_peer_traffic_registration *arg)
{ return sm8750_airlink::handleSetPeerTrafficReg(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *arg)
{
  if (!sm8750_airlink::handleSetSecondaryMasterChannel(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *arg)
{ return sm8750_airlink::handleSetAfTxMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_MIN_RATE(apple80211_awdl_min_rate *arg)
{ return sm8750_airlink::handleSetMinRate(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_ENCRYPTION_KEYS(apple80211_key *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::setAWDL_ENCRYPTION_TYPE(apple80211_encrypt *arg)
{ return sm8750_airlink::handleSetEncryptionType(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_OOB_AUTO_REQUEST(apple80211_awdl_oob_request *arg)
{
  if (!sm8750_airlink::handleSetOobAutoRequest(state_, arg)) return kIOReturnBadArgument;
  pushMifFrame();
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkInterface::setAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::setAWDL_AWDL_ADVERTISERS(awdl_peer_advert_add *arg)
{ return sm8750_airlink::handleSetAwdlAdvertisers(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setAWDL_DFSP_UCSA_CONFIG(apple80211_awdl_dfsp_ucsa_config *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setCOMPANION_SKYWALK_IF_CREATE(apple80211_companion_skywalk_if_create *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setAWDL_OOB_SEC_PAYLOAD_REQUEST(apple80211_awdl_af_sec_payload_request *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setLLW_PARAMS(apple80211_llw_params *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setTX_RATE(apple80211_tx_rate *) { return kIOReturnUnsupported; }

IOReturn Sm8750AirLinkInterface::setP2P_COEX_PROTECTION(apple80211_p2p_coex_protection *arg)
{ return sm8750_airlink::handleSetP2pCoexProtection(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setPSF_DWELL(apple80211_awdl_psf_dwell_params *arg)
{ return sm8750_airlink::handleSetPsfDwell(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn Sm8750AirLinkInterface::setAWDL_CONFIG(apple80211_awdl_config_request *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setAWDL_RTG_PEER_STATS_CONFIG(apple80211_rtg_peer_stats_cfg *) { return kIOReturnUnsupported; }
IOReturn Sm8750AirLinkInterface::setAGGRESSIVE_EDCA(apple80211_aggressive_edca *) { return kIOReturnUnsupported; }
