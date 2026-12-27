/* SPDX-License-Identifier: MIT */
#ifndef GPU_DEVICE_H
#define GPU_DEVICE_H
#include "GpuMemory.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
#include "A830Regs.h"
class IOMemoryMap;

/* What the core asks of the rest of the kernel. */
struct GpuServices {
    void *context;
    /* Held while jobs go on the ring; acquire wakes the GPU and fails while it is lost or the system sleeps. */
    IOReturn (*acquire)(void *);
    void (*release)(void *);
    bool (*awake)(void *);                             /* acquire would not have to wait */
    void (*placed)(void *);                            /* the GPU got jobs: the governor's sign of work */
    bool (*polled)(void *);                            /* no fence interrupt comes */
    void (*ring_failed)(void *);                       /* the ring takes nothing until a recovery */
    void (*log)(const char *line);
    /* An IOSurface the task may look up (retained), with its memory. */
    bool (*surface)(void *task,uint32_t id,void **surface,IOMemoryDescriptor **memory,uint64_t *offset,uint64_t *bytes);
    /* For a surface the GPU may write: null when there is no memory. Once it was marked as written, the next CPU lock of the surface takes
     * the mark off and calls waitSurface(watch). These three take the surface's lock: never under the device's. */
    void *(*surface_watch)(void *surface);
    void (*surface_written)(void *watch);
    void (*surface_done)(void *surface,void *watch);   /* watch: or null */
    /* A descriptor's memory in a task: write-back, or write-combined; null when refused. address receives where. */
    IOMemoryMap *(*map)(IOMemoryDescriptor *,void *task,bool cached,uint64_t *address);
    void (*unmap)(IOMemoryMap *);
    void (*page_done)(void *page_owner);               /* nothing writes a connection's shared page any more */
};
struct GpuDeviceConfig {
    NativeAdrenoRing *ring;
    GpuSpace *space;
    GpuServices services;
    GpuInfo info;                                      /* page is the connection's */
    unsigned output_bits;
    uint64_t render_reserve;                           /* what of the budget only the render server may take */
    const GpuMemory *prr_page=nullptr;                 /* one wired zeroed 4 KiB page for sparse unmapped tiles */
    bool prr_active=false;                             /* hardware SMMU PRR registers + ACTLR.PRR latched */
    uint64_t prr_readback=0;                           /* diagnostic: PRR_CFG_{L,U}ADDR readback */
    uint32_t prr_actlr=0;                              /* diagnostic: CB0 ACTLR readback */
};

struct GpuBuffer {
    GpuConnection *owner=nullptr;
    GpuMemory memory;
    GpuRange range;
    GpuAccess access{};
    IOMemoryMap *cpu=nullptr;
    bool made=false;                                   /* the driver's pages, not a task's */
    bool sparse=false;                                 /* virtual sparse range backed via GpuMethodBoSparseBind */
    GpuPurge wanted=GpuPurge::Keep,applied=GpuPurge::Keep;
    bool closed=false,queued=false;                    /* queued: on its connection's idle list */
    uint32_t sparse_pins=0;                            /* non-sparse: live sparse BOs referencing this backing BO */
    GpuBuffer **backing=nullptr;                       /* sparse: unique backing BOs pinned until destroy() */
    size_t backing_count=0,backing_capacity=0;
    uint64_t after=0;                                  /* idle once the jobs up to this one are done */
    GpuBuffer *next=nullptr;
};
/* Cold, Asked (soon wired, by GpuDevice::work), Wired, Leaving (the sweeper unwires them). */
enum class GpuSurfacePages : uint8_t {Cold,Asked,Wired,Leaving};
struct GpuSurface {
    void *surface=nullptr;
    GpuMemory memory;
    GpuRange range;
    void *watch=nullptr;
    uint32_t handles=0,jobs=0;                         /* unfinished jobs that name it, and one while its pages are Asked or Leaving */
    GpuSurfacePages pages=GpuSurfacePages::Cold;
    bool for_render_server=false;                      /* it asked for them, too */
    uint32_t idle_since=0;                             /* the tick its last job ended in */
    uint64_t asked=0;                                  /* when its pages were asked for */
    GpuSurface *next_asked=nullptr;
    GpuMoment written;                                 /* the newest write in the line, by any process */
    GpuSurface *next=nullptr;
};
struct GpuHandleEntry {
    enum Kind : uint8_t {None,Buffer,Surface,Queue,Event} kind=None;
    uint32_t generation=0;
    union {GpuBuffer *buffer;GpuSurface *surface;GpuTimeline *timeline;};
    GpuView *view=nullptr;                             /* a Queue's or an Event's */
    GpuHandleEntry():buffer(nullptr) {}
};
/* One client. It outlives its close until its last job and its last page are done. */
struct GpuConnection {
    /* Unfinished ones: 64 queues of 64 command buffers, an MTLCommandQueue's default. */
    enum : uint32_t {MaxJobs=4096};
    /* A program that hangs the GPU so many times, each within HangMemory of the last, gets no more of it (what Metal calls
     * MTLCommandBufferErrorAccessRevoked): an endless shader stops everybody for A830RecoveryConfig::busyMs. The render server always does,
     * or the screen is gone. */
    enum : uint32_t {MaxHangs=3};
    static constexpr uint64_t HangMemory=UINT64_C(60000000000);   /* ns */

    uint32_t id=0,references=1;
    int pid=0;
    char name[20]={};
    bool render_server=false,closed=false;
    GpuSlots slots;
    void *page_owner=nullptr;
    GpuHandleEntry *handles=nullptr;
    size_t capacity=0,free_from=0;                     /* no free entry below free_from */
    GpuJob *first=nullptr,*last=nullptr;               /* unfinished, in the order of submission */
    uint64_t submitted=0;
    uint32_t unfinished=0,hangs=0;
    uint64_t hung_at=0;
    GpuBuffer *idle=nullptr,**idle_last=&idle;         /* closed, or to be made purgeable, once the GPU is done with them */
    uint64_t bytes=0;                                  /* of wired buffers */
    GpuConnection *next=nullptr;
};

/* How long something took, for describe(). */
struct GpuTimes {
    static constexpr uint32_t Below[]={50,200,1000,5000,UINT32_MAX};   /* us */
    uint32_t counts[5]={};                             /* since the start */
    uint32_t longest=0;                                /* us, since the last describe() */
    /* True when it is the longest yet. */
    bool add(uint32_t us)
    {
        unsigned i=0;
        while(us>=Below[i] && i<4)++i;
        __atomic_fetch_add(&counts[i],1u,__ATOMIC_RELAXED);
        return us>__atomic_load_n(&longest,__ATOMIC_RELAXED);
    }
};

class GpuDevice final {
public:
    IOReturn start(const GpuDeviceConfig &);

    /* page: GpuPageBytes of zeroed kernel memory, page_owner's until page_done. */
    GpuConnection *open(GpuPage *page,void *page_owner,int pid,const char *name,bool render_server);
    /* The client is gone: every wait ends and every handle goes. What it submitted finishes, except that jobs not on the ring yet run
     * nothing: what they still wait for may never come. */
    void close(GpuConnection *);
    /* After close, once no call uses the connection. */
    void forget(GpuConnection *);

    void info(const GpuConnection *c,GpuInfo *out) const {*out=config_.info;out->budget_bytes-=keptFrom(c->render_server);}
    IOReturn createBo(GpuConnection *,void *task,const GpuBoCreate &,GpuBoCreated *);
    IOReturn setBoState(GpuConnection *,const GpuBoState &,uint32_t *before);
    IOReturn bindSparse(GpuConnection *,const void *input,size_t bytes);
    IOReturn createQueue(GpuConnection *,GpuQueueCreated *);
    IOReturn createEvent(GpuConnection *,GpuTimeline *shared,uint64_t initial,GpuEventCreated *);
    GpuTimeline *copyEvent(GpuConnection *,uint64_t handle);                  /* retained; null unless it is an Event */
    IOReturn signal(GpuConnection *,const GpuPoint &);
    IOReturn submit(GpuConnection *,const void *input,size_t bytes,uint64_t *value);
    IOReturn wait(GpuConnection *,const void *input,size_t bytes);
    IOReturn closeHandle(GpuConnection *,uint64_t handle);

    /* For the other drivers: returns once the GPU's last write of the surface, of those submitted by now, is done. surface: or
     * its watch. run becomes that write's when it ended later than the run there. */
    IOReturn waitSurface(const void *surface,uint64_t deadline,GpuRun *run);

    /* The fence interrupt. */
    void completed() {if(started_)scheduler_.complete();}
    /* Soon after it, on a thread: references go, waiting jobs get their turn. */
    void retired();
    /* About once a second: surfaces nothing used since the last tick give their pages back, and a lost interrupt is made good. */
    void tick();

    /* A recovery, in this order; the GPU stops between halt and rewind. */
    void halt(bool halted);                            /* false: retired() then puts the jobs back on the ring */
    uint32_t rewind(bool blame,uint32_t *replayed);
    void lose();
    bool lost() const {return __atomic_load_n(&lost_,__ATOMIC_ACQUIRE);}
    void faulted(uint64_t iova);
    /* The GPU's counter and mach_absolute_time at one instant; again after the GPU was off. */
    void setClock(uint64_t gpu,uint64_t cpu);

    size_t describe(char *out,size_t size);
    uint64_t wiredBytes() const {return __atomic_load_n(&wired_,__ATOMIC_RELAXED);}
    GpuSpace &space() {return *config_.space;}

private:
    enum : uint32_t {MaxHandles=65536,MaxIbDwords=0xfffff};   /* CP_INDIRECT_BUFFER's IB_SIZE, bits 0..19 (adreno_pm4.xml) */
    static constexpr uint64_t RenderAddresses=UINT64_C(64)<<30;   /* of the space's 512 GiB, what only the render server may take */
    GpuDeviceConfig config_{};
    /* pages_ serializes what wires buffers and what gives pages back; lock_ everything else. pages_ comes first, then lock_, the scheduler's
     * and the space's. */
    GpuMutex pages_,lock_;
    GpuScheduler scheduler_;
    A830Call *sweeper_=nullptr,*worker_=nullptr;
    GpuConnection *connections_=nullptr;
    GpuSurface *surfaces_=nullptr;
    GpuSurface *asked_=nullptr,**asked_last_=&asked_;  /* in the order they were asked for */
    GpuTimes submits_,arrivals_;                       /* of a submission's call; from asking for a surface's pages until they are the GPU's */
    uint32_t longest_[3]={};                           /* the longest submission's parts, us: its place in the line, the marks, the ring */
    uint32_t next_id_=1,ticks_=0,faults_=0;
    uint64_t wired_=0,surface_bytes_=0;                /* all pages the GPU holds, and the surfaces' part */
    uint64_t clock_zero_=0,clock_at_=0;                /* GpuPage::clock_zero, and when it was found */
    uint64_t clock_span_=0;                            /* between the last two pairs */
    int64_t clock_drift_=0;                            /* what the last pair changed */
    uint32_t clocks_=0;                                /* pairs so far */
    bool started_=false,lost_=false;

    GpuConnection *buried_=nullptr;                    /* unreferenced, to be freed outside lock_ */

    /* Suffix Locked: under lock_. */
    void dropLocked(GpuConnection *);
    void bury();
    uint64_t keptFrom(bool render_server) const {return render_server?0:config_.render_reserve;}
    IOReturn charge(uint64_t bytes,bool render_server);
    void refund(uint64_t bytes);
    GpuHandleEntry *entryLocked(GpuConnection *,uint64_t handle,unsigned kinds);
    uint64_t addHandleLocked(GpuConnection *,GpuHandleEntry::Kind,void *object);
    IOReturn addTimelineLocked(GpuConnection *,GpuTimeline *,GpuHandleEntry::Kind,uint64_t *handle,uint32_t *slot);
    void dropHandleLocked(GpuConnection *,GpuHandleEntry &);
    void dropViewLocked(GpuView *);
    void whenIdleLocked(GpuBuffer *);
    uint64_t doneUpTo(const GpuConnection *c) const {return c->first?c->first->serial-1:c->submitted;}
    GpuBuffer *newBuffer(GpuConnection *);
    GpuAccess prrAccess() const {return {ArmSmmu4KRead|(config_.prr_active?unsigned(ArmSmmu4KWrite):0u),false};}
    IOReturn pinBackingLocked(GpuBuffer *sparse_bo,GpuBuffer *backing_bo,bool *added);
    IOReturn back(GpuBuffer *);                        /* wires and maps; the bytes are charged */
    void unback(GpuBuffer *);
    void destroy(GpuBuffer *);
    IOReturn importSurface(GpuConnection *,void *task,uint32_t id,GpuBoCreated *);
    void askLocked(GpuSurface *,bool render_server);
    IOReturn pin(GpuSurface *);
    void unpin(GpuSurface *);
    void destroy(GpuSurface *);
    static GpuJob *newJob(size_t ibs,size_t surfaces,size_t waits,size_t signals);
    static void deleteJob(GpuJob *);
    IOReturn resolveLocked(GpuConnection *,GpuJob *,const GpuSubmit &,const uint8_t *arrays);
    /* The line: jobs that come to run whatever any program does from now on, in the order in which that became certain. Only what is in it
     * holds others up. Both return the jobs to be marked. */
    GpuJob *lineUpLocked(GpuJobList &);
    GpuJob *skipLocked(GpuConnection *);
    void mark(GpuJob *);
    void letGoLocked(GpuJob *);
    void retireLocked(GpuJob *);
    void drive();
    void work();
    bool giveBack();
    void sweep();
    IOReturn waitMoment(const GpuMoment &,uint64_t deadline,GpuRun *run);
    static void sweepCall(void *self,void *);
    static void workCall(void *self,void *) {static_cast<GpuDevice *>(self)->work();}
    /* deadline: mach_absolute_time, UINT64_MAX for none. ready() is looked at once the thread is counted and about to sleep, so a wake in
     * between is not lost. Aborted when *closed or the GPU is gone. Signals end only a program's own waits, those with closed: nobody
     * calls the others again. */
    template<class Ready> IOReturn sleep(uint32_t *waiting,const bool *closed,uint64_t deadline,Ready ready);
};

/* A wait also publishes what the ring finished itself, in case the fence interrupt is off or got lost. With an idle GPU it looks at nothing
 * but its deadline: tick() finds a completion no interrupt told of. */
template<class Ready> IOReturn GpuDevice::sleep(uint32_t *waiting,const bool *closed,uint64_t deadline,Ready ready)
{
    if(ready())return kIOReturnSuccess;
    const GpuServices &services=config_.services;
    __atomic_fetch_add(waiting,1,__ATOMIC_SEQ_CST);
    IOReturn status=kIOReturnTimeout;
    for(bool interrupted=false;!interrupted;) {
        const bool polled=services.polled(services.context);
        if(polled)retired();
        const uint64_t now=a830Now();
        const uint64_t slice=!polled && !scheduler_.running()?UINT64_MAX:
            now+a830NsToAbs(uint64_t(polled?A830_FENCE_POLL_SLICE_US:A830_FENCE_WAIT_SLICE_US)*1000);
        int result=a830AssertWait(waiting,slice<deadline?slice:deadline,closed!=nullptr);
        scheduler_.complete();
        const bool left=closed && __atomic_load_n(closed,__ATOMIC_ACQUIRE),done=ready();
        if(left || done || lost() || now>=deadline) {
            if(result==A830WaitWaiting)a830ClearWait();
            status=left?kIOReturnAborted:done?kIOReturnSuccess:lost()?kIOReturnAborted:kIOReturnTimeout;
            break;
        }
        if(result==A830WaitWaiting)result=a830Block();
        interrupted=result==A830WaitInterrupted;
    }
    __atomic_fetch_sub(waiting,1,__ATOMIC_SEQ_CST);
    return status;
}
#endif
