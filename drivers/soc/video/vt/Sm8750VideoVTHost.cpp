// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// VideoToolbox paravirtual decoder host on the Iris VPU: H.264, HEVC, VP9 and AV1, each stream its own core session.
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <sys/proc.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include "Sm8750VideoVTWire.h"
#include "Sm8750VideoVTContract.h"
#include "Sm8750VideoHevcRandomAccess.h"
#include "Sm8750VideoVTEncHost.h"
#include "Sm8750VideoVTSurface.h"
#include "Sm8750VideoVTCallerSurface.h"
#include "../VideoOps.h"
#include "../VideoSmmu.h"
#include "../VideoStreamState.h"
#include "../VideoZeroCopy.h"
#include "../VideoLoad.h"
using namespace vtwire;
using sm8750video::native::Frame;
namespace contract = sm8750video::vtcontract;
extern "C" {
volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_frames_in, droidvm_vthost_frames_out, droidvm_vthost_errors;
volatile uint32_t droidvm_vthost_error_stage, droidvm_vthost_replies, droidvm_vthost_unknown, droidvm_vthost_last_unknown;
volatile int32_t droidvm_vthost_error_value;
int arm_aperture_contains_pa(unsigned long long pa);
boolean_t pmap_valid_address(uint64_t pa);
vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
}
namespace {
constexpr int kBadData = -12909, kUnsupported = -12910, kBadState = -12903, kDecodeError = -12911, kNoMemory = -12904;
// kVTVideoDecoderNotAvailableNowErr: the core's budget is spent; VideoToolbox's callers fall back to software for this stream.
constexpr int kNotAvailableNow = -12913, kEncoderNotAvailableNow = -12915;
struct Client;
struct Session {
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0, selectedCodec = 0;
  IOLock *lock = nullptr;
  bool started=false, stopping=false, invalidating=false, workerRunning=false;
  sm8750video::codec::Config config;
  sm8750video::hevcra::State hevcAccess{true};
  sm8750video::hevc::PocTracker hevcPoc;
  uint64_t hevcDecodeOrder = 0;
  bool nativeInputSubmitted = false;
  sm8750video::stream::Ledger frames;
  struct Input { uint8_t *bytes=nullptr; uint32_t size=0, allocBytes=0; uint64_t reply=0, deadline=0; bool dropNoOutput=false; } inputs[sm8750video::stream::Credits];
  contract::RejectedFrames rejected;
  bool finishWanted=false;
  uint64_t finishRequest=0;
  uint32_t finishType=0;
  // A VTTileDecompressionSession (dsts): each dtil's crop goes to its place in the canvas it names, which it holds until its
  // TDem; VideoToolbox ignores DecodeTile's status (26C5035r 0x196dfcc84), so every accepted dtil is owed exactly one TDem.
  bool tiles=false;
  struct Tile { contract::Placement at; uint8_t canvas[16]={}; sm8750video::vtsurface::Caller surface; } tile[sm8750video::stream::Credits];
  int firstError=0, closeError=0;
  uint64_t nextRequest=100;
  sm8750video::stream::Guest guest;
  uint32_t replySurfaceID=0;
  bool replyHasSurface=false;
  int replyError=0;
  uint8_t replyUuid[16]={};
  unsigned surfaceLookups=0,surfaceRefusals=0;
  uint64_t copyFrames=0,copyTotalUs=0,copyMaxUs=0,workerWakeups=0,irqMissed=0;
  Frame frame;
  bool externalRaw = false, zcReady = false, zcLoggedBound = false, zcDbufPending = false;
  uint32_t dpbaExtRight = 0, dpbaExtBottom = 0;
  uint64_t zcFrames = 0, zcRefused = 0;
  const char *zcLastRefusal = "none";
  struct ZcRaw {
    bool active = false;
    uint32_t iova = 0;
    int slot = -1;
    uint32_t surfaceID = 0;
    uint8_t uuid[16] = {};
    sm8750video::vtsurface::Caller surface;   // held from its Dbuf reply until the frame is emitted
  } zcRaw[sm8750video::stream::Raws], zcSpare[sm8750video::stream::Raws];
  unsigned zcSpareCount = 0;
  bool frameDbufSent[sm8750video::stream::Credits] = {};
  uint64_t currentToken=0;
  bool current=false, currentAccepted=false, currentEmitted=false, currentImage=false;
  int currentError=0;
  unsigned guestHighWater=0;
  contract::FragmentAssembler frag;
};
struct Client {
  void *transport = nullptr;
  bool (*send)(void *, const uint8_t *, uint32_t) = nullptr;
  task_t task = nullptr;
  int pid = 0;
  IOLock *lock = nullptr;
  Session *sessions[sm8750video::vload::kMaxSessions] = {};   // by the UUID each +dec names
  void *encoders[sm8750video::vload::kMaxSessions] = {};      // by the UUID each +enc names
};
Session *find(Client *c, const uint8_t uuid[16]);
void failure(Session *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) { IOLockLock(s->lock); if (!s->firstError) s->firstError = error; IOLockUnlock(s->lock); sm8750_video_native_wake(); }
  IOLog("Sm8750VideoVT V5a: first-error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
bool send(Client *c, const Writer &w, const uint8_t *b) {
  const bool ok = w.ok() && c->send(c->transport,b,w.size());
  if (ok) droidvm_vthost_replies = droidvm_vthost_replies + 1;
  else failure(nullptr,20,kDecodeError);
  return ok;
}
bool status(Client *c, const Header &h, int error) {
  uint8_t b[128]; Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);
  if (error || h.type == cc("dsta") || h.type == cc("dinv"))
    IOLog("Sm8750VideoVT V5a: reply %c%c%c%c request %llu status %d\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error);
  return send(c,w,b);
}
// The surface the client named in a Dbuf reply, as the client itself may see it.
bool lookupSurface(Session *s,uint32_t id,sm8750video::vtsurface::Caller &c){
  if(!sm8750video::vtsurface::resolve(s->client->task,id,c)){
    if(!s->surfaceRefusals++)IOLog("Sm8750VideoVT: surface %u refused to pid %d session %u\n",id,s->client->pid,s->native);
    failure(s,42,kBadData);return false;
  }
  ++s->surfaceLookups;
  if(contract::surface(c.layout,s->config.s.width,s->config.s.height,s->config.pixelFormat()))return true;
  sm8750video::vtsurface::release(c);failure(s,42,kBadData);return false;
}
// Through the cacheable physical aperture, cleaning each written span to PoC for non-coherent readers.
bool copyToDescriptor(const Frame &f,const contract::Surface &v,IOMemoryDescriptor *md,uint64_t baseOff,const contract::Placement *at=nullptr){
  if(!f.cpu||!md||baseOff>md->getLength()||v.size>md->getLength()-baseOff)return false;
  struct PhysicalWindow {
    IOMemoryDescriptor *md;
    uint64_t baseOff,limit;
    bool operator()(uint64_t offset,uint8_t *&va,uint64_t &len) const {
      if(offset>=limit)return false;
      IOByteCount segLen=0;
      const addr64_t pa=md->getPhysicalSegment(IOByteCount(baseOff+offset),&segLen,kIOMemoryMapperNone);
      if(!pa||!segLen)return false;
      const uint64_t maxWant=limit-offset;
      vm_size_t run=segLen<maxWant?vm_size_t(segLen):vm_size_t(maxWant);
      if(!arm_aperture_contains_pa(pa)||!pmap_valid_address(pa))return false;
      const vm_offset_t addr=phystokv_range(pa,&run);
      if(!addr||!run||run>maxWant||run>UINTPTR_MAX-addr)return false;
      va=reinterpret_cast<uint8_t *>(addr);
      len=uint64_t(run);
      return true;
    }
  } window{md,baseOff,v.size};
  struct Publisher {
    uintptr_t line;
    Publisher(){uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=uintptr_t(4)<<((ctr>>16)&15);}
    void clean(const uint8_t *start,uint64_t length) const {
      if(!length)return;
      const uintptr_t step=line;
      const uintptr_t end=uintptr_t(start)+uintptr_t(length);
      for(uintptr_t a=uintptr_t(start)&~(step-1);;a+=step){
        __asm__ volatile("dc civac, %0"::"r"(a):"memory");
        if(end-a<=step)break;
      }
    }
    void finish() const {__asm__ volatile("dsb sy":::"memory");}
  } publisher;
  const uint8_t *src=const_cast<const uint8_t *>(f.cpu);
  return at?sm8750video::vtsurface::copyTileAndPublishSegments(f.layout,f.length,src,v,*at,window,publisher):
            sm8750video::vtsurface::copyAndPublishSegments(f.layout,f.length,src,v,window,publisher);
}
// The decoded picture into the client's surface, inside IOSurface's device lock.
bool copyFrame(Session *s,const Frame &f,sm8750video::vtsurface::Caller &c) {
  if(!f.memory || f.memory->getLength()<f.length || !f.cpu || !contract::layout(f.layout,f.length) || !contract::surface(c.layout,f.layout.width,f.layout.height,f.layout.format)){failure(s,60,kBadData);return false;}
  const IOReturn prepared=c.memory->prepare();
  if(prepared){failure(s,61,int(prepared));return false;}
  sm8750video::vtsurface::lock(c,sm8750video::vtsurface::kLockWrite);
  bool ok=copyToDescriptor(f,c.layout,c.memory,c.offset);
  sm8750video::vtsurface::unlock(c);
  const IOReturn completed=c.memory->complete();
  if(completed){failure(s,83,int(completed));ok=false;}
  if(!ok)failure(s,62,kNoMemory);
  return ok;
}
// A tile's crop into its place in the canvas, inside IOSurface's device lock.
bool copyTile(Session *s,const Frame &f,Session::Tile &t) {
  if(!f.memory || f.memory->getLength()<f.length || !f.cpu || !contract::layout(f.layout,f.length) ||
     !contract::placement(t.surface.layout,f.layout.format,f.layout.width,f.layout.height,t.at)){failure(s,60,kBadData);return false;}
  const IOReturn prepared=t.surface.memory->prepare();
  if(prepared){failure(s,61,int(prepared));return false;}
  sm8750video::vtsurface::lock(t.surface,sm8750video::vtsurface::kLockWrite);
  bool ok=copyToDescriptor(f,t.surface.layout,t.surface.memory,t.surface.offset,&t.at);
  sm8750video::vtsurface::unlock(t.surface);
  const IOReturn completed=t.surface.memory->complete();
  if(completed){failure(s,83,int(completed));ok=false;}
  if(!ok)failure(s,62,kNoMemory);
  return ok;
}
uint64_t nowUs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000;}
uint64_t nowMs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000000;}
void releaseSurfaces(Session *s){
  for(auto &zr:s->zcRaw){sm8750video::vtsurface::release(zr.surface);zr={};}
  for(auto &zr:s->zcSpare){sm8750video::vtsurface::release(zr.surface);zr={};} s->zcSpareCount=0;
  for(auto &t:s->tile){sm8750video::vtsurface::release(t.surface);t={};}
}
// The message a frame's or tile's original request and completion use.
uint32_t replyType(const Session *s){return s->tiles?cc("dtil"):cc("dfrm");}
bool request(Session *s,Writer &w,const uint8_t *b,uint64_t id,uint32_t type){
  // Queue transport while holding the cancellation fence. The send callback
  // only appends to the receive queue; selector3/guest ACK runs independently.
  IOLockLock(s->lock);const bool admitted=!s->stopping&&!s->invalidating&&!s->firstError&&s->guest.begin(id,type,nowMs());
  s->replyHasSurface=false;s->replyError=kDecodeError;
  const bool ok=admitted&&send(s->client,w,b);IOLockUnlock(s->lock);
  if(!ok)failure(s,30,kDecodeError);return ok;
}
// Caller holds the session lock; exactly one original reply may be claimed.
bool syncReply(Session *s,sm8750video::stream::Record &f,int error){
  const bool success=!error&&!s->stopping&&!s->invalidating&&!s->firstError;
  const uint64_t id=f.completion.claimReply(success,nowMs());
  if(!id)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(replyType(s),FlagReply,s->uuid,id);
  w.s32(cc(",err"),success?0:(error?error:kDecodeError));w.u32(cc(",inf"),0);
  return send(s->client,w,b);
}
// Demt (,frm and the Dbuf surface's UUID) or a tile's TDem (,til and its canvas's UUID; 26C5035r host 0x1972099d0).
uint32_t completionMessage(const Session *s,Writer &w,uint64_t id,int64_t token,int error,uint32_t info,const uint8_t *uuid){
  const uint32_t type=s->tiles?cc("TDem"):cc("Demt");
  w.header(type,FlagHostRequest,s->uuid,id);w.s64(s->tiles?cc(",til"):cc(",frm"),token);w.s32(cc(",err"),error);
  w.u32(cc(",inf"),info);if(uuid)w.uuid(cc(",uui"),uuid);
  return type;
}
void emitCompletion(Session *s,int error,bool image,const uint8_t *uuid){
  IOLockLock(s->lock);auto *record=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
  const bool allowed=!s->stopping&&!s->invalidating&&!s->firstError&&(!record||(!record->completion.expired(nowMs())&&record->completion.claimEmit()));
  const uint32_t async=record?(record->flags&1):1;IOLockUnlock(s->lock);
  if(!allowed)return;
  uint8_t b[192];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
  // Asynchronous=1, FrameDropped=2.
  const uint32_t type=completionMessage(s,w,id,int64_t(s->currentToken),error,contract::completionInfo(async,image,error),uuid);
  s->currentError=error;s->currentImage=image&&!error;
  const bool sent=request(s,w,b,id,type);
  IOLockLock(s->lock);s->currentEmitted=sent;if(s->currentAccepted){auto *f=s->frames.find(s->currentToken);if(f){f->completion.sent(sent);if(sent||f->completion.synchronous)f->phase=sm8750video::stream::Phase::Emitted;}}IOLockUnlock(s->lock);
}
// A NULL no-output completion has no Dbuf UUID.
void emitFrame(Session *s,int error,const uint8_t *uuid=nullptr){emitCompletion(s,error,uuid!=nullptr,uuid);}
// The current tile, its canvas released: the copy failed or there was no picture to place.
void emitTile(Session *s,unsigned index,int error,bool image){
  sm8750video::vtsurface::release(s->tile[index].surface);
  uint8_t canvas[16];memcpy(canvas,s->tile[index].canvas,16);
  emitCompletion(s,error,image,canvas);
}
void settleCurrent(Session *s){
  IOLockLock(s->lock);
  if(s->currentAccepted && !s->frames.retire(s->currentToken) && !s->stopping){
    IOLockUnlock(s->lock);failure(s,73,kBadState);return;
  }
  s->guest.clear();s->current=false;s->currentAccepted=false;s->currentEmitted=false;
  IOLockUnlock(s->lock);
}
bool sendDbuf(Session *s,uint64_t token){
  uint8_t b[128];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
  w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));
  return request(s,w,b,id,cc("Dbuf"));
}
// Re-bind a parked external surface (unlocked after flags&2 / noOutput) without sending another Dbuf.
bool bindSpareRaw(Session *s,int freeIdx){
  auto &sp=s->zcSpare[--s->zcSpareCount];
  sm8750video::vtsurface::Caller c=sp.surface;const uint32_t sid=sp.surfaceID;uint8_t u[16];memcpy(u,sp.uuid,16);sp={};
  sm8750video::native::Layout l;
  if(freeIdx<0||freeIdx>=int(sm8750video::stream::Raws)||s->zcRaw[freeIdx].active||!sm8750_video_native_layout(s->native,&l)){sm8750video::vtsurface::release(c);failure(s,42,kBadData);return false;}
  const auto plan=contract::zeroCopyPlan(l,c.layout,c.offset,sm8750video::vsmmu::kZeroCopyBytes);
  uint32_t zcIova=0;int zcSlot=-1,bindRc=0;
  if(!plan.refused){sm8750video::vtsurface::lock(c,sm8750video::vtsurface::kLockWrite);bindRc=sm8750_video_native_zerocopy_bind(s->native,c.memory,plan.offset,l.bytes,&zcIova,&zcSlot);}
  if(plan.refused||bindRc){sm8750video::vtsurface::release(c);failure(s,70,bindRc==sm8750video::kErrSmmu?bindRc:plan.refused?kUnsupported:kDecodeError);return false;}
  if(const int rrc=sm8750_video_native_raw_requeue(s->native,uint32_t(freeIdx),zcIova,zcSlot)){sm8750_video_native_zerocopy_release_inflight(s->native,zcSlot);sm8750video::vtsurface::release(c);failure(s,74,rrc);return false;}
  auto &zr=s->zcRaw[freeIdx];zr.active=true;zr.iova=zcIova;zr.slot=zcSlot;zr.surfaceID=sid;memcpy(zr.uuid,u,16);zr.surface=c;
  return true;
}
bool deliverStageA(Session *s,uint32_t surfaceID,const uint8_t uuid[16],bool hasSurface,int replyError){
  sm8750video::vtsurface::Caller c;bool ok=!replyError&&hasSurface&&lookupSurface(s,surfaceID,c);
  IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
  if(ok&&!cancelled){
    const uint64_t copyStart=nowUs();
    ok=copyFrame(s,s->frame,c);
    if(ok){
      const uint64_t copyUs=nowUs()-copyStart;
      ++s->copyFrames;
      s->copyTotalUs+=copyUs;
      if(copyUs>s->copyMaxUs)s->copyMaxUs=copyUs;
    }
  }else ok=false;
  sm8750video::vtsurface::release(c);
  const int released=sm8750_video_native_frame_release(s->native,&s->frame);
  if(released){failure(s,74,released);return false;}
  if(cancelled)return false;
  emitFrame(s,ok?0:kDecodeError,hasSurface?uuid:nullptr);
  return true;
}
// Caller holds the session lock. Never wait inside selector3: its caller holds the guest send mutex
// that Dbuf/Demt acknowledgement needs.
bool answerAdmission(Session *s,sm8750video::stream::Record &f,uint64_t id,bool deferred=false){
  // Cancellation may have happened between the worker's loop check and this
  // lock acquisition. Test it atomically with success enqueue/publication.
  if(s->stopping||s->invalidating||s->firstError||f.phase!=sm8750video::stream::Phase::Admitting)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(replyType(s),FlagReply,s->uuid,id);
  w.s32(cc(",err"),0);w.u32(cc(",inf"),1);
  const bool sent=send(s->client,w,b);
  if(sent)s->frames.publish(f.token);
  else {
    // Only an immediate selector return can transfer completion ownership to
    // Apple's transport-error path. A deferred request still needs its reply.
    if(!deferred){f.phase=sm8750video::stream::Phase::Emitted;f.completion.forgo();}
    s->stopping=true;
  }
  return sent;
}
void attributes(Session *s,uint32_t codedW,uint32_t codedH);
void worker(void *arg,wait_result_t){
  Session *s=static_cast<Session *>(arg);thread_set_thread_name(current_thread(),"sm8750-video-v6");
  const uint64_t irqStart=sm8750_video_native_irq_count();
  for(;;){
    // Capture event generation before checking session state and HFI queues so
    // any decoder IRQ or client message arriving mid-pass skips blocking.
    const uint32_t seen=sm8750_video_native_event_seq();
    bool progress=false;
    IOLockLock(s->lock);const bool stopping=s->stopping||s->firstError;IOLockUnlock(s->lock);if(stopping)break;
    IOLockLock(s->lock);
    auto *admission=s->frames.nextAdmission();
    bool expired=false;
    for(const auto &f:s->frames.frames)if(f.phase!=sm8750video::stream::Phase::Free&&f.completion.expired(nowMs()))expired=true;
    if(admission&&!s->stopping&&!s->invalidating&&!s->firstError){
      auto &in=s->inputs[unsigned(admission-s->frames.frames)];
      expired=expired||(in.reply&&nowMs()>=in.deadline);
      if(!expired&&in.reply&&s->frames.replyReady()){
        const uint64_t reply=in.reply;
        if(answerAdmission(s,*admission,reply,true)){in.reply=in.deadline=0;progress=true;}
      }
    }
    const bool admissionStopped=s->stopping||s->invalidating||s->firstError;
    IOLockUnlock(s->lock);
    // QT's asynchronous PV request has a 1.1 s reply deadline. A held reply
    // must fail explicitly while there is still time to wake that caller.
    if(expired){failure(s,77,kDecodeError);break;}
    if(admissionStopped)break;
    // StartSession already prepared input. Observe idle HFI errors too, before
    // the first AU and while waiting for a guest surface or Demt ACK.
    {const int rc=sm8750_video_native_poll(s->native,&s->frame);if(rc<0){failure(s,70,rc);break;}if(!rc)progress=true;}
    IOLockLock(s->lock);const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
    const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
    const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
    const bool timedOut=s->guest.expired(nowMs());
    IOLockUnlock(s->lock);
    if(timedOut){failure(s,30,kDecodeError);break;}
    if(stage&&replied){
      progress=true;
      if(stage==cc("Dbuf")){
        if(s->zcDbufPending){
          IOLockLock(s->lock);s->guest.clear();const bool cancelled=s->stopping;IOLockUnlock(s->lock);
          s->zcDbufPending=false;
          if(cancelled)break;
          if(replyError||!hasSurface){
            ++s->zcRefused;
            s->zcLastRefusal="dbuf-unavailable";
            IOLog("Sm8750VideoVT: external-raw dbuf-unavailable session %u err %d surf %u\n",
                  s->native,replyError,unsigned(hasSurface));
            failure(s,31,replyError?replyError:kDecodeError);break;
          }else{
            bool dupActive=false;
            for(unsigned j=0;j<sm8750video::stream::Raws;++j)
              if((s->zcRaw[j].active&&s->zcRaw[j].surfaceID==surfaceID)||(j<s->zcSpareCount&&s->zcSpare[j].surfaceID==surfaceID)){dupActive=true;break;}
            if(dupActive){failure(s,86,kBadState);break;}
            sm8750video::native::Layout l;sm8750video::vtsurface::Caller c;
            const bool gotSurf=sm8750_video_native_layout(s->native,&l)&&lookupSurface(s,surfaceID,c);
            if(!gotSurf){sm8750video::vtsurface::release(c);failure(s,42,kBadData);break;}
            const int freeIdx=sm8750_video_native_raw_free_index(s->native);
            if(freeIdx<0||freeIdx>=int(sm8750video::stream::Raws)||s->zcRaw[freeIdx].active){
              sm8750video::vtsurface::release(c);
              failure(s,75,kBadState);break;
            }
            const auto plan=contract::zeroCopyPlan(l,c.layout,c.offset,sm8750video::vsmmu::kZeroCopyBytes);
            const char *refusal=plan.refused;
            uint32_t zcIova=0;int zcSlot=-1;int bindRc=0;
            if(!refusal){
              // The VPU writes the surface from here to the frame's FBD: hold IOSurface's device lock that long.
              sm8750video::vtsurface::lock(c,sm8750video::vtsurface::kLockWrite);
              bindRc=sm8750_video_native_zerocopy_bind(s->native,c.memory,plan.offset,l.bytes,&zcIova,&zcSlot);
              if(bindRc==sm8750video::kErrSmmu){
                sm8750video::vtsurface::release(c);
                failure(s,70,bindRc);break;
              }
              if(bindRc==1)refusal="slot-busy";
              else if(bindRc==sm8750video::kErrNoMemory)refusal="slots-full";
              else if(bindRc!=0)refusal="memory";
              if(refusal)sm8750video::vtsurface::unlock(c);
            }
            if(!refusal){
              const int rrc=sm8750_video_native_raw_requeue(s->native,uint32_t(freeIdx),zcIova,zcSlot);
              if(rrc){
                sm8750_video_native_zerocopy_release_inflight(s->native,zcSlot);
                sm8750video::vtsurface::release(c);
                failure(s,74,rrc);break;
              }
              auto &zr=s->zcRaw[freeIdx];
              zr.active=true;zr.iova=zcIova;zr.slot=zcSlot;zr.surfaceID=surfaceID;
              memcpy(zr.uuid,uuid,16);zr.surface=c;
              if(!s->zcLoggedBound){
                s->zcLoggedBound=true;
                IOLog("Sm8750VideoVT: zerocopy bound session %u slot %d iova %08x bytes %u\n",s->native,zcSlot,zcIova,l.bytes);
              }
            }else{
              const contract::Surface &v=c.layout;
              ++s->zcRefused;
              s->zcLastRefusal=refusal;
              erhai_log::logf("Sm8750VideoVT: ",
                    "external-raw refused %s session %u sid %u fmt %08x/%08x p0 %llu/%llu p1 %llu/%llu want %u/%u crop %u/%u bindRc %d",
                    refusal,s->native,surfaceID,v.format,l.format,v.plane[0].offset,v.plane[0].stride,
                    v.plane[1].offset,v.plane[1].stride,l.stride,l.uvOffset,l.cropLeft,l.cropTop,bindRc);
              sm8750video::vtsurface::release(c);
              failure(s,70,plan.refused?kUnsupported:kDecodeError);break;
            }
          }
        }else{
          if(!deliverStageA(s,surfaceID,uuid,hasSurface,replyError))break;
        }
      }else{
        if(replyError){failure(s,31,replyError);break;}
        if(s->currentAccepted&&s->currentImage)droidvm_vthost_frames_out=droidvm_vthost_frames_out+1;
        IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
        bool syncFailed=false;
        if(completed){
          if(!completed->completion.ack())syncFailed=true;
          else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
        }
        IOLockUnlock(s->lock);
        if(syncFailed){failure(s,78,kDecodeError);break;}
        settleCurrent(s);
      }
    }
    if(!s->current&&!s->zcDbufPending){
      contract::RejectedFrame rejected;
      IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
      if(reject){progress=true;s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);}
      else if(s->frame.hasFrame()){
        progress=true;
        IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
        const bool valid=f&&f->phase==sm8750video::stream::Phase::Submitted;
        const uint32_t flags=valid?f->flags:0;
        const int fIdx=valid?int(f-s->frames.frames):-1;
        if(valid)f->phase=sm8750video::stream::Phase::Delivering;
        IOLockUnlock(s->lock);
        if(!valid){failure(s,75,kBadData);break;}
        s->current=true;s->currentAccepted=true;s->currentToken=s->frame.token;
        if((flags&2)||s->frame.noOutput){
          if(s->frame.index!=~0u){
            if(s->externalRaw){
              if(s->frame.index>=sm8750video::stream::Raws||!s->zcRaw[s->frame.index].active||
                 s->zcRaw[s->frame.index].slot!=s->frame.zeroCopySlot||s->zcSpareCount>=sm8750video::stream::Raws){failure(s,75,kBadData);break;}
              auto &zr=s->zcRaw[s->frame.index];
              const int released=sm8750_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
              sm8750video::vtsurface::unlock(zr.surface);
              auto &sp=s->zcSpare[s->zcSpareCount++];
              sp={};sp.surfaceID=zr.surfaceID;memcpy(sp.uuid,zr.uuid,16);sp.surface=zr.surface;zr={};
              if(released){failure(s,74,released);break;}
            }else if(s->frame.zeroCopySlot>=0){failure(s,75,kBadData);break;}
            else if(const int released=sm8750_video_native_frame_release(s->native,&s->frame)){failure(s,74,released);break;}
          }else if(const int released=sm8750_video_native_frame_release_ext(s->native,&s->frame,0,-1,false)){failure(s,74,released);break;}
          if(s->tiles)emitTile(s,unsigned(fIdx),0,false);else emitFrame(s,0);
        }else if(s->externalRaw){
          if(s->frame.index>=sm8750video::stream::Raws||!s->zcRaw[s->frame.index].active||
             s->zcRaw[s->frame.index].slot!=s->frame.zeroCopySlot){failure(s,75,kBadData);break;}
          auto &zr=s->zcRaw[s->frame.index];
          uint8_t zcUuid[16];memcpy(zcUuid,zr.uuid,16);
          const int released=sm8750_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
          sm8750video::vtsurface::release(zr.surface);
          zr={};
          if(released){failure(s,74,released);break;}
          ++s->zcFrames;
          emitFrame(s,0,zcUuid);
        }else if(s->tiles){
          if(s->frame.zeroCopySlot>=0){failure(s,75,kBadData);break;}
          const uint64_t copyStart=nowUs();
          const bool ok=copyTile(s,s->frame,s->tile[fIdx]);
          if(ok){
            const uint64_t copyUs=nowUs()-copyStart;
            ++s->copyFrames;s->copyTotalUs+=copyUs;if(copyUs>s->copyMaxUs)s->copyMaxUs=copyUs;
          }
          const int released=sm8750_video_native_frame_release(s->native,&s->frame);
          if(released){failure(s,74,released);break;}
          emitTile(s,unsigned(fIdx),ok?0:kDecodeError,ok);
        }else{
          if(s->frame.zeroCopySlot>=0){failure(s,75,kBadData);break;}
          sendDbuf(s,s->currentToken);
        }
      }
    }
    unsigned activeZcRaw=0;
    if(s->externalRaw)for(const auto &zr:s->zcRaw)activeZcRaw+=zr.active;
    if(s->externalRaw&&s->zcReady&&!s->current&&!s->zcDbufPending&&!s->frame.hasFrame()){
      const int freeIdx=sm8750_video_native_raw_free_index(s->native);
      if(freeIdx>=0){
        IOLockLock(s->lock);
        const int pickIdx=sm8750video::stream::nextExternalDbufFrame(
            s->frames.frames,s->frameDbufSent,[&](unsigned i){return s->inputs[i].dropNoOutput;},activeZcRaw);
        uint64_t pickTok=0;const bool useSpare=pickIdx>=0&&s->zcSpareCount>0;
        if(pickIdx>=0&&!useSpare){s->frameDbufSent[pickIdx]=true;pickTok=s->frames.frames[pickIdx].token;s->zcDbufPending=true;}
        IOLockUnlock(s->lock);
        if(useSpare){progress=true;if(!bindSpareRaw(s,freeIdx))break;++activeZcRaw;}
        else if(pickIdx>=0){progress=true;if(!sendDbuf(s,pickTok)){s->zcDbufPending=false;break;}}
      }
    }
    // A dropped initial RASL frame completes with a null image without HFI or Dbuf; EBD frees DMA input,
    // never frame credit.
    IOLockLock(s->lock);
    auto *queued=s->frames.nextQueued();int chosen=queued?int(queued-s->frames.frames):-1;
    const bool dropChosen=chosen>=0&&s->inputs[chosen].dropNoOutput;
    if(dropChosen){
      bool earlierInFlight=false;
      for(unsigned i=0;i<sm8750video::stream::Credits;++i){
        const auto &f=s->frames.frames[i];
        if(f.phase!=sm8750video::stream::Phase::Free&&f.serial<queued->serial){earlierInFlight=true;break;}
      }
      if(earlierInFlight||s->current||s->zcDbufPending||s->frame.hasFrame()){
        chosen=-1;
      }else{
        s->inputs[chosen].dropNoOutput=false;
        queued->phase=sm8750video::stream::Phase::Delivering;
        s->current=true;s->currentAccepted=true;s->currentToken=queued->token;
      }
    }else if(chosen>=0&&s->externalRaw&&s->zcReady&&!activeZcRaw&&!s->zcDbufPending){
      chosen=-1;
    }
    IOLockUnlock(s->lock);
    if(dropChosen&&chosen>=0){
      progress=true;
      if(s->tiles)emitTile(s,unsigned(chosen),0,false);else emitFrame(s,0);
    }else if(chosen>=0){
      auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
      const int rc=sm8750_video_native_submit(s->native,in.bytes,in.size,record.token,&s->config);
      if(rc<0){failure(s,70,rc);break;}
      if(!rc){
        progress=true;
        IOFree(in.bytes,in.allocBytes);in={};
        IOLockLock(s->lock);if(!s->stopping)record.phase=sm8750video::stream::Phase::Submitted;IOLockUnlock(s->lock);
        if(!s->zcReady){
          sm8750video::native::Layout l;
          if(!sm8750_video_native_layout(s->native,&l)){failure(s,70,kBadState);break;}
          const auto wantA=sm8750video::zerocopy::directAttributes(l.width,l.height,l.codedWidth,l.codedHeight,l.bitdepth);
          if(!s->tiles&&(wantA.extendedPixelsRight!=s->dpbaExtRight||wantA.extendedPixelsBottom!=s->dpbaExtBottom))
            attributes(s,l.codedWidth,l.codedHeight);
          s->zcReady=true;
        }
      }
    }
    IOLockLock(s->lock);const bool finish=s->finishWanted;const bool rejectedPending=s->rejected.count!=0;IOLockUnlock(s->lock);
    if(finish&&chosen<0&&!s->current&&!s->zcDbufPending&&!s->frame.hasFrame()&&!rejectedPending){
      // Finish is a join, not EOS: keep pumping pictures and guest ACKs (preroll calls it with its first
      // picture in flight).
      IOLockLock(s->lock);const bool done=s->frames.pending==0;
      Header h;h.type=s->finishType;h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      const bool answered=done&&!s->stopping&&!s->invalidating&&!s->firstError;
      if(answered){s->finishWanted=false;status(s->client,h,0);progress=true;}
      IOLockUnlock(s->lock);
    }
    if(progress)continue;
    // Block until decoder IRQ, client input/reply/finish, stop/invalidate, or
    // the nearest active progress/guest/admission deadline (no periodic polling).
    const uint64_t nativeDeadlineUs=sm8750_video_native_deadline_us(s->native);
    uint64_t deadlineUs=nativeDeadlineUs;
    IOLockLock(s->lock);
    const bool stoppingNow=s->stopping||s->invalidating||s->firstError;
    const bool guestWaiting=s->guest.type&&!s->guest.replied;
    if(guestWaiting){
      const uint64_t d=s->guest.deadline*1000ull;
      if(d<deadlineUs)deadlineUs=d;
    }
    for(const auto &f:s->frames.frames){
      if(f.phase!=sm8750video::stream::Phase::Free&&f.completion.synchronous&&!f.completion.replied){
        const uint64_t d=f.completion.deadline*1000ull;
        if(d<deadlineUs)deadlineUs=d;
      }
    }
    for(unsigned i=0;i<sm8750video::stream::Credits;++i){
      if(s->inputs[i].reply){
        const uint64_t d=s->inputs[i].deadline*1000ull;
        if(d<deadlineUs)deadlineUs=d;
      }
    }
    IOLockUnlock(s->lock);
    if(stoppingNow)continue;
    const uint64_t irqBefore=sm8750_video_native_irq_count();
    const int waited=sm8750_video_native_wait(seen,deadlineUs);
    if(waited==1||waited==2)++s->workerWakeups;
    if((waited==2||waited==3)&&nativeDeadlineUs!=UINT64_MAX&&!guestWaiting&&sm8750_video_native_irq_count()==irqBefore){
      ++s->irqMissed;
      IOLog("Sm8750VideoVT: progress timeout without decoder IRQ, polling HFI queue (session %u missed %llu irqs %llu)\n",
            s->native,(unsigned long long)s->irqMissed,(unsigned long long)irqBefore);
      if(deadlineUs<nativeDeadlineUs){
        // Admission/sync timeout fired before nativeDeadlineUs: still poll HFI once.
        const int rc=sm8750_video_native_poll(s->native,&s->frame);
        if(rc<0){failure(s,70,rc);break;}
      }
    }
  }
  // Cancellation suppresses success before STOP/CLOSE. Old epoch replies cannot
  // enter a new session: teardown joins this worker before releasing the client.
  IOLockLock(s->lock);const bool invalidated=s->invalidating;s->stopping=true;s->guest.cancel();
  const bool finish=s->finishWanted;const uint64_t finishID=s->finishRequest;s->finishWanted=false;
  // Error dispositions are sent exactly once. Invalidation instead aborts the
  // old epoch and joins; it never sends a successful late frame.
  if(!invalidated && s->current && !s->currentAccepted && !s->currentEmitted){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),int64_t(s->currentToken));w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);
  }
  if(s->tiles)for(unsigned i=0;i<sm8750video::stream::Credits;++i)if(sm8750video::stream::exitEmit(s->frames.frames[i],true,invalidated)){
    uint8_t b[192];Writer w(b,sizeof b);
    completionMessage(s,w,s->nextRequest++,int64_t(s->frames.frames[i].token),kDecodeError,3,s->tile[i].canvas);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);
  }
  // A synchronous original has exactly one reply owner on every path; never emit a second frame after a
  // Demt attempt or allow a late successful reply.
  for(auto &f:s->frames.frames)if(f.phase!=sm8750video::stream::Phase::Free&&f.completion.synchronous){
    syncReply(s,f,kDecodeError);f.phase=sm8750video::stream::Phase::Emitted;
  }
  // A held async dfrm still needs a deferred reply with ,inf to unblock VT's
  // synchronous RPC. On invalidation reply with error + ,inf=0 and suppress
  // Demt; on decoder failure admit (,err=0, ,inf=1) and let the cleanup Demt
  // loop below retire the token so WaitForAsynchronousFrames cannot deadlock.
  for(unsigned i=0;i<sm8750video::stream::Credits;++i)if(s->inputs[i].reply){
    const uint64_t req=s->inputs[i].reply;
    s->inputs[i].reply=s->inputs[i].deadline=0;
    const auto plan=sm8750video::stream::heldCleanupPlan(invalidated,kDecodeError);
    uint8_t b[128];Writer w(b,sizeof b);w.header(replyType(s),FlagReply,s->uuid,req);
    w.s32(cc(",err"),plan.error);w.u32(cc(",inf"),plan.info);
    IOLockUnlock(s->lock);const bool sent=send(s->client,w,b);IOLockLock(s->lock);
    sm8750video::stream::completeHeldReply(s->frames.frames[i],plan,sent);
  }
  contract::RejectedFrame rejection;
  while(s->rejected.pop(rejection))if(!invalidated){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),rejection.token);w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);
  }
  if(!s->tiles)for(auto &f:s->frames.frames)if(sm8750video::stream::exitEmit(f,false,invalidated)){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),int64_t(f.token));w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);f.phase=sm8750video::stream::Phase::Emitted;
  }
  s->frames.cancel();IOLockUnlock(s->lock);
  sm8750_video_native_cancel(s->native);
  if(s->frame.hasFrame())sm8750_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
  s->closeError=sm8750_video_native_close(s->native);
  releaseSurfaces(s);
  IOLog("Sm8750VideoVT: surface final lookups %u refused %u\n",s->surfaceLookups,s->surfaceRefusals);
  s->zcReady=false;s->zcDbufPending=false;
  for(unsigned i=0;i<sm8750video::stream::Credits;++i)s->frameDbufSent[i]=false;
  for(auto &in:s->inputs)if(in.bytes){IOFree(in.bytes,in.allocBytes);in={};}
  if(finish){Header h;h.type=s->finishType;h.request=finishID;memcpy(h.uuid,s->uuid,16);status(s->client,h,kDecodeError);}
  IOLog("Sm8750VideoVT V6: worker close session %u status %d pending0 cancelled %u high-water %u worker-joined-next 1\n",
        s->native,s->closeError,s->frames.cancelled,s->frames.highWater);
  const uint64_t sessionIrqs=sm8750_video_native_irq_count()-irqStart;
  erhai_log::logf("Sm8750VideoVT: ",
        "copy stats session %u frames %llu total-us %llu max-us %llu irqs %llu wakeups %llu zc-frames %llu zc-refused %llu last-refusal %s",
        s->native,(unsigned long long)s->copyFrames,(unsigned long long)s->copyTotalUs,(unsigned long long)s->copyMaxUs,
        (unsigned long long)sessionIrqs,(unsigned long long)s->workerWakeups,(unsigned long long)s->zcFrames,
        (unsigned long long)s->zcRefused,s->zcLastRefusal);
  IOLockLock(s->lock);s->native=0;s->workerRunning=false;IOLockWakeup(s->lock,&s->workerRunning,false);IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
void teardown(Session *s) {
  IOLockLock(s->lock);s->invalidating=true;s->stopping=true;
  sm8750_video_native_wake();
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  s->frag.reset([](void *p,uint32_t sz){IOFree(p,sz);});
  if(s->native){s->closeError=sm8750_video_native_close(s->native);s->native=0;}
  releaseSurfaces(s);
  IOLog("Sm8750VideoVT V5a: invalidate safe worker-joined 1 surfaces-released 1 close-status %d\n",s->closeError);
}
void destroy(Session *s){if(!s)return;teardown(s);IOLockFree(s->lock);delete s;}
Session *find(Client *c, const uint8_t uuid[16]) {
  for(Session *s:c->sessions)if(s&&!memcmp(s->uuid,uuid,16))return s;
  return nullptr;
}
bool descriptor(Client *c,const Header &h,const uint8_t *m,uint32_t n,contract::FormatReport &r,sm8750video::codec::Config *config) {
  const bool valid=contract::formatRequest(m,n,r,config);
  erhai_log::logf("Sm8750VideoVT V5b: ",
    "format %c%c%c%c request %llu pid %d fds-type %08x bytes %u declared %u codec %08x size %ux%u extensions %u atoms %u terminal-zero4 %u avcC %u decision %s",
    int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,
    r.parameterType,r.bytes,r.declared,r.codec,r.width,r.height,r.extensionBytes,r.atomBytes,unsigned(r.terminalZero),r.avcBytes,r.decision);
  if(!valid&&!strcmp(r.decision,"hevc-native-envelope"))
    IOLog("Sm8750VideoVT V9d: HEVC decline pid %d request %llu size %ux%u native-reserve 0 before-PAS-HFI 1 status %d\n",c->pid,h.request,r.width,r.height,kUnsupported);
  return valid;
}
void attributes(Session *s,uint32_t codedW,uint32_t codedH) {
  Plist *p=new Plist();if(!p){failure(s,10,kNoMemory);return;}
  uint8_t b[768];
  const int attrs=contract::pixelBufferAttributes(*p,s->config.s.width,s->config.s.height,codedW,codedH,s->config.pixelFormat(),s->config.depth);
  Writer w(b,sizeof b);w.header(cc("Dpba"),0,s->uuid,0);w.plist(cc(",pba"),*p,attrs);send(s->client,w,b);delete p;
  const auto a=sm8750video::zerocopy::directAttributes(s->config.s.width,s->config.s.height,codedW,codedH,s->config.depth);
  s->dpbaExtRight=a.extendedPixelsRight;
  s->dpbaExtBottom=a.extendedPixelsBottom;
  IOLog("Sm8750VideoVT V12: Dpba active %ux%u coded %ux%u codec %08x format %08x depth %u bprAlign %u planeAlign %u extBottom %u extRight %u\n",
        s->config.s.width,s->config.s.height,codedW,codedH,s->config.format(),s->config.pixelFormat(),s->config.depth,
        a.bytesPerRowAlignment,a.planeAlignment,a.extendedPixelsBottom,a.extendedPixelsRight);
}
// dsta, or dsts for a tile session, which first tells the guest (TDsr, one way as 26C5035r's host 0x1972097c4 sends it)
// the canvas it writes and the tiles it takes.
int start(Session *s,const Header &h,const uint8_t *m,uint32_t n,bool tiles) {
  IOLockLock(s->lock);const bool started=s->started||s->stopping;IOLockUnlock(s->lock);if(started)return kBadState;
  contract::FormatReport r;if(!descriptor(s->client,h,m,n,r,&s->config)||s->config.format()!=s->selectedCodec)return kUnsupported;
  uint8_t requirements[1024];Writer w(requirements,sizeof requirements);
  if(tiles){
    Plist *p=new Plist();if(!p)return kNoMemory;
    const int cba=contract::canvasAttributes(*p,s->config.pixelFormat());
    const int tdr=contract::tileRequirements(*p,*sm8750video::caps::findById(s->config.codec()));
    w.header(cc("TDsr"),0,s->uuid,0);w.plist(cc(",cba"),*p,cba);w.plist(cc(",tdr"),*p,tdr);delete p;
    if(!w.ok())return kNoMemory;
  }
  const bool externalRaw=!tiles&&s->config.s.left==0&&s->config.s.top==0;
  const int rc=sm8750_video_native_open(&s->native);if(rc)return rc==-16?kNotAvailableNow:kDecodeError;
  if(const int prc=sm8750_video_native_prepare(s->native,&s->config,externalRaw)){
    s->closeError=sm8750_video_native_close(s->native);s->native=0;return prc==-16?kNotAvailableNow:kDecodeError;
  }
  const auto initAttr=sm8750video::zerocopy::directAttributes(s->config.s.width,s->config.s.height,
                                                             s->config.s.codedWidth,s->config.s.codedHeight,s->config.depth);
  s->dpbaExtRight=initAttr.extendedPixelsRight;
  s->dpbaExtBottom=initAttr.extendedPixelsBottom;
  s->tiles=tiles;s->externalRaw=externalRaw;s->started=true;s->workerRunning=true;thread_t t=nullptr;
  if(kernel_thread_start(worker,s,&t)!=KERN_SUCCESS){s->workerRunning=false;s->stopping=true;s->closeError=sm8750_video_native_close(s->native);s->native=0;return kNoMemory;}
  thread_deallocate(t);
  if(tiles)send(s->client,w,requirements);else attributes(s,s->config.s.codedWidth,s->config.s.codedHeight);
  IOLog("Sm8750VideoVT V11: %s native session %u %ux%u codec %08x profile %u level %u depth %u external-raw %u\n",tiles?"dsts tile":"dsta",
        s->native,s->config.s.width,s->config.s.height,s->config.format(),s->config.s.profile,s->config.s.level,s->config.depth,unsigned(externalRaw));
  return 0;
}
int admit(Session *s,uint64_t request,contract::InputReport &r,sm8750video::vtsurface::Caller &canvas){
  IOLockLock(s->lock);
  if(!s->started||s->stopping||s->firstError||s->finishWanted||s->frames.pending==sm8750video::stream::Credits||s->frames.find(uint64_t(r.token))){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  bool dropNoOutput=false;
  uint32_t hevcType=0;
  int32_t hevcPoc=0;
  auto nextHevcPoc=s->hevcPoc;
  uint64_t nextDecodeOrder=s->hevcDecodeOrder;
  if(s->config.isHevc()){
    if(!r.picture.hasPoc){IOLockUnlock(s->lock);r.decision="hevc-poc-invalid";return kBadData;}
    hevcType=r.picture.nalType;
    const bool irap=hevcType>=16&&hevcType<=21;
    const bool firstIrap=s->hevcAccess.phase()==sm8750video::hevcra::Phase::WaitingFirstIrap;
    const bool resetMsb=irap&&(firstIrap||hevcType!=21);
    bool pocOk=false;
    hevcPoc=nextHevcPoc.compute(r.picture.pocLsb,r.picture.pocBits,resetMsb,&pocOk);
    if(!pocOk){IOLockUnlock(s->lock);r.decision="hevc-poc-overflow";return kBadData;}
    const uint64_t decodeOrder=nextDecodeOrder+1;
    auto previewAccess=s->hevcAccess;
    const auto decision=previewAccess.admit({hevcType,hevcPoc,decodeOrder});
    if(decision==sm8750video::hevcra::Decision::Reject){
      IOLockUnlock(s->lock);r.decision="hevc-random-access";return kBadData;
    }
    nextHevcPoc.commit(hevcType,r.picture.temporalId,r.picture.pocLsb,hevcPoc);
    nextDecodeOrder=decodeOrder;
    dropNoOutput=(decision==sm8750video::hevcra::Decision::DropNoOutput);
  }
  const bool first=!dropNoOutput&&!s->nativeInputSubmitted;
  const uint32_t extra = first ? s->config.parameterBytes() : 0u;
  if (r.bytes > contract::kMaxAuBytes || extra > contract::kMaxAuBytes - r.bytes) {
    IOLockUnlock(s->lock);r.decision="sample-too-large";return kBadData;
  }
  uint8_t *input=nullptr; uint32_t allocSize=0, normalized=0;
  if(!dropNoOutput){
    allocSize = r.bytes + extra;
    input=static_cast<uint8_t *>(IOMalloc(allocSize));
    if(!input){IOLockUnlock(s->lock);r.decision="no-memory";return kNoMemory;}
    normalized = contract::normalize(r.data, r.bytes, input, allocSize, s->config, first);
    if(!normalized){IOLockUnlock(s->lock);IOFree(input,allocSize);r.decision="normalize-failed";return kBadData;}
  }
  auto *record=s->frames.accept(uint64_t(r.token),r.flags,false);
  if(!record){IOLockUnlock(s->lock);if(input)IOFree(input,allocSize);r.decision="credit-or-duplicate";return kBadState;}
  if(s->config.isHevc()){
    (void)s->hevcAccess.admit({hevcType,hevcPoc,nextDecodeOrder});
    s->hevcPoc=nextHevcPoc;
    s->hevcDecodeOrder=nextDecodeOrder;
  }
  if(!dropNoOutput)s->nativeInputSubmitted=true;
  record->completion.begin(r.flags,request,nowMs());
  const unsigned index=unsigned(record-s->frames.frames);s->inputs[index]={input,normalized,allocSize,0,0,dropNoOutput};
  s->frameDbufSent[index]=false;
  if(s->tiles){s->tile[index].at=r.at;memcpy(s->tile[index].canvas,r.canvas,16);s->tile[index].surface=canvas;canvas={};}
  // Successful admission keeps the session lock through reply publication so a worker failure cannot
  // settle an unpublished frame; error paths unlock themselves.
  droidvm_vthost_frames_in=droidvm_vthost_frames_in+1;return 0;
}
// A dfrm, or in a tile session a dtil with its canvas, the one surface the message carries.
int queue(Session *s,const uint8_t *m,uint32_t n,uint64_t request,contract::InputReport &r,bool tile,const uint32_t *ids,unsigned surfaces){
  if(tile!=s->tiles||!contract::inputRequest(m,n,r,&s->config,tile))return kBadData;
  sm8750video::vtsurface::Caller canvas;
  if(tile&&(surfaces!=1||!ids||!sm8750video::vtsurface::resolve(s->client->task,ids[0],canvas)||
            !contract::placement(canvas.layout,s->config.pixelFormat(),s->config.s.width,s->config.s.height,r.at))){
    sm8750video::vtsurface::release(canvas);r.decision="tile-canvas";return kBadData;
  }
  const int rc=admit(s,request,r,canvas);
  sm8750video::vtsurface::release(canvas);
  if(!rc&&tile&&s->frames.accepted==1){
    const auto &v=s->tile[unsigned(s->frames.find(uint64_t(r.token))-s->frames.frames)].surface.layout;
    IOLog("Sm8750VideoVT: dtil first canvas session %u format %08x %llux%llu bytes %llu crop %ux%u at %u,%u\n",s->native,v.format,
          (unsigned long long)v.plane[0].width,(unsigned long long)v.plane[0].height,(unsigned long long)v.size,r.at.width,r.at.height,r.at.dx,r.at.dy);
  }
  return rc;
}
void inventory(Client *c,const Header &h) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[4096];int entries[sm8750video::caps::kCodecCount]={};
  const bool ready=sm8750_video_native_ready();
  unsigned n=0;
  if(h.type==cc("decs")&&ready){
    for(unsigned i=0;i<sm8750video::caps::kCodecCount;++i)
      entries[n++]=contract::inventoryEntry(*p,sm8750video::caps::kCodecs[i]);
  } else if(h.type==cc("encs")&&ready){
    n=sm8750_video_vtenc_inventory(p,entries,sizeof(entries)/sizeof(entries[0]));
  }
  const int list=p->array(entries,n);
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.plist(h.type==cc("decs")?cc(",dec"):cc(",enc"),*p,list);w.u32(cc(",ver"),6);send(c,w,b);delete p;
  IOLog("Sm8750VideoVT V11: inventory version6 avc1 hvc1 vp09 av01 ready %u count %u rating400 (pid %d)\n",unsigned(ready),n,c->pid);
}
void capabilities(Client *c,const Header &h,const uint8_t *m,uint32_t n){
  int32_t codec=0,version=0;
  const sm8750video::caps::CodecCaps *ccaps = paramS32(m,n,cc(",cod"),codec) ? sm8750video::caps::findByFourcc(uint32_t(codec)) : nullptr;
  const bool supported=ccaps&&paramS32(m,n,cc(",ver"),version)&&version==6&&sm8750_video_native_ready();
  if(!supported){status(c,h,kUnsupported);return;}
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[2048];
  const int root=contract::capabilities(*p,*ccaps);Writer w(b,sizeof b);
  w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",dca"),*p,root);send(c,w,b);delete p;
  IOLog("Sm8750VideoVT V11: dcap codec %08x version6 maxLevel %u maxBits %u (pid %d)\n",
        uint32_t(codec),ccaps->maxLevel,ccaps->maxBitDepth,c->pid);
}
void properties(Client *c,const Header &h,bool value) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[512];int root;
  if(value){
    Session *s=find(c,h.uuid);bool hardware=false;
    if(s){IOLockLock(s->lock);hardware=s->started&&!s->stopping;IOLockUnlock(s->lock);}
    root=p->boolean(hardware);
  }
  else{
    const int keys[]={p->string("PropertyType"),p->string("ReadWriteStatus")};const int values[]={p->string("Boolean"),p->string("ReadOnly")};
    const int name=p->string("UsingHardwareAcceleratedVideoDecoder"),type=p->dict(keys,values,2);root=p->dict(&name,&type,1);
  }
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.plist(value?cc(",val"):cc(",sup"),*p,root);send(c,w,b);delete p;
}
}
extern "C" {
bool droidvm_vthost_available(void){return sm8750_video_native_ready();}
void *droidvm_vthost_client_open(void *transport,bool (*sendFn)(void *,const uint8_t *,uint32_t),task_t task,int pid) {
  Client *c=new Client();if(!c)return nullptr;c->lock=IOLockAlloc();if(!c->lock){delete c;return nullptr;}
  c->transport=transport;c->send=sendFn;c->task=task;c->pid=pid;return c;
}
void droidvm_vthost_client_close(void *host){Client *c=static_cast<Client *>(host);if(!c)return;for(void *&e:c->encoders)sm8750_video_vtenc_destroy(&e);for(Session *&s:c->sessions){destroy(s);s=nullptr;}IOLockFree(c->lock);delete c;}
int droidvm_vthost_message(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  Client *c=static_cast<Client *>(host);Header h;if(!c||!m||n>contract::kMaxMessageBytes||!header(m,n,h))return -1;
  if(h.type==cc("dcan")){
    IOLog("Sm8750VideoVT V5b: dcan received request %llu pid %d bytes %u flags %u\n",h.request,c->pid,n,h.flags);
    if(h.flags!=FlagRequest&&h.flags!=0){
      IOLog("Sm8750VideoVT V5b: dcan request %llu pid %d decision message-flags status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
      return -1;
    }
  }
  if(!contract::message(m,n)){
    if(h.type==cc("dcan"))IOLog("Sm8750VideoVT V5b: dcan request %llu pid %d decision message-layout status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
    return -1;
  }
  if(sm8750video::vtenc::isEncoderMessage(h.type)){
    const sm8750video::vtenc::HostCallbacks cb{c->transport,c->send,c->task,c->pid};
    IOLockLock(c->lock);
    void *none=nullptr,**slot=&none;
    for(void *&e:c->encoders)if(e&&sm8750_video_vtenc_owns(e,h.uuid)){slot=&e;break;}
    if(slot==&none&&h.type==cc("+enc")){
      for(void *&e:c->encoders)if(!e){slot=&e;break;}
      if(slot==&none){status(c,h,kEncoderNotAvailableNow);IOLockUnlock(c->lock);return 0;}
    }
    const int rc=sm8750_video_vtenc_message(slot,&cb,m,n,ids,surfaces);
    IOLockUnlock(c->lock);
    return rc;
  }
  Session *s=nullptr;
  if(h.flags==FlagGuestReply){
    IOLockLock(c->lock);s=find(c,h.uuid);IOLockUnlock(c->lock);
    if(!s)return -1;
    IOLockLock(s->lock);const bool expected=s->guest.matches(h.request,h.type)&&!s->guest.expired(nowMs())&&!s->stopping;IOLockUnlock(s->lock);
    if(!expected)return -1;
    int32_t error=0;paramS32(m,n,cc(",err"),error);Param uuid;bool hasSurface=false;
    if(h.type==cc("Dbuf")&&!error){
      hasSurface=surfaces==1&&param(m,n,cc(",uui"),uuid)&&uuid.type==cc("=uui")&&uuid.size==16;
      if(!hasSurface)error=kDecodeError;
    }
    bool woke=false;
    IOLockLock(s->lock);
    if(s->guest.matches(h.request,h.type)&&!s->guest.expired(nowMs())&&!s->stopping){s->replyError=error;s->replyHasSurface=hasSurface;if(hasSurface){s->replySurfaceID=ids[0];memcpy(s->replyUuid,uuid.value,16);}s->guest.reply(h.request,h.type);woke=true;}
    IOLockUnlock(s->lock);
    if(woke)sm8750_video_native_wake();
    return 0;
  }
  const bool sample=h.type==cc("dfrm")||h.type==cc("dtil");
  const bool fragment=(h.flags==FlagFragment&&sample);
  if(!fragment&&h.flags!=FlagRequest&&h.flags!=0){
    if(sample)
      IOLog("Sm8750VideoVT: dfrm rejected pid %d request %llu flags %u decision message-flags status %d\n",c->pid,h.request,h.flags,kBadData);
    return kBadData;
  }
  IOLockLock(c->lock);
  s=find(c,h.uuid);const bool owned=s!=nullptr;
  if(h.type==cc("decs")||h.type==cc("encs"))inventory(c,h);
  else if(h.type==cc("dcap"))capabilities(c,h,m,n);
  else if(h.type==cc("+dec")){
    int32_t codec=0;
    const sm8750video::caps::CodecCaps *ccaps = paramS32(m,n,cc(",cod"),codec) ? sm8750video::caps::findByFourcc(uint32_t(codec)) : nullptr;
    Session **slot=nullptr;
    for(Session *&e:c->sessions)if(!e){slot=&e;break;}
    if(owned||!ccaps)status(c,h,kUnsupported);
    else if(!slot)status(c,h,kNotAvailableNow);
    else{
      s=new Session();if(s)s->lock=IOLockAlloc();
      if(!s||!s->lock){delete s;status(c,h,kNoMemory);}
      else{
        s->selectedCodec=uint32_t(codec);s->client=c;memcpy(s->uuid,h.uuid,16);*slot=s;droidvm_vthost_sessions=droidvm_vthost_sessions+1;
        Plist *p=new Plist();if(!p)status(c,h,kNoMemory);else{
          uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("Sm8750Video native V11 AVC HEVC VP9 AV1");const int info=p->dict(&key,&value,1);
          Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);send(c,w,b);delete p;
        }
        IOLog("Sm8750VideoVT V11: +dec selected %s codec %08x pid %d\n",ccaps->vtId,uint32_t(codec),c->pid);
        IOLog("Sm8750VideoVT V6p: session-client per-copy invalidate56 release1 no-address-cache\n");
        IOLog("Sm8750VideoVT V7e: reply-window4 credits8 software-finish no-EOS\n");
      }
    }
  }else if(!owned){
    if(sample){
      IOLog("Sm8750VideoVT: %c%c%c%c rejected pid %d request %llu decision unowned-session status %d\n",
        int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),c->pid,h.request,kBadState);
      IOLockUnlock(c->lock);return kBadState;
    } // guest transport-error path retires its frame
    const bool sent=(h.flags&FlagRequest)?status(c,h,kBadState):false;
    if(h.type==cc("dcan"))IOLog("Sm8750VideoVT V5b: dcan request %llu pid %d decision uuid-session status %d can-absent 1 transport %u\n",h.request,c->pid,kBadState,unsigned(sent));
  }
  else switch(h.type){
    case cc("dsta"):case cc("dsts"):status(c,h,start(s,h,m,n,h.type==cc("dsts")));break;
    case cc("dcan"):{
      sm8750video::codec::Config *candidate=new sm8750video::codec::Config();
      contract::FormatReport r;const bool valid=candidate&&descriptor(c,h,m,n,r,candidate);
      IOLockLock(s->lock);const bool active=s->started&&!s->stopping;IOLockUnlock(s->lock);
      const bool can=active&&valid&&s->config.sameFormat(*candidate);delete candidate;uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),can?1:0);
      const bool sent=send(c,w,b);
      IOLog("Sm8750VideoVT V5b: dcan request %llu pid %d active %u decision %s status 0 ,can %u transport %u side-effect-free 1\n",h.request,c->pid,unsigned(active),active?r.decision:"inactive-session",unsigned(can),unsigned(sent));
      IOLog("Sm8750VideoVT V5a: dcan ,can %u side-effect-free 1\n",unsigned(can));break;
    }
    case cc("dfrm"):case cc("dtil"):{
      auto allocFn=[](uint32_t sz)->void*{return IOMalloc(sz);};
      auto freeFn=[](void *p,uint32_t sz){IOFree(p,sz);};
      if(fragment){
        IOLockLock(s->lock);
        const bool acceptFrag=s->started&&!s->stopping&&!s->firstError&&!s->finishWanted;
        IOLockUnlock(s->lock);
        if(!acceptFrag){
          s->frag.reset(freeFn);
          IOLog("Sm8750VideoVT: dfrm fragment rejected pid %d decision session-state status %d\n",c->pid,kBadState);
          IOLockUnlock(c->lock);return kBadState;
        }
        const int frc=s->frag.push(m,n,false,allocFn,freeFn);
        if(frc){
          IOLog("Sm8750VideoVT: dfrm fragment rejected pid %d bytes %u decision fragment-layout status %d\n",c->pid,n,frc);
          IOLockUnlock(c->lock);return frc;
        }
        break;
      }
      const uint8_t *msg=m;uint32_t msgLen=n;bool usedFrag=false;
      if(s->frag.active()){
        IOLockLock(s->lock);
        const bool acceptFrag=s->started&&!s->stopping&&!s->firstError&&!s->finishWanted;
        IOLockUnlock(s->lock);
        if(!acceptFrag){
          s->frag.reset(freeFn);
          IOLog("Sm8750VideoVT: dfrm final fragment rejected pid %d request %llu decision session-state status %d\n",c->pid,h.request,kBadState);
          IOLockUnlock(c->lock);return kBadState;
        }
        const int frc=s->frag.push(m,n,true,allocFn,freeFn);
        if(frc){
          IOLog("Sm8750VideoVT: dfrm final fragment rejected pid %d request %llu bytes %u decision fragment-final status %d\n",c->pid,h.request,n,frc);
          IOLockUnlock(c->lock);return frc;
        }
        msg=s->frag.buf;msgLen=s->frag.totalBytes();usedFrag=true;
      }
      contract::InputReport r;const int error=queue(s,msg,msgLen,h.request,r,h.type==cc("dtil"),ids,surfaces);
      // A rejected request belongs to Apple's immediate error completion path (a dtil's at 26C5035r 0x196e12f04).
      // Returning an error and later sending Demt or TDem would complete it twice.
      if(error){
        if(usedFrag)s->frag.reset(freeFn);
        IOLog("Sm8750VideoVT: %s rejected pid %d request %llu token %lld flags %u bytes %u decision %s status %d\n",
          s->tiles?"dtil":"dfrm",c->pid,h.request,(long long)r.token,r.flags,r.bytes,r.decision,error);
        IOLockUnlock(c->lock);return error;
      }
      auto *f=s->frames.find(uint64_t(r.token));
      const bool synchronous=!(r.flags&1);
      const bool deferred=synchronous||!s->frames.replyReady()||s->frames.nextAdmission()!=f;
      bool sent=false;
      if(!synchronous){
        if(deferred){
          auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=h.request;in.deadline=nowMs()+900;
        }else sent=answerAdmission(s,*f,h.request);
      }
      IOLockUnlock(s->lock);
      if(usedFrag)s->frag.reset(freeFn);
      sm8750_video_native_wake();
      if(!deferred&&!sent){IOLockUnlock(c->lock);return kDecodeError;}
      break;
    }
    case cc("dfin"):case cc("dtfi"):{
      s->frag.reset([](void *p,uint32_t sz){IOFree(p,sz);});
      IOLockLock(s->lock);
      const auto decision=sm8750video::stream::finishDecision(s->started,s->invalidating,s->firstError!=0,
        s->workerRunning,s->stopping,s->finishWanted);
      const bool schedule=decision==sm8750video::stream::FinishDecision::Schedule;
      if(schedule){s->finishWanted=true;s->finishRequest=h.request;s->finishType=h.type;}
      IOLockUnlock(s->lock);
      if(schedule)sm8750_video_native_wake();
      if(!schedule)status(c,h,decision==sm8750video::stream::FinishDecision::Failed?kDecodeError:kBadState);break;
    }
    case cc("dinv"):teardown(s);status(c,h,s->closeError?kDecodeError:0);break;
    case cc("-dec"):for(Session *&e:c->sessions)if(e==s)e=nullptr;destroy(s);break;
    case cc("dsup"):properties(c,h,false);break;
    case cc("dcop"):{Param p;char key[96]="";if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key)&&!strcmp(key,"UsingHardwareAcceleratedVideoDecoder"))properties(c,h,true);else status(c,h,-12900);break;}
    case cc("dset"):case cc("dmul"):status(c,h,-12900);break;
    default:droidvm_vthost_unknown=droidvm_vthost_unknown+1;droidvm_vthost_last_unknown=h.type;if(h.flags&FlagRequest)status(c,h,-12900);break;
  }
  IOLockUnlock(c->lock);return 0;
}
#ifdef KERNEL
IOService **sm8750_video_surface_root_slot(void) {
  static IOService *gSurfaceRoot = nullptr;
  return &gSurfaceRoot;
}
#endif
void sm8750_video_vt_release_surface_root(void) {
  sm8750video::vtsurface::releaseSurfaceRoot();
}
}
