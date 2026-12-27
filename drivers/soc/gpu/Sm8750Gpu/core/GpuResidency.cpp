/* SPDX-License-Identifier: MIT */
/* GpuDevice's memory: what programs make and share, and when its pages are the GPU's. */
#include "GpuDevice.h"
#include <IOKit/IOLib.h>
#include <string.h>

namespace {
enum : uint32_t {IdleTicks=2};                         /* a surface unused for a whole tick */
constexpr GpuAccess kSharedPages={ArmSmmu4KRead|ArmSmmu4KWrite,true};
constexpr uint64_t pageUp(uint64_t bytes) {return (bytes+GpuPageSize-1)&~uint64_t(GpuPageSize-1);}
}

/* ---- buffers */

IOReturn GpuDevice::charge(uint64_t bytes,bool render_server)
{
    for(bool swept=false;;swept=true) {
        {
            GpuHeld held(lock_);
            if(wired_+bytes+keptFrom(render_server)<=config_.info.budget_bytes) {wired_+=bytes;return kIOReturnSuccess;}
        }
        if(swept)return kIOReturnNoResources;
        sweep();                                       /* what was closed a moment ago may be all that is missing */
    }
}
void GpuDevice::refund(uint64_t bytes)
{
    GpuHeld held(lock_);
    wired_-=bytes;
}
GpuBuffer *GpuDevice::newBuffer(GpuConnection *c)
{
    auto *b=new GpuBuffer;
    if(!b)return nullptr;
    b->owner=c;b->range.owner=c->id;
    GpuHeld held(lock_);
    ++c->references;
    return b;
}
IOReturn GpuDevice::back(GpuBuffer *b)
{
    IOReturn status=b->memory.wired()?kIOReturnSuccess:b->memory.wire();
    if(!status && (status=config_.space->map(&b->range,b->memory,b->access)))b->memory.unwire();
    GpuHeld held(lock_);
    if(status)wired_-=b->memory.bytes();else b->owner->bytes+=b->memory.bytes();
    return status;
}
void GpuDevice::unback(GpuBuffer *b)
{
    config_.space->unmap(&b->range);
    b->memory.unwire();
    GpuHeld held(lock_);
    wired_-=b->memory.bytes();b->owner->bytes-=b->memory.bytes();
}
void GpuDevice::destroy(GpuBuffer *b)
{
    if(b->cpu)config_.services.unmap(b->cpu);
    if(b->range.mapped) {
        if(b->sparse)config_.space->unmap(&b->range);
        else unback(b);
    }
    config_.space->release(&b->range);
    b->memory.release();
    bool kick_sweeper=false;
    {
        GpuHeld held(lock_);
        for(size_t i=0;i<b->backing_count;++i) {
            GpuBuffer *src=b->backing[i];
            if(--src->sparse_pins==0 && (src->closed || src->wanted!=GpuPurge::Keep)) {
                whenIdleLocked(src);
                kick_sweeper=true;
            }
        }
        dropLocked(b->owner);
    }
    if(b->backing)IODelete(b->backing,GpuBuffer *,b->backing_capacity);
    if(kick_sweeper)a830CallEnter(sweeper_);
    delete b;
}
IOReturn GpuDevice::pinBackingLocked(GpuBuffer *sparse_bo,GpuBuffer *backing_bo,bool *added)
{
    *added=false;
    for(size_t i=0;i<sparse_bo->backing_count;++i)if(sparse_bo->backing[i]==backing_bo)return kIOReturnSuccess;
    if(sparse_bo->backing_count==sparse_bo->backing_capacity) {
        const size_t cap=sparse_bo->backing_capacity?2*sparse_bo->backing_capacity:4;
        GpuBuffer **wider=IONew(GpuBuffer *,cap);
        if(!wider)return kIOReturnNoMemory;
        if(sparse_bo->backing_count)memcpy(wider,sparse_bo->backing,sparse_bo->backing_count*sizeof *wider);
        if(sparse_bo->backing)IODelete(sparse_bo->backing,GpuBuffer *,sparse_bo->backing_capacity);
        sparse_bo->backing=wider;sparse_bo->backing_capacity=cap;
    }
    sparse_bo->backing[sparse_bo->backing_count++]=backing_bo;
    ++backing_bo->sparse_pins;
    *added=true;
    return kIOReturnSuccess;
}
IOReturn GpuDevice::createBo(GpuConnection *c,void *task,const GpuBoCreate &request,GpuBoCreated *out)
{
    *out={};
    if(request.source==GpuBoSurface)
        return request.bytes || request.flags || request.object>UINT32_MAX?kIOReturnBadArgument:
            importSurface(c,task,uint32_t(request.object),out);
    const bool made=request.source==GpuBoNew;
    const unsigned allowed=made?GpuBoCached|GpuBoNoCpu|GpuBoGpuReadOnly|GpuBoUnbacked|GpuBoSparse:unsigned(GpuBoGpuReadOnly);
    if(request.source>GpuBoPages || request.flags&~allowed || !request.bytes || request.bytes>GpuMemoryMaxBytes ||
        (made?request.object!=0:request.object%GpuPageSize || request.bytes%GpuPageSize))return kIOReturnBadArgument;
    const bool sparse=(request.flags&GpuBoSparse)!=0;
    if(sparse && (!(request.flags&GpuBoNoCpu) || (request.flags&GpuBoUnbacked) || !config_.prr_page || !config_.prr_page->wired() ||
        config_.prr_page->bytes()!=GpuPageSize))return kIOReturnBadArgument;
    if(lost())return kIOReturnNotResponding;
    const uint64_t bytes=pageUp(request.bytes);
    const bool backed=!sparse && !(request.flags&GpuBoUnbacked),cached=!made || request.flags&GpuBoCached;
    IOReturn status=backed?charge(bytes,c->render_server):kIOReturnSuccess;
    if(status)return status;
    GpuBuffer *b=newBuffer(c);
    if(!b)status=kIOReturnNoMemory;
    else {
        b->made=made;b->sparse=sparse;b->range.sparse=sparse;
        b->access={ArmSmmu4KRead|(request.flags&GpuBoGpuReadOnly?0u:unsigned(ArmSmmu4KWrite)),cached};
        if(!sparse)
            status=made?b->memory.create(bytes,config_.output_bits,cached):b->memory.importTask(task,request.object,bytes,config_.output_bits);
        if(!status)status=config_.space->reserve(&b->range,bytes,c->render_server?0:RenderAddresses);
    }
    if(status) {
        if(backed)refund(bytes);
    } else if(sparse)status=config_.space->fill(&b->range,*config_.prr_page,prrAccess());
    else if(!backed)b->wanted=b->applied=GpuPurge::Empty;
    else status=back(b);
    if(!status && made && !sparse && !(request.flags&GpuBoNoCpu) &&
        !(b->cpu=config_.services.map(b->memory.descriptor(),task,cached,&out->cpu)))status=kIOReturnNoMemory;
    if(!status) {
        GpuHeld held(lock_);
        out->iova=b->range.iova;out->bytes=bytes;
        /* Last: a program that guesses the handle may close it from here on. */
        out->handle=c->closed?0:addHandleLocked(c,GpuHandleEntry::Buffer,b);
        if(!out->handle)status=kIOReturnNoResources;
    }
    if(status) {
        if(b)destroy(b);
        bury();
        *out={};
    }
    return status;
}
void GpuDevice::whenIdleLocked(GpuBuffer *b)
{
    GpuConnection *c=b->owner;
    b->after=c->submitted;
    if(b->queued)return;
    b->queued=true;b->next=nullptr;
    *c->idle_last=b;c->idle_last=&b->next;
}
IOReturn GpuDevice::setBoState(GpuConnection *c,const GpuBoState &request,uint32_t *before)
{
    if(request.zero || request.state>GpuBoEmpty)return kIOReturnBadArgument;
    const auto state=GpuPurge(request.state);
    const auto buffer=[&] {
        GpuHandleEntry *e=entryLocked(c,request.handle,1u<<GpuHandleEntry::Buffer);
        return e && e->buffer->made && !e->buffer->sparse?e->buffer:nullptr;
    };
    uint64_t missing=0,charged=0;                      /* charge() may need pages_ itself */
    IOReturn status;
    do {
        if(missing && (status=charge(missing,c->render_server)))return status;
        charged=missing;missing=0;status=kIOReturnSuccess;
        GpuHeld pages(pages_);                         /* no buffer goes away and no state is applied meanwhile */
        GpuBuffer *b;
        {
            GpuHeld held(lock_);
            b=buffer();
            if(!b)status=kIOReturnBadArgument;
            else if(state!=GpuPurge::Keep && b->sparse_pins)status=kIOReturnBusy;
            else if(state==GpuPurge::Keep && b->applied!=GpuPurge::Keep && !charged)missing=b->memory.bytes();
            else {
                *before=uint32_t(b->wanted);
                b->wanted=state;
                if(state!=GpuPurge::Keep && b->applied==GpuPurge::Keep)whenIdleLocked(b);
            }
        }
        if(missing || !b || status || b->applied==GpuPurge::Keep)continue;
        if(b->memory.purge(state)==GpuPurge::Empty)*before=GpuBoEmpty;
        if(state!=GpuPurge::Keep)b->applied=state;
        else {
            status=back(b);
            charged=0;
            if(status) {b->memory.purge(b->applied);b->wanted=b->applied;}
            else b->applied=GpuPurge::Keep;
        }
    } while(missing);
    if(charged)refund(charged);
    a830CallEnter(sweeper_);
    return status;
}

IOReturn GpuDevice::bindSparse(GpuConnection *c,const void *input,size_t bytes)
{
    if(!config_.prr_page || !config_.prr_page->wired() || config_.prr_page->bytes()!=GpuPageSize)return kIOReturnUnsupported;
    if(lost())return kIOReturnNotResponding;
    if(bytes<sizeof(GpuBoSparseBind) || bytes>GpuMaxInput)return kIOReturnBadArgument;
    GpuBoSparseBind hdr{};
    memcpy(&hdr,input,sizeof hdr);
    enum : uint32_t {MaxOps=(GpuMaxInput-sizeof(GpuBoSparseBind))/sizeof(GpuSparseBindOp)};
    if(!hdr.count || hdr.count>MaxOps || hdr.flags || bytes!=sizeof hdr+size_t(hdr.count)*sizeof(GpuSparseBindOp))
        return kIOReturnBadArgument;
    struct Resolved {uint64_t dst_offset,bytes,src_offset;GpuBuffer *src;};
    Resolved ops[MaxOps];
    GpuBuffer *newly_pinned[MaxOps];
    size_t newly_pinned_count=0;
    GpuHeld pages(pages_);                             /* keeps dst and every src wired and alive through remap + TLBSYNC */
    GpuBuffer *dst=nullptr;
    {
        GpuHeld held(lock_);
        if(c->closed)return kIOReturnAborted;
        GpuHandleEntry *de=entryLocked(c,hdr.bo,1u<<GpuHandleEntry::Buffer);
        if(!de || !de->buffer->sparse || de->buffer->closed || !de->buffer->range.mapped)return kIOReturnBadArgument;
        dst=de->buffer;
        const auto *raw=static_cast<const uint8_t *>(input)+sizeof hdr;
        IOReturn status=kIOReturnSuccess;
        for(uint32_t i=0;i<hdr.count;++i) {
            GpuSparseBindOp op{};
            memcpy(&op,raw+size_t(i)*sizeof op,sizeof op);
            if(!op.bytes || (op.dst_offset|op.bytes)%GpuPageSize || op.dst_offset>dst->range.bytes ||
                op.bytes>dst->range.bytes-op.dst_offset) {status=kIOReturnBadArgument;break;}
            GpuBuffer *src=nullptr;
            if(op.src_bo) {
                GpuHandleEntry *se=entryLocked(c,op.src_bo,1u<<GpuHandleEntry::Buffer);
                if(!se || !se->buffer->made || se->buffer->sparse || se->buffer->closed ||
                    se->buffer->applied!=GpuPurge::Keep || !se->buffer->memory.wired()) {status=kIOReturnBadArgument;break;}
                src=se->buffer;
                if(op.src_offset%GpuPageSize || op.src_offset>src->memory.bytes() ||
                    op.bytes>src->memory.bytes()-op.src_offset) {status=kIOReturnBadArgument;break;}
                bool added=false;
                status=pinBackingLocked(dst,src,&added);
                if(status)break;
                if(added)newly_pinned[newly_pinned_count++]=src;
            } else if(op.src_offset) {
                status=kIOReturnBadArgument;break;
            }
            ops[i]={op.dst_offset,op.bytes,op.src_offset,src};
        }
        if(status) {
            for(size_t i=0;i<newly_pinned_count;++i) {
                --newly_pinned[i]->sparse_pins;
                --dst->backing_count;
            }
            return status;
        }
    }
    uint64_t min_iova=UINT64_MAX,max_end=0;
    IOReturn status=kIOReturnSuccess;
    for(uint32_t i=0;i<hdr.count;++i) {
        const Resolved &r=ops[i];
        if(r.src) {
            const GpuAccess acc={dst->access.permissions&r.src->access.permissions,r.src->access.cached};
            status=config_.space->remap(&dst->range,r.dst_offset,r.bytes,r.src->memory,r.src_offset,acc,true);
        } else {
            status=config_.space->remapZero(&dst->range,r.dst_offset,r.bytes,*config_.prr_page,prrAccess(),true);
        }
        if(status)break;
        const uint64_t lo=dst->range.iova+r.dst_offset,hi=lo+r.bytes;
        if(lo<min_iova)min_iova=lo;
        if(hi>max_end)max_end=hi;
    }
    if(min_iova<max_end)config_.space->flushSubrange(min_iova,max_end-min_iova);
    return status;
}

/* ---- surfaces */

IOReturn GpuDevice::importSurface(GpuConnection *c,void *task,uint32_t id,GpuBoCreated *out)
{
    const GpuServices &services=config_.services;
    void *surface=nullptr;
    IOMemoryDescriptor *memory=nullptr;
    uint64_t offset=0,bytes=0;
    if(!services.surface(task,id,&surface,&memory,&offset,&bytes))return kIOReturnNotFound;
    void *const watch=services.surface_watch(surface);  /* the surface's own for this device, however often it is imported */
    if(!watch) {services.surface_done(surface,nullptr);return kIOReturnNoMemory;}
    const uint64_t into=offset%GpuPageSize;
    IOReturn status=kIOReturnSuccess;
    {
        GpuHeld held(lock_);
        GpuSurface *s=surfaces_;
        while(s && s->surface!=surface)s=s->next;
        if(!s && !(s=new GpuSurface))status=kIOReturnNoMemory;
        if(!status && !s->surface) {
            status=s->memory.import(memory,offset-into,pageUp(into+bytes),config_.output_bits);
            if(!status)status=config_.space->reserve(&s->range,s->memory.bytes(),c->render_server?0:RenderAddresses);
            if(status) {s->memory.release();delete s;}
            else {s->surface=surface;s->watch=watch;surface=nullptr;s->next=surfaces_;surfaces_=s;}
        }
        if(!status) {
            ++s->handles;
            askLocked(s,c->render_server);             /* it is about to be used */
            out->handle=c->closed?0:addHandleLocked(c,GpuHandleEntry::Surface,s);
            out->iova=s->range.iova+into;out->bytes=bytes;
            if(!out->handle) {--s->handles;status=kIOReturnNoResources;}
        }
    }
    if(surface)services.surface_done(surface,watch);
    if(status)a830CallEnter(sweeper_);
    return status;
}
/* worker_ is their thread: wiring a large surface takes milliseconds, most of them for zeroing its pages. */
void GpuDevice::askLocked(GpuSurface *s,bool render_server)
{
    if(s->pages==GpuSurfacePages::Wired)return;
    s->for_render_server|=render_server;
    if(s->pages!=GpuSurfacePages::Cold)return;
    s->pages=GpuSurfacePages::Asked;++s->jobs;
    s->asked=a830Now();
    s->next_asked=nullptr;
    *asked_last_=s;asked_last_=&s->next_asked;
    a830CallEnter(worker_);
}
void GpuDevice::work()
{
    for(;;) {
        GpuSurface *s;
        bool render_server;
        {
            GpuHeld held(lock_);
            if(!(s=asked_))break;
            if(!(asked_=s->next_asked))asked_last_=&asked_;
            render_server=s->for_render_server;
        }
        IOReturn status=charge(s->memory.bytes(),render_server);
        if(!status && (status=pin(s)))refund(s->memory.bytes());
        {
            GpuHeld held(lock_);
            s->pages=status?GpuSurfacePages::Cold:GpuSurfacePages::Wired;
            s->for_render_server=false;
            if(!status)surface_bytes_+=s->memory.bytes();
            unsigned lost=0;
            scheduler_.eachPending([&](GpuJob *job) {
                for(unsigned i=0;i<job->surfaces;++i)if(job->surface()[i]==s) {
                    --job->cold;
                    if(status) {lost+=!job->skipped;job->skipped=true;}
                }
            });
            if(lost) {
                char line[96];
                snprintf(line,sizeof line,"a surface's pages cannot be the GPU's (%#x): skipped %u jobs",unsigned(status),lost);
                config_.services.log(line);
            }
            const auto took=uint32_t(a830AbsToNs(a830Now()-s->asked)/1000);
            if(arrivals_.add(took))arrivals_.longest=took;
            if(!--s->jobs)s->idle_since=ticks_;
        }
        drive();
    }
    drive();
}
IOReturn GpuDevice::pin(GpuSurface *s)
{
    IOReturn status=s->memory.wire();
    if(!status && (status=config_.space->map(&s->range,s->memory,kSharedPages)))s->memory.unwire();
    return status;
}
void GpuDevice::unpin(GpuSurface *s)
{
    config_.space->unmap(&s->range);
    s->memory.unwire();
    s->memory.settlePurge();
    GpuHeld held(lock_);
    wired_-=s->memory.bytes();surface_bytes_-=s->memory.bytes();
}
void GpuDevice::destroy(GpuSurface *s)
{
    if(s->range.mapped)unpin(s);
    config_.space->release(&s->range);
    s->memory.release();
    if(s->written.timeline)s->written.timeline->release();
    config_.services.surface_done(s->surface,s->watch);
    delete s;
}
IOReturn GpuDevice::waitMoment(const GpuMoment &moment,uint64_t deadline,GpuRun *run)
{
    const IOReturn status=sleep(&moment.timeline->waiting,nullptr,deadline,[&] {return moment.timeline->reached()>=moment.value;});
    GpuRun last;
    if(!status && scheduler_.ran(moment,&last) && last.done>run->done)*run=last;
    return status;
}
IOReturn GpuDevice::waitSurface(const void *surface,uint64_t deadline,GpuRun *run)
{
    GpuMoment written;
    {
        GpuHeld held(lock_);
        const GpuSurface *s=surfaces_;
        while(s && s->surface!=surface && s->watch!=surface)s=s->next;
        if(!s || !s->written.timeline)return kIOReturnSuccess;
        written=s->written;written.timeline->retain();
    }
    const IOReturn status=waitMoment(written,deadline,run);
    written.timeline->release();
    return status;
}

/* ---- giving back */

/* One buffer or surface; false when nothing is left. A program that waits for pages_ gets its turn in between. */
bool GpuDevice::giveBack()
{
    GpuHeld pages(pages_);
    GpuBuffer *b=nullptr;
    GpuSurface *gone=nullptr,*cold=nullptr;
    {
        GpuHeld held(lock_);
        for(GpuConnection *c=connections_;c && !b;c=c->next) {
            for(GpuBuffer **at=&c->idle;*at;) {
                GpuBuffer *cand=*at;
                if(cand->after>doneUpTo(c))break;
                if(cand->sparse_pins) {at=&cand->next;continue;}
                b=cand;
                *at=b->next;
                if(!*at)c->idle_last=at;
                b->queued=false;
                break;
            }
        }
        if(!b)for(GpuSurface **at=&surfaces_;*at;at=&(*at)->next) {
            GpuSurface *s=*at;
            if(s->jobs)continue;
            if(!s->handles) {gone=s;*at=s->next;break;}
            if(s->pages==GpuSurfacePages::Wired && ticks_-s->idle_since>=IdleTicks) {cold=s;s->pages=GpuSurfacePages::Leaving;s->jobs=1;break;}
        }
    }
    if(b) {
        if(b->closed)destroy(b);
        else if(b->wanted!=GpuPurge::Keep && b->applied==GpuPurge::Keep) {unback(b);b->memory.purge(b->wanted);b->applied=b->wanted;}
    } else if(gone)destroy(gone);
    else if(cold) {
        unpin(cold);
        GpuHeld held(lock_);
        cold->pages=GpuSurfacePages::Cold;
        if(--cold->jobs)askLocked(cold,false);         /* a job came meanwhile */
        else cold->idle_since=ticks_;
    }
    return b || gone || cold;
}
void GpuDevice::sweep()
{
    while(giveBack()) {}
    bury();
}
void GpuDevice::tick()
{
    if(!started_)return;
    __atomic_fetch_add(&ticks_,1,__ATOMIC_RELAXED);
    a830CallEnter(sweeper_);
}
void GpuDevice::sweepCall(void *self,void *)
{
    auto *device=static_cast<GpuDevice *>(self);
    if(device->scheduler_.complete())device->retired();
    device->sweep();
}
