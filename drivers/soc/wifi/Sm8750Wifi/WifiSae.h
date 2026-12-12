// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Wifi level 7, the WPA3-SAE lane's own pieces (wifi-sae): the 802.11 authentication frame of
// algorithm 3 (SAE Personal, AKM 00-0F-AC:8) built and read, and the frame-level relay that carries the exchange between the
// access point's air and the 802.1X port's client (sm8750-wifi-supplicant holds the passphrase and the dragonfly crypto; the
// kext never sees either — it drives the frames and relays their variable parts, exactly as Sm8750WifiNet.h's
// sm8750_wifi_8021x_auth carries them). The frame formats are IEEE 802.11-2020's (the SAE authentication exchange,
// transaction sequences 1 and 2); nothing here comes from another driver.
//
// The association waits for both peers' commit and confirm frames and the supplicant's verification of the peer confirm.
// Retries repeat the last transmitted frame. The deadline bounds both air and supplicant waits.
#pragma once
#include <stdint.h>
#include "WifiDot11.h"
#include "WifiHw.h"
#include "Sm8750WifiNet.h"

namespace sm8750wifi {

// The SAE authentication frame's own constants (the suite type 00-0F-AC:8's exchange, group 19's field sizes).
constexpr uint32_t kDot11AuthSae = 3;   // the authentication algorithm the SAE exchange speaks
constexpr uint32_t kDot11AuthTransactionCommit = 1, kDot11AuthTransactionConfirm = 2;
constexpr uint32_t kSaeScalarBytes = 32, kSaeElementBytes = 64;
// wifi-sae (P1 review): a commit's variable part names its finite cyclic group first — the 2-byte little-endian group
// identifier (19, the P-256 this suite runs), then the 96 bytes of scalar and element. A commit without it is not one
// the standard's peers accept (802.11-2020's SAE commit: status || group || scalar || element).
constexpr uint32_t kSaeGroupBytes = 2, kSaeGroupId = 19;
constexpr uint32_t kSaeCommitBytes = kSaeGroupBytes + kSaeScalarBytes + kSaeElementBytes;   // 98
constexpr uint32_t kSaeSendConfirmBytes = 2, kSaeConfirmBytes = 32;
constexpr uint32_t kSaeConfirmFrameBytes = kSaeSendConfirmBytes + kSaeConfirmBytes;   // 34
constexpr uint32_t kSaePmkidBytes = 16;

// The frame: the 24-byte management header, the algorithm (3), the transaction sequence, the status, then the exchange's own
// bytes. `transaction` 1 takes exactly kSaeCommitBytes of them, `transaction` 2 exactly kSaeConfirmFrameBytes. Returns the
// frame's length, 0 when a field does not fit or a length is not its transaction's.
inline uint32_t dot11BuildAuthSae(uint8_t *f, uint32_t capacity, const uint8_t *own, const uint8_t *bssid, uint16_t seq,
                                  uint32_t transaction, uint16_t status, const uint8_t *payload, uint32_t payloadBytes)
{
  using namespace dot11detail;
  const uint32_t want = transaction == kDot11AuthTransactionCommit ? kSaeCommitBytes
                        : transaction == kDot11AuthTransactionConfirm ? kSaeConfirmFrameBytes : 0;
  const uint32_t bytes = kDot11HeaderBytes + kDot11AuthBodyBytes + want;
  if (!want || payloadBytes != want || !payload) return 0;
  if (!f || capacity < bytes || !own || !bssid) return 0;
  header(f, kDot11Auth, bssid, own, bssid, seq);
  uint8_t *body = f + kDot11HeaderBytes;
  put16(body, kDot11AuthSae);
  put16(body + 2, uint32_t(uint16_t(transaction)));
  put16(body + 4, status);
  uint8_t *at = body + kDot11AuthBodyBytes;
  for (uint32_t i = 0; i < want; ++i) at[i] = payload[i];
  return bytes;
}

// What an authentication frame from the air says, its variable part bounded: the algorithm, the transaction sequence, the
// status, and (when the frame is whole) the payload out of it. False when any of it does not add up.
inline bool dot11ParseAuthSae(const uint8_t *f, uint32_t length, uint32_t &transaction, uint16_t &status,
                              const uint8_t *&payload, uint32_t &payloadBytes)
{
  using namespace dot11detail;
  transaction = 0;
  status = 0;
  payload = nullptr;
  payloadBytes = 0;
  if (!f || length < kDot11HeaderBytes + kDot11AuthBodyBytes) return false;
  if ((f[0] & kDot11FcTypeMask) != kDot11FcTypeManagement || (f[0] & kDot11FcSubtypeMask) != kDot11Auth) return false;
  if (get16(f + kDot11HeaderBytes) != kDot11AuthSae) return false;
  transaction = get16(f + kDot11HeaderBytes + 2);
  status = uint16_t(get16(f + kDot11HeaderBytes + 4));
  const uint32_t bodyBytes = length - kDot11HeaderBytes - kDot11AuthBodyBytes;
  if (transaction != kDot11AuthTransactionCommit && transaction != kDot11AuthTransactionConfirm) return false;
  if (bodyBytes != (transaction == kDot11AuthTransactionCommit ? kSaeCommitBytes : kSaeConfirmFrameBytes)) return false;
  payload = f + kDot11HeaderBytes + kDot11AuthBodyBytes;
  payloadBytes = bodyBytes;
  return true;
}

// ----------------------------------------------------------------------------------------------- the relay's state machine
enum SaeRelayState : uint32_t {
  kSaeOff = 0,        // no exchange (no SAE join, or its pieces taken down)
  kSaeWaitCommit,     // the client's commit is waited for (the port's AUTH_TX 1)
  kSaeWaitApCommit,   // our commit is out: the access point's commit is waited for
  kSaeOpen,           // both commits done: the confirms' turn (ours out, theirs waited for, in either order)
  kSaeDone,           // both confirms exchanged and the peer's verified by the supplicant
  kSaeRejected        // the supplicant found a confirm MIC mismatch
};

// One exchange's pieces, all of it in place. The last frame's bytes are kept only for its retransmits; the PMKID is what the
// client handed over with its confirm (the association request's RSN element carries it when it did). The relay snapshot
// (relay*) holds the frame relayed up most recently: the owner reads it the moment the machine saw the frame, so one
// snapshot is enough (the machine sees one frame per event, and the owner drains it in the same event's turn).
struct SaeRelay {
  uint32_t state = kSaeOff;
  bool sentCommit = false, seenCommit = false, sentConfirm = false, seenConfirm = false;
  uint16_t commitStatus = 0;   // H&P uses success; H2E uses the SAE Hash-to-Element status.
  bool frameOut = false;   // a frame of ours is in the air, its answer or retransmit awaited
  uint32_t tries = 0;
  uint64_t deadline = 0;
  uint32_t lastTransaction = 0;
  uint8_t lastPayload[kSaeCommitBytes] = {};
  uint32_t lastPayloadBytes = 0;
  uint8_t pmkid[kSaePmkidBytes] = {};
  bool pmkidSet = false;
  uint8_t relayTransaction = 0;
  uint16_t relayStatus = 0;
  uint8_t relayPayload[kSaeCommitBytes] = {};
  uint32_t relayBytes = 0;
  uint32_t relayId = 0;   // one more per frame relayed up (the owner's drain reads it)
  // counters (the log's and the telemetry's)
  uint32_t commitsTx = 0, confirmsTx = 0, commitsRx = 0, confirmsRx = 0, refused = 0, dropped = 0, timeouts = 0;
  uint32_t verified = 0, confirmMismatch = 0;
};

inline void saeRelayReset(SaeRelay &r)
{
  auto wipe = [](volatile uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) p[i] = 0;
  };
  wipe(r.lastPayload, sizeof r.lastPayload);
  wipe(r.pmkid, sizeof r.pmkid);
  wipe(r.relayPayload, sizeof r.relayPayload);
  const uint32_t commitsTx = r.commitsTx, confirmsTx = r.confirmsTx, commitsRx = r.commitsRx, confirmsRx = r.confirmsRx;
  const uint32_t refused = r.refused, dropped = r.dropped, timeouts = r.timeouts;
  const uint32_t verified = r.verified, confirmMismatch = r.confirmMismatch;
  renew(r);
  r.commitsTx = commitsTx;
  r.confirmsTx = confirmsTx;
  r.commitsRx = commitsRx;
  r.confirmsRx = confirmsRx;
  r.refused = refused;
  r.dropped = dropped;
  r.timeouts = timeouts;
  r.verified = verified;
  r.confirmMismatch = confirmMismatch;
}

inline bool saeRelayDone(const SaeRelay &r)
{
  return r.state == kSaeDone && r.sentCommit && r.seenCommit && r.sentConfirm && r.seenConfirm;
}

namespace saedetail {

inline void keepLast(SaeRelay &r, uint32_t transaction, const uint8_t *payload, uint32_t bytes)
{
  r.lastTransaction = uint8_t(transaction);
  r.lastPayloadBytes = bytes <= kSaeCommitBytes ? bytes : kSaeCommitBytes;
  for (uint32_t i = 0; i < r.lastPayloadBytes; ++i) r.lastPayload[i] = payload[i];
}

inline void keepRelay(SaeRelay &r, uint32_t transaction, uint16_t status, const uint8_t *payload, uint32_t bytes)
{
  r.relayTransaction = uint8_t(transaction <= 255 ? transaction : 0);
  r.relayStatus = status;
  r.relayBytes = bytes <= kSaeCommitBytes ? bytes : kSaeCommitBytes;
  for (uint32_t i = 0; i < r.relayBytes; ++i) r.relayPayload[i] = payload[i];
  ++r.relayId;
}

// The counts a relayed frame is: commit 1, confirm 2.
inline void countSeen(SaeRelay &r, uint32_t transaction)
{
  if (transaction == kDot11AuthTransactionCommit) ++r.commitsRx;
  else ++r.confirmsRx;
}

}  // namespace saedetail

// The exchange begins: the client's commit is waited for. `waitMs` bounds the wait (the machine fails it when it passes).
inline void saeRelayBegin(SaeRelay &r, uint64_t nowMs, uint32_t waitMs, bool h2e = false)
{
  saeRelayReset(r);
  r.state = kSaeWaitCommit;
  r.commitStatus = h2e ? SM8750_WIFI_SAE_H2E_STATUS : 0;
  r.deadline = nowMs + waitMs;
}

inline bool saeRelayStatusMatches(const SaeRelay &r, uint32_t transaction, uint16_t status)
{
  return status == (transaction == kDot11AuthTransactionCommit ? r.commitStatus : 0);
}

// What the owner does with a frame of the client's (an AUTH_TX accepted): nothing, or send it.
enum SaePortDecision : uint32_t { kSaePortIdle = 0, kSaePortSend, kSaePortRefused, kSaePortBusy, kSaePortVerdict };

// One authentication frame from the client (the port's AUTH_TX, every field already bounds-checked by the port's read):
// the frame to send is kept and the machine moves. The client's confirm is only wanted after the access point's commit was
// processed (a confirm proves it was); anything else is refused, and a frame of the wrong shape is refused without a state
// change. `frameWaitMs` arms the wait for the access point's answer.
inline SaePortDecision saeRelayPortAuth(SaeRelay &r, uint32_t transaction, uint16_t status, const uint8_t *payload,
                                        uint32_t payloadBytes, const uint8_t *pmkid, uint64_t nowMs, uint32_t frameWaitMs)
{
  using namespace saedetail;
  if (r.state == kSaeOff || r.state == kSaeDone || r.state == kSaeRejected) return kSaePortIdle;
  if (transaction == SM8750_WIFI_8021X_AUTH_TX_VERIFIED || transaction == SM8750_WIFI_8021X_AUTH_TX_MISMATCH) {
    if (status || payloadBytes || pmkid || nowMs > r.deadline || !r.sentCommit || !r.seenCommit ||
        !r.sentConfirm || !r.seenConfirm || !r.pmkidSet || r.relayStatus) {
      ++r.dropped;
      return kSaePortRefused;
    }
    if (transaction == SM8750_WIFI_8021X_AUTH_TX_VERIFIED) {
      ++r.verified;
      r.state = kSaeDone;
    } else {
      ++r.confirmMismatch;
      r.state = kSaeRejected;
    }
    return kSaePortVerdict;
  }
  if (!saeRelayStatusMatches(r, transaction, status)) {
    ++r.dropped;
    return kSaePortRefused;
  }
  const uint32_t want = transaction == kDot11AuthTransactionCommit ? kSaeCommitBytes
                        : transaction == kDot11AuthTransactionConfirm ? kSaeConfirmFrameBytes : 0;
  if (!want || payloadBytes != want || !payload) {
    ++r.dropped;
    return kSaePortRefused;
  }
  if (transaction == kDot11AuthTransactionCommit) {
    if (r.sentCommit) return kSaePortBusy;   // one commit of ours per exchange (a retransmit repeats the frame, not the ask)
    keepLast(r, transaction, payload, payloadBytes);
    r.sentCommit = true;
    // the access point's commit may already have been relayed (the order reversed): the confirms' turn, not a wait repeated
    r.state = r.seenCommit ? kSaeOpen : kSaeWaitApCommit;
    ++r.commitsTx;
  } else {
    if (!r.seenCommit) {                     // the confirm's order: the access point's commit first, always
      ++r.dropped;
      return kSaePortRefused;
    }
    if (r.sentConfirm) return kSaePortBusy;
    keepLast(r, transaction, payload, payloadBytes);
    r.sentConfirm = true;
    ++r.confirmsTx;
    if (r.state == kSaeWaitApCommit) r.state = kSaeOpen;
  }
  if (pmkid) {
    for (uint32_t i = 0; i < kSaePmkidBytes; ++i) r.pmkid[i] = pmkid[i];
    r.pmkidSet = true;
  }
  r.frameOut = transaction == kDot11AuthTransactionCommit || !r.seenConfirm;
  r.tries = 1;
  r.deadline = nowMs + frameWaitMs;
  return kSaePortSend;
}

// One authentication frame of the access point's (every field already bounds-checked): true when the frame is relayed up
// (the owner reads the relay snapshot), false when it is not one of this exchange's or is out of its order. A refusal
// status ends the exchange (the join fails with the refusal, `refused` counted); the frame is still relayed up, so the
// client sees what the access point said. `waitMs` re-arms the wait that follows a relayed frame: after the access point's
// commit the client's confirm is waited for, after its confirm (with ours not yet out) the client's answer still is.
inline bool saeRelayAirAuth(SaeRelay &r, uint32_t transaction, uint16_t status, const uint8_t *payload, uint32_t payloadBytes,
                            uint64_t nowMs, uint32_t waitMs)
{
  using namespace saedetail;
  if (r.state == kSaeOff || r.state == kSaeDone || r.state == kSaeRejected) return false;
  const bool commit = transaction == kDot11AuthTransactionCommit;
  if (!commit && transaction != kDot11AuthTransactionConfirm) {
    ++r.dropped;
    return false;
  }
  // a frame of the air is believed only whole: its payload is its transaction's exact length, nothing else
  if (!payload || payloadBytes != (commit ? kSaeCommitBytes : kSaeConfirmFrameBytes)) {
    ++r.dropped;
    return false;
  }
  if (commit ? r.seenCommit : (r.seenConfirm || !r.seenCommit || !r.sentCommit)) return false;   // a repeat of one already processed: nothing to relay
  keepRelay(r, transaction, status, payload, payloadBytes);
  countSeen(r, transaction);
  if (commit) {
    r.seenCommit = true;
    r.frameOut = false;
  } else {
    r.seenConfirm = true;
    r.frameOut = false;
  }
  if (!saeRelayStatusMatches(r, transaction, status)) ++r.refused;
  if (commit) r.state = kSaeOpen;
  r.deadline = nowMs + waitMs;
  return true;
}

// The deadline's turn: none, or the frame out again (its bytes kept), or the exchange failed. A wait with no frame in the
// air that passes is the client's to answer (its commit never came); a frame in the air without an answer is retried up to
// `maxTries` times (each try the same `frameWaitMs`), then the exchange fails.
enum SaeTick : uint32_t { kSaeTickNone = 0, kSaeTickRetry, kSaeTickFail };

inline SaeTick saeRelayTick(SaeRelay &r, uint64_t nowMs, uint32_t maxTries, uint32_t frameWaitMs)
{
  if (r.state == kSaeOff || r.state == kSaeDone || !r.deadline || nowMs <= r.deadline) return kSaeTickNone;
  if (r.frameOut && r.tries < maxTries) {
    ++r.tries;
    r.deadline = nowMs + frameWaitMs;
    return kSaeTickRetry;
  }
  ++r.timeouts;
  r.state = kSaeOff;
  return kSaeTickFail;
}

}  // namespace sm8750wifi
