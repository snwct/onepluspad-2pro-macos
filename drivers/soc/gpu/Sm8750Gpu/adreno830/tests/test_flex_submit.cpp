/* SPDX-License-Identifier: MIT */
/* Host unit tests for Sm8750Gpu Direct ABI Method 21 (SubmitManifestFlex) and Memory Pressure reporting.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp NativeAdrenoClient.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoClient.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoMeter.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

extern "C" volatile uint32_t native_adreno_method_stats[24][3];

#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"test_flex_submit line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(bytes && !((physical|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.physical_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool){return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *reset)
{if(reset)*reset=0;return kIOReturnSuccess;}
extern "C" int proc_selfpid(void){return 4242;}

static uint32_t mmio[SMMU_BYTES/4];
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int mread32(void *,size_t at,uint32_t *v){*v=mmio[at/4];return 0;}
static int mread64(void *,size_t at,uint64_t *v){std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *,size_t at,uint32_t v){mmio[at/4]=v;return 0;}
static int mwrite64(void *,size_t at,uint64_t v){std::memcpy(mmio+at/4,&v,8);return 0;}
static int mbarrier(void *){return 0;}

struct CpPeer {
    std::vector<uint32_t> regs;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clock_us=0;
static int cwrite(void *,uint32_t reg,uint32_t v){cp.regs[reg]=v;return 0;}
static int cread(void *,uint32_t reg,uint32_t *v){*v=cp.regs[reg];return 0;}
static int cbarrier(void *){return 0;}
static int cpublish(void *,const volatile uint32_t *,size_t){return 0;}
static int cacquire(void *,volatile uint32_t *,size_t){return 0;}
static uint64_t cnow(void *){return clock_us;}
static int cidle(void *){clock_us+=1000;return 0;}

static uint32_t ringmem[8192],fencemem[1024];
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};

struct Path {
    NativeAdrenoMemory tables;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit execbuf;
    NativeAdrenoUserClient client;
};

enum : uint64_t {Base=0x800000,ArenaBytes=0x10000};

static void setup(Path &p)
{
    std::memset(mmio,0,sizeof(mmio));
    streams=(ArmSmmu4KStreamState){};
    smmuio=(ArmSmmu4KIo){nullptr,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
    cp=CpPeer{};clock_us=0;
    std::memset(ringmem,0,sizeof(ringmem));
    std::memset(fencemem,0,sizeof(fencemem));
    CHECK(p.tables.allocate(32*4096,40,true,32*4096)==kIOReturnSuccess);
    CHECK(NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,Base,ArenaBytes,0,16,&p.arena,&p.state,&p.visibility)==kIOReturnSuccess);
    context=(ArmSmmu4KContextConfig){.lower=&p.arena.config,.lower_tables=&p.state.tables,
        .id0=mmio[0x20/4],.id2=mmio[0x28/4],.asid=1,.coherent_walk=1,.stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&context_image)==ArmSmmu4KSuccess);
    mmio[0x1008/4]=context_image.cbar;mmio[0x1808/4]=context_image.cba2r;
    mmio[CB/4]=context_image.sctlr;mmio[(CB+0x10)/4]=context_image.tcr2;mmio[(CB+0x30)/4]=context_image.tcr;
    std::memcpy(mmio+(CB+0x20)/4,&context_image.ttbr0,8);
    std::memcpy(mmio+(CB+0x28)/4,&context_image.ttbr1,8);
    mmio[(CB+0x38)/4]=context_image.mair0;
    CHECK(ArmSmmu4KAttachStreams(&smmuio,&streams,routes,2,2,&context,&route_result)==ArmSmmu4KSuccess);
    NativeAdrenoVmRegion lower={&p.tables,&p.arena,&p.state};
    CHECK(p.vm.attach(&smmuio,&context,&streams,&lower,nullptr,1024,1000)==kIOReturnSuccess);
    p.vm.setFenceSource(&fencemem[1]);
    CHECK(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000)==kIOReturnSuccess);
    CHECK(p.execbuf.attach(&p.vm,&p.ring)==kIOReturnSuccess);
    CHECK(p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,36)==kIOReturnSuccess);
}

static IOReturn dispatchAdapter(void *cookie,uint32_t method,const void *in,size_t in_sz,void *out,size_t out_sz)
{
    return static_cast<NativeAdrenoUserClient *>(cookie)->dispatch(method,in,in_sz,out,out_sz,&ringclock);
}

int main()
{
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceOff);
    sm8750_gpu_memory_pressure_override=0;
    for(int i=0;i<4;++i)native_adreno_flex_stats[i]=0;

    std::unique_ptr<Path> pp(new Path());
    Path &p = *pp;
    setup(p);

    // 1. QUERY advertises SubmitManifestFlex + MemoryPressureCap; live pressure toggle works without touching bit 2.
    NativeAdrenoAbiParams qp{};
    CHECK(p.client.query(&qp)==kIOReturnSuccess);
    CHECK((qp.flags&NativeAdrenoParamsSubmitManifestFlex)!=0);
    CHECK((qp.flags&NativeAdrenoParamsMemoryPressureCap)!=0);
    CHECK((qp.flags&NativeAdrenoParamsMemoryPressureActive)==0);
    sm8750_gpu_memory_pressure_override=1;
    CHECK(p.client.query(&qp)==kIOReturnSuccess);
    CHECK((qp.flags&NativeAdrenoParamsMemoryPressureActive)!=0);
    sm8750_gpu_memory_pressure_override=0;
    CHECK(p.client.query(&qp)==kIOReturnSuccess);
    CHECK((qp.flags&NativeAdrenoParamsMemoryPressureActive)==0);

    // 2. NativeAdrenoClient::open() accepts the new QUERY flags and calls Method 21 end-to-end.
    NativeAdrenoTransport tr{&p.client,dispatchAdapter};
    NativeAdrenoClient uc;
    CHECK(uc.open(&tr)==kIOReturnSuccess);

    uint64_t ibH=0,tex1H=0,tex2H=0,unmappedH=0;
    uint64_t ibIova=0,tex1Iova=0,tex2Iova=0;
    CHECK(uc.allocBo(4096,12,false,&ibH)==kIOReturnSuccess);
    CHECK(uc.mapBo(ibH,Base+0x0000,ArmSmmu4KRead,0,2,&ibIova)==kIOReturnSuccess);
    CHECK(uc.allocBo(8192,12,false,&tex1H)==kIOReturnSuccess);
    CHECK(uc.mapBo(tex1H,Base+0x1000,ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&tex1Iova)==kIOReturnSuccess);
    CHECK(uc.allocBo(4096,12,false,&tex2H)==kIOReturnSuccess);
    CHECK(uc.mapBo(tex2H,Base+0x3000,ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&tex2Iova)==kIOReturnSuccess);
    CHECK(uc.allocBo(4096,12,false,&unmappedH)==kIOReturnSuccess);

    // 3. 1 IB + 0 accesses (72 B wire record) succeeds.
    NativeAdrenoAbiSubmitBuffer ib{ibH,ibIova,16};
    uint64_t fence1=0;
    CHECK(uc.submitManifestFlex(&ib,1,nullptr,0,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,
                                1,0,0,&fence1,0)==kIOReturnSuccess);
    CHECK(fence1==1);
    fencemem[1]=(uint32_t)fence1;fencemem[0]=cp.regs[0x0807];
    CHECK(uc.waitFence(fence1,0)==kIOReturnSuccess);

    // 4. Multi-access with duplicate handle deduplication + per-BO noteUse fence pinning!
    NativeAdrenoAbiSubmitAccess accs[2]={
        {tex1H,0,2u|NativeAdrenoAccessRead|NativeAdrenoAccessWrite,0x1111},
        {tex1H,1,1u|NativeAdrenoAccessRead,0x2222},
    };
    uint64_t fence2=0;
    CHECK(uc.submitManifestFlex(&ib,1,accs,2,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,
                                2,fence1,0,&fence2,0)==kIOReturnSuccess);
    CHECK(fence2==2);
    // tex1H is pinned by fence2 via vm->noteUse: freeBo MUST fail with kIOReturnBusy while fence2 is in flight!
    CHECK(uc.freeBo(tex1H)==kIOReturnBusy);
    // tex2H was NOT referenced by fence2: freeBo succeeds immediately!
    CHECK(uc.freeBo(tex2H)==kIOReturnSuccess);
    // Once CP retires fence2, tex1H can be freed cleanly!
    fencemem[1]=(uint32_t)fence2;fencemem[0]=cp.regs[0x0807];
    CHECK(uc.waitFence(fence2,0)==kIOReturnSuccess);
    CHECK(uc.freeBo(tex1H)==kIOReturnSuccess);

    // 5. Scoped cache maintenance on coherence=0 with two maintained read-only imports.
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceOff);
    NativeAdrenoAbiBoImport impReq1{0x10000000,4096},impReq2{0x20000000,4096};
    NativeAdrenoAbiBoAllocReply impRep1{},impRep2{};
    void *fakeTask=reinterpret_cast<void *>(0x77);
    CHECK(p.client.importBo(&impReq1,fakeTask,&impRep1)==kIOReturnSuccess);
    CHECK(p.client.importBo(&impReq2,fakeTask,&impRep2)==kIOReturnSuccess);
    uint64_t imp1Iova=0,imp2Iova=0;
    CHECK(uc.mapBo(impRep1.handle,Base+0x4000,ArmSmmu4KRead,0,2,&imp1Iova)==kIOReturnSuccess);
    CHECK(uc.mapBo(impRep2.handle,Base+0x5000,ArmSmmu4KRead,0,2,&imp2Iova)==kIOReturnSuccess);
    CHECK(p.vm.maintainedCount()==2);

    // Complete manifest declaring ONLY imp1 cleans ONLY imp1 (1 cache call, not 2!).
    const unsigned cc0=fixture.physical_calls;
    NativeAdrenoAbiSubmitAccess impAcc{impRep1.handle,0,1u|NativeAdrenoAccessRead,0};
    uint64_t fence3=0;
    CHECK(uc.submitManifestFlex(&ib,1,&impAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,
                                3,0,0,&fence3,0)==kIOReturnSuccess);
    CHECK(fixture.physical_calls-cc0==1);
    fencemem[1]=(uint32_t)fence3;fencemem[0]=cp.regs[0x0807];
    CHECK(uc.waitFence(fence3,0)==kIOReturnSuccess);

    // Incomplete manifest falls back to global cleanForSubmission (2 cache calls!).
    const unsigned cc1=fixture.physical_calls;
    uint64_t fence4=0;
    CHECK(uc.submitManifestFlex(&ib,1,&impAcc,1,NativeAdrenoManifestHasManifest,
                                4,0,0,&fence4,0)==kIOReturnSuccess);
    CHECK(fixture.physical_calls-cc1==2);
    fencemem[1]=(uint32_t)fence4;fencemem[0]=cp.regs[0x0807];
    CHECK(uc.waitFence(fence4,0)==kIOReturnSuccess);

    // 6. Legacy Selector 5 submit still works unchanged.
    uint64_t fence5=0;
    CHECK(uc.submit(&ib,1,0,0,&fence5,0)==kIOReturnSuccess);
    CHECK(fence5==5);
    fencemem[1]=(uint32_t)fence5;fencemem[0]=cp.regs[0x0807];
    CHECK(uc.waitFence(fence5,0)==kIOReturnSuccess);

    // 7. Malformed / boundary / overflow negative cases.
    NativeAdrenoAbiSubmitReply rep{};
    uint8_t badWire[NativeAdrenoAbiMaxManifestFlexWireBytes]{};
    // Truncated (< 48 B)
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,47,&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // Oversized (> 4080 B)
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,NativeAdrenoAbiMaxManifestFlexWireBytes+24,&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // buffer_count == 0
    NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
    hdr.buffer_count=0;hdr.manifest_flags=NativeAdrenoManifestHasManifest;
    std::memcpy(badWire,&hdr,sizeof(hdr));
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,sizeof(hdr),&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // Mismatched wire size (header says 1 IB, wire only has header)
    hdr.buffer_count=1;
    std::memcpy(badWire,&hdr,sizeof(hdr));
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,sizeof(hdr),&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // Nonzero reserved
    hdr.reserved=1;
    std::memcpy(badWire,&hdr,sizeof(hdr));
    std::memcpy(badWire+sizeof(hdr),&ib,sizeof(ib));
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,sizeof(hdr)+sizeof(ib),&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // Unknown manifest flag bit
    hdr.reserved=0;hdr.manifest_flags=0x00010000u;
    std::memcpy(badWire,&hdr,sizeof(hdr));
    CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex,badWire,sizeof(hdr)+sizeof(ib),&rep,sizeof(rep),&ringclock)==kIOReturnBadArgument);
    // Unmapped access handle
    NativeAdrenoAbiSubmitAccess badAcc{unmappedH,0,1u|NativeAdrenoAccessRead,0};
    uint64_t badFence=0;
    CHECK(uc.submitManifestFlex(&ib,1,&badAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,5,0,0,&badFence,0)==kIOReturnBadArgument);
    // Out-of-bounds page range (imp1 is 1 page, asking 2 pages)
    badAcc={impRep1.handle,0,2u|NativeAdrenoAccessRead,0};
    CHECK(uc.submitManifestFlex(&ib,1,&badAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,6,0,0,&badFence,0)==kIOReturnBadArgument);
    // 32-bit overflow in offset_pages + pages
    badAcc={impRep1.handle,0xFFFFFFFFu,1u|NativeAdrenoAccessRead,0};
    CHECK(uc.submitManifestFlex(&ib,1,&badAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,7,0,0,&badFence,0)==kIOReturnBadArgument);
    // Zero pages
    badAcc={impRep1.handle,0,NativeAdrenoAccessRead,0};
    CHECK(uc.submitManifestFlex(&ib,1,&badAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,8,0,0,&badFence,0)==kIOReturnBadArgument);
    // Missing R/W flags
    badAcc={impRep1.handle,0,1u,0};
    CHECK(uc.submitManifestFlex(&ib,1,&badAcc,1,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,9,0,0,&badFence,0)==kIOReturnBadArgument);

    // Verify telemetry counters
    CHECK(native_adreno_flex_stats[0]==4);
    CHECK(native_adreno_flex_stats[1]>0);
    CHECK(native_adreno_flex_stats[2]==4); // 0 + 2 + 1 + 1
    CHECK(native_adreno_flex_stats[3]==3); // fences 1, 2, 3 complete; fence 4 incomplete
    CHECK(native_adreno_method_stats[NativeAdrenoMethodSubmitManifestFlex][0]>0);
#ifdef ADRENO830_MACOS
    CHECK(std::strcmp(NativeAdrenoMethodName(NativeAdrenoMethodSubmitManifestFlex),"SubmitManifestFlex")==0);
#endif
    CHECK(NativeAdrenoMeterKindOf(NativeAdrenoMethodSubmitManifestFlex)==Adreno830CallSubmit);

    // 7. Transient admission-control kIOReturnBusy on a non-zero range must NOT increment flex fail counter.
    {
        NativeAdrenoUserClient busyClient;
        CHECK(busyClient.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,36)==kIOReturnSuccess);
        CHECK(busyClient.setScope(8,Base+0x8000,0x8000)==kIOReturnSuccess);
        NativeAdrenoTransport btr{&busyClient,dispatchAdapter};
        NativeAdrenoClient buc;
        CHECK(buc.open(&btr)==kIOReturnSuccess);
        uint64_t bIbH=0,bIbIova=0;
        CHECK(buc.allocBo(4096,12,false,&bIbH)==kIOReturnSuccess);
        CHECK(buc.mapBo(bIbH,Base+0x8000,ArmSmmu4KRead,0,2,&bIbIova)==kIOReturnSuccess);
        NativeAdrenoAbiSubmitBuffer bib{bIbH,bIbIova,16};
        uint64_t bf1=0,bf2=0;
        CHECK(buc.submitManifestFlex(&bib,1,nullptr,0,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,10,0,0,&bf1,0)==kIOReturnSuccess);
        const uint64_t failBeforeBusy=native_adreno_flex_stats[1];
        CHECK(buc.submitManifestFlex(&bib,1,nullptr,0,NativeAdrenoManifestHasManifest|NativeAdrenoManifestComplete,11,0,0,&bf2,0)==kIOReturnBusy);
        CHECK(native_adreno_flex_stats[1]==failBeforeBusy);
        fencemem[1]=(uint32_t)bf1;
        CHECK(buc.waitFence(bf1,1000000)==kIOReturnSuccess);
        CHECK(buc.freeBo(bIbH)==kIOReturnSuccess);
        CHECK(buc.close()==kIOReturnSuccess);
        CHECK(busyClient.close()==kIOReturnSuccess);
        fence5=bf1;
    }

    CHECK(uc.freeBo(impRep1.handle)==kIOReturnSuccess);
    CHECK(uc.freeBo(impRep2.handle)==kIOReturnSuccess);
    CHECK(uc.freeBo(unmappedH)==kIOReturnSuccess);
    CHECK(uc.freeBo(ibH)==kIOReturnSuccess);
    CHECK(uc.close()==kIOReturnSuccess);
    CHECK(p.client.close()==kIOReturnSuccess);
    CHECK(p.execbuf.detach()==kIOReturnSuccess);
    p.ring.seedFence((uint32_t)fence5);
    CHECK(p.ring.detach()==kIOReturnSuccess);
    CHECK(p.vm.detach()==kIOReturnSuccess);
    CHECK(p.tables.retireAfterQuiescence()==kIOReturnSuccess);
    CHECK(p.tables.release()==kIOReturnSuccess);

    std::puts("PASS: Method 21 SubmitManifestFlex (wire validation, dedup, noteUse pinning, scoped cleanForManifest, legacy Selector 5, memory pressure QUERY)");
    return 0;
}
