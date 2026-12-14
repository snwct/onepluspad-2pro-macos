// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shadow IO80211InfraProtocol for Sm8750AirLinkController.
// Never registers a BSD interface, Skywalk channel, or IORegistry service so
// Sm8750Wifi80211 retains exclusive ownership of en0.
#include "Sm8750AirLinkInfra.h"
#include "Sm8750WifiRadio.h"

namespace {

// Exported non-virtual setter in 26C5035r IO80211Family (sets _ivars->_role).
extern "C" void appleSetInterfaceRole(IO80211SkywalkInterface *iface, unsigned int role)
    __asm__("__ZN23IO80211SkywalkInterface16setInterfaceRoleEj");

constexpr unsigned int kInfraInterfaceRole = 1u;

}  // namespace

OSDefineMetaClassAndStructors(Sm8750AirLinkInfra, IO80211InfraProtocol)

bool Sm8750AirLinkInfra::initShadow(IO80211Controller *controller)
{
  if (!controller) return false;
  if (!IO80211InfraInterface::init()) return false;
  __atomic_store_n(&controller_, controller, __ATOMIC_RELEASE);
  appleSetInterfaceRole(this, kInfraInterfaceRole);
  return true;
}

void Sm8750AirLinkInfra::detachShadow()
{
  __atomic_store_n(&controller_, static_cast<IO80211Controller *>(nullptr), __ATOMIC_RELEASE);
}

void Sm8750AirLinkInfra::free()
{
  detachShadow();
  IO80211InfraInterface::free();
}

void Sm8750AirLinkInfra::postMessage(unsigned int, void *, unsigned long, bool) {}

void Sm8750AirLinkInfra::postMessageOutOfOrder(unsigned int, void *, unsigned long, bool) {}

IO80211LinkState Sm8750AirLinkInfra::linkState()
{
  // Binary-verified 26C5035r IO80211InfraInterface::setLinkStateInternal: 1 = down, 2 = up.
  return static_cast<IO80211LinkState>(getAssocState() ? 2u : 1u);
}

void Sm8750AirLinkInfra::setScanningState(unsigned int, bool, apple80211_scan_data *, int) {}

void Sm8750AirLinkInfra::setDataPathState(bool) {}

IO80211Controller *Sm8750AirLinkInfra::getController()
{
  return __atomic_load_n(&controller_, __ATOMIC_ACQUIRE);
}

IOReturn Sm8750AirLinkInfra::updateLinkParameters(apple80211_interface_availability *)
{
  return kIOReturnSuccess;
}

void Sm8750AirLinkInfra::updateInterfaceCoexRiskPct(unsigned long long) {}

void Sm8750AirLinkInfra::setLQM(unsigned long long) {}

void Sm8750AirLinkInfra::updateLinkStatus() {}

void Sm8750AirLinkInfra::updateLinkStatusGated() {}

bool Sm8750AirLinkInfra::getAssocState()
{
  if (!getController()) return false;
  sm8750_wifi_sta_state sta{};
  return sm8750_wifi_awdl_get_sta_state(&sta) == 0 && sta.associated != 0u;
}

IOReturn Sm8750AirLinkInfra::setMacAddress(mloAddrArray &)
{
  return kIOReturnUnsupported;
}

IOReturn Sm8750AirLinkInfra::getCHANNEL(apple80211_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!getController()) return kIOReturnNotReady;
  sm8750_wifi_sta_state sta{};
  if (sm8750_wifi_awdl_get_sta_state(&sta) != 0) return kIOReturnNotReady;
  return sm8750_airlink::fillInfraChannelData(out, 16u, sta) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkInfra::getOP_MODE(apple80211_opmode_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillOpModeData(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkInfra::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillSupportedChannels(reinterpret_cast<uint8_t *>(out),
                                              sm8750_airlink::kSupportedChannelsMinBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkInfra::getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  return getSUPPORTED_CHANNELS(out);
}

IOReturn Sm8750AirLinkInfra::getHT_CAPABILITY(apple80211_ht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillHtCapability(out, 32u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn Sm8750AirLinkInfra::getVHT_CAPABILITY(apple80211_vht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillVhtCapability(out, 18u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn Sm8750AirLinkInfra::getCHANNELS_INFO(apple80211_channels_info *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillChannelsInfo(reinterpret_cast<uint8_t *>(out),
                                         sm8750_airlink::kChannelsInfoBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkInfra::getCOUNTRY_CHANNELS_INFO(apple80211_channels_info *out)
{
  return getCHANNELS_INFO(out);
}

IOReturn Sm8750AirLinkInfra::getSIB_COEX_STATUS(apple80211_sib_coex_status *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillSibCoexStatus(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

#include "AppleInfraStubsDef26C5035r.inc"
