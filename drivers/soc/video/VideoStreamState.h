// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Single-writer ownership model shared by the firmware pump and host tests.
#pragma once
#include <stdint.h>
namespace sm8750video { namespace stream {
constexpr unsigned Credits = 8, Inputs = 2, Raws = 64;
// Reply to at most four dfrm requests ahead of their Demt acknowledgements.
// The next request can reserve a credit but stays Admitting until its reply;
// selector3 must return so the earlier frames' guest replies remain routable.
constexpr unsigned PublishedWindow = 4;
constexpr uint32_t kFlagNoShow = 2u;
enum class FinishDecision { Schedule, Failed, BadState };
inline FinishDecision finishDecision(bool started, bool invalidating, bool failed, bool running, bool stopping, bool pending) {
  // A decoder error ends native work, but the PV session still owns its error
  // until explicit invalidation. Repeated finish must report that same error.
  if(!started||invalidating)return FinishDecision::BadState;
  if(failed)return FinishDecision::Failed;
  return running&&!stopping&&!pending?FinishDecision::Schedule:FinishDecision::BadState;
}
struct HeldReplyPlan {
  bool admit = false;
  int32_t error = 0;
  uint32_t info = 0;
};
inline HeldReplyPlan heldCleanupPlan(bool invalidated, int32_t decodeError) {
  // On invalidation the client is tearing down and only needs the blocked
  // dfrm released with an error (,err + ,inf=0). On decoder failure, however,
  // an error dfrm reply alone does not retire an async VT frame on macOS 27.3:
  // publish the deferred dfrm (,err=0, ,inf=1) so cleanup Demt(,err=-12911,
  // ,inf=3) retires the token cleanly like already-admitted frames.
  if (invalidated) return {false, decodeError, 0u};
  return {true, 0, 1u};
}
// Synchronous requests own a deferred original reply. They can enter hardware
// before that reply; asynchronous requests still wait for publication.
enum class Phase : uint8_t { Free, Admitting, SyncQueued, Queued, Submitted, Picture, Delivering, Emitted };
struct Completion {
  static constexpr uint64_t SyncDeadlineMs = 8000; // target PV operation timeout is 10 s
  uint64_t request=0, deadline=0;
  bool synchronous=false, emitAttempted=false, emitSent=false, acknowledged=false, replied=false, failed=false;
  void begin(uint32_t flags,uint64_t id,uint64_t now) {
    *this=Completion{};synchronous=!(flags&1);request=synchronous?id:0;
    deadline=synchronous?now+SyncDeadlineMs:0;
  }
  bool expired(uint64_t now) const {return synchronous&&!replied&&now>=deadline;}
  bool claimEmit() {if(emitAttempted||replied)return false;emitAttempted=true;return true;}
  // The request failed back to the caller, whose own error path completes it.
  void forgo() {emitAttempted=true;}
  void sent(bool ok) {emitSent=ok;if(!ok)failed=true;}
  bool needsErrorEmit() const {return !synchronous&&!emitSent;}
  bool ack() {if(!emitSent||acknowledged||replied)return false;acknowledged=true;return true;}
  // An error reply is the sole completion owner if emission never began.
  // After a Demt was sent it only releases the waiting original call; it never
  // authorizes a second emit. Claim under the session lock before transport.
  uint64_t claimReply(bool success,uint64_t now) {
    if(!synchronous||replied||!request||(success&&(!acknowledged||failed||expired(now))))return 0;
    replied=true;if(!success)failed=true;return request;
  }
};
struct Record {
  uint64_t token = 0, serial = 0;
  uint32_t flags = 0;
  Phase phase = Phase::Free;
  Completion completion;
};
// Whether a stopping session still sends a record its error completion. A synchronous frame completes with its error reply
// and an invalidated session sends no frame. A tile's caller (VTTileDecompressionSession, 26C5035r 0x196dfcc84) ignores
// DecodeTile's status, so every tile the host accepted gets exactly one completion whatever stopped the session; claim
// it before any error reply, which would otherwise own the record.
inline bool exitEmit(Record &f, bool tiles, bool invalidated) {
  if (f.phase == Phase::Free) return false;
  if (tiles) return f.completion.claimEmit();
  return !invalidated && f.phase != Phase::Emitted && f.completion.needsErrorEmit();
}
inline void completeHeldReply(Record &f, const HeldReplyPlan &plan, bool sent) {
  // Only leave the token eligible for cleanup Demt when the deferred dfrm
  // admission reply was both planned and actually delivered on the transport.
  if (!plan.admit || !sent) f.phase = Phase::Emitted;
}
// Pick the next in-flight frame whose token should request a Dbuf IOSurface in an external-RAW session.
// Visible frames (!(flags & 2)) demand one active surface each; when only DoNotOutputFrame (flags & 2)
// frames are pending, one recycled external surface serves Port 2 without arena RAW backing.
template <class Dropped>
inline int nextExternalDbufFrame(const Record (&frames)[Credits], const bool (&dbufSent)[Credits],
                                 Dropped &&isDropped, unsigned activeRaw) {
  unsigned visible = 0, noOut = 0;
  int pick[4] = {-1, -1, -1, -1};
  uint64_t ser[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
  for (unsigned i = 0; i < Credits; ++i) {
    const auto &f = frames[i];
    if ((f.phase != Phase::Queued && f.phase != Phase::SyncQueued && f.phase != Phase::Submitted) || isDropped(i))
      continue;
    const unsigned g = (f.flags & 2) ? 2u : 0u;
    ++(g ? noOut : visible);
    if (!dbufSent[i] && f.serial < ser[g]) { ser[g] = f.serial; pick[g] = int(i); }
    if (f.serial < ser[g + 1]) { ser[g + 1] = f.serial; pick[g + 1] = int(i); }
  }
  if (activeRaw >= (visible ? visible : (noOut ? 1u : 0u))) return -1;
  for (int p : pick) if (p >= 0) return p;
  return -1;
}
struct Ledger {
  Record frames[Credits] = {};
  bool inputOwned[Inputs] = {}, rawHeld[Raws] = {};
  uint64_t inputToken[Inputs] = {}, rawToken[Raws] = {};
  unsigned pending = 0, highWater = 0, inputReuse = 0, rawReuse = 0, retired = 0, cancelled = 0;
  uint64_t accepted = 0, barrier = 0;
  unsigned inputUses[Inputs] = {}, rawUses[Raws] = {};
  bool draining = false, ack = false, last = false, paused = false, stopped = false;
  Record *find(uint64_t t) { for(auto &f:frames) if(f.phase!=Phase::Free && f.token==t)return &f; return nullptr; }
  unsigned published() const {
    unsigned n=0;for(const auto &f:frames)if((f.flags&1)&&f.phase!=Phase::Free&&f.phase!=Phase::Admitting)++n;return n;
  }
  Record *nextAdmission() {
    Record *next=nullptr;
    for(auto &f:frames)if(f.phase==Phase::Admitting&&(!next||f.serial<next->serial))next=&f;
    return next;
  }
  Record *nextQueued() {
    Record *next=nullptr;
    for(auto &f:frames)if((f.phase==Phase::Admitting||f.phase==Phase::Queued||f.phase==Phase::SyncQueued)&&(!next||f.serial<next->serial))next=&f;
    // A later synchronous AU cannot overtake an older held async admission.
    return next&&next->phase!=Phase::Admitting?next:nullptr;
  }
  bool replyReady() const {return !stopped&&published()<PublishedWindow;}
  Record *accept(uint64_t t, uint32_t flags = 1, bool published = true) {
    if(stopped || draining || pending==Credits || find(t))return nullptr;
    for(auto &f:frames)if(f.phase==Phase::Free){f=Record{};f.token=t;f.serial=++accepted;f.flags=flags;f.phase=published?Phase::Queued:((flags&1)?Phase::Admitting:Phase::SyncQueued);++pending;if(pending>highWater)highWater=pending;return &f;}
    return nullptr;
  }
  bool publish(uint64_t t) {auto *f=find(t);if(!f||f->phase!=Phase::Admitting||stopped)return false;f->phase=Phase::Queued;return true;}
  int freeInput() const {
    int chosen=-1;
    for(unsigned i=0;i<Inputs;++i)if(!inputOwned[i]&&(chosen<0||inputUses[i]<inputUses[chosen]))chosen=int(i);
    return chosen;
  }
  bool submit(uint64_t t,unsigned i) {
    Record *f=find(t);if(stopped||!f||(f->phase!=Phase::Queued&&f->phase!=Phase::SyncQueued)||i>=Inputs||inputOwned[i])return false;
    inputOwned[i]=true;inputToken[i]=t;if(inputUses[i]++)++inputReuse;f->phase=Phase::Submitted;return true;
  }
  bool ebd(unsigned i, uint64_t *tokOut = nullptr) {
    if(i>=Inputs||!inputOwned[i])return false;
    if(tokOut)*tokOut=inputToken[i];
    inputOwned[i]=false;return true;
  }
  bool pictureNoOutput(uint64_t t) {
    Record *f=find(t);if(!f||f->phase!=Phase::Submitted)return false;
    f->phase=Phase::Picture;return true;
  }
  bool picture(uint64_t t,unsigned i) {
    Record *f=find(t);if(!f||f->phase!=Phase::Submitted||i>=Raws||rawHeld[i])return false;
    f->phase=Phase::Picture;rawHeld[i]=true;rawToken[i]=t;if(rawUses[i]++)++rawReuse;return true;
  }
  bool release(unsigned i,uint64_t t) {
    if(i>=Raws||!rawHeld[i]||rawToken[i]!=t)return false;
    rawHeld[i]=false;return true;
  }
  bool retire(uint64_t t) {
    Record *f=find(t);if(!f)return false;f->phase=Phase::Free;--pending;++retired;return true;
  }
  bool inputsEmpty() const {for(bool x:inputOwned)if(x)return false;return true;}
  bool loansEmpty() const {for(bool x:rawHeld)if(x)return false;return true;}
  bool beginDrain() {if(stopped)return false;if(draining||paused)return true;draining=true;barrier=accepted;ack=last=false;return true;}
  bool drainReady() const {return draining&&ack&&last&&inputsEmpty();}
  bool drained() {if(!drainReady()||pending||!loansEmpty())return false;draining=false;paused=true;return true;}
  bool resume() {if(stopped||draining||pending||!paused)return false;paused=ack=last=false;return true;}
  void cancel() {stopped=true;for(auto &f:frames)if(f.phase!=Phase::Free){f.phase=Phase::Free;++cancelled;}pending=0;}
};
// One guest request at a time. An epoch belongs to one session UUID; IDs never
// reset within it. No blocking wait is required to keep pumping firmware.
struct Guest {
  uint64_t request=0, deadline=0;
  uint32_t type=0;
  bool replied=false, stopped=false;
  bool begin(uint64_t id,uint32_t t,uint64_t now) {
    if(stopped||!id||!t||(type&&!replied))return false;
    request=id;type=t;deadline=now+2000;replied=false;return true;
  }
  bool matches(uint64_t id,uint32_t t) const {return !stopped&&type&&id==request&&t==type&&!replied;}
  bool reply(uint64_t id,uint32_t t) {if(!matches(id,t))return false;replied=true;return true;}
  bool expired(uint64_t now) const {return type&&!replied&&now>=deadline;}
  void clear(){request=deadline=0;type=0;replied=false;}
  void cancel(){clear();stopped=true;}
};
} }
