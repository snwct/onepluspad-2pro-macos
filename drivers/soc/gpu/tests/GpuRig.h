/* SPDX-License-Identifier: MIT */
/* The device under test on a modelled machine: the CP runs one submission per step(), so a test decides when the GPU gets how far. */
#ifndef GPU_RIG_H
#define GPU_RIG_H
#include "GpuHost.h"
#include "A830HostSched.h"
#include "A830Regs.h"
#include "GpuDevice.h"
#include "GpuSurfaceCache.h"
#include "IOSurfaceModel.h"
#include "NativeAdrenoGpuContext.h"

inline int failures;
#define CHECK(x) do {if(!(x)) {std::printf("%s:%d: %s\n",__FILE__,__LINE__,#x);++failures;}} while(0)

bool GpuCpuPagesFit() {return true;}
IOReturn GpuCacheMaintain(void *,size_t,GpuCacheOperation) {return kIOReturnSuccess;}
IOReturn GpuCacheSetWriteCombined(const GpuSpan *,size_t,bool) {return kIOReturnSuccess;}

class Rig {
    enum : uint64_t {Cb=0x20000,RingIova=0x200000,MemptrsIova=0x300000,Asid=1};
    NativeAdrenoSmmuContext smmu_;
    GpuMemory ring_memory_,memptrs_memory_,prr_memory_;
    GpuRange ring_range_,memptrs_range_;
    std::map<uint64_t,uint64_t> tlb_;                  /* page -> physical */
    uint64_t root_=0;
    uint32_t wptr_=0;
    ArmSmmu4KIo io_{};
    NativeAdrenoSmmuProgrammer programmer_{};

    static Rig *self(void *context) {return static_cast<Rig *>(context);}
    static int tlbiAsid(void *c,size_t at,uint32_t value) {if(at==Cb+0x610 && value==Asid)self(c)->tlb_.clear();return self(c)->asleep;}
    static int tlbiPage(void *c,size_t at,uint64_t value) {if(at==Cb+0x620)self(c)->tlb_.erase((value<<12)&((UINT64_C(1)<<49)-1));return self(c)->asleep;}
    static int tlbStatus(void *c,size_t,uint32_t *value) {*value=0;return self(c)->asleep;}
    static int barrier(void *) {return 0;}
    static int ringWrite(void *c,uint32_t reg,uint32_t value) {if(reg==A8XX_CP_RB_WPTR)self(c)->wptr_=value;return self(c)->asleep;}
    static int ringRead(void *,uint32_t,uint32_t *value) {*value=0;return 0;}
    static IOReturn acquire(void *c)
    {
        Rig *r=self(c);
        if(r->down)return kIOReturnNotResponding;
        r->asleep=false;++r->holders;
        return kIOReturnSuccess;
    }
    static void releasePower(void *c) {--self(c)->holders;}
    static bool look(void *task,uint32_t id,void **surface,IOMemoryDescriptor **memory,uint64_t *offset,uint64_t *bytes)
    {
        const auto found=surfaces().find(id);
        if(found==surfaces().end() || !found->second->visible.count(task))return false;
        IOSurface &s=*found->second;
        s.retain();
        *surface=static_cast<OSObject *>(&s);*memory=s.memory;*offset=s.offset;*bytes=s.bytes;
        return true;
    }
    /* Whoever locks the surface the moment it is marked must wait for the write it is marked for. */
    inline static void (*mark_)(void *watch);
    static void written(void *watch)
    {
        mark_(watch);
        GpuRun run{};
        CHECK(current()->device.waitSurface(watch,a830Now(),&run)==kIOReturnTimeout);
    }
    static IOMemoryMap *map(IOMemoryDescriptor *memory,void *,bool,uint64_t *address)
    {
        *address=reinterpret_cast<uint64_t>(memory->pages->bytes);
        return new IOMemoryMap(memory);
    }
public:
    NativeAdrenoRing ring;
    GpuSpace space;
    GpuDevice device;
    bool asleep=false,down=false,polled=false;
    int holders=0,ring_failures=0,pages_done=0;
    unsigned placed=0;                                 /* times the governor heard of work */
    std::function<void()> recovering;                  /* set: a recovery has the GPU, which still runs until this was called */
    uint64_t cp_ahead=0;                               /* the CP's always-on counter at 0 of the CPU's clock */
    uint64_t counter(uint64_t at) const {return at*12/625+cp_ahead;}   /* 19.2 MHz against this host's nanoseconds */
    uint32_t hang_at=0;                                /* the CP stops in a submission that runs an IB at this address */
    std::vector<uint32_t> ran;                         /* the first dword of every IB, in the order the CP ran them */
    std::vector<uint64_t> faults;
    std::vector<std::string> lines;
    static std::map<uint32_t,std::unique_ptr<IOSurface>> &surfaces() {static std::map<uint32_t,std::unique_ptr<IOSurface>> all;return all;}
    static Rig *&current() {static Rig *rig;return rig;}

    explicit Rig(uint64_t budget=UINT64_C(1)<<30,uint64_t reserve=0)
    {
        current()=this;
        a830HostManualCalls(true);
        surfaces().clear();
        io_={this,0x40000,tlbStatus,nullptr,tlbiAsid,tlbiPage,barrier};
        programmer_={this,&io_,A830_SMMU_IDR0_S1TS|A830_SMMU_IDR0_SMS,0,A830_SMMU_IDR2_SM8750,
            [](void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;},
            [](void *c,unsigned,const ArmSmmu4KContextImage *image,uint64_t,NativeAdrenoSmmuProgramReport *report) {
                self(c)->root_=image->ttbr0&((UINT64_C(1)<<48)-1)&~UINT64_C(4095);report->context_offset=Cb;return kIOReturnSuccess;},
            [](void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;},
            [](void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;},
            [](void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;},
            [](void *,unsigned) {return kIOReturnSuccess;}};
        uint64_t root=0;
        const ArmSmmu4KStream stream={0,0};
        CHECK(!space.prepare({39,36,UINT64_C(1)<<39,GpuPoolStart,UINT64_C(1)<<39},&root));
        CHECK(!smmu_.prepare(root,0,Asid,36,39) && !smmu_.program(&programmer_,&stream,1) && !smmu_.attach());
        CHECK(!space.attach(smmu_.binding()));
        CHECK(!ring_memory_.allocate(0x8000,36,true) && !memptrs_memory_.allocate(Page,36,true) && !prr_memory_.allocate(Page,36,true));
        CHECK(!space.reserveAt(&ring_range_,RingIova,0x8000) && !space.map(&ring_range_,ring_memory_,{ArmSmmu4KRead|ArmSmmu4KPrivileged,false}));
        CHECK(!space.reserveAt(&memptrs_range_,MemptrsIova,Page) &&
            !space.map(&memptrs_range_,memptrs_memory_,{ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,false}));
        const NativeAdrenoRingIo io={this,ringWrite,ringRead,barrier,nullptr,nullptr,nullptr};
        CHECK(!ring.attach(&io,ring_memory_.mapping(),0x8000,RingIova,memptrs_memory_.mapping(),Page,MemptrsIova));
        space.setPower({this,
            [](void *c) {if(self(c)->asleep || self(c)->recovering)return false;++self(c)->holders;return true;},
            releasePower,[](void *c) {
                if(self(c)->recovering)std::exchange(self(c)->recovering,nullptr)();
                return self(c)->asleep;
            }});
        GpuDeviceConfig config{};
        config.ring=&ring;config.space=&space;config.output_bits=36;config.render_reserve=reserve;
        config.prr_page=&prr_memory_;config.prr_active=true;
        config.info.flags=GpuInfoCached|GpuInfoSparse|GpuInfoSparsePrr;
        config.info.budget_bytes=budget;config.info.max_bo_bytes=GpuMemoryMaxBytes;config.info.chip_id=0x44050001;
        config.services={this,acquire,releasePower,[](void *c) {return !self(c)->asleep;},[](void *c) {++self(c)->placed;},
            [](void *c) {return self(c)->polled;},[](void *c) {++self(c)->ring_failures;},
            [](const char *line) {current()->lines.push_back(line);},
            look,nullptr,nullptr,nullptr,map,[](IOMemoryMap *m) {delete m;},[](void *page) {std::free(page);++current()->pages_done;}};
        GpuSurfaceCachesStart(&device,this,&config.services);
        mark_=config.services.surface_written;config.services.surface_written=written;
        CHECK(!device.start(config));
    }

    /* ---- the machine */

    uint64_t prrPhysical() const {return prr_memory_.spans()[0].physical;}
    /* The physical address the GPU reaches at iova: from the TLB, else the walk; 0 for a fault. */
    uint64_t reach(uint64_t iova,bool write=false)
    {
        const uint64_t page=iova&~uint64_t(Page-1);
        if(const auto hit=tlb_.find(page);hit!=tlb_.end())return hit->second+iova%Page;
        uint64_t table=root_;
        for(unsigned level=1;level<=3;++level) {
            const uint8_t *cpu=ram.at(table);
            if(!cpu)return 0;
            uint64_t entry;
            std::memcpy(&entry,cpu+(iova>>(39-9*level)&511)*8,8);
            if((entry&3)!=3 || (level==3 && write && entry&0x80))return 0;
            table=entry&UINT64_C(0xfffffff000);
        }
        tlb_[page]=table;
        return table+iova%Page;
    }
    uint8_t *cpu(uint64_t iova,bool write=false) {const uint64_t p=reach(iova,write);return p?ram.at(p):nullptr;}
    /* The CP runs the next submission up to its fence; false when there is none or it hangs. */
    bool step()
    {
        auto *memptrs=static_cast<uint32_t *>(memptrs_memory_.mapping());
        const auto *words=static_cast<const uint32_t *>(ring_memory_.mapping());
        uint32_t at=memptrs[0];
        const auto next=[&] {const uint32_t w=words[at];at=(at+1)%(0x8000/4);return w;};
        while(at!=wptr_) {
            const uint32_t header=next(),opcode=header>>16&0x7f;
            if(header>>28==4) {for(uint32_t n=header&0x7f;n;--n)next();continue;}
            uint32_t payload[8]={},n=header&0x3fff;
            for(uint32_t i=0;i<n;++i) {const uint32_t w=next();if(i<8)payload[i]=w;}
            const uint64_t address=payload[0]|uint64_t(payload[1])<<32;
            if(opcode==A8XX_PM4_CP_INDIRECT_BUFFER) {
                uint32_t first=0;
                for(uint64_t end=address+payload[2]*UINT64_C(4),p=address;p<end;p+=Page)
                    if(const uint8_t *ib=cpu(p)) {if(p==address)std::memcpy(&first,ib,4);} else faults.push_back(p);
                if(hang_at && first==hang_at)return false;
                ran.push_back(first);
            }
            if(opcode==A8XX_PM4_CP_REG_TO_MEM) {
                CHECK(payload[0]==(A8XX_CP_ALWAYS_ON_COUNTER|2u<<18|1u<<30));
                const uint64_t count=counter(a830Now());
                std::memcpy(cpu(payload[1]|uint64_t(payload[2])<<32,true),&count,8);
            }
            if(opcode==A8XX_PM4_CP_EVENT_WRITE7 && payload[0]&A8XX_CP_EVENT_WRITE7_IRQ) {
                CHECK((payload[1]|uint64_t(payload[2])<<32)==MemptrsIova+A830_MEMPTRS_FENCE);
                __atomic_store_n(&memptrs[0],at,__ATOMIC_RELEASE);
                __atomic_store_n(&memptrs[1],payload[3],__ATOMIC_RELEASE);
                return true;
            }
        }
        __atomic_store_n(&memptrs[0],at,__ATOMIC_RELEASE);
        return false;
    }
    /* The fence interrupt, its thread and the calls it kicks. */
    void interrupt() {device.completed();device.retired();settle();}
    void settle() {while(a830HostRunCalls(true)) {}}
    void run() {for(settle();step();)interrupt();}
    void recover(bool blame)
    {
        uint32_t replayed=0;
        device.halt(true);
        device.rewind(blame,&replayed);
        CHECK(!ring.recover());
        wptr_=0;tlb_.clear();
        device.halt(false);
        device.retired();
        settle();
    }
    uint32_t onRing() const {return ring.lastSubmitted()-static_cast<const uint32_t *>(memptrs_memory_.mapping())[1];}

    /* ---- the system */

    static IOSurface *surface(uint32_t id,uint64_t bytes,std::set<void *> visible,uint64_t offset=0)
    {
        auto pages=std::make_shared<Pages>((offset+bytes+Page-1)/Page*Page);
        auto &made=surfaces()[id];
        made=std::make_unique<IOSurface>(new IOMemoryDescriptor(std::move(pages),kIODirectionInOut),offset,bytes,std::move(visible));
        return made.get();
    }
};

/* A program: its task, its connection and the calls it makes. */
struct Client {
    Rig &rig;
    Task task;
    GpuPage *page;
    GpuConnection *c;
    explicit Client(Rig &r,const char *name="test",bool render_server=false,int pid=100):rig(r)
    {
        page=static_cast<GpuPage *>(std::aligned_alloc(GpuPageBytes,GpuPageBytes));
        std::memset(static_cast<void *>(page),0,GpuPageBytes);
        c=rig.device.open(page,page,pid,name,render_server);
    }
    ~Client() {quit();}
    /* The program exits. */
    void quit()
    {
        if(!c)return;
        rig.device.close(c);
        rig.device.forget(c);
        c=nullptr;
        rig.settle();
    }
    IOReturn create(GpuBoCreated *out,GpuBoCreate request) {return rig.device.createBo(c,&task,request,out);}
    GpuBoCreated bo(uint64_t bytes=Page,uint32_t flags=GpuBoCached)
    {
        GpuBoCreated out{};
        CHECK(!create(&out,{0,bytes,GpuBoNew,flags}));
        return out;
    }
    GpuBoCreated import(uint32_t id)
    {
        GpuBoCreated out{};
        CHECK(!create(&out,{id,0,GpuBoSurface,0}));
        return out;
    }
    /* An IB whose first dword is tag. */
    GpuIb ib(uint32_t tag)
    {
        const GpuBoCreated b=bo();
        *reinterpret_cast<uint32_t *>(b.cpu)=tag;
        return {b.iova,16,0};
    }
    GpuQueueCreated queue() {GpuQueueCreated q{};CHECK(!rig.device.createQueue(c,&q));return q;}
    GpuEventCreated event(uint64_t initial=0,GpuTimeline *shared=nullptr)
    {
        GpuEventCreated e{};
        CHECK(!rig.device.createEvent(c,shared,initial,&e));
        return e;
    }
    struct Job {
        std::vector<GpuIb> ibs;
        std::vector<GpuSurfaceUse> surfaces={};
        std::vector<GpuPoint> waits={},signals={};
    };
    IOReturn submit(uint64_t queue,const Job &job,uint64_t *value)
    {
        const GpuSubmit head={queue,uint16_t(job.ibs.size()),uint16_t(job.surfaces.size()),uint16_t(job.waits.size()),uint16_t(job.signals.size())};
        std::vector<uint8_t> bytes(sizeof head);
        std::memcpy(bytes.data(),&head,sizeof head);
        const auto add=[&](const auto &array) {
            const auto *from=reinterpret_cast<const uint8_t *>(array.data());
            bytes.insert(bytes.end(),from,from+array.size()*sizeof array[0]);
        };
        add(job.ibs);add(job.surfaces);add(job.waits);add(job.signals);
        return rig.device.submit(c,bytes.data(),bytes.size(),value);
    }
    uint64_t submit(uint64_t queue,const Job &job) {uint64_t value=0;CHECK(!submit(queue,job,&value));return value;}
    IOReturn wait(std::vector<GpuPoint> points,uint64_t deadline,uint32_t flags=0)
    {
        const GpuWait head={deadline,uint32_t(points.size()),flags};
        std::vector<uint8_t> bytes(sizeof head+points.size()*sizeof(GpuPoint));
        std::memcpy(bytes.data(),&head,sizeof head);
        if(!points.empty())std::memcpy(bytes.data()+sizeof head,points.data(),points.size()*sizeof(GpuPoint));
        return rig.device.wait(c,bytes.data(),bytes.size());
    }
    IOReturn bindSparse(uint64_t bo,std::vector<GpuSparseBindOp> ops,uint32_t flags=0)
    {
        const GpuBoSparseBind head={bo,uint32_t(ops.size()),flags};
        std::vector<uint8_t> bytes(sizeof head+ops.size()*sizeof(GpuSparseBindOp));
        std::memcpy(bytes.data(),&head,sizeof head);
        if(!ops.empty())std::memcpy(bytes.data()+sizeof head,ops.data(),ops.size()*sizeof(GpuSparseBindOp));
        return rig.device.bindSparse(c,bytes.data(),bytes.size());
    }
    uint64_t slot(uint32_t n) const {return page->slots[n];}
};
#endif
