// SPDX-License-Identifier: BSD-2-Clause-Patent
// The apple80211 requests (docs/drivers/wifi-menu.md section 5, milestones M1/M2): the BSD ioctls SIOCSA80211 / SIOCGA80211 that
// airportd and IO80211.framework send to a Wi-Fi interface (private/host-checks/20261114-io80211/REPORT.md section 2: the 40-byte
// request, the 27.3 request numbers), their answers' layouts and the handler that answers from Sm8750Wifi's own state: the
// identity, power, channels, scan list, and (when sheng bit 0x100 is enabled) the supplicant association snapshot. Portable:
// no kernel header; the kext (Sm8750Wifi80211.h) gives it copyin/copyout, a scratch buffer and its
// lock, and does what the answer asks for (events, the scan's completion). Host tests: tests/apple80211_host.cpp.
//
// Prior art: UniXNU-sheng package/WifiNet.cpp (our own organisation's, BSD-2-Clause-Patent, UPSTREAM), a raw SIOC[SG]A80211
// binding for iPadOS 24A446's wifid. Its layouts are used here where the 27.3 host analysis agrees and marked where it does not
// say (each struct below says which). Nothing of OpenIntelWireless (GPL) is used.
#pragma once
#include <stdint.h>
#include "WifiHw.h"   // kScanEntriesMax, kSsidMax
#include "WifiAssocSnapshot.h"
#include "WifiProfile.h"

namespace sm8750wifi {
namespace a80211 {

// ---------------------------------------------------------------------------------------------------------- the transport
// _IOW('i', 200, struct apple80211req) and _IOWR('i', 201, ...): 27.3 confirmed (REPORT.md 2.1).
constexpr unsigned long kSiocSA80211 = 0x802869c8UL;
constexpr unsigned long kSiocGA80211 = 0xc02869c9UL;

// The request as the ioctl carries it (64-bit user space): 27.3 confirmed, 40 bytes.
struct Req {
  char name[16];      // the BSD interface ("en2")
  int32_t type;       // the request number below
  int32_t value;      // a small value in or out (some gets answer here when no buffer is given)
  uint32_t length;    // the buffer's length (some answers set it to the length they have)
  uint32_t pad;
  uint64_t data;      // the user-space buffer
};
static_assert(sizeof(Req) == 40, "apple80211req is 40 bytes");
static_assert(__builtin_offsetof(Req, type) == 16 && __builtin_offsetof(Req, value) == 20 &&
              __builtin_offsetof(Req, length) == 24 && __builtin_offsetof(Req, data) == 32, "apple80211req's fields");

// ------------------------------------------------------------------------------------------ the request numbers (27.3)
// Decoded from 27.3's own name table (REPORT.md 2.2); 7, 8, 28, 29, 54 are from sheng's set (unchanged numbers, not re-read).
enum : int32_t {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10,
  kScanResult = 11, kCardCapabilities = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19,
  kAssociate = 20, kAssociateResult = 21, kDisassociate = 22, kStatusDevName = 23, kSupportedChannels = 27, kLocale = 28,
  kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kRsnIe = 46, kCountryCode = 51, kRadioInfo = 54,
  kGuardInterval = 55, kMcs = 57, kRsnConf = 77,
  kPmkCache = 83, kScanReqMultiple = 86, kScanCacheClear = 90, kVirtualIfCreate = 94, kVirtualIfRole = 96, kCurrentNetwork = 103, kLinkChangedEventData = 156, kOffloadRsn = 177, kChannelsInfo = 207,
  kHwSupportedChannels = 254, kNss = 353, kScanControl = 360, kCurPmk = 376, kRsnXe = 457, kInfraEnumerated = 512, kHeCapability = 570,
  kSuspendInterface = 606, kAggressiveEdca = 607,
};

// The name of a request for the log (the 27.3 names of the ones above; "?" for the rest, which the log gives by number).
inline const char *requestName(int32_t type)
{
  switch (type) {
  case kSsid: return "SSID";
  case kAuthType: return "AUTH_TYPE";
  case kCipherKey: return "CIPHER_KEY";
  case kChannel: return "CHANNEL";
  case kPowerSave: return "POWERSAVE";
  case kTxPower: return "TXPOWER";
  case kRate: return "RATE";
  case kBssid: return "BSSID";
  case kScanReq: return "SCAN_REQ";
  case kScanResult: return "SCAN_RESULT";
  case kCardCapabilities: return "CARD_CAPABILITIES";
  case kState: return "STATE";
  case kPhyMode: return "PHY_MODE";
  case kOpMode: return "OP_MODE";
  case kRssi: return "RSSI";
  case kNoise: return "NOISE";
  case kPower: return "POWER";
  case kAssociate: return "ASSOCIATE";
  case kAssociateResult: return "ASSOCIATE_RESULT";
  case kDisassociate: return "DISASSOCIATE";
  case kStatusDevName: return "STATUS_DEV_NAME";
  case kSupportedChannels: return "SUPPORTED_CHANNELS";
  case kLocale: return "LOCALE";
  case kDeauth: return "DEAUTH";
  case kDriverVersion: return "DRIVER_VERSION";
  case kHardwareVersion: return "HARDWARE_VERSION";
  case kRsnIe: return "RSN_IE";
  case kCountryCode: return "COUNTRY_CODE";
  case kRadioInfo: return "RADIO_INFO";
  case kGuardInterval: return "GUARD_INTERVAL";
  case kMcs: return "MCS";
  case kRsnConf: return "RSN_CONF";
  case kPmkCache: return "PMK_CACHE";
  case kScanReqMultiple: return "SCAN_REQ_MULTIPLE";
  case kScanCacheClear: return "SCANCACHE_CLEAR";
  case kVirtualIfCreate: return "VIRTUAL_IF_CREATE";
  case kVirtualIfRole: return "VIRTUAL_IF_ROLE";
  case kCurrentNetwork: return "CURRENT_NETWORK";
  case kLinkChangedEventData: return "LINK_CHANGED_EVENT_DATA";
  case kOffloadRsn: return "OFFLOAD_RSN";
  case kChannelsInfo: return "CHANNELS_INFO";
  case kHwSupportedChannels: return "HW_SUPPORTED_CHANNELS";
  case kNss: return "NSS";
  case kScanControl: return "SCAN_CONTROL";
  case kCurPmk: return "CUR_PMK";
  case kRsnXe: return "RSN_XE";
  case kInfraEnumerated: return "INFRA_ENUMERATED";
  case kHeCapability: return "HE_CAPABILITY";
  case kSuspendInterface: return "SUSPEND_INTERFACE";
  case kAggressiveEdca: return "AGGRESSIVE_EDCA";
  default: return "?";
  }
}

// --------------------------------------------------------------------------------- events (kernel events, class 6 / subclass 1)
// Vendor Apple, class KEV_IEEE80211_CLASS (6), subclass 1, the data: the interface's name (16 bytes) and then the payload.
// The codes are sheng's and AirportItlwm's historical ones (REPORT.md section 4: "prior-art evidence to test", not re-decoded).
constexpr uint32_t kEventClass = 6, kEventSubclass = 1;
// This transport posts BSD kernel events, not the IO80211 internal event
// ordinal table. In 27.3 airportd's BSD callback, 11 is COUNTRY_CODE_CHANGED
// (which clears the scan cache); 15 is SCAN_CACHE_UPDATED. The synchronous
// scan/association paths also drain GET11 and poll GET21, respectively.
enum : uint32_t {
  kEvPowerChanged = 1,
  kEvSsidChanged = 2,
  kEvBssidChanged = 3,
  kEvLinkChanged = 4,
  kEvAssocDone = 9,
  kEvScanDone = 10,
  kEvCountryCodeChanged = 11,
  kEvScanCacheUpdated = 15,
  kEvDriverAvailable = 55,
};

// The interface's link quality metric (XNU IFNET_LQM_THRESH_*). configd publishes it as the interface's LinkQuality, and apsd
// does not use an interface whose quality is off. Off while the link is not authorized, as IOEthernetInterface reports a link
// down (IONetworkingFamily IOEthernetInterface::inputEvent, which leaves 802.11 media to the Wi-Fi family). -75 dBm is where
// macOS starts to roam (Apple, "Wi-Fi roaming support in Apple devices"); -82 dBm is 802.11's minimum sensitivity at MCS 0 in
// 20 MHz. Abort (10) is never reported: the kernel drops TCP connections on it.
enum : int32_t { kLqmOff = -2, kLqmMinimallyViable = 20, kLqmPoor = 50, kLqmGood = 100 };
inline int32_t linkQuality(bool authorized, int32_t rssiDbm)
{
  if (!authorized) return kLqmOff;
  if (!rssiDbm || rssiDbm >= -75) return kLqmGood;
  return rssiDbm >= -82 ? kLqmPoor : kLqmMinimallyViable;
}

// Link-changed event4 and GET156: 27.3 airportd/CoreWiFi consume the same 32 bytes.
struct LinkEvent {
  uint8_t down, unused0[3];
  int32_t rssi;
  uint16_t snr, noise;
  uint8_t unused1[4];
  uint8_t involuntary, unused2[3];
  uint32_t reason, subreason;
  uint8_t unused3[4];
};
static_assert(sizeof(LinkEvent) == 32 && __builtin_offsetof(LinkEvent, involuntary) == 0x10 &&
              __builtin_offsetof(LinkEvent, reason) == 0x14 && __builtin_offsetof(LinkEvent, subreason) == 0x18,
              "27.3 link event layout");

constexpr uint32_t kBsdEventHeaderSize = 24, kBsdEventNameSize = 16;
constexpr uint32_t kBsdEventMaxSize = 288; // MLEN in the pinned 27.3 kernel
constexpr uint32_t kBsdScanDoneStatus[] = {1, 0}; // diagnostic {version, status}
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(LinkEvent) <= kBsdEventMaxSize, "link kernel event fits");
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(kBsdScanDoneStatus) <= kBsdEventMaxSize, "scan kernel event fits");

struct BsdEventPayload {
  const void *data;
  uint32_t size;
};

// Power/SSID/BSSID are change notices and their values come from GETs.
// Keep ASSOC_DONE in the BSD sequence as a notice. 27.3 airportd's BSD
// callback has no event-9 payload parser and reads the join result via GET21.
struct Power {
  uint32_t version, radios, state[4];
};
static_assert(sizeof(Power) == 24, "power");

// DRIVER_AVAILABLE (BSD event 55). 27.3 airportd's _bsd_80211_event_callback (0x1000723f0) reads the u32 at +8 as `available` (flags at
// +4, reason at +0x10, subreason at +0x14) into its device node's isDriverAvailable byte; __allowAutoJoinWithTrigger refuses every
// auto-join ("driver not available", DriverUnavailable) while it is 0, and a node found through interfaceAdded starts at 0 (owner
// R4, LOCATIOND-AIRPORTD-R4.md). Apple's family posts a 0xf8-byte record; flags stay 0 so no trap/minidump fields are parsed.
struct DriverAvailability {
  uint32_t version, flags, available, unused0, reason, subreason;
  uint8_t unused1[0xf8 - 24];
};
static_assert(sizeof(DriverAvailability) == 0xf8 && __builtin_offsetof(DriverAvailability, available) == 8 &&
              __builtin_offsetof(DriverAvailability, reason) == 0x10 && __builtin_offsetof(DriverAvailability, subreason) == 0x14,
              "27.3 driver availability layout");
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(DriverAvailability) <= kBsdEventMaxSize,
              "driver availability kernel event fits");

inline BsdEventPayload bsdEventPayload(uint32_t code, const LinkEvent &link, bool scanStatus, const Power *power = nullptr,
                                       const DriverAvailability *availability = nullptr)
{
  if (code == kEvLinkChanged) return {&link, sizeof link};
  // POWER_CHANGED keeps the power structure the POWER get answers (24 bytes, well inside the BSD limit). (The v13.1b boot helper's
  // stall once blamed on its absence was the locationd wait: LOCATIOND-SSID.md.)
  if (code == kEvPowerChanged && power) return {power, sizeof *power};
  if (code == kEvDriverAvailable && availability) return {availability, sizeof *availability};
  if (code == kEvScanDone && scanStatus) return {kBsdScanDoneStatus, sizeof kBsdScanDoneStatus};
  return {nullptr, 0};
}

// SET 20 carries one of two fixed association records.  The field meanings and offsets are
// confirmed by the 27.3 Apple80211Associate2 parser and by the Pad 6 Pro binding (PAD6P0125;
// SHENG-JOIN): the modern record has 32-bit authentication/key fields and moves the network
// prefix from 0x0c to 0x10.  The trailing bytes are opaque to us and are deliberately zeroed.
struct AssociateParameters {
  uint32_t ssid_length;
  uint8_t ssid[32];
  uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher;
  uint16_t key_flags, key_index;
  uint8_t key[64];
};
struct AssociateRequestLegacy {
  uint32_t version;
  uint16_t mode, auth_lower, auth_upper, unused;
  AssociateParameters network;
  uint8_t rest[0x250 - 0x88];
};
struct AssociateRequest27 {
  uint32_t version;
  uint16_t mode, unused;
  uint32_t auth_lower, auth_upper;
  AssociateParameters network;
  uint8_t rest[0x290 - 0x8c];
};
static_assert(sizeof(AssociateParameters) == 0x7c && offsetof(AssociateParameters, key) == 0x3c,
              "association network prefix");
static_assert(sizeof(AssociateRequestLegacy) == 592 && offsetof(AssociateRequestLegacy, network) == 0x0c,
              "legacy association layout");
static_assert(sizeof(AssociateRequest27) == 656 && offsetof(AssociateRequest27, network) == 0x10,
              "modern association layout");

enum : uint32_t {
  kAssociateProblemNone = 0,
  kAssociateProblemLayout,
  kAssociateProblemVersion,
  kAssociateProblemAuth,
  kAssociateProblemSsid,
  kAssociateProblemKeyLength,
  kAssociateProblemCipher,
  kAssociateProblemProfile,
};

inline const char *associateProblemName(uint32_t problem)
{
  switch (problem) {
  case kAssociateProblemLayout: return "unsupported association layout";
  case kAssociateProblemVersion: return "association version is not 1";
  case kAssociateProblemAuth: return "authentication selector/flags are inconsistent";
  case kAssociateProblemSsid: return "network name length is not 1 to 32 bytes";
  case kAssociateProblemKeyLength: return "credential length is out of range";
  case kAssociateProblemCipher: return "credential cipher/length is not supported";
  case kAssociateProblemProfile: return "the association did not form a usable join profile";
  default: return "unknown association refusal";
  }
}

// ------------------------------------------------------------------------------------------------------------- the values
enum : uint32_t { kStateInit = 0, kStateScan = 1, kStateAuth = 2, kStateAssoc = 3, kStateRun = 4 };
constexpr uint32_t kOpModeStation = 1;
// PHY modes (bit masks from 27.3 IO80211LinkQualityMonitor::getPhyModeIndex): auto, 11a, 11b, 11g, 11n, 11ac, 11ax.
enum : uint32_t { kPhyAuto = 0x1, kPhy11a = 0x2, kPhy11b = 0x4, kPhy11g = 0x8, kPhy11n = 0x10, kPhy11ac = 0x80, kPhy11ax = 0x100 };
constexpr uint32_t kPhySupported = kPhyAuto | kPhy11a | kPhy11b | kPhy11g | kPhy11n | kPhy11ac | kPhy11ax;
// Channel flags (27.3 ChanSpecConvToApple80211Channel): width, band, 40 MHz extension direction, and active scan bit.
enum : uint32_t {
  kChan20MHz = 0x2, kChan40MHz = 0x4, kChan2GHz = 0x8, kChan5GHz = 0x10,
  kChanActive = 0x80, kChanExtAbv = 0x200, kChan80MHz = 0x400, kChan160MHz = 0x800,
};
// Card capabilities, the bit numbers of the bitmap: AES, AES-CCM, power management, short slot, short preamble, WPA2, short
// guard interval at 20 MHz, TSN — sheng's set (what this station does: WPA2-PSK with CCMP, power save, 11n). 27.3 (host analysis
// 2026-11-14, docs/drivers/wifi-menu.md section 5.2): a raw 23-byte bitmap from offset 0, no version word, asked by
// the bind (the only sanity request of the ioctl path: any error fails the bind). The scan's two (27.3 IO80211 Apple80211Scan,
// which keeps the bitmap at its handle + 0x58):
//   22: SCAN_REQ_MULTIPLE (a scan naming a list of networks, what airportd's auto-join sends for a saved hidden network) is
//       sent; without it such a scan, unless it asks for the held results, fails with -3903 before it reaches the driver
//       (0x1c4641c5c: ldrb [handle + 0x5a], tbz bit 6);
//   46: the end of a live scan is this driver's SCAN_DONE event (10): the framework sends the request, waits for the event
//       (20 s at most, 0x1c4641f3c) and then reads the results; without it, it reads them the moment the request returns
//       (0x1c4641f0c: ldrb [handle + 0x5d], tbnz bit 6; else "No scan done event monitored for live scan").
// Bit 73 is not set: it would keep a named scan in SCAN_REQ (0x1c4641bb0: [handle + 0x61] bit 1).
// Apple80211Associate2 also consumes these bytes directly.  Its RSN/TKIP branch at
// 0x1c4648bf8 tests handle[0x58] bit 1 and returns -3903 at 0x1c4648c00 when that
// bit is absent.  The WPA fallback at 0x1c4647bec tests handle[0x59] bit 5; bit 6
// of that byte is the existing WPA2 gate.  Keep all three advertised for the
// mixed WPA/WPA2 networks accepted by the native supplicant.
constexpr uint8_t kCapTkip = 1;  // RSN group cipher 2 (TKIP), confirmed in Associate2.
constexpr uint8_t kCapWpa = 13;   // WPA fallback gate, inferred from handle+0x59 bit 5.
constexpr uint8_t kCapWpa2 = 14;  // RSN/WPA2 gate, confirmed from handle+0x59 bit 6.
constexpr uint8_t kCapNamedScan = 22, kCapDualBand = 29, kCapAwdl = 32, kCapScanDoneEvent = 46;
// 27.3 IO80211 / airportd WPA3-Personal + PMF capability bits:
//   48 (handle+0x5e bit 0): MFP/PMF (_getMFPCaps and Apple80211Associate2 test bit 48 or 52).
//   75 (handle+0x61 bit 3): WPA3-SAE (airportd __allowJoinCandidate:trigger:reply:, IO80211 Apple80211IsAuthSelAllowed
//       and Apple80211Associate2). Keep bits 33 (FT), 76 (GCMP), 96 (OWE), 105/107/109, 140/141, 160 clear.
constexpr uint8_t kCapMfp = 48;
constexpr uint8_t kCapWpa3Sae = 75;
constexpr uint8_t kCapBits[] = {kCapTkip, 2, 3, 6, 9, 10, kCapWpa, kCapWpa2, 17, 19, kCapNamedScan,
                                kCapDualBand, kCapScanDoneEvent, kCapMfp, kCapWpa3Sae};
constexpr uint32_t kCapBytes = 23;
constexpr int kErrPowerOff = 82;      // EPWROFF on Darwin: "device power is off"
constexpr int kErrNotAssociated = 2;  // ENOENT (sheng's answer for what needs an association)
// EIO after the last scan result (sheng's; the cursor starts again). 27.3's synchronous scan ends its result loop well only on a
// get that returns exactly 5: whether the ioctl path hands it errno (then this works) or ioctl()'s -1 (then a scan over ioctls
// always fails and only a user client can end it) was not settled on the host: the M1 boot's first question
// (docs/drivers/wifi-menu.md section 5.7).
constexpr int kErrEndOfResults = 5;
constexpr int kErrUnsupported = 102;  // EOPNOTSUPP on Darwin
constexpr int kErrInval = 22, kErrFault = 14;
constexpr int kErrAccess = 13;        // EACCES, IO80211's answer to a caller without the Wi-Fi entitlement

// ---------------------------------------------------------------------------------------------------------- who may ask
// The Wi-Fi entitlement of IO80211Family 1200.13.1 (the pinned collection): IO80211APIUserClient::initWithTask refuses a task
// without it (checkEntitlement: copyClientEntitlement is true), and over the ioctls setCountryCode answers EACCES to a caller
// without it (isCallingProcessEntitled; the kernel's own process counts as entitled). airportd, ControlCenter (the menu
// bar's Wi-Fi), sharingd, configd, wifip2pd, wifivelocityd and wifianalyticsd of the pinned system hold it; System Settings
// and networksetup do not and go through airportd. The family's other ioctl sets check nothing; here every set is the
// entitled callers' and root's (this tablet's own root daemons, which sign without entitlements), so a process that is
// neither cannot turn the radio off or join, and the regulatory country stays the entitled callers' alone. Gets stay open
// to every caller, as the family's are.
constexpr const char *kWlanEntitlement = "com.apple.wlan.authentication";
struct Caller {
  bool kernel = false, entitled = false, administrator = false;
};
inline bool mayOpenClient(const Caller &c) { return c.entitled; }
inline int mayRequest(const Caller &c, bool set, int32_t type)
{
  if (!set || c.kernel || c.entitled) return 0;
  return type != kCountryCode && c.administrator ? 0 : kErrAccess;
}

// ---------------------------------------------------------------------------------------------------------- the layouts
struct Channel {
  uint32_t version, channel, flags;
};
struct ChannelAnswer {
  uint32_t version;
  Channel channel;
};
static_assert(sizeof(ChannelAnswer) == 16, "channel answer");
static_assert(sizeof(Channel) == 12, "channel");

// {version, count, channels}: 4824 bytes on 27.3 (count at 4, entries from 8, stride 12; user space does not bound the count:
// at most 401), as sheng's 24A446 list. Only the entries we have are written.
constexpr uint32_t kChannelsMax = 64;
struct ChannelList {
  uint32_t version, count;
  Channel list[kChannelsMax];
};
static_assert(sizeof(ChannelList) == 8 + 12 * kChannelsMax, "channel list");

// IO80211's CHANNELS_INFO reply is an out-of-line 0x2720-byte SoA record on 27.3.
// Header: u32 version=1 at +0x00, u16 count at +0x0c, u16 chanSpec[400] at +0x0e,
// followed by six u8[400] (0x190-byte) arrays (channel, indoor, DFS, passive, 40MHz, 80MHz)
// and u32 chanBitmap[400] at +0x12d0.
constexpr uint32_t kChannelsInfoBytes = 0x2720;
constexpr uint32_t kChannelsInfoCountAt = 0x0c;
constexpr uint32_t kChannelsInfoSpecAt = 0x0e;
constexpr uint32_t kChannelsInfoChannelAt = 0x32e;
constexpr uint32_t kChannelsInfoIndoorAt = 0x4be;
constexpr uint32_t kChannelsInfoDfsAt = 0x64e;
constexpr uint32_t kChannelsInfoPassiveAt = 0x7de;
constexpr uint32_t kChannelsInfo40At = 0x96e;
constexpr uint32_t kChannelsInfo80At = 0xafe;
constexpr uint32_t kChannelsInfoBitmapAt = 0x12d0;
constexpr uint32_t kChannelsInfoMax = 0x190;
static_assert(SM8750_WIFI_REG_CHANNELS_MAX <= kChannelsMax && SM8750_WIFI_REG_CHANNELS_MAX <= kChannelsInfoMax,
              "regulatory channel snapshot fits Apple80211 channel tables");
// VIRTUAL_IF_CREATE (IOC 94): 32 bytes {u32 version (0 or 1), u8 mac[6], u16 rsv, u32 role (6=AWDL), char name[16]}.
constexpr uint32_t kVirtualIfCreateBytes = 32;
constexpr uint32_t kVirtualIfRoleAwdl = 6;

constexpr uint16_t kChannelFreqs[] = {2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
                                      5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825};
constexpr uint32_t kChannelCount = sizeof(kChannelFreqs) / sizeof(kChannelFreqs[0]);

// A scan result's head: the fields to the elements are sheng's 24A446 layout, which 27.3 keeps (the element length at 0x8a, preset
// by user space to its capacity, the elements at 0x8c). 27.3's record is 2280 bytes: 2048 bytes of elements, then fields from
// 0x88c (a request identifier user space puts there itself, a timestamp, an RSN priority, the AP's PHY mode, MLO flags). The
// The caller pre-fills the complete 27.3 record (including its tail) before each get.  Return the complete record so that stale
// bytes from that prefill cannot be parsed as a second answer; fillScanResult() and the scratch buffer zero the unused tail.
struct ScanResult {
  uint32_t version;              // 0x00
  Channel channel;               // 0x04
  uint16_t noiseKnown;           // 0x10
  int16_t noise, snr, rssi;      // 0x12 0x14 0x16
  uint16_t beaconInterval;       // 0x18
  uint16_t capability;           // 0x1a
  uint8_t bssid[6];              // 0x1c
  uint8_t rateCount, unused0;    // 0x22
  uint32_t rates[15];            // 0x24
  uint8_t ssidLength;            // 0x60
  uint8_t ssid[32];              // 0x61
  uint8_t unused1[3];
  uint32_t ageMs;                // 0x84
  uint8_t flags, unused2;        // 0x88
  uint16_t elementsLength;       // 0x8a
  uint8_t elements[1024];        // 0x8c
};
constexpr uint32_t kScanResultBytes27 = 2280;   // what airportd asks with (its SCAN_RESULT and CURRENT_NETWORK buffers)
// The record's TIMESTAMP: IO80211's __addScanResultToList (0x1c4644e48) puts the u64 at 0x8d0 under "TIMESTAMP"; CoreWiFi's
// -[NSDictionary(ScanRecord) timestamp] takes it as is and -[CWFScanResult age] is (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) -
// timestamp) / 1000000 ms, which airportd's auto-join compares with its maxAge (20000 ms). Nanoseconds of mach_continuous_time.
constexpr uint32_t kScanResultTimestampAt = 0x8d0;
static_assert(kScanResultTimestampAt + 8 <= kScanResultBytes27, "timestamp inside the record");
static_assert(sizeof(ScanResult) == 1164 && __builtin_offsetof(ScanResult, rssi) == 0x16 &&
              __builtin_offsetof(ScanResult, bssid) == 0x1c && __builtin_offsetof(ScanResult, ssidLength) == 0x60 &&
              __builtin_offsetof(ScanResult, ageMs) == 0x84 && __builtin_offsetof(ScanResult, elementsLength) == 0x8a &&
              __builtin_offsetof(ScanResult, elements) == 0x8c, "scan result layout");

// POWER: {version, radios, state per radio}; 24 bytes on 27.3 as in sheng's. The set reads state[0]; airportd's set first gets the
// radio count, so radios must not be 0.


// PHY_MODE: {version, supported modes, the active mode}.
struct PhyMode {
  uint32_t version, supported, active;
};
// RSSI and NOISE: {version, radios (0 is an error), unit (0 dBm), per chain[4], aggregate, extension per chain[4], its aggregate}:
// 52 bytes on 27.3 as in sheng's.
struct Rssi {
  uint32_t version, radios, unit;
  int32_t chain[4], aggregate, extChain[4], extAggregate;
};
static_assert(sizeof(Rssi) == 52, "rssi");

// DRIVER_VERSION / HARDWARE_VERSION: 27.3 asks with a 384-byte buffer and reads a NUL-terminated UTF-8 string from offset 0 (no
// version word, no number checked; sheng's layout). airportd's interface set-up fails without a DRIVER_VERSION answer.
constexpr uint32_t kVersionBytes = 384;
// STATUS_DEV_NAME: not asked by 27.3's bind; answered like the versions (a string from offset 0), its layout not re-read.
// COUNTRY_CODE: 3 bytes, a C string (27.3, as sheng's).

// SCAN_REQ (the parts read; 5528 bytes on 27.3): version, BSS type, BSSID, the SSID's length at 16 and its bytes at 20, the
// scan type at 0x34 (27.3, as sheng's). Type 3 asks for the results already held: the framework reads them at once, without
// waiting for the scan's end (27.3 Apple80211Scan); "Join Other Network" sends type 1 with the name.
constexpr uint32_t kScanReqSsidLengthAt = 16, kScanReqSsidAt = 20, kScanReqTypeAt = 0x34;
constexpr uint32_t kScanTypeCached = 3;
// SCAN_REQ_MULTIPLE (5352 bytes on 27.3, filled by IO80211 __getScanData from SCAN_SSID_LIST): at 8 the number of name entries,
// from 0xc the entries, 40 bytes each {version, length, 32 bytes}: at most 9 names and then one zeroed entry (a wildcard, every
// network); the scan type at 0x200 (sheng's WifiScan.h, and 27.3's own fill at 0x1c46427c8-0x1c4642850 and 0x1c4642ba8).
constexpr uint32_t kScanMultiCountAt = 8, kScanMultiEntriesAt = 0xc, kScanMultiEntryBytes = 40, kScanMultiTypeAt = 0x200;
constexpr uint32_t kScanMultiEntriesMax = kScanNamesMax + 1;

// ------------------------------------------------------------------------------------------------- our scan list, compact
// One network of Sm8750Wifi's scan list (the registry property sm8750-wifi-scan, published by level 6: Sm8750Wifi.cpp publishScan).
struct Bss {
  uint8_t bssid[6] = {};
  uint8_t ssid[kSsidMax] = {};
  uint8_t ssidLength = 0;
  bool hidden = false;
  uint16_t channel = 0;
  uint32_t freq = 0;
  int32_t rssi = 0;
  uint16_t capability = 0;       // the beacon's capability field (0 when the list predates it: then ESS, and privacy with an RSN)
  uint16_t beaconInterval = 0;   // TU (0: 100)
  uint8_t rates[16] = {};        // as the frame carried them (bit 7: basic), 500 kb/s units
  uint8_t rateCount = 0;
  uint8_t rsn[64] = {};          // the RSN element whole (48, length, body)
  uint8_t rsnLength = 0;
  uint8_t rsnxe[8] = {};         // RSNXE whole (244, len, body); capped at 8B to stay under the 32 KiB State budget
  uint8_t rsnxeLength = 0;
};

struct ScanSnapshot {
  Bss bss[kScanEntriesMax];
  uint32_t count = 0;
};

// "aa:bb:cc:dd:ee:ff" (the registry's form) into six bytes; false for anything else (a masked "**" included).
inline bool parseBssid(const char *text, uint8_t out[6])
{
  if (!text) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (unsigned i = 0; i < 6; ++i) {
    const int hi = nibble(text[3 * i]), lo = hi < 0 ? -1 : nibble(text[3 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    if (i < 5 ? text[3 * i + 2] != ':' : text[3 * i + 2] != 0) return false;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return true;
}

inline uint32_t channelOfFreq(uint32_t mhz)
{
  if (mhz == 2484) return 14;
  if (mhz >= 2412 && mhz < 2484) return (mhz - 2407) / 5;
  if (mhz >= 5000 && mhz < 5900) return (mhz - 5000) / 5;
  return 0;
}

inline void fillChannel(Channel &c, uint32_t mhz, uint32_t channel, uint32_t bandwidthMhz = 20, bool ht40Above = false)
{
  c.version = 1;
  c.channel = channel ? channel : channelOfFreq(mhz);
  uint32_t widthFlag = kChan20MHz;
  if (bandwidthMhz == 160) widthFlag = kChan160MHz;
  else if (bandwidthMhz == 80) widthFlag = kChan80MHz;
  else if (bandwidthMhz == 40) widthFlag = kChan40MHz | (ht40Above ? kChanExtAbv : 0u);
  c.flags = widthFlag | (mhz >= 4900 ? kChan5GHz : kChan2GHz);
}

// The elements of a scan result, rebuilt from what the list keeps (the list does not keep the frame's elements): SSID (0), the
// supported rates (1, at most 8), the DS parameter set (3, 2.4 GHz), the extended rates (50, the rest) and the RSN element (48)
// as the frame carried it. Enough for the menu: the name, the band, the security. Returns the bytes written.
inline uint32_t buildElements(const Bss &b, uint8_t *out, uint32_t capacity)
{
  uint32_t n = 0;
  auto put = [&](uint8_t id, const uint8_t *body, uint32_t length) {
    if (n + 2 + length > capacity) return;
    out[n++] = id;
    out[n++] = uint8_t(length);
    for (uint32_t i = 0; i < length; ++i) out[n++] = body[i];
  };
  put(0, b.ssid, b.ssidLength <= kSsidMax ? b.ssidLength : kSsidMax);
  const uint32_t rates = b.rateCount <= sizeof b.rates ? b.rateCount : uint32_t(sizeof b.rates);
  if (rates) put(1, b.rates, rates < 8 ? rates : 8);
  if (b.freq && b.freq < 4900) {
    const uint8_t ch = uint8_t(b.channel ? b.channel : channelOfFreq(b.freq));
    put(3, &ch, 1);
  }
  if (rates > 8) put(50, b.rates + 8, rates - 8);
  if (b.rsnLength >= 2 && b.rsn[0] == 48 && uint32_t(b.rsn[1]) + 2 <= b.rsnLength && n + b.rsn[1] + 2u <= capacity) {
    for (uint32_t i = 0; i < uint32_t(b.rsn[1]) + 2; ++i) out[n++] = b.rsn[i];
  }
  if (b.rsnxeLength >= 3 && b.rsnxe[0] == kDot11ElementRsnxe && uint32_t(b.rsnxe[1]) + 2u == b.rsnxeLength &&
      uint32_t(b.rsnxe[2] & 0x0fu) + 1u == b.rsnxe[1] && n + b.rsnxeLength <= capacity) {
    for (uint32_t i = 0; i < b.rsnxeLength; ++i) out[n++] = b.rsnxe[i];
  }
  return n;
}

// The bytes of a filled result to copy out.  27.3's caller asks for 0x8e8 bytes and parses fields in the tail, so both ioctl and
// user-client paths must return the full record even though our named struct contains only the common 1164-byte prefix.
inline uint32_t resultBytes(const ScanResult &) { return kScanResultBytes27; }

// The full record's TIMESTAMP (the caller's buffer holds kScanResultBytes27): the time the record is handed out. The list is the
// last completed scan's (refreshed at every SCAN_REQ from the published list), so its age as airportd counts it starts here.
inline void stampScanResult(uint8_t *record, uint64_t nowNs)
{
  for (unsigned i = 0; i < 8; ++i) record[kScanResultTimestampAt + i] = uint8_t(nowNs >> (8 * i));
}

inline void fillScanResult(ScanResult &r, const Bss &b)
{
  uint8_t *raw = reinterpret_cast<uint8_t *>(&r);
  for (uint32_t i = 0; i < sizeof r; ++i) raw[i] = 0;
  r.version = 1;
  fillChannel(r.channel, b.freq, b.channel);
  r.noiseKnown = 1;
  r.noise = -95;
  r.rssi = int16_t(b.rssi);
  r.snr = int16_t(b.rssi > -95 ? b.rssi + 95 : 0);
  r.beaconInterval = b.beaconInterval ? b.beaconInterval : 100;
  // ESS (bit 0); privacy (bit 4) whenever the network has an RSN element, should the list predate the capability field
  r.capability = uint16_t(b.capability ? b.capability : (0x1 | (b.rsnLength ? 0x10 : 0)));
  for (unsigned i = 0; i < 6; ++i) r.bssid[i] = b.bssid[i];
  const uint32_t rates = b.rateCount < 15 ? b.rateCount : 15;
  r.rateCount = uint8_t(rates);
  for (uint32_t i = 0; i < rates; ++i) r.rates[i] = uint32_t(b.rates[i] & 0x7f) / 2;   // Mb/s (the 5.5 rate reads 5)
  r.ssidLength = b.ssidLength <= kSsidMax ? b.ssidLength : kSsidMax;
  for (uint32_t i = 0; i < r.ssidLength; ++i) r.ssid[i] = b.ssid[i];
  r.ageMs = 0;
  r.elementsLength = uint16_t(buildElements(b, r.elements, sizeof r.elements));
}

// ----------------------------------------------------------------------------------------------------------- the handler
// The accept modes (machdep.sm8750_wifi_a80211, sm8750-wifi-apple80211-accept=N): what the requests airportd asks on the tablet,
// whose layouts we do not have, get. Each one switchable at run time, so one boot compares them (docs/drivers/wifi-menu.md 6).
enum : uint32_t {
  kAcceptInfraEnumerated = 0x1,   // INFRA_ENUMERATED (512) set: accepted (airportd's own value; its result was found ignored)
  kAcceptUnknownSets = 0x2,       // any other set without a handler: accepted (0), the value ignored
  kAcceptUnknownGets = 0x4,       // any other get without a handler: a zeroed buffer of the asked length (0 in req_val without one)
  kAcceptVirtualRole = 0x8,       // VIRTUAL_IF_ROLE (96) get: 0 in req_val (else refused: an answer may make the interface virtual)
};
enum : uint32_t {
  kGapChannelsInfo = 1u << 0,
  kGapCountryCode = 1u << 1,
  kGapAll = kGapChannelsInfo | kGapCountryCode,
};
constexpr uint32_t kGapDefault = kGapAll;
constexpr uint32_t kAcceptDefault = kAcceptInfraEnumerated;

// The UniXNU-sheng binding bits (`sm8750-wifi-sheng=MASK` at boot, `machdep.sm8750_wifi_sheng` at run time; each bit its own
// A/B, docs/drivers/wifi-menu.md section 9): what their macOS-27.3 en0 binding — hardware-verified on our exact OS build
// 26C5035r — does that ours does not (private/host-checks/20261115-unixnu-sheng/STUDY.md section 1). Their WifiNet.cpp /
// ShengEthernet.cpp are BSD-2-Clause-Patent prior art; nothing of their code is used here, the values and layouts are
// calibration data. The kext implements 0x1/0x2/0x8/0x10/0x20 around this header.
enum : uint32_t {
  kShengMedium = 0x1,    // SIOCGIFMEDIA answers IEEE 802.11 auto ("the framework lists wireless interfaces by this media
                         // type"): the medium dictionary carries kIOMediumIEEE80211Auto and it is the selected medium
  kShengEvents = 0x2,    // retained boot-argument bit; link and identity events are unconditional
  // 0x4 is retired: CARD_CAPABILITIES bit 46 is always set (kCapScanDoneEvent), the scan's end being reported when it ends
  kShengUcKernel = 0x8,  // a user-client request's data rides inside the structure itself (a kernel buffer): byte replies
                         // are memcpy'd, not copyout'd (their macOS-27.3 EFAULT fix)
  kShengGrant = 0x10,    // NativeSandboxGrantProcess = "airportd" (their "airportd,sharingd,wifivelocityd" cannot match:
                         // our kernel's native_sandbox_grant compares the whole property with one process name)
  kShengMediaFilter = 0x20,  // SIOCGIFMEDIA answered in the interface filter outright (their non-macOS if_ioctl form), for
                             // the case the family's answer lags the selected medium
  kShengInterfaceBinding = 0x40, // interface primary/class/name/grant plus controller discovery identity A/B
  kShengInterfaceUc = 0x80,     // interface-side IOUserClientClass / open path
  kShengAssocState = 0x100,      // supplicant association state, request answers and transition kevs
};
constexpr uint32_t kShengAll = kShengMedium | kShengEvents | kShengUcKernel | kShengGrant | kShengMediaFilter |
                                kShengInterfaceBinding | kShengInterfaceUc | kShengAssocState;

// sm8750-wifi-ifnet2-old=1 selects the pre-D.1 synchronous/preassigned path for one A/B boot.
// The default (0, including an omitted argument) is D.1's asynchronous registration path.
constexpr uint32_t kIfnet2Old = 1u;
constexpr bool useIfnet2Old(uint32_t mode) { return (mode & kIfnet2Old) != 0; }

struct Association {
  bool associated = false;
  bool authorized = false;
  uint8_t ssid[kSsidMax] = {};
  uint8_t ssidLength = 0;
  uint8_t bssid[6] = {};
  uint16_t channel = 0;
  uint32_t frequency = 0;
  int32_t rssi = -95;
  int32_t noise = -95;
  uint32_t rate = 0;
  uint8_t authType = SM8750_WIFI_AUTH_OPEN;
  uint8_t cipher = 0;
  uint8_t opMode = kOpModeStation;
  uint32_t result = 0;
  uint32_t generation = 0;
  uint32_t linkGeneration = 0;
  uint32_t state = kStateInit;
  uint8_t phyKind = 0;         // 0=legacy, 1=HT, 2=VHT, 3=HE
  uint8_t bandwidthMhz = 20;
  uint8_t ht40Above = 0;
  uint8_t nss = 1;
  uint8_t mcs = 0;
  uint16_t guardIntervalNs = 800;
};

inline uint32_t activePhyMode(const Association &a)
{
  if (!a.associated) return 0;
  if (a.phyKind == 3) return kPhy11ax;
  if (a.phyKind == 2) return kPhy11ac;
  if (a.phyKind == 1) return kPhy11n;
  return a.frequency >= 4900 ? kPhy11a : kPhy11g;
}

// Event ordering shared by the kernel front end and its host contract.  The
// custom 802.1X path reports ASSOC_DONE as soon as 802.11 association is
// complete, while SSID/BSSID/LINK-up wait for the private port's AUTHORIZE.
// That lets airportd observe the 540-byte completion without advertising a
// DHCP-capable link before the WPA2 keys are installed.
struct AssociationTransition {
  bool assocDone = false;
  bool connected = false;
  bool disconnected = false;
};

inline AssociationTransition associationTransition(const Association &old, const Association &next)
{
  AssociationTransition t;
  bool bssidChanged = false, ssidChanged = old.ssidLength != next.ssidLength;
  for (unsigned i = 0; i < sizeof old.bssid; ++i) bssidChanged = bssidChanged || old.bssid[i] != next.bssid[i];
  for (unsigned i = 0; i < kSsidMax; ++i) ssidChanged = ssidChanged || old.ssid[i] != next.ssid[i];
  t.assocDone = next.associated && (!old.associated || bssidChanged || ssidChanged);
  t.connected = next.associated && next.authorized &&
                (!old.associated || !old.authorized || bssidChanged || ssidChanged);
  t.disconnected = !next.associated && (old.associated || old.authorized);
  return t;
}

// A new pending result0 is progress, not another link-down indication.
// Failure before association still needs a down notification; an old live
// association going away always does, independently of the result code.
inline bool associationLinkDownEvent(const Association &old, const Association &next)
{
  return associationTransition(old, next).disconnected ||
         (!next.associated && next.result != 0 && (old.result != next.result || old.generation != next.generation));
}

struct AssociationEvents {
  uint32_t codes[4] = {};
  unsigned count = 0;
};

inline AssociationEvents associationEvents(const Association &old, const Association &next, bool voluntary)
{
  AssociationEvents events;
  const auto transition = associationTransition(old, next);
  const bool down = associationLinkDownEvent(old, next);
  const bool completion = transition.assocDone ||
                          ((old.result != next.result || old.generation != next.generation) && next.result &&
                           (!down || (!voluntary && !old.authorized)));
  if (completion) events.codes[events.count++] = kEvAssocDone;
  if (transition.connected || down) {
    events.codes[events.count++] = kEvLinkChanged;
    events.codes[events.count++] = kEvSsidChanged;
    events.codes[events.count++] = kEvBssidChanged;
  }
  return events;
}

// The interface's apple80211 state (one per interface; the kext keeps it under its lock). No pointer in it: the kext keeps it in
// a data allocation.
struct State {
  bool power = true;              // requested power; the worker owns physical off/on
  Association association;        // current GET state
  Association eventAssociation;   // last notified state: GET polling never consumes an event
  bool eventPower = true;
  LinkEvent linkEvent = {};        // event4 and GET156 agree, including a voluntary leave
  uint32_t cursor = 0;            // the next SCAN_RESULT
  bool cacheCleared = false;      // SCANCACHE_CLEAR since the last SCAN_REQ: no result until the next scan
  ScanSnapshot scan;              // the scan list as of the last refresh
  uint8_t mac[6] = {};
  char country[3] = {'X', 'X', 0};   // XX until Sm8750Wifi publishes the firmware regulatory alpha2
  uint32_t gaps = kGapDefault;       // A/B bits for this round's 207 and 51 responses
  uint32_t scanRequests = 0, resultsServed = 0, listEnds = 0, powerSets = 0;
  uint32_t accept = kAcceptDefault;   // kAccept*: how requests without a layout of ours are answered (a runtime switch, M1b)
  uint32_t acceptedUnknown = 0;   // requests answered only because of `accept`
  uint32_t sheng = 0;             // kSheng*: the UniXNU-sheng binding bits above (a runtime switch)
  uint64_t nowNs = 0;             // the request's time (mach_continuous_time in ns): the scan records' TIMESTAMP
  bool awdlEnabled = false;       // true when Sm8750AirLink has registered a VIRTUAL_IF_CREATE handler
};

// A successful SET19 must notify even when it repeats the boot-on state:
// airportd's event consumer initializes its cached power and scan clients.
// A GET observes state; it cannot substitute for this notification.
inline bool powerEventRequired(const State &s, bool power, bool acceptedSet = false)
{
  return acceptedSet || s.eventPower != power;
}

// Current GET state and last-notified state are separate: a GET arriving
// before the periodic callback cannot swallow a pending link/power event.
inline Association observeAssociation(State &s, const Association &next, bool power, bool emit)
{
  const Association old = s.eventAssociation;
  s.association = next;
  s.power = power;
  if (emit) { s.eventAssociation = next; s.eventPower = power; }
  return old;
}

// A state as a fresh interface has it, in place (the kext's is a zeroed data allocation, too large for a temporary on the stack).
inline void reset(State &s)
{
  uint8_t *raw = reinterpret_cast<uint8_t *>(&s);
  for (uint32_t i = 0; i < sizeof s; ++i) raw[i] = 0;
  s.power = true;
  s.eventPower = true;
  s.country[0] = 'X';
  s.country[1] = 'X';
  s.gaps = kGapDefault;
  s.accept = kAcceptDefault;
  s.sheng = 0;
}

// The identity strings (the kext's; the host test passes its own).
struct Identity {
  const char *driverVersion;   // "Sm8750Wifi 1.0 (apple80211 M1)"
  const char *hardwareVersion; // "WCN7860"
  const char *devName;         // "Sm8750Wifi"
};

// What the kext does after the answer, outside its lock.
enum : uint32_t {
  kDoPowerChanged = 0x1,   // post kEvPowerChanged
  kDoScanStarted = 0x2,    // the scan's end is owed (ScanEnds)
  kDoDisassociate = 0x8,   // ask the radio worker to tear down and suppress retry
  kDoRefreshScan = 0x4,    // (asked before the handler runs for SCAN_REQ: the kext refreshes the snapshot first)
  kDoSetCountry = 0x10,    // SET 51 for another country: the kext has the firmware set Answer::country (its answer is the error)
  kDoVirtualIfCreate = 0x20,  // SET 94 for role=6 (AWDL): hand off (virtualIfMac, virtualIfRole) to Sm8750AirLink
  kDoCipherKey = 0x40,        // SET 3 (148 B native MSK record): verify eapolclient and pass PMK/clear to Sm8750Wifi
};

// macOS 27.3 eapolclient submits the 64-byte EAP MSK through SET CIPHER_KEY (IOC 3) using a 148-byte
// record: {u32 version=1, u32 keyLength (0=clear, 64=MSK), u32 cipher (9=primary MSK, 7=preauth),
// u32 index=0, u8 key[64] at +0x10, ...}. IEEE 802.11 PMK is key[0..31] (RFC 5247 §1.2).
struct NativeMskHeader {
  uint32_t version;
  uint32_t keyLength;
  uint32_t cipher;
  uint32_t index;
};
static_assert(sizeof(NativeMskHeader) == 16);
constexpr uint32_t kNativeMskRecordBytes = 148;
constexpr uint32_t kNativeMskPrimary = 9;
constexpr uint32_t kNativeMskPreauth = 7;
constexpr uint32_t kNativeMskBytes = 64;
constexpr uint32_t kNativePmkBytes = 32;

struct Answer {
  int error = 0;           // the ioctl's result (0 or an errno)
  uint32_t effects = 0;    // kDo*
  uint32_t wrote = 0;      // bytes copied out (the log line's "wrote")
  bool accepted = false;   // answered by an accept mode, not by a handler of ours
  bool associationProfile = false;  // SET 20 parsed into associationProfileData below
  bool cipherKeyClear = false;      // kDoCipherKey: keyLength == 0 (invalidate pending PMK)
  bool cipherKeyHasPmk = false;     // kDoCipherKey: keyLength == 64 (PMK at rq.data + sizeof(NativeMskHeader))
  bool powerOn = false;            // requested SET19 state, published only by the owner
  uint32_t associationProblem = kAssociateProblemNone;
  uint32_t associationLayout = 0;
  uint32_t associationHeader0 = 0;
  uint32_t associationHeader4 = 0;
  uint32_t associationHeader8 = 0;
  uint32_t associationHeaderC = 0;
  uint32_t associationCredentialLength = 0;
  uint32_t associationCredentialCipher = 0;
  bool associationHeaderValid = false;
  sm8750_wifi_profile associationProfileData = {};
  uint32_t cipherKeyLinkGeneration = 0;
  char country[3] = {};            // kDoSetCountry: the country asked for
  uint32_t virtualIfRole = 0;      // kDoVirtualIfCreate: requested virtual interface role
  uint8_t virtualIfMac[6] = {};    // kDoVirtualIfCreate: requested MAC address
};

// The user-space copies (copyin/copyout in the kext, memcpy in the host test); each returns 0 or an errno.
struct UserIo {
  void *ctx;
  int (*copyIn)(void *ctx, uint64_t from, void *to, uint32_t length);
  int (*copyOut)(void *ctx, const void *from, uint64_t to, uint32_t length);
};

// The scratch buffer the kext gives the handler (never on the stack). It holds
// the complete 27.3 scan record and the larger out-of-line CHANNELS_INFO reply.
constexpr uint32_t kScratchBytes = kChannelsInfoBytes;
static_assert(sizeof(ScanResult) <= kScratchBytes && sizeof(ChannelList) <= kScratchBytes && kVersionBytes <= kScratchBytes,
              "the scratch buffer holds every answer");

namespace detail {
inline void zero(uint8_t *p, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) p[i] = 0;
}
inline void wipe(volatile uint8_t *p, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) p[i] = 0;
}
inline uint32_t clip(uint32_t a, uint32_t b) { return a < b ? a : b; }
// The answer copied into the caller's buffer, as much as fits (sheng's copy_out): a request without a buffer is refused.
inline int copyOut(Req &rq, const UserIo &io, const void *src, uint32_t size, Answer &a)
{
  if (rq.length == 0 || !rq.data) return kErrInval;
  const uint32_t n = clip(rq.length, size);
  const int e = io.copyOut(io.ctx, src, rq.data, n);
  if (!e) a.wrote = n;
  return e ? kErrFault : 0;
}
// A single value: in req_val when no buffer is given, raw 32-bit scalar for 4-byte IOUserClient GETs
// (27.3 IO80211Family getRATE/getMCS/getNSS/getGUARD_INTERVAL), else {version 1, value}.
inline int value(Req &rq, const UserIo &io, uint32_t v, Answer &a)
{
  if (rq.length == 0 || !rq.data) {
    rq.value = int32_t(v);
    return 0;
  }
  if (rq.length == sizeof(uint32_t)) return copyOut(rq, io, &v, sizeof v, a);
  const uint32_t w[2] = {1, v};
  return copyOut(rq, io, w, sizeof w, a);
}
// Raw bytes, their own length put in req_len (sheng's answer_bytes).
inline int bytes(Req &rq, const UserIo &io, const void *src, uint32_t size, Answer &a)
{
  if (!rq.data) return kErrInval;
  const uint32_t n = clip(rq.length, size);
  rq.length = size;
  const int e = n ? io.copyOut(io.ctx, src, rq.data, n) : 0;
  if (!e) a.wrote = n;
  return e ? kErrFault : 0;
}
// A zeroed answer of the asked length (kAcceptUnknownGets), in scratch-sized pieces; 0 in req_val when no buffer is given.
inline int zeros(Req &rq, const UserIo &io, uint8_t *scratch, uint32_t scratchBytes, Answer &a)
{
  if (rq.length == 0 || !rq.data) {
    rq.value = 0;
    return 0;
  }
  zero(scratch, scratchBytes);
  const uint32_t total = clip(rq.length, 64 * 1024);
  for (uint32_t at = 0; at < total;) {
    const uint32_t n = clip(total - at, scratchBytes);
    if (io.copyOut(io.ctx, scratch, rq.data + at, n)) return kErrFault;
    at += n;
  }
  a.wrote = total;
  rq.length = total;   // what was written, as bytes() does (review F8: a request over 64 KiB is clipped)
  return 0;
}
inline int copyIn(const Req &rq, const UserIo &io, void *dst, uint32_t size)
{
  zero(static_cast<uint8_t *>(dst), size);
  if (!rq.data || !rq.length) return kErrInval;
  return io.copyIn(io.ctx, rq.data, dst, clip(rq.length, size)) ? kErrFault : 0;
}
inline uint32_t strLen(const char *s, uint32_t max)
{
  uint32_t n = 0;
  while (s && n < max && s[n]) ++n;
  return n;
}

inline void associateProblem(Answer &a, uint32_t problem, uint32_t layout)
{
  a.associationProblem = problem;
  a.associationLayout = layout;
  a.error = kErrInval;
}

// Convert airportd's association request into the profile consumed by level 7 and the
// 802.1X client.  Cipher 10 is the passphrase form; cipher 6 is the 32-byte PMK form
// and is represented as the profile's accepted 64 hexadecimal characters.  No input
// bytes are logged; the caller reports only the refusal class or length metadata.
inline bool parseAssociate(const Req &rq, const UserIo &io, Answer &a)
{
  const uint32_t layout = rq.length;
  if (layout != sizeof(AssociateRequestLegacy) && layout != sizeof(AssociateRequest27)) {
    associateProblem(a, kAssociateProblemLayout, layout);
    return false;
  }
  union {
    AssociateRequestLegacy legacy;
    AssociateRequest27 modern;
  } wire = {};
  if (copyIn(rq, io, &wire, sizeof wire)) {
    associateProblem(a, kAssociateProblemLayout, layout);
    return false;
  }
  const uint8_t *raw = reinterpret_cast<const uint8_t *>(&wire);
  auto le32 = [&](uint32_t at) {
    return uint32_t(raw[at]) | uint32_t(raw[at + 1]) << 8 | uint32_t(raw[at + 2]) << 16 |
           uint32_t(raw[at + 3]) << 24;
  };
  a.associationHeader0 = le32(0);
  a.associationHeader4 = le32(4);
  a.associationHeader8 = le32(8);
  a.associationHeaderC = le32(0x0c);
  a.associationCredentialLength = le32(0x40);
  a.associationCredentialCipher = le32(0x44);
  a.associationHeaderValid = true;
  const uint32_t version = layout == sizeof(AssociateRequest27) ? wire.modern.version : wire.legacy.version;
  const AssociateParameters *network = layout == sizeof(AssociateRequest27) ? &wire.modern.network : &wire.legacy.network;
  // Associate2 emits two version-bearing words in the modern record: the record
  // version at 0x00 and the authentication selector at 0x08 (both are one in
  // the 27.3 request).  Keep the legacy check exact, while accepting a modern
  // request whose wrapper preserved the selector word but did not preserve the
  // first word; the rest of the fixed offsets are unchanged.
  const bool modernVersion = layout == sizeof(AssociateRequest27) &&
                             (version == 1 || (version == 0 && a.associationHeader8 == 1));
  if (!modernVersion && version != 1) {
    associateProblem(a, kAssociateProblemVersion, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  // Associate2's selector is open-system (1); the upper word is the upper
  // authentication bit field of a keyed request: WPA_PSK 0x02, WPA2_PSK 0x08
  // (27.3 menu join), SHA256_PSK 0x0400, WPA3_SAE 0x1000, and the 0x10 / 0x40
  // encodings of the host fixtures. Enterprise requests carry WPA2_8021X
  // (0x0004) or SHA256_8021X / WPA3-Enterprise 128-bit (0x0800) with zero
  // credential because macOS eapolclient owns EAP and delivers the MSK later.
  const uint32_t selector = layout == sizeof(AssociateRequest27) ? a.associationHeader8 : uint32_t(wire.legacy.auth_lower);
  const uint32_t flags = layout == sizeof(AssociateRequest27) ? a.associationHeaderC : uint32_t(wire.legacy.auth_upper);
  const bool wpa2Flags = flags == 0x02 || flags == 0x08 || flags == 0x10 || flags == 0x40 || flags == 0x0400;
  const bool saeFlags = flags == 0x1000;
  const bool enterprise = (flags == 0x0004 || flags == 0x0800) && network->key_length == 0 && network->key_cipher == 0;
  if (selector != 1 || (network->key_length ? (!wpa2Flags && !saeFlags) : (flags != 0 && !enterprise))) {
    associateProblem(a, kAssociateProblemAuth, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->ssid_length < 1 || network->ssid_length > kSsidMax) {
    associateProblem(a, kAssociateProblemSsid, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->key_length > sizeof network->key) {
    associateProblem(a, kAssociateProblemKeyLength, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->key_length) {
    const bool saeOk = saeFlags && network->key_cipher == 10 && network->key_length >= 8 && network->key_length <= 64;
    const bool wpa2Ok = !saeFlags && ((network->key_cipher == 6 && network->key_length == 32) ||
                                      (network->key_cipher == 10 && network->key_length >= 8 && network->key_length <= 63));
    if (!saeOk && !wpa2Ok) {
      associateProblem(a, kAssociateProblemCipher, layout);
      wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
      return false;
    }
  }
  sm8750_wifi_profile &p = a.associationProfileData;
  p.magic = SM8750_WIFI_PROFILE_MAGIC;
  p.version = SM8750_WIFI_PROFILE_VERSION;
  p.security = enterprise ? (flags == 0x0800 ? Sm8750WifiSecWpa2EnterpriseSha256 : Sm8750WifiSecWpa2Enterprise)
             : !network->key_length ? Sm8750WifiSecOpen
             : saeFlags ? Sm8750WifiSecSae
                        : Sm8750WifiSecWpa2Psk;
  p.ssid_len = uint8_t(network->ssid_length);
  for (uint32_t i = 0; i < network->ssid_length; ++i) p.ssid[i] = network->ssid[i];
  bool bssid = false;
  for (unsigned i = 0; i < sizeof p.bssid; ++i) {
    p.bssid[i] = network->bssid[i];
    bssid = bssid || network->bssid[i] != 0;
  }
  if (bssid) p.flags |= Sm8750WifiProfileBssid;
  if (network->key_cipher == 6 && network->key_length == 32) {
    static const char hex[] = "0123456789abcdef";
    p.psk_len = 64;
    for (uint32_t i = 0; i < 32; ++i) {
      p.psk[2 * i] = uint8_t(hex[network->key[i] >> 4]);
      p.psk[2 * i + 1] = uint8_t(hex[network->key[i] & 0xf]);
    }
  } else if (network->key_length) {
    p.psk_len = uint8_t(network->key_length);
    for (uint32_t i = 0; i < network->key_length; ++i) p.psk[i] = network->key[i];
  }
  const char *problem = sm8750_wifi_profile_problem(&p, sizeof p);
  if (problem) {
    associateProblem(a, kAssociateProblemProfile, layout);
    sm8750_wifi_profile_wipe(&p);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  a.associationProfile = true;
  a.associationProblem = kAssociateProblemNone;
  a.associationLayout = layout;
  wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
  return true;
}
}  // namespace detail

// Supported channels from the firmware's active regulatory domain, falling back to the 22 default 20 MHz channels before
// the first regulatory event arrives. Each entry carries 20 MHz band flags and kChanActive when not passive.
inline uint32_t fillChannelList(ChannelList &out, const struct sm8750_wifi_reg_channels *regulatory = nullptr)
{
  detail::zero(reinterpret_cast<uint8_t *>(&out), sizeof out);
  out.version = 1;
  const bool haveReg = regulatory && regulatory->count > 0;
  const uint32_t limit = haveReg ? (regulatory->count <= SM8750_WIFI_REG_CHANNELS_MAX ? regulatory->count
                                                                                      : SM8750_WIFI_REG_CHANNELS_MAX)
                                 : kChannelCount;
  out.count = limit <= kChannelsMax ? limit : kChannelsMax;
  for (uint32_t i = 0; i < out.count; ++i) {
    const uint32_t freq = haveReg ? regulatory->channels[i].frequency : kChannelFreqs[i];
    fillChannel(out.list[i], freq, 0);
    if (!haveReg || !(regulatory->channels[i].flags & SM8750_WIFI_REG_CHAN_PASSIVE)) out.list[i].flags |= kChanActive;
  }
  return 8 + 12 * out.count;
}

// Fill 27.3 CHANNELS_INFO SoA arrays (u16 chanSpec[400], u8 channel/indoor/DFS/passive/40MHz/80MHz[400],
// and u32 chanBitmap[400] carrying the same 20 MHz band/active flags as GET 27/254).
inline uint32_t fillChannelsInfo(uint8_t *out, uint32_t capacity, const struct sm8750_wifi_reg_channels *regulatory = nullptr)
{
  if (!out || capacity < kChannelsInfoBytes) return 0;
  detail::zero(out, kChannelsInfoBytes);
  out[0] = 1;  // version = 1
  const bool haveReg = regulatory && regulatory->count > 0;
  const uint32_t rawCount = haveReg ? (regulatory->count <= SM8750_WIFI_REG_CHANNELS_MAX ? regulatory->count
                                                                                        : SM8750_WIFI_REG_CHANNELS_MAX)
                                    : kChannelCount;
  const uint16_t count = uint16_t(rawCount <= kChannelsInfoMax ? rawCount : kChannelsInfoMax);
  out[kChannelsInfoCountAt] = uint8_t(count);
  out[kChannelsInfoCountAt + 1] = uint8_t(count >> 8);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t freq = haveReg ? regulatory->channels[i].frequency : kChannelFreqs[i];
    Channel ch;
    fillChannel(ch, freq, 0);
    const bool is5g = freq >= 4900;
    const uint16_t spec = uint16_t((is5g ? 0xd000u : 0x1000u) | (ch.channel & 0xffu));
    out[kChannelsInfoSpecAt + i * 2u] = uint8_t(spec & 0xffu);
    out[kChannelsInfoSpecAt + i * 2u + 1u] = uint8_t(spec >> 8);
    uint32_t bitmap = ch.flags;
    out[kChannelsInfoChannelAt + i] = uint8_t(ch.channel);
    if (haveReg) {
      const struct sm8750_wifi_reg_channel &rc = regulatory->channels[i];
      if (!(rc.flags & SM8750_WIFI_REG_CHAN_PASSIVE)) bitmap |= kChanActive;
      out[kChannelsInfoIndoorAt + i] = (rc.flags & SM8750_WIFI_REG_CHAN_INDOOR) ? 1 : 0;
      out[kChannelsInfoDfsAt + i] = (rc.flags & SM8750_WIFI_REG_CHAN_RADAR) ? 1 : 0;
      out[kChannelsInfoPassiveAt + i] = (rc.flags & SM8750_WIFI_REG_CHAN_PASSIVE) ? 1 : 0;
      out[kChannelsInfo40At + i] = rc.max_bw_mhz >= 40 ? 1 : 0;
      out[kChannelsInfo80At + i] = rc.max_bw_mhz >= 80 ? 1 : 0;
    } else {
      bitmap |= kChanActive;
      if (is5g && ch.channel != 165) {
        out[kChannelsInfo40At + i] = 1;
        out[kChannelsInfo80At + i] = 1;
      }
    }
    for (unsigned byte = 0; byte < sizeof bitmap; ++byte)
      out[kChannelsInfoBitmapAt + i * sizeof(uint32_t) + byte] = uint8_t(bitmap >> (8 * byte));
  }
  return kChannelsInfoBytes;
}

// One request. `scratch` holds kScratchBytes. The kext refreshes s.scan first for a SCAN_REQ / SCAN_REQ_MULTIPLE set.
inline Answer handle(State &s, const Identity &id, bool set, Req &rq, const UserIo &io, uint8_t *scratch,
                     const struct sm8750_wifi_reg_channels *regulatory = nullptr)
{
  using namespace detail;
  Answer a;
  zero(scratch, kScratchBytes);
  uint32_t *w = reinterpret_cast<uint32_t *>(scratch);
  if (set) {
    switch (rq.type) {
    case kPower: {
      Power p;
      if (rq.length < sizeof p) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, &p, sizeof p))) return a;
      if (p.version != 1 || p.radios != 1 || p.state[0] > 1) { a.error = kErrInval; return a; }
      a.powerOn = p.state[0] != 0;
      ++s.powerSets;
      a.effects |= kDoPowerChanged;
      return a;
    }
    case kScanReq:
    case kScanReqMultiple: {
      if (!s.power) {
        a.error = kErrPowerOff;
        return a;
      }
      // Accepted at once; the answer is the whole list, read after the scan's end (ScanEnds). A live scan runs on the radio
      // meanwhile (scanAskLive, scanAskProbes), and the list is read again at its end. The held results are the list now.
      s.cursor = 0;
      s.cacheCleared = false;
      ++s.scanRequests;
      a.effects |= kDoScanStarted;
      return a;
    }
    case kScanCacheClear:
      s.scan.count = 0;
      s.cursor = 0;
      s.cacheCleared = true;
      return a;
    case kCountryCode: {
      // Firmware owns the regulatory domain. Never acknowledge an unperformed
      // change. SET51 is version1 + alpha2/NUL/pad (8 bytes), unlike GET51.
      uint8_t country[8];
      if (rq.length != sizeof country) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, country, sizeof country))) return a;
      if (country[0] != 1 || country[1] || country[2] || country[3] || country[4] < 'A' || country[4] > 'Z' ||
          country[5] < 'A' || country[5] > 'Z' || country[6]) {
        a.error = kErrInval;
        return a;
      }
      if (country[4] == uint8_t(s.country[0]) && country[5] == uint8_t(s.country[1])) return a;   // already the domain
      // Another country is the firmware's to set. The kext asks for it (kDoSetCountry) and its answer is this request's
      // error; s.country follows the domain the firmware confirms, never the request.
      a.effects |= kDoSetCountry;
      a.country[0] = char(country[4]);
      a.country[1] = char(country[5]);
      a.country[2] = 0;
      return a;
    }
    case kLocale:
    case kPowerSave:
      return a;   // accepted, nothing to change in M1
    case kAssociate:
      if (!s.power) { a.error = kErrPowerOff; return a; }
      // Parse the complete request before acknowledging it.  The front end hands the
      // resulting profile to Sm8750Wifi's level-7 machine after this lock is released.
      a.associationProfile = false;
      a.associationProblem = kAssociateProblemNone;
      a.associationLayout = rq.length;
      (void)parseAssociate(rq, io, a);
      if (a.associationProfile) {
        a.error = 0;
      }
      return a;
    case kDisassociate:
    case kDeauth:
      // Disassociate accepts no data or the extended {version, reason, flush}
      // record. Reason is an Apple policy value, not an IEEE reason to put on air.
      if (rq.length) {
        uint32_t leave[4];
        const uint32_t bytes = rq.type == kDeauth ? 16u : 12u;
        if (rq.length < bytes) { a.error = kErrInval; return a; }
        if ((a.error = copyIn(rq, io, leave, bytes))) return a;
        if (leave[0] != 1) { a.error = kErrInval; return a; }
        if (rq.type == kDisassociate && leave[2]) {
          s.scan.count = s.cursor = 0;
          s.cacheCleared = true;
        }
      }
      a.effects |= kDoDisassociate;
      return a;
    case kCipherKey: {
      // Validate only the 16-byte header of the 148-byte macOS 27.3 eapolclient MSK record
      // (cipher 9 primary, cipher 7 preauth). Caller identity verification and reading the
      // 32-byte IEEE 802.11 PMK prefix (never the trailing EMSK) run outside fLock in
      // Sm8750Wifi80211::apple80211().
      const bool enterprise = s.association.associated &&
                              sm8750_wifi_auth_type_is_enterprise(s.association.authType) != 0;
      if (rq.length == kNativeMskRecordBytes && rq.data) {
        uint8_t rawHdr[sizeof(NativeMskHeader)] = {};
        const int copyErr = copyIn(rq, io, rawHdr, sizeof rawHdr);
        if (copyErr) {
          a.error = copyErr;
          return a;
        }
        auto le32 = [&](uint32_t off) {
          return uint32_t(rawHdr[off]) | (uint32_t(rawHdr[off + 1]) << 8) | (uint32_t(rawHdr[off + 2]) << 16) |
                 (uint32_t(rawHdr[off + 3]) << 24);
        };
        const NativeMskHeader hdr = {le32(0), le32(4), le32(8), le32(12)};
        if (hdr.version == 1 && hdr.cipher == kNativeMskPreauth) {
          a.error = kErrUnsupported;
          return a;
        }
        if (hdr.version == 1 && hdr.cipher == kNativeMskPrimary && hdr.index == 0 &&
            (hdr.keyLength == 0 || hdr.keyLength == kNativeMskBytes)) {
          a.effects |= kDoCipherKey;
          a.cipherKeyClear = hdr.keyLength == 0;
          a.cipherKeyHasPmk = hdr.keyLength == kNativeMskBytes;
          a.cipherKeyLinkGeneration = enterprise ? s.association.linkGeneration : 0u;
          a.error = 0;
          return a;
        }
        a.error = enterprise ? kErrInval : 0;
        return a;
      }
      if (enterprise) {
        a.error = kErrInval;
        return a;
      }
      // Legacy non-enterprise bind command from airportd: accept idempotently.
      a.error = 0;
      return a;
    }
    case kAuthType:
    case kRsnIe:
      // The native supplicant owns the join.  airportd may still issue these
      // legacy commands while binding; accept them as an idempotent request
      // and report the real link through the following gets/events.
      a.error = 0;
      return a;
    case kVirtualIfCreate: {
      if (!s.awdlEnabled) {
        a.error = kErrUnsupported;
        return a;
      }
      uint8_t req[kVirtualIfCreateBytes] = {};
      if (rq.length < kVirtualIfCreateBytes) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, req, sizeof req))) return a;
      const uint32_t ver = uint32_t(req[0]) | (uint32_t(req[1]) << 8) | (uint32_t(req[2]) << 16) | (uint32_t(req[3]) << 24);
      const uint32_t role = uint32_t(req[12]) | (uint32_t(req[13]) << 8) | (uint32_t(req[14]) << 16) | (uint32_t(req[15]) << 24);
      uint8_t macOr = 0;
      for (unsigned i = 0; i < 6; ++i) macOr |= req[4 + i];
      // Live 26C5035r wifip2pd sends version == 0 or 1 with role == 6 (AWDL).
      if (ver > 1u || role != kVirtualIfRoleAwdl || macOr == 0u) {
        a.error = kErrInval;
        return a;
      }
      a.virtualIfRole = role;
      for (unsigned i = 0; i < 6; ++i) a.virtualIfMac[i] = req[4 + i];
      a.effects |= kDoVirtualIfCreate;
      return a;
    }
    case kInfraEnumerated:
      if (s.accept & kAcceptInfraEnumerated) {
        a.accepted = true;
        ++s.acceptedUnknown;
        return a;
      }
      a.error = kErrUnsupported;
      return a;
    default:
      if (s.accept & kAcceptUnknownSets) {
        a.accepted = true;
        ++s.acceptedUnknown;
        return a;
      }
      a.error = kErrUnsupported;
      return a;
    }
  }
  switch (rq.type) {
  case kDriverVersion:
  case kHardwareVersion:
  case kStatusDevName: {   // a NUL-terminated string from offset 0, the rest of the buffer zeros
    const char *text = rq.type == kDriverVersion ? id.driverVersion : rq.type == kHardwareVersion ? id.hardwareVersion : id.devName;
    const uint32_t n = strLen(text, kVersionBytes - 1);
    for (uint32_t i = 0; i < n; ++i) scratch[i] = uint8_t(text[i]);
    a.error = copyOut(rq, io, scratch, kVersionBytes, a);
    return a;
  }
  case kCardCapabilities: {
    for (uint8_t b : kCapBits) scratch[b / 8] |= uint8_t(1u << (b % 8));
    if (s.awdlEnabled) scratch[kCapAwdl / 8] |= uint8_t(1u << (kCapAwdl % 8));
    a.error = bytes(rq, io, scratch, kCapBytes, a);
    return a;
  }
  case kPower: {
    Power *p = reinterpret_cast<Power *>(scratch);
    p->version = 1;
    p->radios = 1;
    p->state[0] = s.power ? 1 : 0;
    a.error = copyOut(rq, io, p, sizeof *p, a);
    return a;
  }
  case kLinkChangedEventData:
    a.error = copyOut(rq, io, &s.linkEvent, sizeof s.linkEvent, a);
    return a;
  case kState:
    a.error = value(rq, io, s.association.state, a);
    return a;
  case kOpMode:
    a.error = value(rq, io, s.association.opMode, a);
    return a;
  case kPhyMode: {
    PhyMode *p = reinterpret_cast<PhyMode *>(scratch);
    p->version = 1;
    p->supported = kPhySupported;
    p->active = activePhyMode(s.association);
    a.error = copyOut(rq, io, p, sizeof *p, a);
    return a;
  }
  case kGuardInterval:
    a.error = value(rq, io, s.association.associated ? s.association.guardIntervalNs : 0u, a);
    return a;
  case kMcs:
    a.error = value(rq, io, s.association.associated ? s.association.mcs : 0u, a);
    return a;
  case kNss:
    a.error = value(rq, io, s.association.associated ? s.association.nss : 0u, a);
    return a;
  case kNoise: {
    Rssi *r = reinterpret_cast<Rssi *>(scratch);
    r->version = 1;
    r->radios = 1;
    for (int i = 0; i < 4; ++i) r->chain[i] = r->extChain[i] = s.association.noise;
    r->aggregate = r->extAggregate = s.association.noise;
    a.error = copyOut(rq, io, r, sizeof *r, a);
    return a;
  }
  case kRssi:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    { Rssi *r = reinterpret_cast<Rssi *>(scratch); r->version = 1; r->radios = 1; r->unit = 0;
      for (int i = 0; i < 4; ++i) r->chain[i] = r->extChain[i] = s.association.rssi;
      r->aggregate = r->extAggregate = s.association.rssi;
      a.error = copyOut(rq, io, r, sizeof *r, a); }
    return a;
  case kChannel:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    if (rq.length == 0 || !rq.data) a.error = value(rq, io, s.association.channel, a);
    else { ChannelAnswer *c = reinterpret_cast<ChannelAnswer *>(scratch); c->version = 1;
      fillChannel(c->channel, s.association.frequency, s.association.channel,
                  s.association.bandwidthMhz, s.association.ht40Above != 0);
      a.error = copyOut(rq, io, c, sizeof *c, a); }
    return a;
  case kRate:
    a.error = s.association.associated ? value(rq, io, s.association.rate, a) : kErrNotAssociated;
    return a;
  case kSsid:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    a.error = bytes(rq, io, s.association.ssid, s.association.ssidLength, a);
    return a;
  case kBssid:
    a.error = s.association.associated ? bytes(rq, io, s.association.bssid, sizeof s.association.bssid, a) : kErrNotAssociated;
    return a;
  case kCurrentNetwork:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    { Bss b = {};
      for (uint32_t i = 0; i < s.scan.count; ++i) {
        const Bss &candidate = s.scan.bss[i];
        bool same = true;
        for (unsigned j = 0; j < 6; ++j) same = same && candidate.bssid[j] == s.association.bssid[j];
        if (same) { b = candidate; break; }
      }
      for (unsigned i = 0; i < 6; ++i) b.bssid[i] = s.association.bssid[i];
      b.ssidLength = s.association.ssidLength; for (unsigned i = 0; i < b.ssidLength; ++i) b.ssid[i] = s.association.ssid[i];
      b.channel = s.association.channel; b.freq = s.association.frequency; b.rssi = s.association.rssi;
      if (s.association.authType >= 2) b.capability |= 0x11; // ESS + privacy even after cache clear
      if (!b.rateCount) {
        b.rateCount = 1;
        b.rates[0] = uint8_t(s.association.rate > 63 ? 126 : s.association.rate * 2);
      }
      ScanResult *r = reinterpret_cast<ScanResult *>(scratch); fillScanResult(*r, b);
      stampScanResult(scratch, s.nowNs);
      a.error = copyOut(rq, io, r, resultBytes(*r), a); }
    return a;
  case kAuthType: {
    const uint32_t upper = s.association.authType == SM8750_WIFI_AUTH_WPA3_SAE ? 0x1000u
                         : s.association.authType == SM8750_WIFI_AUTH_WPA2_ENTERPRISE_SHA256 ? 0x0800u
                         : s.association.authType == SM8750_WIFI_AUTH_WPA2_PSK_SHA256 ? 0x0400u
                         : s.association.authType == SM8750_WIFI_AUTH_WPA2_PSK ? 0x0008u
                         : s.association.authType == SM8750_WIFI_AUTH_WPA2_ENTERPRISE ? 0x0004u
                                                                                      : 0u;
    w[0] = 1; w[1] = 1; w[2] = upper; w[3] = 0;
    a.error = copyOut(rq, io, w, 16, a);
    return a;
  }
  case kRsnIe:
    a.error = s.association.associated ? kErrUnsupported : kErrNotAssociated;
    return a;
  case kAssociateResult:
    a.error = value(rq, io, s.association.result, a);
    return a;
  case kVirtualIfRole:   // an answer may make airportd take the interface for a virtual one: refused unless kAcceptVirtualRole
    if (s.accept & kAcceptVirtualRole) {
      a.accepted = true;
      ++s.acceptedUnknown;
      a.error = value(rq, io, 0, a);
      return a;
    }
    a.error = kErrUnsupported;
    return a;
  case kCountryCode:
    if (!(s.gaps & kGapCountryCode)) {
      a.error = kErrUnsupported;
      return a;
    }
    a.error = bytes(rq, io, s.country, 3, a);
    return a;
  case kChannelsInfo:
    if (!(s.gaps & kGapChannelsInfo)) {
      a.error = kErrUnsupported;
      return a;
    }
    a.error = copyOut(rq, io, scratch, fillChannelsInfo(scratch, kScratchBytes, regulatory), a);
    return a;
  case kSupportedChannels:
  case kHwSupportedChannels: {
    ChannelList *l = reinterpret_cast<ChannelList *>(scratch);
    const uint32_t n = fillChannelList(*l, regulatory);
    a.error = copyOut(rq, io, l, n, a);
    return a;
  }
  case kScanResult: {
    if (!s.power) {
      a.error = kErrPowerOff;
      return a;
    }
    if (s.cacheCleared || s.cursor >= s.scan.count) {
      s.cursor = 0;
      ++s.listEnds;
      a.error = kErrEndOfResults;
      return a;
    }
    ScanResult *r = reinterpret_cast<ScanResult *>(scratch);
    fillScanResult(*r, s.scan.bss[s.cursor]);
    stampScanResult(scratch, s.nowNs);
    a.error = copyOut(rq, io, r, resultBytes(*r), a);
    if (a.error) return a;   // the cursor stays where it is: a faulted record is asked for again (review 2026-11-14 F9)
    ++s.cursor;
    ++s.resultsServed;
    return a;
  }
  default:
    if (s.accept & kAcceptUnknownGets) {
      a.accepted = true;
      ++s.acceptedUnknown;
      a.error = zeros(rq, io, scratch, kScratchBytes, a);
      return a;
    }
    a.error = kErrUnsupported;
    return a;
  }
}

// What a SCAN_REQ or SCAN_REQ_MULTIPLE asks for that this driver acts on: the names (none: every network; a name the buffer
// does not hold whole, or longer than 32 bytes, counts as none) and the scan type (0xffffffff: not read — a short buffer).
struct ScanAsk {
  uint32_t nameCount = 0;
  uint8_t nameLength[kScanNamesMax] = {};
  uint8_t names[kScanNamesMax][kSsidMax] = {};
  uint32_t scanType = 0xffffffffu;
};

// Reads the request's buffer through `io`, into `scratch` (kScratchBytes).
inline void scanReqInfo(const Req &rq, const UserIo &io, ScanAsk &ask, uint8_t *scratch)
{
  ask = ScanAsk();
  const bool multiple = rq.type == kScanReqMultiple;
  const uint32_t typeAt = multiple ? kScanMultiTypeAt : kScanReqTypeAt;
  if (rq.length < (multiple ? kScanMultiEntriesAt : kScanReqSsidAt) || detail::copyIn(rq, io, scratch, typeAt + 4)) return;
  auto word = [scratch](uint32_t at) {
    return uint32_t(scratch[at]) | uint32_t(scratch[at + 1]) << 8 | uint32_t(scratch[at + 2]) << 16 |
           uint32_t(scratch[at + 3]) << 24;
  };
  auto take = [&](uint32_t lengthAt, uint32_t bytesAt) {
    const uint32_t length = word(lengthAt);
    if (!length || length > kSsidMax || rq.length < bytesAt + length || ask.nameCount == kScanNamesMax) return;
    ask.nameLength[ask.nameCount] = uint8_t(length);
    for (uint32_t i = 0; i < length; ++i) ask.names[ask.nameCount][i] = scratch[bytesAt + i];
    ++ask.nameCount;
  };
  if (!multiple) {
    take(kScanReqSsidLengthAt, kScanReqSsidAt);
  } else {
    const uint32_t entries = word(kScanMultiCountAt);
    for (uint32_t k = 0; entries <= kScanMultiEntriesMax && k < entries; ++k) {
      const uint32_t at = kScanMultiEntriesAt + k * kScanMultiEntryBytes;
      if (rq.length < at + 8) break;
      take(at + 4, at + 8);
    }
  }
  if (rq.length >= typeAt + 4) ask.scanType = word(typeAt);
}

// Whether an access point of the list says the name (a network that hides its name says none).
inline bool scanListNames(const ScanSnapshot &list, const uint8_t *name, uint32_t length)
{
  for (uint32_t i = 0; i < list.count; ++i) {
    const Bss &b = list.bss[i];
    if (b.hidden || b.ssidLength != length) continue;
    bool same = true;
    for (uint32_t k = 0; k < length && same; ++k) same = b.ssid[k] == name[k];
    if (same) return true;
  }
  return false;
}

// Whether a scan goes on the air (the radio on, and not the held results): every live scan does, and its end is reported
// when the radio's scan ended (ScanEnds).
inline bool scanAskLive(const State &s, const ScanAsk &ask) { return s.power && ask.scanType != kScanTypeCached; }

// The names of a live scan that the held list does not say, into `probe` (their count returned): an access point that hides its
// name answers only a probe request that carries it, so the radio's scan for this one probes for them (WifiNameScan.h).
inline uint32_t scanAskProbes(const State &s, const ScanAsk &ask, ScanAsk &probe)
{
  probe = ScanAsk();
  probe.scanType = ask.scanType;
  if (!scanAskLive(s, ask)) return 0;
  for (uint32_t k = 0; k < ask.nameCount && k < kScanNamesMax; ++k) {
    if (scanListNames(s.scan, ask.names[k], ask.nameLength[k])) continue;
    probe.nameLength[probe.nameCount] = ask.nameLength[k];
    for (uint32_t i = 0; i < kSsidMax; ++i) probe.names[probe.nameCount][i] = ask.names[k][i];
    ++probe.nameCount;
  }
  return probe.nameCount;
}

inline void scanAskWipe(ScanAsk &ask)
{
  volatile uint8_t *raw = reinterpret_cast<volatile uint8_t *>(&ask);
  for (uint32_t i = 0; i < sizeof ask; ++i) raw[i] = 0;
}

// The scan events the front end owes airportd (27.3):
//   SCAN_DONE (10), one for every live SCAN_REQ / SCAN_REQ_MULTIPLE it accepted, when that scan's results are there: the
//     framework's Apple80211Scan waits for it before it reads them (CARD_CAPABILITIES bit 46) and is its only reader
//     (__eventRead 0x1c4662114; airportd's _bsd_80211_event_callback drops 10, 0x100071aa0-0x100071ab4). Kinds:
//       radio: the radio's ask with that serial ended (sm8750_wifi_scan_done: every ask up to that serial ended);
//       now:   the radio could not take it (not up): at once, the list as it is;
//       held:  the held results (type 3): none, the framework does not wait for them (Apple80211Scan skips the wait for
//              type 3), and a SCAN_DONE nobody waits for would end the next live scan's wait before that scan ran.
//   SCAN_CACHE_UPDATED (15), when the published scan list changed: airportd (airportdProcessDriverEvent 0x1000558b0) then
//     re-derives its country from its scan cache, and starts an auto-join only for a 4-byte nonzero payload, which this
//     driver never sends; no request of its own answers it.
enum ScanEndKind : uint32_t { kScanEndHeld = 0, kScanEndNow, kScanEndRadio };
struct ScanEnds {
  uint32_t radioAsked = 0, radioDone = 0;  // the last serial asked of the radio, the last one whose end went out
  uint32_t listSeen = 0;                   // the published lists counted at the last look
  bool listKnown = false;
};

inline ScanEndKind scanEndKind(uint32_t scanType, bool radioAsked)
{
  return scanType == kScanTypeCached ? kScanEndHeld : radioAsked ? kScanEndRadio : kScanEndNow;
}

// `serial`: the radio's ask (kScanEndRadio). With none owed, the one before it is taken as ended (the radio's serials run on
// across this front end's restarts). A held-results scan owes nothing.
inline void scanEndOwed(ScanEnds &e, ScanEndKind kind, uint32_t serial)
{
  if (kind != kScanEndRadio) return;
  if (e.radioAsked == e.radioDone) e.radioDone = serial - 1;
  e.radioAsked = serial;
}

// The radio's last ended ask (`done`): the number of the radio's scans whose ends are due now (each ask's serial is one more
// than the one before; a serial at or before the last one posted is nothing new).
inline uint32_t scanEndsFromRadio(ScanEnds &e, uint32_t done)
{
  const uint32_t ahead = e.radioAsked - e.radioDone;   // asks owed
  const uint32_t moved = done - e.radioDone;
  if (!moved || moved > ahead) return 0;
  e.radioDone = done;
  return moved;
}

// The lists published so far (`published`): whether one was published since the last look (the first look only counts).
inline bool scanListChanged(ScanEnds &e, uint32_t published)
{
  const bool changed = e.listKnown && published != e.listSeen;
  e.listSeen = published;
  e.listKnown = true;
  return changed;
}

// The user client's request data may ride inside the structure the client passed — kernel memory the kext holds — instead of
// at a user address; their macOS-27.3 finding is that copyout of it faults (their EFAULT fix: memcpy). True, and the offset
// within [base, base+bytes), when the whole of [at, at+n) lies there; the checks are overflow-safe (an at below base or an
// end above bytes cannot wrap into a match).
inline bool shengKernelBuffer(uint64_t at, uint32_t n, const void *base, uint32_t bytes, uint32_t &offset)
{
  // A null/empty descriptor is not a kernel buffer.  Do not turn (nullptr, 0)
  // into a successful match that would call memcpy with a null destination.
  if (!base || !bytes) return false;
  const uint64_t b = reinterpret_cast<uintptr_t>(base);
  if (at < b) return false;
  const uint64_t into = at - b;
  if (into > bytes || n > bytes - into) return false;
  offset = uint32_t(into);
  return true;
}

// ------------------------------------------------------------------------------------------- the log: one line per kind
// A request's kind for the log: its number, direction, length and result. The kext logs each kind once (and counts the rest).
struct Seen {
  static constexpr uint32_t kMax = 192;
  uint64_t keys[kMax] = {};
  uint32_t count = 0, overflow = 0;
  void clear()
  {
    for (uint32_t i = 0; i < kMax; ++i) keys[i] = 0;
    count = overflow = 0;
  }
  // true the first time a kind is seen (and remembered); false after (and when the table is full: counted in overflow)
  bool first(int32_t type, bool set, uint32_t length, int error)
  {
    // The length is folded, not cut (review F10: two requests of the same kind whose lengths differ above 16 bits were one).
    const uint32_t folded = (length ^ (length >> 16)) & 0xffffu;
    const uint64_t key = uint64_t(uint32_t(type)) << 32 | uint64_t(set ? 1u : 0u) << 31 | uint64_t(folded) << 8 |
                         uint64_t(uint32_t(error) & 0xffu);
    for (uint32_t i = 0; i < count; ++i)
      if (keys[i] == key) return false;
    if (count == kMax) {
      ++overflow;
      return false;
    }
    keys[count++] = key;
    return true;
  }
};

}  // namespace a80211
}  // namespace sm8750wifi
