// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Protocol/ownership test, not firmware evidence. The actual worker uses these
// ledger, completion and guest-request primitives under its session lock.
#include "../VideoStreamState.h"
#include "../vt/Sm8750VideoVTContract.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <mutex>
#include <vector>
using namespace sm8750video;
using namespace vtwire;
struct Peer {
  stream::Ledger ledger;
  stream::Guest guest;
  std::mutex selector;
  std::vector<uint32_t> requests;
  unsigned replies=0, emissions=0, surfaces=0;
  bool cancelled=false, receiveUnlocked=false;
  uint64_t clock=100;
  stream::Record *frame=nullptr;
  void selector3(uint32_t flags) {
    std::lock_guard<std::mutex> sendMutex(selector);
    frame=ledger.accept(19,flags,false);assert(frame);
    frame->completion.begin(flags,71,clock);
    // A sync call returns without publication or a reply. No callback can run
    // here: selector3 owns Apple's guest send mutex until it returns.
    assert(frame->phase==stream::Phase::SyncQueued&&!ledger.published()&&!replies);
  }
  void workerSubmit() {
    assert(selector.try_lock());selector.unlock();
    assert(ledger.submit(19,0)&&ledger.ebd(0));
    assert(!ledger.submit(19,1));
  }
  bool request(uint32_t type,bool sendWorks=true) {
    // Receiver reentry must acquire the same mutex that selector3 released.
    receiveUnlocked=selector.try_lock();assert(receiveUnlocked);selector.unlock();
    assert(guest.begin(100+requests.size(),type,clock));requests.push_back(type);
    if(sendWorks)assert(guest.reply(guest.request,type));return sendWorks;
  }
  bool reply(bool success) {
    const auto id=frame->completion.claimReply(success&&!cancelled,clock);
    if(!id)return false;assert(id==71);++replies;return true;
  }
  bool emit(bool image,bool sendWorks=true) {
    if(cancelled||frame->completion.expired(clock)||!frame->completion.claimEmit())return false;
    ++emissions;
    uint8_t wire[192],uuid[16]={};Writer w(wire,sizeof wire);
    w.header(cc("Demt"),FlagHostRequest,uuid,101);w.u32(cc(",inf"),vtcontract::completionInfo(frame->flags,image,0));
    Param info;assert(param(wire,w.size(),cc(",inf"),info));
    assert(be32(info.value)==(image?0u:2u));
    const bool sent=request(cc("Demt"),sendWorks);frame->completion.sent(sent);return sent;
  }
  void acknowledge() {assert(guest.replied&&guest.type==cc("Demt"));assert(frame->completion.ack());}
  void cancel() {cancelled=true;guest.cancel();assert(reply(false));}
};
static void success(uint32_t flags) {
  Peer p;p.selector3(flags);p.workerSubmit();
  assert(!p.reply(true)); // original dfrm cannot succeed before Demt ACK
  if(!(flags&2)){assert(p.request(cc("Dbuf")));++p.surfaces;}
  assert(p.emit(!(flags&2))&&!p.reply(true));p.acknowledge();
  assert(p.reply(true)&&!p.reply(true)&&!p.reply(false));
  assert(p.emissions==1&&p.replies==1&&p.surfaces==((flags&2)?0u:1u));
  assert(!p.frame->completion.claimEmit()&&p.ledger.retire(19));
}
static void failures() {
  // Error/cancel before RAW: original reply owns completion; no Demt.
  {Peer p;p.selector3(0);p.workerSubmit();p.cancel();assert(!p.emit(true)&&p.emissions==0);}
  // Cancel after Dbuf ACK suppresses all successful emit/reply paths.
  {Peer p;p.selector3(0);p.workerSubmit();assert(p.request(cc("Dbuf")));p.cancel();assert(!p.emit(true)&&!p.reply(true));}
  // Cancel after emission never emits a second time, even on a late ACK.
  {Peer p;p.selector3(0);p.workerSubmit();assert(p.emit(true));p.cancel();assert(!p.frame->completion.ack()&&!p.emit(true)&&!p.reply(true));assert(p.emissions==1);}
  // Send failure is a terminal attempt; cleanup releases the original once.
  {Peer p;p.selector3(2);p.workerSubmit();assert(!p.emit(false,false));assert(p.reply(false)&&!p.reply(false)&&!p.emit(false));assert(p.emissions==1);}
  // Deadline is whole request, not reset by a Dbuf or repeated native polls.
  {Peer p;p.selector3(0);p.workerSubmit();assert(p.request(cc("Dbuf")));p.clock+=stream::Completion::SyncDeadlineMs;assert(p.frame->completion.expired(p.clock));assert(!p.emit(true)&&p.reply(false)&&!p.reply(true));}
  {Peer p;p.selector3(0);p.workerSubmit();assert(p.emit(true));p.clock+=stream::Completion::SyncDeadlineMs;p.acknowledge();assert(!p.reply(true)&&p.reply(false)&&p.emissions==1);}
}
static void asynchronousRegression() {
  stream::Ledger l;
  for(unsigned i=1;i<=stream::PublishedWindow;++i){auto *f=l.accept(i,1,false);assert(f&&l.replyReady()&&l.publish(i));}
  assert(!l.replyReady());auto *held=l.accept(5,1,false);assert(held&&held->phase==stream::Phase::Admitting&&!l.submit(5,0));
  // A sync record neither depends on publication nor consumes the async window.
  auto *sync=l.accept(6,0,false);assert(sync&&sync->phase==stream::Phase::SyncQueued&&l.submit(6,0));
  assert(l.published()==4&&l.retire(1)&&l.replyReady()&&l.publish(5));
  stream::Ledger order;assert(order.accept(20,1,false));auto *later=order.accept(21,0,false);
  assert(later&&!order.nextQueued());assert(order.publish(20)&&order.nextQueued()->token==20);
  assert(order.submit(20,0)&&order.nextQueued()==later);
  assert(vtcontract::completionInfo(1,true,0)==1&&vtcontract::completionInfo(3,false,0)==3);
  // queue->enqueue false guarantees the attempted async Demt was not
  // delivered. Its accepted token still needs the cleanup error emission;
  // sync instead settles through its original reply, never a second Demt.
  stream::Completion async;async.begin(1,70,0);assert(async.claimEmit());async.sent(false);
  unsigned delivered=0;assert(async.needsErrorEmit());if(async.needsErrorEmit()){++delivered;async.sent(true);}
  assert(delivered==1&&!async.needsErrorEmit());
  stream::Completion syncFailure;syncFailure.begin(0,71,0);assert(syncFailure.claimEmit());syncFailure.sent(false);
  assert(!syncFailure.needsErrorEmit()&&syncFailure.claimReply(false,1)==71&&!syncFailure.claimReply(false,2));
  assert(vtcontract::completionInfo(0,true,0)==0&&vtcontract::completionInfo(2,false,0)==2);
  // Held async dfrm cleanup: verify wire ,err / ,inf encoding and Demt eligibility across
  // (a) decoder failure + delivered admission, (b) decoder failure + failed send (no orphan Demt),
  // and (c) invalidation (error reply + ,inf=0, no Demt).
  struct HeldCase { bool invalidated; bool sendOk; int32_t wantErr; int32_t wantInf; bool wantHeldDemt; };
  for (const auto &tc : {
      HeldCase{false, true, 0, 1, true},
      HeldCase{false, false, 0, 1, false},
      HeldCase{true, true, -12911, 0, false},
  }) {
    stream::Ledger hl;
    for(unsigned i=1;i<=stream::PublishedWindow;++i){auto *f=hl.accept(i,1,false);assert(f&&hl.publish(i));f->completion.begin(1,10+i,0);}
    auto *held5=hl.accept(5,1,false);assert(held5&&held5->phase==stream::Phase::Admitting);
    held5->completion.begin(1,15,0);
    const auto plan=stream::heldCleanupPlan(tc.invalidated,-12911);
    uint8_t b[128]={},uuid[16]={};
    vtwire::Writer w(b,sizeof b);
    w.header(vtwire::cc("dfrm"),vtwire::FlagReply,uuid,15);
    w.s32(vtwire::cc(",err"),plan.error);
    w.u32(vtwire::cc(",inf"),plan.info);
    assert(w.ok());
    int32_t wireErr=99,wireInf=99;
    assert(vtwire::paramS32(b,w.size(),vtwire::cc(",err"),wireErr)&&wireErr==tc.wantErr);
    assert(vtwire::paramS32(b,w.size(),vtwire::cc(",inf"),wireInf)&&wireInf==tc.wantInf);
    stream::completeHeldReply(*held5,plan,tc.sendOk);
    bool heldDemt=false;
    unsigned totalDemts=0;
    for(auto &f:hl.frames)if(stream::exitEmit(f,false,tc.invalidated)){
      if(f.token==5)heldDemt=true;
      ++totalDemts;
      f.phase=stream::Phase::Emitted;
    }
    assert(heldDemt==tc.wantHeldDemt);
    assert(totalDemts==(tc.invalidated?0u:(tc.wantHeldDemt?5u:4u)));
  }
}
// A tile session as the worker drives it: the guest (ParavirtualizedVideoDecoder_DecodeTile, 26C5035r 0x196e1275c) emits a
// tile itself only when its dtil send fails (0x196e12f04), never on a reply, and VideoToolbox ignores DecodeTile's status, so
// every dtil must end in exactly one emission: the host's TDem or, for a dtil the handler refused, the guest's own.
struct TileSession {
  stream::Ledger ledger;
  bool stopping=false;
  uint64_t clock=100;
  std::map<uint64_t,unsigned> tdem,selfEmit,errorReply;
  // selector3. A handler error, or an immediate reply the transport lost, fails the guest's send.
  stream::Record *dtil(uint64_t token,uint32_t flags,bool refused=false,bool held=false,bool replyLost=false) {
    if(refused){++selfEmit[token];return nullptr;}
    auto *f=ledger.accept(token,flags,false);assert(f);f->completion.begin(flags,200+token,clock);
    if(!(flags&1)||held)return f;
    if(replyLost){f->phase=stream::Phase::Emitted;f->completion.forgo();++selfEmit[token];stopping=true;return f;}
    assert(ledger.publish(token));return f;
  }
  // emitCompletion: a copy failure has already recorded the session's first error.
  bool emit(stream::Record &f,bool firstError=false) {
    if(stopping||firstError||f.completion.expired(clock)||!f.completion.claimEmit())return false;
    ++tdem[f.token];f.completion.sent(true);f.phase=stream::Phase::Emitted;return true;
  }
  void acknowledge(stream::Record &f) {
    assert(f.completion.ack());
    if(f.completion.synchronous)assert(f.completion.claimReply(true,clock));
    assert(ledger.retire(f.token));
  }
  // The worker's exit, in its order: owed TDems, synchronous error replies, held async replies.
  void exit(bool invalidated) {
    stopping=true;
    for(auto &f:ledger.frames)if(stream::exitEmit(f,true,invalidated))++tdem[f.token];
    for(auto &f:ledger.frames)if(f.phase!=stream::Phase::Free&&f.completion.synchronous){
      if(f.completion.claimReply(false,clock))++errorReply[f.token];
      f.phase=stream::Phase::Emitted;
    }
    for(auto &f:ledger.frames)if(f.phase==stream::Phase::Admitting){
      const auto plan=stream::heldCleanupPlan(invalidated,-12911);if(plan.error)++errorReply[f.token];
      stream::completeHeldReply(f,plan,true);
    }
    for(auto &f:ledger.frames)assert(!stream::exitEmit(f,true,invalidated));
    ledger.cancel();
  }
  void once(std::initializer_list<uint64_t> tokens) {for(auto t:tokens)assert(tdem[t]+selfEmit[t]==1);}
};
static void tiles() {
  {TileSession t;t.dtil(1,1,true);t.exit(false);t.once({1});}                                   // refused by the handler
  {TileSession t;auto *f=t.dtil(1,1);assert(t.emit(*f));t.acknowledge(*f);t.exit(false);t.once({1});}  // async decoded
  {TileSession t;auto *f=t.dtil(1,0);assert(t.emit(*f));t.acknowledge(*f);t.exit(false);t.once({1});}  // sync decoded
  {TileSession t;t.dtil(1,1,false,false,true);t.exit(false);t.once({1});}                       // its reply lost
  for(bool invalidated:{false,true}){
    {TileSession t;t.dtil(1,1,false,true);t.exit(invalidated);t.once({1});}                     // held reply, decoder failed
    {TileSession t;t.dtil(1,0);t.exit(invalidated);t.once({1});assert(t.errorReply[1]==1);}     // sync, decoder failed
    {TileSession t;auto *f=t.dtil(1,1);t.exit(invalidated);assert(!t.emit(*f));t.once({1});}    // async, no picture yet
  }
  {TileSession t;auto *f=t.dtil(1,0);assert(t.emit(*f));t.exit(false);t.once({1});assert(t.errorReply[1]==1);} // ACK never came
  {TileSession t;auto *f=t.dtil(1,1);assert(!t.emit(*f,true));t.exit(false);t.once({1});}       // copy into the canvas failed
  {TileSession t;auto *f=t.dtil(1,0);t.clock+=stream::Completion::SyncDeadlineMs;assert(!t.emit(*f));t.exit(false);t.once({1});}
  // A full window: four published, one held, one sync, then two more admitted before the decoder fails.
  {
    TileSession t;std::vector<stream::Record *> r;
    for(uint64_t i=1;i<=4;++i)r.push_back(t.dtil(i,1));
    r.push_back(t.dtil(5,1,false,true));r.push_back(t.dtil(6,0));
    assert(t.emit(*r[0]));t.acknowledge(*r[0]);assert(t.emit(*r[1]));
    t.exit(false);t.once({1,2,3,4,5,6});
  }
  // A frame session keeps its rules: a synchronous frame completes with its reply, an invalidated one sends nothing.
  {stream::Record f;f.phase=stream::Phase::Submitted;f.completion.begin(0,9,0);assert(!stream::exitEmit(f,false,false));}
  {stream::Record f;f.phase=stream::Phase::Submitted;f.completion.begin(1,9,0);assert(!stream::exitEmit(f,false,true)&&stream::exitEmit(f,false,false));}
}
static void externalRawDbufScheduling() {
  auto pick = [](const stream::Ledger &l, const bool (&sent)[stream::Credits], const bool (&dropped)[stream::Credits], unsigned active) {
    return stream::nextExternalDbufFrame(l.frames, sent, [&](unsigned i) { return dropped[i]; }, active);
  };
  // 1. Visible frames demand 1 surface each in serial order, skipping Admitting and dropped RASL frames.
  {
    stream::Ledger l;
    bool sent[stream::Credits] = {}, dropped[stream::Credits] = {};
    auto *f0 = l.accept(10, 1, true); auto *f1 = l.accept(11, 1, true);
    auto *f2 = l.accept(12, 1, false); // Admitting: must not trigger Dbuf before publication
    assert(f0 && f1 && f2 && f2->phase == stream::Phase::Admitting);
    dropped[unsigned(f0 - l.frames)] = true; // dropped RASL never asks for Dbuf
    const int p1 = pick(l, sent, dropped, 0);
    assert(p1 == int(f1 - l.frames));
    sent[p1] = true;
    assert(pick(l, sent, dropped, 1) == -1);
  }
  // 2. Scrubbing/seeking with DoNotOutputFrame (flags & 2, sync or async): requests 1 external Dbuf surface,
  //    releases+parks it unlocked on each completion (so activeRaw==0 at idle -> VPU power collapse works),
  //    rebinds the parked spare across 30 consecutive DoNotOutputFrame frames and onto the next visible frame
  //    with 0 extra Dbufs (dbufCount==1).
  {
    stream::Ledger l;
    bool sent[stream::Credits] = {}, dropped[stream::Credits] = {};
    unsigned activeRaw = 0, spareCount = 0, dbufCount = 0, spareBinds = 0;
    for (uint64_t tok = 1; tok <= 30; ++tok) {
      auto *f = l.accept(tok, tok == 1 ? 2u : 3u, true);
      assert(f);
      const unsigned idx = unsigned(f - l.frames);
      sent[idx] = false; dropped[idx] = false;
      const int p = pick(l, sent, dropped, activeRaw);
      assert(p == int(idx));
      if (spareCount) { --spareCount; ++spareBinds; ++activeRaw; }
      else { sent[p] = true; ++dbufCount; ++activeRaw; }
      assert(pick(l, sent, dropped, activeRaw) == -1);
      // DoNotOutputFrame completes: release requeue=false (activeRaw->0) and park unlocked surface in spare.
      --activeRaw; ++spareCount;
      assert(l.retire(tok) && activeRaw == 0 && spareCount == 1);
    }
    // Idle after seek (pending==0): activeRaw==0 (anyInFlight()==false) so suspendResident() succeeds.
    assert(l.pending == 0 && dbufCount == 1 && spareBinds == 29 && activeRaw == 0 && spareCount == 1);
    // Target visible frame arrives (e.g. after sleep/wake): pops parked spare with 0 extra Dbufs.
    auto *vis1 = l.accept(31, 1, true); assert(vis1);
    sent[unsigned(vis1 - l.frames)] = false;
    const int pv1 = pick(l, sent, dropped, activeRaw);
    assert(pv1 == int(vis1 - l.frames) && spareCount == 1);
    --spareCount; ++spareBinds; ++activeRaw;
    assert(pick(l, sent, dropped, activeRaw) == -1 && dbufCount == 1 && activeRaw == 1 && spareCount == 0);
    // A second pipelined visible frame demands a 2nd surface via Dbuf on vis1's token (spare is empty).
    auto *vis2 = l.accept(32, 1, true); assert(vis2);
    sent[unsigned(vis2 - l.frames)] = false;
    const int p2 = pick(l, sent, dropped, activeRaw);
    assert(p2 == int(vis1 - l.frames) && spareCount == 0);
    sent[p2] = true; ++dbufCount; ++activeRaw;
    assert(pick(l, sent, dropped, activeRaw) == -1 && dbufCount == 2 && activeRaw == 2);
  }
  // 3. Mixed DoNotOutputFrame + visible pending together with activeRaw==0 prefers the visible frame's token.
  {
    stream::Ledger l;
    bool sent[stream::Credits] = {}, dropped[stream::Credits] = {};
    auto *noOut = l.accept(100, 3, true);
    auto *vis = l.accept(101, 1, true);
    assert(noOut && vis);
    assert(pick(l, sent, dropped, 0) == int(vis - l.frames));
    sent[unsigned(vis - l.frames)] = true;
    // Defensive fallback if all remaining visible frames already have sent==true while activeRaw < visible.
    assert(pick(l, sent, dropped, 0) == int(vis - l.frames));
  }
}
int main(){success(0);success(2);failures();asynchronousRegression();tiles();externalRawDbufScheduling();std::puts("V9 sync host PASS selector-release reentry ACK-before-reply single-owner cancel send-failure deadline async-window4 one-TDem-per-dtil external-raw-dbuf");}
