// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Wifi level 8: the portable side of the network boundary (Sm8750WifiNet.h): the 802.1X port's messages read and built,
// the EAPOL frames wrapped and unwrapped, the keys' order (the pairwise key before the group key), the frame queues between
// the threads that hand frames in and the one that sends them, and the handshake's message numbers for the log. Nothing here
// locks, allocates or sleeps: the kext wraps each piece in its own lock (host tests: tests/net_host.cpp).
#pragma once
#include <stdint.h>
#include "Sm8750WifiNet.h"
#include "WifiHw.h"

namespace sm8750wifi {

namespace netdetail {
inline void put16(uint8_t *at, uint32_t v)
{
  at[0] = uint8_t(v);
  at[1] = uint8_t(v >> 8);
}
inline void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
inline uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }
inline uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
inline void copy(uint8_t *to, const uint8_t *from, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) to[i] = from[i];
}
inline void wipe(volatile uint8_t *at, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) at[i] = 0;
}
}  // namespace netdetail

constexpr uint32_t kNetHdrBytes = sizeof(sm8750_wifi_8021x_hdr);
static_assert(sizeof(sm8750_wifi_8021x_hdr) == 8, "the header's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_link) == 164, "the link message's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_eapol) == 12, "the EAPOL part's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_key) == 48, "the key message's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_request) == 8, "the request's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_result) == 12, "the result's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_profile) == 108, "the profile message's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_auth) == 126, "the authentication message's size is part of the boundary");
static_assert(sizeof(sm8750_wifi_8021x_pmk) == 40, "the PMK message's size is part of the boundary");

// ---------------------------------------------------------------------------------------------- the client's requests
enum NetRequestKind : uint32_t {
  kNetReqNone = 0, kNetReqEapol, kNetReqKey, kNetReqAuthorize, kNetReqLinkQuery, kNetReqLeave, kNetReqAuth
};

struct NetRequest {
  uint32_t kind = kNetReqNone;
  uint32_t type = 0, seq = 0, generation = 0;
  // EAPOL_TX
  const uint8_t *pdu = nullptr;
  uint32_t pduLength = 0;
  // KEY
  sm8750_wifi_8021x_key key = {};
  // AUTH_TX
  sm8750_wifi_8021x_auth auth = {};
  // LEAVE
  uint16_t reason = 0;
  int error = 0;   // why the message was refused (an errno), 0 when it was read
};

// One message of the client, read. The key's bytes are copied into the request (the caller wipes it when done).
inline NetRequest netParseRequest(const uint8_t *m, uint32_t length)
{
  using namespace netdetail;
  NetRequest r;
  if (!m || length < kNetHdrBytes || get16(m + 2) != length) {
    r.error = 22;   // EINVAL
    return r;
  }
  r.type = get16(m);
  r.seq = get32(m + 4);
  const uint8_t *body = m + kNetHdrBytes;
  const uint32_t bodyLength = length - kNetHdrBytes;
  switch (r.type) {
  case SM8750_WIFI_8021X_EAPOL_TX: {
    if (bodyLength < sizeof(sm8750_wifi_8021x_eapol)) break;
    r.generation = get32(body);
    r.pduLength = get16(body + 10);
    if (r.pduLength < 4 || r.pduLength > SM8750_WIFI_8021X_EAPOL_MAX || sizeof(sm8750_wifi_8021x_eapol) + r.pduLength != bodyLength)
      break;
    r.pdu = body + sizeof(sm8750_wifi_8021x_eapol);
    r.kind = kNetReqEapol;
    return r;
  }
  case SM8750_WIFI_8021X_KEY: {
    if (bodyLength != sizeof(sm8750_wifi_8021x_key)) break;
    copy(reinterpret_cast<uint8_t *>(&r.key), body, sizeof r.key);
    r.generation = r.key.generation;
    const bool ccmp = r.key.cipher == kRsnCipherCcmp, tkip = r.key.cipher == kRsnCipherTkip,
               cmac = r.key.cipher == kWmiCipherCmac;
    if (r.key.group > 1 || (!ccmp && !tkip && !cmac) || ((tkip || cmac) && !r.key.group)) break;
    if (((ccmp || cmac) && r.key.key_len != 16) || (tkip && r.key.key_len != 32)) break;
    if (!r.key.group) {
      if (r.key.index != 0) break;
    } else if (cmac) {
      if (r.key.index != 4 && r.key.index != 5) break;
    } else {
      if (r.key.index < 1 || r.key.index > 3) break;
    }
    r.kind = kNetReqKey;
    return r;
  }
  case SM8750_WIFI_8021X_AUTHORIZE:
  case SM8750_WIFI_8021X_LINK_QUERY:
  case SM8750_WIFI_8021X_LEAVE:
    if (bodyLength != sizeof(sm8750_wifi_8021x_request)) break;
    r.generation = get32(body);
    r.reason = uint16_t(get16(body + 4));
    r.kind = r.type == SM8750_WIFI_8021X_AUTHORIZE ? kNetReqAuthorize : r.type == SM8750_WIFI_8021X_LEAVE ? kNetReqLeave
                                                                                                     : kNetReqLinkQuery;
    return r;
  case SM8750_WIFI_8021X_AUTH_TX: {
    if (bodyLength != sizeof(sm8750_wifi_8021x_auth)) break;
    copy(reinterpret_cast<uint8_t *>(&r.auth), body, sizeof r.auth);
    r.generation = r.auth.generation;
    const uint16_t tx = r.auth.transaction;
    if (tx == SM8750_WIFI_8021X_AUTH_TX_VERIFIED || tx == SM8750_WIFI_8021X_AUTH_TX_MISMATCH) {
      if (r.auth.payload_len != 0 || r.auth.status != 0 || r.auth.pmkid_len != 0) break;
    } else if (tx == SM8750_WIFI_8021X_AUTH_TX_COMMIT) {
      if (r.auth.payload_len != SM8750_WIFI_8021X_AUTH_COMMIT_BYTES ||
          (r.auth.status != 0 && r.auth.status != SM8750_WIFI_SAE_H2E_STATUS) ||
          (r.auth.pmkid_len != 0 && r.auth.pmkid_len != SM8750_WIFI_8021X_AUTH_PMKID_BYTES))
        break;
    } else if (tx == SM8750_WIFI_8021X_AUTH_TX_CONFIRM) {
      if (r.auth.payload_len != SM8750_WIFI_8021X_AUTH_CONFIRM_BYTES || r.auth.status != 0 ||
          (r.auth.pmkid_len != 0 && r.auth.pmkid_len != SM8750_WIFI_8021X_AUTH_PMKID_BYTES))
        break;
    } else {
      break;
    }
    r.kind = kNetReqAuth;
    return r;
  }
  default:
    break;
  }
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.key), sizeof r.key);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.auth), sizeof r.auth);
  r.kind = kNetReqNone;
  r.error = 22;
  return r;
}

inline void netWipeRequest(NetRequest &r)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.key), sizeof r.key);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.auth), sizeof r.auth);
  r.pdu = nullptr;
}

// ------------------------------------------------------------------------------------------- the kext's messages
inline uint32_t netHeader(uint8_t *m, uint32_t type, uint32_t length, uint32_t seq)
{
  netdetail::put16(m, type);
  netdetail::put16(m + 2, length);
  netdetail::put32(m + 4, seq);
  return kNetHdrBytes;
}

inline uint32_t netBuildLink(uint8_t *m, uint32_t capacity, uint32_t seq, const sm8750_wifi_8021x_link &link)
{
  const uint32_t length = kNetHdrBytes + sizeof link;
  if (!m || capacity < length) return 0;
  netHeader(m, SM8750_WIFI_8021X_LINK, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&link), sizeof link);
  return length;
}

inline uint32_t netBuildProfile(uint8_t *m, uint32_t capacity, uint32_t seq, const sm8750_wifi_8021x_profile &profile)
{
  const uint32_t length = kNetHdrBytes + sizeof profile;
  if (!m || capacity < length) return 0;
  netHeader(m, SM8750_WIFI_8021X_PROFILE, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&profile), sizeof profile);
  return length;
}

inline uint32_t netBuildEapolRx(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t generation, const uint8_t *peer,
                                const uint8_t *pdu, uint32_t pduLength)
{
  using namespace netdetail;
  const uint32_t length = kNetHdrBytes + sizeof(sm8750_wifi_8021x_eapol) + pduLength;
  if (!m || !pdu || pduLength > SM8750_WIFI_8021X_EAPOL_MAX || capacity < length) return 0;
  netHeader(m, SM8750_WIFI_8021X_EAPOL_RX, length, seq);
  uint8_t *body = m + kNetHdrBytes;
  put32(body, generation);
  for (unsigned i = 0; i < 6; ++i) body[4 + i] = peer ? peer[i] : 0;
  put16(body + 10, pduLength);
  copy(body + sizeof(sm8750_wifi_8021x_eapol), pdu, pduLength);
  return length;
}

inline uint32_t netBuildResult(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t request, int status, uint32_t detail,
                               uint32_t generation)
{
  using namespace netdetail;
  const uint32_t length = kNetHdrBytes + sizeof(sm8750_wifi_8021x_result);
  if (!m || capacity < length) return 0;
  netHeader(m, SM8750_WIFI_8021X_RESULT, length, seq);
  uint8_t *body = m + kNetHdrBytes;
  put16(body, request);
  put16(body + 2, uint32_t(uint16_t(int16_t(status))));
  put32(body + 4, detail);
  put32(body + 8, generation);
  return length;
}

inline uint32_t netBuildAuthRx(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t generation, uint16_t transaction,
                               uint16_t status, const uint8_t *payload, uint32_t payloadLength)
{
  const uint32_t length = kNetHdrBytes + sizeof(sm8750_wifi_8021x_auth);
  if (!m || !payload || capacity < length) return 0;
  const uint32_t want = transaction == SM8750_WIFI_8021X_AUTH_TX_COMMIT ? SM8750_WIFI_8021X_AUTH_COMMIT_BYTES
                        : transaction == SM8750_WIFI_8021X_AUTH_TX_CONFIRM ? SM8750_WIFI_8021X_AUTH_CONFIRM_BYTES : 0;
  if (!want || payloadLength != want) return 0;
  sm8750_wifi_8021x_auth a = {};
  a.generation = generation;
  a.transaction = transaction;
  a.payload_len = uint16_t(payloadLength);
  a.status = status;
  netdetail::copy(a.payload, payload, payloadLength);
  netHeader(m, SM8750_WIFI_8021X_AUTH_RX, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&a), sizeof a);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&a), sizeof a);
  return length;
}

inline uint32_t netBuildPmk(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t generation,
                            const uint8_t pmk[SM8750_WIFI_8021X_PMK_BYTES])
{
  const uint32_t length = kNetHdrBytes + sizeof(sm8750_wifi_8021x_pmk);
  if (!m || !pmk || !generation || capacity < length) return 0;
  sm8750_wifi_8021x_pmk body = {};
  body.version = SM8750_WIFI_8021X_PMK_VERSION;
  body.generation = generation;
  netdetail::copy(body.pmk, pmk, SM8750_WIFI_8021X_PMK_BYTES);
  netHeader(m, SM8750_WIFI_8021X_PMK, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&body), sizeof body);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&body), sizeof body);
  return length;
}

// ------------------------------------------------------------------------------------------------ EAPOL frames
// Our RSN element (and optional 3-byte SAE H2E RSNXE) as the association request carries it (WifiDot11.h builds the same bytes):
// 22 bytes without PMKID, 40 bytes with 1 SAE PMKID, plus 3 bytes when saeH2e is enabled.
inline uint32_t netRsnElement(uint8_t *out, uint32_t capacity, uint8_t group, uint8_t pairwise, uint8_t akm,
                              uint16_t rsnCaps = 0, const uint8_t *pmkid = nullptr, bool saeH2e = false)
{
  const uint32_t rsnBytes = pmkid ? 40u : 22u;
  const uint32_t total = rsnBytes + (saeH2e ? 3u : 0u);
  if (!out || capacity < total) return 0;
  const uint8_t e[22] = {kDot11ElementRsn, uint8_t(rsnBytes - 2u), 1, 0, 0x00, 0x0f, 0xac, group, 1, 0, 0x00, 0x0f,
                         0xac, pairwise, 1, 0, 0x00, 0x0f, 0xac, akm, uint8_t(rsnCaps), uint8_t(rsnCaps >> 8)};
  netdetail::copy(out, e, 22);
  uint32_t at = 22;
  if (pmkid) {
    netdetail::put16(out + at, 1);
    at += 2;
    netdetail::copy(out + at, pmkid, 16);
    at += 16;
  }
  if (saeH2e) {
    out[at++] = SM8750_WIFI_RSNXE_ID;
    out[at++] = 1;
    out[at++] = SM8750_WIFI_RSNXE_H2E;
  }
  return at;
}

// An EAPOL PDU into an Ethernet frame: to the access point, from the station, type 0x888e.
inline uint32_t netEapolFrame(uint8_t *f, uint32_t capacity, const uint8_t *own, const uint8_t *bssid, const uint8_t *pdu,
                              uint32_t pduLength)
{
  if (!f || !own || !bssid || !pdu || capacity < 14 + pduLength) return 0;
  netdetail::copy(f, bssid, 6);
  netdetail::copy(f + 6, own, 6);
  f[12] = uint8_t(kEtherTypeEapol >> 8);
  f[13] = uint8_t(kEtherTypeEapol);
  netdetail::copy(f + 14, pdu, pduLength);
  return 14 + pduLength;
}

// Which message of the handshakes an EAPOL PDU is, for the log (protocol fields only, nothing of the keys): 1-4 the four-way
// handshake's, 5 the group key handshake's first, 6 its second, 0 an EAPOL frame that is not a key frame or not one of those.
struct EapolKind {
  uint32_t message = 0;
  uint32_t type = 0, descriptor = 0, keyInfo = 0, keyDataLength = 0;
};
constexpr uint32_t kEapolTypeEap = 0, kEapolTypeStart = 1, kEapolTypeLogoff = 2, kEapolTypeKey = 3;
constexpr uint32_t kNativeEapolHeaderBytes = 14 + 4 + 4;   // Ethernet + EAPOL + fixed 4-byte EAP header

inline bool netIsEapol(const uint8_t *header)
{
  return header[12] == uint8_t(kEtherTypeEapol >> 8) && header[13] == uint8_t(kEtherTypeEapol);
}

// Validate a native macOS eapolclient (PF_NDRV on en0) EAPOL frame.
// RX accepts EAP-Packet (type 0) from AP -> station (allowing trailing Ethernet padding);
// TX accepts EAP-Packet (0), EAPOL-Start (1), or EAPOL-Logoff (2) from station -> AP.
// EAPOL-Key (type 3) is always rejected here and stays strictly on the private 802.1X socket.
inline bool netNativeEapol(const uint8_t *frame, uint32_t headerBytes, uint32_t length, const uint8_t *source,
                           const uint8_t *destination, bool tx)
{
  if (!frame || !source || !destination || headerBytes < 18 || length < 18 ||
      length > 14 + SM8750_WIFI_8021X_EAPOL_MAX)
    return false;
  if (!netIsEapol(frame)) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (frame[i] != destination[i] || frame[6 + i] != source[i]) return false;
  const uint32_t type = frame[15], body = uint32_t(frame[16]) << 8 | frame[17];
  if (body > length - 18 || (tx && body != length - 18)) return false;
  if (type == kEapolTypeEap) {
    if (headerBytes < kNativeEapolHeaderBytes || body < 4) return false;
    const uint32_t eapLen = uint32_t(frame[20]) << 8 | frame[21];
    return tx ? (eapLen == body) : (eapLen >= 4 && eapLen <= body);
  }
  return tx && body == 0 && (type == kEapolTypeStart || type == kEapolTypeLogoff);
}

enum class NetTraffic : uint8_t { data, nativeEap, handshake };

struct NetInterfaceTx {
  bool open = false;
  NetTraffic traffic = NetTraffic::data;
};

// Classify an en0 TX frame against the current link state. Any 0x888e frame on en0 is rejected
// unless it is a valid native EAP/Start/Logoff frame on an active Enterprise association.
inline NetInterfaceTx netInterfaceTx(bool enterprise, bool txData, bool txEapol, const uint8_t *header,
                                     uint32_t headerBytes, uint32_t length, const uint8_t *own, const uint8_t *bssid)
{
  if (!header || headerBytes < 14 || length < 14) return {};
  if (netIsEapol(header)) {
    if (!enterprise || !txEapol) return {};
    return {netNativeEapol(header, headerBytes, length, own, bssid, true), NetTraffic::nativeEap};
  }
  return {txData, NetTraffic::data};
}
constexpr uint32_t kEapolKeyInfoPairwise = 1u << 3, kEapolKeyInfoInstall = 1u << 6, kEapolKeyInfoAck = 1u << 7,
                   kEapolKeyInfoMic = 1u << 8, kEapolKeyInfoSecure = 1u << 9, kEapolKeyInfoEncrypted = 1u << 12;
constexpr uint32_t kEapolKeyFixedBytes = 4 + 95;   // the 802.1X header and the key frame's fields up to its data length

inline EapolKind netEapolKind(const uint8_t *pdu, uint32_t length)
{
  EapolKind k;
  if (!pdu || length < 4) return k;
  k.type = pdu[1];
  if (k.type != kEapolTypeKey || length < kEapolKeyFixedBytes) return k;
  k.descriptor = pdu[4];
  k.keyInfo = uint32_t(pdu[5]) << 8 | pdu[6];
  k.keyDataLength = uint32_t(pdu[4 + 93]) << 8 | pdu[4 + 94];
  const uint32_t i = k.keyInfo;
  const bool pairwise = i & kEapolKeyInfoPairwise, ack = i & kEapolKeyInfoAck, mic = i & kEapolKeyInfoMic,
             secure = i & kEapolKeyInfoSecure, install = i & kEapolKeyInfoInstall;
  if (pairwise) {
    if (ack && !mic) k.message = 1;
    else if (ack && mic && install) k.message = 3;
    else if (!ack && mic && !secure) k.message = 2;
    else if (!ack && mic && secure) k.message = 4;
  } else {
    if (ack && mic) k.message = 5;
    else if (!ack && mic) k.message = 6;
  }
  return k;
}

inline const char *netEapolMessageName(uint32_t message)
{
  switch (message) {
  case 1: return "message 1 of the four-way handshake";
  case 2: return "message 2 of the four-way handshake";
  case 3: return "message 3 of the four-way handshake";
  case 4: return "message 4 of the four-way handshake";
  case 5: return "message 1 of the group key handshake";
  case 6: return "message 2 of the group key handshake";
  default: return "an EAPOL frame that is not one of the handshakes' key messages";
  }
}

// ---------------------------------------------------------------------------------------------- the frame queue
// Frames handed in by other threads (en0's output, the 802.1X port's EAPOL_TX) for the ladder's thread to send; a fixed ring
// of copies. EAPOL frames may go out before the port is open; the others only after. Sized to SM8750_WIFI_NET_QUEUE_SLOTS
// (512, matching kDpTclEntries) so burst uploads do not stall IOBasicOutputQueue prematurely.
constexpr uint32_t kNetQueueSlots = SM8750_WIFI_NET_QUEUE_SLOTS;
struct NetFrame {
  uint16_t length = 0;
  uint8_t csumFlags = 0;
  NetTraffic traffic = NetTraffic::data;
  uint8_t bytes[SM8750_WIFI_NET_FRAME_MAX];
  bool isControl() const { return traffic != NetTraffic::data; }
};
struct NetQueue {
  // The slots are the owner's: the kext allocates them once at its start, up to kNetQueueSlots (~800 KiB: not in its static
  // data, which the kernel collection places in the few gaps its own data leaves). None: every frame is refused as "full".
  NetFrame *slot = nullptr;
  uint32_t slots = 0;
  uint32_t head = 0, tail = 0;   // head: the next slot written; tail: the next one sent
  bool stalled = false;          // a family-owned mbuf awaits space
  uint32_t highWater = 0, dataCount = 0;
  uint32_t queued = 0, full = 0, sent = 0, dropped = 0;
};

inline uint32_t netQueueCount(const NetQueue &q) { return q.slots ? (q.head + q.slots - q.tail) % q.slots : 0; }

// Leave one usable slot for the supplicant during a group rekey under load.
inline uint32_t netDataCapacity(const NetQueue &q)
{
  return q.slots > 2 ? q.slots - 2 : uint32_t(q.slots == 2);
}

enum class NetOffer { queued, down, full, retry, badFrame };

template <class Copy>
inline NetOffer netOffer(NetQueue &q, bool open, NetTraffic traffic, bool canRetry, uint32_t length, Copy copy,
                         uint32_t csumFlags = 0)
{
  const bool control = traffic != NetTraffic::data;
  if (!open) return NetOffer::down;
  if (length < 14 || length > SM8750_WIFI_NET_FRAME_MAX) return NetOffer::badFrame;
  if (q.slots < 2 || netQueueCount(q) == q.slots - 1 || (!control && q.dataCount >= netDataCapacity(q))) {
    ++q.full;
    if (!canRetry || q.slots < 2) return NetOffer::full;
    q.stalled = true;
    return NetOffer::retry;
  }
  NetFrame &f = q.slot[q.head];
  if (!copy(f)) return NetOffer::badFrame;
  if (!control) ++q.dataCount;
  f.csumFlags = control ? 0 : uint8_t(csumFlags & SM8750_WIFI_CSUM_MASK);
  f.traffic = traffic;
  f.length = uint16_t(length);
  q.head = (q.head + 1) % q.slots;
  const uint32_t used = netQueueCount(q);
  if (used > q.highWater) q.highWater = used;
  ++q.queued;
  return NetOffer::queued;
}

template <class Copy>
inline NetOffer netOffer(NetQueue &q, bool open, bool control, bool canRetry, uint32_t length, Copy copy,
                         uint32_t csumFlags = 0)
{
  return netOffer(q, open, control ? NetTraffic::handshake : NetTraffic::data, canRetry, length, copy, csumFlags);
}

inline bool netQueuePut(NetQueue &q, const uint8_t *frame, uint32_t length, bool eapol)
{
  return frame && netOffer(q, true, eapol ? NetTraffic::handshake : NetTraffic::data, false, length, [&](NetFrame &f) {
    netdetail::copy(f.bytes, frame, length);
    return true;
  }) == NetOffer::queued;
}

inline bool netQueueWake(const NetQueue &q, bool waiting) { return waiting && netQueueCount(q) == 1; }

// Resume once the software ring has drained to half the usable data quota (matches Sm8750UsbNet's size / 2 low-water mark).
inline bool netQueueResume(NetQueue &q)
{
  if (!q.stalled || netQueueCount(q) > netDataCapacity(q) / 2) return false;
  q.stalled = false;
  return true;
}

inline const NetFrame *netQueuePeek(const NetQueue &q) { return q.head == q.tail ? nullptr : &q.slot[q.tail]; }

inline void netQueuePop(NetQueue &q, bool sent)
{
  if (q.head == q.tail) return;
  if (!q.slot[q.tail].isControl()) --q.dataCount;
  q.slot[q.tail].length = 0;
  q.slot[q.tail].csumFlags = 0;
  q.slot[q.tail].traffic = NetTraffic::data;
  q.tail = (q.tail + 1) % q.slots;
  if (sent) ++q.sent;
  else ++q.dropped;
}

inline void netQueueClear(NetQueue &q)
{
  q.stalled = false;
  while (q.head != q.tail) netQueuePop(q, false);
}

// The owner returns to RX, completions and station control between slices. A blocked head
// waits for the next hardware poll even when producers continue to fill the tail.
enum class TxStep { empty, advanced, blocked };
enum class TxSlice { empty, budget, blocked };
template <class Step> inline TxSlice netDrain(unsigned budget, Step step)
{
  for (unsigned i = 0; i < budget; ++i) {
    const TxStep result = step();
    if (result == TxStep::empty) return TxSlice::empty;
    if (result == TxStep::blocked) return TxSlice::blocked;
  }
  return TxSlice::budget;
}

inline bool netShouldWait(const NetQueue &q, bool blocked) { return blocked || q.head == q.tail; }

// Batch consecutive data-frame deliveries under a single hold and flush before control/EAPOL handoff or poll end.
template <class Acquire, class Deliver, class Flush>
class NetRxBatch {
  Acquire acquire_;
  Deliver deliver_;
  Flush flush_;
  bool holding_ = false;
  bool queued_ = false;

 public:
  NetRxBatch(Acquire acquire, Deliver deliver, Flush flush)
      : acquire_(acquire), deliver_(deliver), flush_(flush) {}
  ~NetRxBatch() { flush(); }

  bool deliver(const uint8_t *frame, uint32_t length, uint32_t csumValid)
  {
    if (!holding_) holding_ = acquire_();
    if (!holding_) return false;
    if (!deliver_(frame, length, csumValid)) return false;
    queued_ = true;
    return true;
  }

  void flush()
  {
    if (!holding_) return;
    const bool hadFrames = queued_;
    queued_ = false;
    holding_ = false;
    flush_(hadFrames);
  }
};

// ----------------------------------------------------------------------------------------------------- the keys
// The firmware of this chip family installs a group key only after the pairwise one: a group key that comes first waits here
// until the pairwise key's completion. One firmware key is in flight at a time (its completion event names it).
// IGTK (cipher 7, key indices 4 and 5) is handled purely in host software after the pairwise key completes, matching
// ath12k_mac_op_set_key(), and tracked separately so a GTK failure cannot be masked by IGTK completion.
struct NetKeys {
  sm8750_wifi_8021x_key pairwise = {}, group = {}, igtk = {};
  uint32_t pairwiseSeq = 0, groupSeq = 0, igtkSeq = 0;
  bool pairwiseWaiting = false, groupWaiting = false, igtkWaiting = false;   // given by the client, not installed yet
  bool inFlight = false, inFlightGroup = false, inFlightPeerSet = false;
  uint32_t inFlightSeq = 0, inFlightVdev = 0, inFlightIndex = 0;
  uint8_t inFlightPeer[6] = {};
  uint64_t inFlightAt = 0;
  bool pairwiseDone = false, groupDone = false, igtkDone = false, keyFailed = false;
  // Set if a firmware key command timed out or was still in flight across teardown:
  // WMI_VDEV_INSTALL_KEY_COMPLETE_EVENT carries no generation number, so a late reply from
  // a previous association could otherwise match a new association to the same BSSID.
  // Cleared only by netKeysRadioReset() after the chip is powered down and firmware reloads.
  bool completionUncertain = false;
  uint32_t installed = 0, refused = 0;
};

inline bool netKeysIsIgtk(const sm8750_wifi_8021x_key &key)
{
  return key.group != 0 && key.cipher == kWmiCipherCmac;
}

inline void netKeysReset(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  const uint32_t installed = k.installed, refused = k.refused;
  const bool uncertain = k.completionUncertain || k.inFlight;
  renew(k);
  k.completionUncertain = uncertain;
  k.installed = installed;
  k.refused = refused;
}

// Called only after the radio has been powered down and before firmware reloads on a fresh pass.
inline void netKeysRadioReset(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  const uint32_t installed = k.installed, refused = k.refused;
  renew(k);
  k.installed = installed;
  k.refused = refused;
}

// Client socket disconnected while the association may still be live: wipe unsent keys and orphan any
// in-flight completion sequence so a later client never receives a stale RESULT, while preserving
// pairwiseDone/groupDone/igtkDone and in-flight firmware tracking for the association.
inline void netKeysClientDisconnect(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  k.pairwiseWaiting = k.groupWaiting = k.igtkWaiting = false;
  k.pairwiseSeq = k.groupSeq = k.igtkSeq = 0;
  k.inFlightSeq = 0;
}

// A key of the client's. False (EBUSY / uncertain firmware state) when refused.
inline bool netKeysOffer(NetKeys &k, const sm8750_wifi_8021x_key &key, uint32_t seq)
{
  if (k.completionUncertain) return false;
  if (netKeysIsIgtk(key)) {
    if (k.igtkWaiting) return false;
    netdetail::copy(reinterpret_cast<uint8_t *>(&k.igtk), reinterpret_cast<const uint8_t *>(&key), sizeof key);
    k.igtkSeq = seq;
    k.igtkWaiting = true;
    k.igtkDone = false;
    k.keyFailed = false;
    return true;
  }
  if (key.group) {
    if (k.groupWaiting) return false;
    netdetail::copy(reinterpret_cast<uint8_t *>(&k.group), reinterpret_cast<const uint8_t *>(&key), sizeof key);
    k.groupSeq = seq;
    k.groupWaiting = true;
    k.groupDone = false;
    k.keyFailed = false;
    return true;
  }
  if (k.pairwiseWaiting) return false;
  netdetail::copy(reinterpret_cast<uint8_t *>(&k.pairwise), reinterpret_cast<const uint8_t *>(&key), sizeof key);
  k.pairwiseSeq = seq;
  k.pairwiseWaiting = true;
  k.pairwiseDone = false;
  k.keyFailed = false;
  return true;
}

// The next firmware key to send now, if any: pairwise first, group only after pairwise completes.
inline const sm8750_wifi_8021x_key *netKeysNext(const NetKeys &k, uint32_t *seq)
{
  if (k.completionUncertain || k.inFlight) return nullptr;
  if (k.pairwiseWaiting) {
    if (seq) *seq = k.pairwiseSeq;
    return &k.pairwise;
  }
  if (k.groupWaiting && k.pairwiseDone) {
    if (seq) *seq = k.groupSeq;
    return &k.group;
  }
  return nullptr;
}

// The firmware key netKeysNext gave went out: its copy is wiped, its completion awaited.
inline void netKeysSent(NetKeys &k, bool group, uint64_t nowMs, uint32_t vdevId = 0, const uint8_t *peer = nullptr)
{
  k.inFlight = true;
  k.inFlightGroup = group;
  k.inFlightVdev = vdevId;
  k.inFlightIndex = group ? k.group.index : k.pairwise.index;
  k.inFlightPeerSet = peer != nullptr;
  for (unsigned i = 0; i < 6; ++i) k.inFlightPeer[i] = peer ? peer[i] : 0;
  k.inFlightAt = nowMs;
  if (group) {
    k.inFlightSeq = k.groupSeq;
    k.groupWaiting = false;
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  } else {
    k.inFlightSeq = k.pairwiseSeq;
    k.pairwiseWaiting = false;
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  }
}

inline bool netKeysMatches(const NetKeys &k, uint32_t vdevId, uint32_t index, uint32_t flags, const uint8_t *peer,
                           bool hasStatus)
{
  if (k.completionUncertain || !k.inFlight || !hasStatus) return false;
  if (vdevId != k.inFlightVdev || index != k.inFlightIndex) return false;
  // Qualcomm WMI key_flags (ath12k/wmi.h): bit 0 selects group (WMI_KEY_GROUP=1) vs pairwise (0);
  // higher bits carry optional usage flags (e.g. TX_USAGE), so match bit 0 rather than the full word.
  if ((flags & kWmiKeyGroup) != (k.inFlightGroup ? kWmiKeyGroup : 0u)) return false;
  if (!k.inFlightPeerSet) return true;
  if (!peer) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (peer[i] != k.inFlightPeer[i]) return false;
  return true;
}

// Its completion (status 0: installed). Returns the client's seq of the key it answers (0 if orphaned).
inline uint32_t netKeysDone(NetKeys &k, bool ok, bool timedOut = false)
{
  if (!k.inFlight) return 0;
  k.inFlight = false;
  k.inFlightPeerSet = false;
  if (ok) {
    ++k.installed;
    if (k.inFlightGroup) k.groupDone = true;
    else k.pairwiseDone = true;
  } else {
    ++k.refused;
    if (k.inFlightGroup) k.groupDone = false;
    else k.pairwiseDone = false;
    k.keyFailed = true;
    if (timedOut) k.completionUncertain = true;
  }
  return k.inFlightSeq;
}

// Host-software IGTK dequeue after pairwise completion; copies out and wipes the slot immediately.
inline bool netKeysTakeIgtk(NetKeys &k, sm8750_wifi_8021x_key &out, uint32_t &seq)
{
  if (!k.igtkWaiting || !k.pairwiseDone) return false;
  netdetail::copy(reinterpret_cast<uint8_t *>(&out), reinterpret_cast<const uint8_t *>(&k.igtk), sizeof out);
  seq = k.igtkSeq;
  k.igtkWaiting = false;
  k.igtkSeq = 0;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  return true;
}

inline bool netKeysRejectIgtk(NetKeys &k, uint32_t &seq)
{
  if (!k.igtkWaiting) return false;
  seq = k.igtkSeq;
  k.igtkWaiting = false;
  k.igtkSeq = 0;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  ++k.refused;
  return true;
}

inline void netKeysIgtkDone(NetKeys &k, bool ok)
{
  if (ok) {
    ++k.installed;
    k.igtkDone = true;
  } else {
    ++k.refused;
    k.igtkDone = false;
    k.keyFailed = true;
  }
}

inline bool netKeysReady(const NetKeys &k, bool needIgtk)
{
  return !k.completionUncertain && !k.keyFailed && !k.inFlight && !k.pairwiseWaiting && !k.groupWaiting &&
         !k.igtkWaiting && k.pairwiseDone && k.groupDone && (!needIgtk || k.igtkDone);
}

// Bounded FIFO for pre-association WPA3-SAE AUTH_TX messages: an AP may send Commit and Confirm back-to-back, causing the
// supplicant to submit AUTH_TX(CONFIRM) and AUTH_TX(VERIFIED) before the ladder thread drains the first slot. Every slot
// is volatile-wiped on dequeue or reset.
constexpr uint32_t kSaePortAuthSlots = 4;
struct SaePortAuthItem {
  uint32_t seq = 0;
  sm8750_wifi_8021x_auth auth = {};
};
struct SaePortAuthQueue {
  SaePortAuthItem slots[kSaePortAuthSlots] = {};
  uint32_t head = 0, tail = 0, count = 0;
};

inline void netSaeAuthReset(SaePortAuthQueue &q)
{
  for (uint32_t i = 0; i < kSaePortAuthSlots; ++i) {
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&q.slots[i].auth), sizeof q.slots[i].auth);
    q.slots[i].seq = 0;
  }
  q.head = q.tail = q.count = 0;
}

inline bool netSaeAuthOffer(SaePortAuthQueue &q, const sm8750_wifi_8021x_auth &auth, uint32_t seq)
{
  if (q.count >= kSaePortAuthSlots) return false;
  SaePortAuthItem &slot = q.slots[q.tail];
  netdetail::copy(reinterpret_cast<uint8_t *>(&slot.auth), reinterpret_cast<const uint8_t *>(&auth), sizeof auth);
  slot.seq = seq;
  q.tail = (q.tail + 1) % kSaePortAuthSlots;
  ++q.count;
  return true;
}

inline bool netSaeAuthTake(SaePortAuthQueue &q, sm8750_wifi_8021x_auth &outAuth, uint32_t &outSeq)
{
  if (!q.count) return false;
  SaePortAuthItem &slot = q.slots[q.head];
  netdetail::copy(reinterpret_cast<uint8_t *>(&outAuth), reinterpret_cast<const uint8_t *>(&slot.auth), sizeof outAuth);
  outSeq = slot.seq;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&slot.auth), sizeof slot.auth);
  slot.seq = 0;
  q.head = (q.head + 1) % kSaePortAuthSlots;
  --q.count;
  return true;
}

// Per-association native Enterprise PMK handoff state (guarded by gPortLock in the kext).
// Tracks the authenticated com.apple.eapolclient process unique ID that observed the active link generation:
// - Allows process reuse across reconnects/roams/switches once that process queries the new generation
//   (GET BSSID / GET SSID / GET AUTH_TYPE), while rejecting stale SET 3 calls from prior rounds.
// - Allows in-session EAP re-authentication from the bound process (or a restarted eapolclient that
//   re-observes the generation) on the same generation.
// - SET 3(clear) never binds an unbound caller, preventing stale teardown cleanup from claiming a new round.
enum class NetPmkResult : uint8_t { ok, notConnected, stale, invalid };

struct NetEnterprisePmk {
  uint32_t generation = 0;
  uint64_t boundOwner = 0;
  bool pending = false;
  bool delivered = false;
  uint32_t rev = 0;
  uint8_t pmk[SM8750_WIFI_8021X_PMK_BYTES] = {};
};

inline void netEnterprisePmkReset(NetEnterprisePmk &p, uint32_t generation = 0)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(p.pmk), sizeof p.pmk);
  p.generation = generation;
  p.boundOwner = 0;
  p.pending = false;
  p.delivered = false;
  p.rev = 0;
}

inline bool netEnterprisePmkObserve(NetEnterprisePmk &p, uint32_t linkGeneration, uint64_t owner)
{
  if (!p.generation || linkGeneration != p.generation || !owner) return false;
  if (p.boundOwner != owner) {
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(p.pmk), sizeof p.pmk);
    p.pending = false;
    p.boundOwner = owner;
    ++p.rev;
  }
  return true;
}

inline NetPmkResult netEnterprisePmkClear(NetEnterprisePmk &p, uint32_t linkGeneration, uint64_t owner)
{
  if (!owner) return NetPmkResult::invalid;
  if (!p.generation) return NetPmkResult::ok;
  if (!linkGeneration || linkGeneration != p.generation) return NetPmkResult::stale;
  if (p.boundOwner != 0 && p.boundOwner != owner) return NetPmkResult::stale;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(p.pmk), sizeof p.pmk);
  p.pending = false;
  ++p.rev;
  return NetPmkResult::ok;
}

inline NetPmkResult netEnterprisePmkSet(NetEnterprisePmk &p, uint32_t linkGeneration, uint64_t owner,
                                        const uint8_t *pmk, uint32_t pmkLen)
{
  if (!pmk || pmkLen != SM8750_WIFI_8021X_PMK_BYTES || !owner) return NetPmkResult::invalid;
  if (!p.generation) return NetPmkResult::notConnected;
  if (!linkGeneration || linkGeneration != p.generation || p.boundOwner != owner) return NetPmkResult::stale;
  netdetail::copy(p.pmk, pmk, SM8750_WIFI_8021X_PMK_BYTES);
  p.pending = true;
  ++p.rev;
  return NetPmkResult::ok;
}

inline bool netEnterprisePmkTake(NetEnterprisePmk &p, uint32_t linkGeneration,
                                 uint8_t outPmk[SM8750_WIFI_8021X_PMK_BYTES])
{
  if (!outPmk || !p.pending || !p.generation || p.generation != linkGeneration) return false;
  netdetail::copy(outPmk, p.pmk, SM8750_WIFI_8021X_PMK_BYTES);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(p.pmk), sizeof p.pmk);
  p.pending = false;
  p.delivered = true;
  return true;
}

}  // namespace sm8750wifi
