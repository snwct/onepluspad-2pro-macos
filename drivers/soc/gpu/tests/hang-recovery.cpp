// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "XnuMemoryFixture.h"
#include "A830Fence.h"
#include "A830HostSched.h"
#include "A830Irq.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoKopt.h"
#include "NativeAdrenoMeter.h"
#include "NativeAdrenoPoolBypass.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoUserClient.h"
#include "Sm8750GpuPower.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define CHECK(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        std::exit(1); \
    } \
} while (0)

extern "C" {
volatile uint32_t native_adreno_kopt = 0;
volatile uint32_t native_adreno_trace_stage = 0;
int proc_selfpid(void) { return 1001; }
}

volatile uint32_t native_adreno_meter_waits[Adreno830WaitKinds]{};
volatile uint32_t native_adreno_meter_zero[2]{};
volatile uint32_t native_adreno_meter_contig[3]{};
volatile uint32_t native_adreno_pool_bypass = 0;
uint64_t (*native_adreno_p0b_now_us)(void) = nullptr;
volatile uint64_t native_adreno_p0b_alloc[NativeAdrenoPaths][5]{};
volatile uint64_t native_adreno_p0b_alloc_us[NativeAdrenoPaths][NativeAdrenoP0bTimeWords]{};
volatile uint64_t native_adreno_p0b_map_us[NativeAdrenoP0bMapKinds][NativeAdrenoP0bTimeWords]{};
volatile uint64_t native_adreno_p0b_map_pages[NativeAdrenoP0bMapKinds]{};
volatile uint64_t native_adreno_p0b_tlbi[4]{};
volatile uint64_t native_adreno_p0b_submit[3]{};

IOReturn NativeAdrenoMemory::allocate(size_t bytes, unsigned bits, bool, size_t budget, bool pooled)
{
    if (descriptor_ || spans_ || quarantined_) return kIOReturnBusy;
    if (!bytes || (bytes & 4095) || bits < 12 || (budget && bytes > budget)) return kIOReturnBadArgument;
    uint64_t mask = (bits >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << bits) - 1u);
    auto *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone, bytes, mask);
    if (!desc) return kIOReturnNoMemory;
    if (desc->prepare() != kIOReturnSuccess) { desc->release(); return kIOReturnNoMemory; }
    auto *spans = static_cast<NativeAdrenoPhysicalSpan *>(std::calloc(1, sizeof(NativeAdrenoPhysicalSpan)));
    if (!spans) { desc->complete(); desc->release(); return kIOReturnNoMemory; }
    void *va = desc->getBytesNoCopy();
    std::memset(va, 0, bytes);
    size_t segLen = 0;
    spans[0] = {0, desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone), bytes};
    descriptor_ = desc;
    mapping_ = va;
    spans_ = spans;
    bytes_ = bytes;
    span_count_ = 1;
    span_capacity_ = 1;
    prepared_ = true;
    pooled_ = pooled;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::allocateBacking(size_t b, unsigned bits, bool c, size_t bud, bool p, bool, bool)
{
    return allocate(b, bits, c, bud, p);
}
IOReturn NativeAdrenoMemory::allocatePooled(size_t, unsigned, bool) { return kIOReturnNoResources; }
IOReturn NativeAdrenoMemory::finishPooled() { return kIOReturnSuccess; }
void NativeAdrenoMemory::noteTierRequest(NativeAdrenoTierRequest) {}
bool NativeAdrenoMemory::tierEligible(size_t) { return false; }
IOReturn NativeAdrenoMemory::allocateTier(size_t, unsigned) { return kIOReturnUnsupported; }
size_t NativeAdrenoMemory::poolBytes() { return 0; }
size_t NativeAdrenoMemory::poolFreeBytes() { return 0; }
uint64_t NativeAdrenoMemory::poolPhysical() { return 0; }
IOReturn NativeAdrenoMemory::importTask(void *, uint64_t, size_t, unsigned, size_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoMemory::importDevice(IOMemoryDescriptor *, uint64_t, size_t) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoMemory::makeWriteCombined() { write_combined_ = true; return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::release()
{
    if (device_references_ || quarantined_) return kIOReturnBusy;
    if (descriptor_) {
        if (prepared_) descriptor_->complete();
        descriptor_->release();
        descriptor_ = nullptr;
    }
    std::free(spans_);
    spans_ = nullptr;
    mapping_ = nullptr;
    bytes_ = span_count_ = span_capacity_ = 0;
    prepared_ = pooled_ = write_combined_ = false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    if (!spans_ || quarantined_) return kIOReturnNotReady;
    ++device_references_;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if (!device_references_) return kIOReturnNotReady;
    --device_references_;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t, size_t) { return kIOReturnSuccess; }
bool NativeAdrenoMemory::unmappedUser() { return false; }

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    CHECK(out);
    *out = {};
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMaintainOwnedPages(void *mapping, size_t bytes, NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping | bytes) & 4095));
    CHECK(op == NativeAdrenoClean || op == NativeAdrenoCleanInvalidate || op == NativeAdrenoInvalidate);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans, size_t count, bool)
{
    return spans && count ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans, size_t count, uint32_t *reset)
{
    return spans && count && reset ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical, size_t bytes, NativeAdrenoCacheOperation op)
{
    if (!physical || !bytes || ((physical | bytes) & 4095) || op > NativeAdrenoInvalidate)
        std::abort();
    return kIOReturnSuccess;
}

namespace {

constexpr size_t kSmmuBytes = 0x40000;
constexpr size_t kContextBank = 0x22000;
constexpr uint64_t kRingIova = 0x100000;
constexpr uint64_t kMemptrsIova = 0x108000;
constexpr uint64_t kWin0Base = 0x800000;
constexpr uint64_t kWin1Base = 0x808000;
constexpr uint64_t kWinSize = 0x8000;

uint32_t gSmmuMmio[kSmmuBytes / 4];
int gSmmuCookie;
ArmSmmu4KStream gRoutes[2] = {{2, 0}, {4, 1}};

int smmuRead32(void *c, size_t at, uint32_t *v)
{
    CHECK(c == &gSmmuCookie && !(at & 3) && at <= kSmmuBytes - 4);
    *v = gSmmuMmio[at / 4];
    return 0;
}

int smmuRead64(void *c, size_t at, uint64_t *v)
{
    CHECK(c == &gSmmuCookie && !(at & 7) && at <= kSmmuBytes - 8);
    std::memcpy(v, gSmmuMmio + at / 4, 8);
    return 0;
}

int smmuWrite32(void *c, size_t at, uint32_t v)
{
    CHECK(c == &gSmmuCookie && !(at & 3) && at <= kSmmuBytes - 4);
    gSmmuMmio[at / 4] = v;
    return 0;
}

int smmuWrite64(void *c, size_t at, uint64_t v)
{
    CHECK(c == &gSmmuCookie && !(at & 7) && at <= kSmmuBytes - 8);
    std::memcpy(gSmmuMmio + at / 4, &v, 8);
    return 0;
}

int smmuBarrier(void *c)
{
    CHECK(c == &gSmmuCookie);
    return 0;
}

struct CpPeer {
    std::vector<uint32_t> regs;
    CpPeer() : regs(0x10000, 0) {}
};

CpPeer gCp;
uint64_t gClockUs;

int cpWrite(void *c, uint32_t reg, uint32_t v)
{
    CHECK(c == &gCp && reg < gCp.regs.size());
    gCp.regs[reg] = v;
    return 0;
}

int cpRead(void *c, uint32_t reg, uint32_t *v)
{
    CHECK(c == &gCp && v && reg < gCp.regs.size());
    *v = gCp.regs[reg];
    return 0;
}

int cpBarrier(void *c) { CHECK(c == &gCp); return 0; }
int cpPublish(void *c, const volatile uint32_t *w, size_t bytes)
{
    CHECK(c == &gCp && w && bytes && bytes <= 32768 && !(bytes & 3));
    return 0;
}
int cpAcquire(void *c, volatile uint32_t *w, size_t bytes)
{
    CHECK(c == &gCp && w && bytes >= 8 && bytes <= 4096);
    return 0;
}
uint64_t clkNowUs(void *c) { CHECK(c == &gCp); return gClockUs; }
int clkIdle(void *c) { CHECK(c == &gCp); gClockUs += 1000; return 0; }

struct Rig {
    NativeAdrenoMemory tables, ringBuf, memptrsBuf;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState smmuState{};
    ArmSmmu4KLiveVisibility vis{};
    ArmSmmu4KIo smmuIo{};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KStreamResult routeResult{};
    ArmSmmu4KContextConfig ctxCfg{};
    ArmSmmu4KContextImage ctxImg{};
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    uint32_t ringMem[8192]{};
    uint32_t memptrs[1024]{};
    uint32_t replayStore[NativeAdrenoSubmitReplayStoreWords]{};
    NativeAdrenoRingIo ringIo{&gCp, cpWrite, cpRead, cpBarrier, nullptr, nullptr, nullptr};
    NativeAdrenoRingCache ringCache{&gCp, cpPublish, cpAcquire};
    NativeAdrenoRingClock ringClock{&gCp, clkNowUs, clkIdle};
};

void setupRig(Rig &r)
{
    std::memset(gSmmuMmio, 0, sizeof(gSmmuMmio));
    r.smmuIo = ArmSmmu4KIo{&gSmmuCookie, kSmmuBytes, smmuRead32, smmuRead64, smmuWrite32, smmuWrite64, smmuBarrier};
    gSmmuMmio[0x20 / 4] = (1u << 30) | (1u << 27) | (4u << 9) | 8;
    gSmmuMmio[0x24 / 4] = 0x40000010;
    gSmmuMmio[0x28 / 4] = 0x1433;
    gSmmuMmio[0] = 0x436;
    for (unsigned i = 0; i < 8; ++i)
        gSmmuMmio[(0xc00 + 4 * i) / 4] = 0x20000;
    gSmmuMmio[0x800 / 4] = (1u << 31) | 9;
    gSmmuMmio[0xc00 / 4] = 3;
    gCp = CpPeer{};
    gClockUs = 0;

    CHECK(r.tables.allocate(32 * 4096, 40, true, 32 * 4096) == kIOReturnSuccess);
    CHECK(NativeAdrenoPrepareSmmuMemory(&r.tables, 32, 40, 0x800000, 65536, 0, 16, &r.arena, &r.smmuState, &r.vis) == kIOReturnSuccess);
    r.ctxCfg = ArmSmmu4KContextConfig{};
    r.ctxCfg.lower = &r.arena.config;
    r.ctxCfg.lower_tables = &r.smmuState.tables;
    r.ctxCfg.id0 = gSmmuMmio[0x20 / 4];
    r.ctxCfg.id2 = gSmmuMmio[0x28 / 4];
    r.ctxCfg.asid = 1;
    r.ctxCfg.coherent_walk = 1;
    r.ctxCfg.continue_after_fault = 1;
    ArmSmmu4KContextConfig actual = r.ctxCfg;
    CHECK(ArmSmmu4KEncodeContext(&actual, &r.ctxImg) == ArmSmmu4KSuccess);
    gSmmuMmio[0x1008 / 4] = r.ctxImg.cbar;
    gSmmuMmio[0x1808 / 4] = r.ctxImg.cba2r;
    gSmmuMmio[kContextBank / 4] = r.ctxImg.sctlr;
    gSmmuMmio[(kContextBank + 0x10) / 4] = r.ctxImg.tcr2;
    gSmmuMmio[(kContextBank + 0x30) / 4] = r.ctxImg.tcr;
    std::memcpy(gSmmuMmio + (kContextBank + 0x20) / 4, &r.ctxImg.ttbr0, 8);
    std::memcpy(gSmmuMmio + (kContextBank + 0x28) / 4, &r.ctxImg.ttbr1, 8);
    gSmmuMmio[(kContextBank + 0x38) / 4] = r.ctxImg.mair0;
    CHECK(ArmSmmu4KAttachStreams(&r.smmuIo, &r.streams, gRoutes, 2, 2, &r.ctxCfg, &r.routeResult) == ArmSmmu4KSuccess);

    NativeAdrenoVmRegion lower = {&r.tables, &r.arena, &r.smmuState};
    CHECK(r.vm.attach(&r.smmuIo, &r.ctxCfg, &r.streams, &lower, nullptr, 32, 1000) == kIOReturnSuccess);
    r.vm.setFenceSource(&r.memptrs[1]);

    CHECK(r.ring.attach(&r.ringIo, &r.ringCache, r.ringMem, sizeof(r.ringMem), kRingIova,
                        r.memptrs, sizeof(r.memptrs), kMemptrsIova) == kIOReturnSuccess);
    CHECK(r.submit.attach(&r.vm, &r.ring) == kIOReturnSuccess);
    CHECK(r.submit.attachReplayStore(r.replayStore, sizeof(r.replayStore) / sizeof(r.replayStore[0])) == kIOReturnSuccess);
}

uint64_t allocAndMap(NativeAdrenoUserClient &uc, uint64_t iova)
{
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ar{};
    CHECK(uc.allocBo(&alloc, &ar) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap map{ar.handle, iova, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mr{};
    CHECK(uc.mapBo(&map, &mr) == kIOReturnSuccess);
    return ar.handle;
}

uint32_t submitBo(NativeAdrenoUserClient &uc, uint64_t handle, uint64_t iova)
{
    NativeAdrenoAbiSubmit req{};
    req.buffer_count = 1;
    req.buffers[0] = {handle, iova, 64};
    NativeAdrenoAbiSubmitReply rep{};
    CHECK(uc.submit(&req, &rep, nullptr) == kIOReturnSuccess);
    return uint32_t(rep.fence);
}

/* The words the replay wrote: an IB to iova, and a CP_NOP fence marker (a cancelled job). */
void scanRing(const Rig &r, uint64_t iova, bool *sawIb, bool *sawNop)
{
    const uint32_t nopHeader = 0x70000000u | (A8XX_PM4_CP_NOP << 16) | 1u;
    *sawIb = *sawNop = false;
    for (uint32_t i = 0; i + 1 < sizeof(r.ringMem) / 4; ++i) {
        if (r.ringMem[i] == uint32_t(iova) && r.ringMem[i + 1] == uint32_t(iova >> 32))
            *sawIb = true;
        if ((r.ringMem[i] & 0xfff00000u) == (nopHeader & 0xfff00000u) && (r.ringMem[i] & 0x7fffu) == 1u)
            *sawNop = true;
    }
}

void restartAndReplay(Rig &r, const NativeAdrenoSubmitPlan &plan, uint32_t expected)
{
    std::memset(r.ringMem, 0, sizeof(r.ringMem));
    uint32_t last = 0, restart = plan.restart;
    CHECK(r.ring.recover(&last, &restart) == kIOReturnSuccess);
    r.memptrs[1] = restart;
    r.memptrs[3] = restart;
    uint32_t replayed = 0;
    CHECK(r.submit.replay(&replayed) == kIOReturnSuccess);
    CHECK(replayed == expected);
    r.submit.resume();
}

void complete(Rig &r, uint32_t fence)
{
    r.memptrs[1] = fence;
    r.memptrs[3] = fence;
}

/* A hang skips the culprit's job only: its connection keeps its context (as Metal fails that command buffer only), its later job replays,
 * and it submits and completes again after the recovery; the innocent's job replays. A closing client's job becomes a CP_NOP marker. */
void testCulpritKeepsItsConnection()
{
    auto r = std::make_unique<Rig>();
    setupRig(*r);

    NativeAdrenoUserClient culprit, innocent;
    NativeAdrenoStatus culpritStatus, innocentStatus;
    CHECK(culprit.open(NativeAdrenoAbiVersion, &r->vm, &r->submit, &r->ring, 32, 36) == kIOReturnSuccess);
    CHECK(culprit.attachStatus(&culpritStatus) == kIOReturnSuccess);
    CHECK(culprit.setScope(0, kWin0Base, kWinSize) == kIOReturnSuccess);
    CHECK(innocent.open(NativeAdrenoAbiVersion, &r->vm, &r->submit, &r->ring, 32, 36) == kIOReturnSuccess);
    CHECK(innocent.attachStatus(&innocentStatus) == kIOReturnSuccess);
    /* Shared queue range 0 with distinct context token and VA window. */
    CHECK(innocent.setScope(0, kWin1Base, kWinSize) == kIOReturnSuccess);
    CHECK(culprit.context() != innocent.context());

    const uint64_t h1 = allocAndMap(culprit, kWin0Base);
    const uint64_t h2 = allocAndMap(innocent, kWin1Base);
    const uint64_t h3 = allocAndMap(culprit, kWin0Base + 0x4000);
    const uint32_t f1 = submitBo(culprit, h1, kWin0Base);
    const uint32_t f2 = submitBo(innocent, h2, kWin1Base);
    const uint32_t f3 = submitBo(culprit, h3, kWin0Base + 0x4000);
    CHECK(f1 == 1 && f2 == 2 && f3 == 3);

    NativeAdrenoRangeMask ranges = 0;
    uint32_t oldest = UINT32_MAX;
    CHECK(r->submit.halt(&ranges, &oldest) == kIOReturnSuccess);
    NativeAdrenoSubmitPlan plan{};
    CHECK(r->submit.plan(true, &plan) == kIOReturnSuccess);
    CHECK(plan.mode == NativeAdrenoSubmitPlanReplay);
    CHECK(plan.culprit_fence == f1 && plan.culprit_context == culprit.context() && plan.restart == f1);
    CHECK(plan.failed == 1 && plan.replay_jobs == 2);
    CHECK(plan.first_replay == f2 && plan.last_replay == f3);

    restartAndReplay(*r, plan, 2);
    bool sawIb = false, sawNop = false;
    scanRing(*r, kWin0Base + 0x4000, &sawIb, &sawNop);
    CHECK(sawIb);
    scanRing(*r, kWin1Base, &sawIb, &sawNop);
    CHECK(sawIb);

    /* The skipped job's fence counts as completed; the replayed ones complete; nobody's context is lost. */
    NativeAdrenoAbiWaitFence waitSkipped{f1, 0};
    CHECK(culprit.waitFence(&waitSkipped, &r->ringClock) == kIOReturnSuccess);
    complete(*r, f3);
    NativeAdrenoAbiWaitFence waitInnocent{f2, 1000000}, waitFollow{f3, 1000000};
    CHECK(innocent.waitFence(&waitInnocent, &r->ringClock) == kIOReturnSuccess);
    CHECK(culprit.waitFence(&waitFollow, &r->ringClock) == kIOReturnSuccess);
    CHECK(!culpritStatus.contextLost() && culpritStatus.faults() == 0);
    CHECK(!innocentStatus.contextLost() && innocentStatus.faults() == 0);

    /* The culprit's next command buffer runs as any other. */
    const uint32_t f4 = submitBo(culprit, h1, kWin0Base);
    CHECK(f4 == 4);
    complete(*r, f4);
    NativeAdrenoAbiWaitFence waitNext{f4, 1000000};
    CHECK(culprit.waitFence(&waitNext, &r->ringClock) == kIOReturnSuccess);

    /* A closing client's job in flight at a recovery keeps its fence as a CP_NOP marker, never its IB. */
    const uint32_t f5 = submitBo(innocent, h2, kWin1Base);
    CHECK(f5 == 5 && innocent.cancelJobs());
    CHECK(r->submit.halt(&ranges, &oldest) == kIOReturnSuccess);
    CHECK(r->submit.plan(false, &plan) == kIOReturnSuccess);
    CHECK(plan.mode == NativeAdrenoSubmitPlanReplay && !plan.culprit_fence && plan.restart == f4 && plan.failed == 1);
    restartAndReplay(*r, plan, 0);
    scanRing(*r, kWin1Base, &sawIb, &sawNop);
    CHECK(!sawIb && sawNop);
    complete(*r, f5);

    CHECK(culprit.releaseAll(&r->ringClock, 0) == kIOReturnSuccess);
    CHECK(innocent.releaseAll(&r->ringClock, 0) == kIOReturnSuccess);
    CHECK(r->vm.objectCount() == 0);
    std::puts("PASS: hang skips the culprit's job only; its connection submits and completes after the recovery; close -> CP_NOP");
}

void testRecoveringWaiterWakeup()
{
    uint32_t memptrs[1024]{};
    memptrs[1] = 9;
    A830Fence fence;
    A830FenceConfig fc{};
    fc.memptrs = memptrs;
    fc.watchdog_period_ms = 0;
    fc.hang_ms = 2000;
    fc.slice_ms = 16;
    CHECK(fence.start(fc) == kIOReturnSuccess);
    fence.submitted(11);

    volatile uint32_t closing = 0, recovering = 0;
    std::atomic<IOReturn> waited{kIOReturnIOError};
    std::thread t([&] { waited = fence.waitNs(11, UINT64_MAX, nullptr, &closing, &recovering); });
    for (unsigned i = 0; i < 5000 && !a830HostWaiting(fence.event()); ++i)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    CHECK(a830HostWaiting(fence.event()) == 1);

    __atomic_store_n(&recovering, 1u, __ATOMIC_RELEASE);
    fence.wakeAll();
    t.join();
    CHECK(waited == kIOReturnTimeout);

    fence.forceComplete(10);
    CHECK(fence.waitNs(11, 0, nullptr, &closing, &recovering) == kIOReturnTimeout);
    __atomic_store_n(&recovering, 0u, __ATOMIC_RELEASE);
    memptrs[1] = 11;
    CHECK(fence.waitNs(11, 0, nullptr, &closing, &recovering) == kIOReturnSuccess);
    fence.stopWatchdog();   /* its thread call reads this stack frame */
    std::puts("PASS: recovering wakes sleeping fence waiter with kIOReturnTimeout for retry");
}

struct RecoveryHarness {
    A830PowerState power;
    A830Recovery rec;
    uint32_t regs[0x40000]{};
    uint64_t nowNs = 1000000;
    uint32_t planResult = 0;
    uint32_t failInflightResult = 3;
    unsigned gateCalls = 0, failCalls = 0, cpStarts = 0;
    IOReturn cpResult = kIOReturnSuccess;
    uint8_t lastGate = 0xff, stateAtGate = 0xff;
    std::vector<uint8_t> gateStates;

    void setup()
    {
        std::memset(regs, 0, sizeof(regs));
        nowNs = 1000000;
        adreno830_status = Adreno830Status{};
        gateCalls = failCalls = cpStarts = 0;
        cpResult = kIOReturnSuccess;
        lastGate = 0xff;
        gateStates.clear();

        A830PowerIo io{this,
            [](void *c, uint8_t, uint32_t off) { return static_cast<RecoveryHarness *>(c)->regs[off & 0x3ffffu]; },
            [](void *c, uint8_t, uint32_t off, uint32_t v) { static_cast<RecoveryHarness *>(c)->regs[off & 0x3ffffu] = v; },
            [](void *) {}};
        A830PowerEnv env{this,
            [](void *c) { return static_cast<RecoveryHarness *>(c)->nowNs; },
            [](void *c, uint32_t us) { static_cast<RecoveryHarness *>(c)->nowNs += uint64_t(us) * 1000; },
            [](void *c, uint32_t us) { static_cast<RecoveryHarness *>(c)->nowNs += uint64_t(us) * 1000; },
            [](void *) {}, [](void *) {},
            [](void *, uint64_t) {},
            [](void *) {},
            [](void *, void (*)(void *), void *) -> IOReturn { return kIOReturnSuccess; },
            [](void *c, const void *, bool (*ready)(void *), void *a, uint64_t deadline) {
                auto *h = static_cast<RecoveryHarness *>(c);
                if (!ready(a) && deadline > h->nowNs) h->nowNs = deadline;
            },
            [](void *, const void *) {}};
        A830PowerOps pops{};
        pops.context = this;
        pops.cxPowerOn = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.cxPowerOff = [](void *, uint32_t *w) -> IOReturn { *w = 0; return kIOReturnSuccess; };
        pops.smmuRestore = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.cxTimerSeed = [](void *) {};
        pops.gmuStart = [](void *, const A830GmuStartArgs *, uint16_t *) -> IOReturn { return kIOReturnSuccess; };
        pops.gmuForceOff = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.rsccSleep = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.oobSet = [](void *) -> IOReturn { return kIOReturnSuccess; };
        pops.oobClear = [](void *) {};
        pops.hfiSend = [](void *, uint8_t, const uint32_t *, uint8_t) -> IOReturn { return kIOReturnSuccess; };
        pops.cpStart = [](void *c, uint32_t, uint16_t *) -> IOReturn {
            ++static_cast<RecoveryHarness *>(c)->cpStarts;
            return static_cast<RecoveryHarness *>(c)->cpResult;
        };
        pops.secureResume = [](void *, uint16_t *) -> IOReturn { return kIOReturnSuccess; };
        pops.irqEnable = [](void *, uint32_t, bool) {};
        pops.lastSubmitted = [](void *) -> uint32_t { return 10; };
        pops.retired = [](void *) -> uint32_t { return 9; };

        A830RecoveryOps rops{};
        rops.context = this;
        rops.failInflight = [](void *c) -> uint32_t {
            auto *h = static_cast<RecoveryHarness *>(c);
            ++h->failCalls;
            return h->failInflightResult;
        };
        rops.gate = [](void *c, uint8_t g, uint8_t) {
            auto *h = static_cast<RecoveryHarness *>(c);
            ++h->gateCalls;
            h->lastGate = g;
            h->gateStates.push_back(adreno830_status.state);
        };
        rops.fenceSignal = [](void *) {};
        rops.irqRestore = [](void *) {};
        rops.plan = [](void *c, uint8_t, uint32_t *restart) -> uint32_t {
            auto *h = static_cast<RecoveryHarness *>(c);
            *restart = 10;
            return h->planResult;
        };
        rops.replay = [](void *, uint32_t *n) -> IOReturn { *n = 0; return kIOReturnSuccess; };

        A830RecoveryConfig rc{};
        CHECK(power.init(A830PowerConfig{}, io, env, pops) == kIOReturnSuccess);
        CHECK(rec.init(rc, io, env, pops, rops, &power) == kIOReturnSuccess);
        power.start(2, 2);
    }
};

void testPlanUnavailable()
{
    RecoveryHarness h;

    /* 1. Recoverable report stays faultPending until gate closes and never marks A830Lost on status block. */
    h.setup();
    h.planResult = 0;
    h.rec.report(A830FaultHang, 42);
    CHECK(h.rec.faultPending() && adreno830_recovery_report_pending());
    CHECK(h.rec.runPending() == kIOReturnSuccess);
    CHECK(!h.rec.faultPending() && !h.rec.lost());
    CHECK(adreno830_status.state == A830Done && h.gateStates.size() == 2);
    CHECK(h.gateStates.back() != A830Lost);

    /* 2. A830RecoveryPlanUnavailable transitions cleanly to final loss without restarting CP. */
    h.setup();
    h.planResult = A830RecoveryPlanUnavailable;
    CHECK(h.rec.recover(A830FaultHang, 99) == kIOReturnNotReady);
    CHECK(h.rec.lost() && h.failCalls == 1 && h.cpStarts == 0);
    CHECK(h.lastGate == A830GateLost && adreno830_status.state == A830Lost);

    /* 3. Every recovery replays: the plan and the replay run, never a discard of every job in flight. */
    h.setup();
    h.planResult = 0;
    CHECK(h.rec.recover(A830FaultHang, 1) == kIOReturnSuccess);
    CHECK(!h.rec.lost() && h.lastGate == A830GateOpen && h.rec.stats().replayRecoveries == 1);

    std::puts("PASS: PlanUnavailable forces final loss; recoverable path never publishes A830Lost");
}

/* How often the GPU hangs is no reason to give it up: hangs 1 s apart all recover (Linux recover_worker has no global limit);
 * only a recovery step that fails (here the CP restart) is final. */
void testRepeatedHangsRecoverAndOnlyStepFailureLoses()
{
    RecoveryHarness h;
    h.setup();
    for (unsigned i = 0; i < 6; ++i) {
        h.nowNs += 1000000000ull;
        h.rec.report(A830FaultHang, i);
        CHECK(h.rec.runPending() == kIOReturnSuccess);
        CHECK(!h.rec.lost() && h.lastGate == A830GateOpen && adreno830_status.state != A830Lost);
    }
    CHECK(h.rec.stats().recoveries == 6 && h.rec.stats().failures == 0 && h.cpStarts == 6);
    h.cpResult = kIOReturnTimeout;
    h.nowNs += 1000000000ull;
    h.rec.report(A830FaultWatchdog, 7);
    CHECK(h.rec.runPending() != kIOReturnSuccess);
    CHECK(h.rec.lost() && h.lastGate == A830GateLost && h.rec.stats().failures == 1);
    std::puts("PASS: six hangs in 6 s all recover; only a failed recovery step (CP restart) loses the GPU");
}

void testOrphanReclaimMountAndContextScopedClose()
{
    /* NativeAdrenoRecoveryGate reopen clears lost/recovering and invokes reap. */
    NativeAdrenoRecoveryGate gate{A830ReasonHang, 1u};
    bool fenceCleared = false;
    unsigned reapCalls = 0;
    CHECK(gate.closed() && gate.deviceLost());
    const unsigned reaped = gate.reopen([&] { fenceCleared = true; }, [&] { ++reapCalls; return 2u; });
    CHECK(fenceCleared && reapCalls == 1 && reaped == 2u);
    CHECK(!gate.closed() && !gate.deviceLost());

    /* NativeAdrenoPrepareMount sweeps and waits for post-reset slot-0 orphan teardown. */
    NativeAdrenoStatus oldOrphan;
    oldOrphan.noteSuspend();
    bool orphanPresent = true, orphanBusy = false;
    unsigned sleeps = 0, sweeps = 0;
    const char *why = "";
    CHECK(NativeAdrenoPrepareMount([] { return false; }, [] { return kIOReturnSuccess; },
        [&] { ++sweeps; if (sleeps) orphanPresent = false; },
        [&]() -> const NativeAdrenoStatus * { return orphanPresent ? &oldOrphan : nullptr; },
        [&] { ++sleeps; return true; }, why, orphanBusy) == kIOReturnSuccess);
    CHECK(sleeps == 1 && sweeps == 2 && !orphanBusy);

    /* Context-scoped ownRangeOutstanding & releaseAll across two contexts sharing queue range 0. */
    auto r = std::make_unique<Rig>();
    setupRig(*r);
    NativeAdrenoUserClient a, b;
    CHECK(a.open(NativeAdrenoAbiVersion, &r->vm, &r->submit, &r->ring, 32, 36) == kIOReturnSuccess);
    CHECK(a.setScope(0, kWin0Base, kWinSize) == kIOReturnSuccess);
    CHECK(b.open(NativeAdrenoAbiVersion, &r->vm, &r->submit, &r->ring, 32, 36) == kIOReturnSuccess);
    CHECK(b.setScope(0, kWin1Base, kWinSize) == kIOReturnSuccess);
    const uint64_t ha = allocAndMap(a, kWin0Base);
    (void)submitBo(a, ha, kWin0Base);
    CHECK(a.ownRangeOutstanding() && !b.ownRangeOutstanding());
    CHECK(b.releaseAll(&r->ringClock, 0) == kIOReturnSuccess);
    CHECK(a.cancelJobs());
    r->memptrs[1] = 1;
    CHECK(a.releaseAll(&r->ringClock, 0) == kIOReturnSuccess);

    std::puts("PASS: orphan reclaim on reopen, PrepareMount wait/reap, and context-scoped releaseAll");
}

void testSlumberCxMiscMaskAndRestore()
{
    struct CxRig {
        uint32_t gpuRegs[0x10000]{};
        uint32_t gmuRegs[0x10000]{};
        uint32_t cxMask = 0x12345678u;
        uint32_t cxStatus = 0x00300000u;
        uint32_t cxClears = 0;
        uint32_t cxMaskReads = 0;
        bool line112Enabled = false;
        uint64_t nowNs = 1000000;
        A830Irq irq;
        A830PowerState power;
    };
    auto r = std::make_unique<CxRig>();
    adreno830_status = Adreno830Status{};

    static CxRig *activeRig = nullptr;
    activeRig = r.get();
    static const A830IrqPlatform kPlat = {
        [](uint32_t intid, bool edge, void (*)(void *), void *, uint32_t *rb, uint64_t *router) -> IOReturn {
            if (intid == 112) activeRig->line112Enabled = true;
            if (rb) *rb = edge ? A830IrqReadbackEdge : A830IrqReadbackLevel;
            if (router) *router = 0;
            return kIOReturnSuccess;
        },
        [](uint32_t intid) -> IOReturn {
            if (intid == 112) activeRig->line112Enabled = false;
            return kIOReturnSuccess;
        },
        [](uint32_t intid) -> IOReturn {
            if (intid == 112) activeRig->line112Enabled = true;
            return kIOReturnSuccess;
        },
        [](uint32_t) -> uint64_t { return 0; }
    };

    A830IrqConfig icfg{};
    icfg.gpu = {r.get(),
        [](void *c, uint32_t off) -> uint32_t { return static_cast<CxRig *>(c)->gpuRegs[(off >> 2) & 0xffffu]; },
        [](void *c, uint32_t off, uint32_t v) { static_cast<CxRig *>(c)->gpuRegs[(off >> 2) & 0xffffu] = v; }};
    icfg.cx_misc = {r.get(),
        [](void *c, uint32_t off) -> uint32_t {
            auto *x = static_cast<CxRig *>(c);
            if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_MASK)) { ++x->cxMaskReads; return x->cxMask; }
            if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_STATUS)) return x->cxStatus;
            return 0;
        },
        [](void *c, uint32_t off, uint32_t v) {
            auto *x = static_cast<CxRig *>(c);
            if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_MASK)) x->cxMask = v;
            else if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_CLEAR_CMD)) {
                ++x->cxClears;
                x->cxStatus &= ~v;
            }
        }};
    icfg.platform = &kPlat;
    CHECK(r->irq.start(icfg) == kIOReturnSuccess);
    CHECK(r->irq.attachCxHost(112) == kIOReturnSuccess);
    CHECK(r->cxStatus == 0 && r->cxMask == A8XX_CX_MISC_INT_GPU_CC_IRQ && r->line112Enabled);

    A830PowerIo pio{r.get(),
        [](void *c, uint8_t win, uint32_t off) -> uint32_t {
            auto *x = static_cast<CxRig *>(c);
            if (win == A830PowerWinGpu && off == A830_GPU_REG_BYTE(A8XX_GBIF_HALT_ACK))
                return x->gpuRegs[A8XX_GBIF_HALT & 0xffffu];
            if (win == A830PowerWinCxMisc) {
                if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_MASK)) return x->cxMask;
                if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_STATUS)) return x->cxStatus;
                return 0;
            }
            if (win == A830PowerWinRscc) return A8XX_RSCC_TCS_IDLE;
            if (win == A830PowerWinGmu) {
                if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_RPMH_POWER_STATE))
                    return A830_GMU_RPMH_POWER_STATE_ACTIVE;
                return x->gmuRegs[(off >> 2) & 0xffffu];
            }
            return x->gpuRegs[(off >> 2) & 0xffffu];
        },
        [](void *c, uint8_t win, uint32_t off, uint32_t v) {
            auto *x = static_cast<CxRig *>(c);
            if (win == A830PowerWinCxMisc) {
                if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_0_MASK)) x->cxMask = v;
                else if (off == A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_INT_CLEAR_CMD)) {
                    ++x->cxClears;
                    x->cxStatus &= ~v;
                }
            } else if (win == A830PowerWinGmu) {
                x->gmuRegs[(off >> 2) & 0xffffu] = v;
            } else if (win == A830PowerWinGpu) {
                x->gpuRegs[(off >> 2) & 0xffffu] = v;
            }
        },
        [](void *) {}};
    A830PowerEnv env{r.get(),
        [](void *c) { return static_cast<CxRig *>(c)->nowNs; },
        [](void *c, uint32_t us) { static_cast<CxRig *>(c)->nowNs += uint64_t(us) * 1000; },
        [](void *c, uint32_t us) { static_cast<CxRig *>(c)->nowNs += uint64_t(us) * 1000; },
        [](void *) {}, [](void *) {}, [](void *, uint64_t) {}, [](void *) {},
        [](void *, void (*)(void *), void *) -> IOReturn { return kIOReturnSuccess; },
        [](void *c, const void *, bool (*ready)(void *), void *a, uint64_t deadline) {
            auto *x = static_cast<CxRig *>(c);
            if (!ready(a) && deadline > x->nowNs) x->nowNs = deadline;
        },
        [](void *, const void *) {}};
    A830PowerOps pops{};
    pops.context = r.get();
    pops.cxPowerOn = [](void *) -> IOReturn { return kIOReturnSuccess; };
    pops.cxPowerOff = [](void *, uint32_t *w) -> IOReturn { *w = Sm8750GpuOffCxStillOn; return kIOReturnSuccess; };
    pops.smmuRestore = [](void *) -> IOReturn { return kIOReturnSuccess; };
    pops.cxTimerSeed = [](void *) {};
    pops.gmuStart = [](void *, const A830GmuStartArgs *, uint16_t *) -> IOReturn { return kIOReturnSuccess; };
    pops.rsccSleep = [](void *) -> IOReturn { return kIOReturnSuccess; };
    pops.oobSet = [](void *) -> IOReturn { return kIOReturnSuccess; };
    pops.oobClear = [](void *) {};
    pops.hfiSend = [](void *, uint8_t, const uint32_t *, uint8_t) -> IOReturn { return kIOReturnSuccess; };
    pops.cpStart = [](void *, uint32_t, uint16_t *) -> IOReturn { return kIOReturnSuccess; };
    pops.secureResume = [](void *, uint16_t *) -> IOReturn { return kIOReturnSuccess; };
    pops.irqEnable = [](void *c, uint32_t lines, bool enable) {
        auto *x = static_cast<CxRig *>(c);
        if (lines & A830PowerIrqGpu) {
            if (enable) x->irq.restore();
            else x->irq.quiesce(true);
        }
        if (lines & A830PowerIrqCxHost) {
            if (enable) x->irq.cxGuard().resume();
            else x->irq.cxGuard().suspend();
        }
    };
    pops.lastSubmitted = [](void *) -> uint32_t { return 10; };
    pops.retired = [](void *) -> uint32_t { return 10; };

    A830PowerConfig pcfg{};
    pcfg.slumber = A830SlumberFull;
    pcfg.idleMs = 250;
    CHECK(r->power.init(pcfg, pio, env, pops) == kIOReturnSuccess);
    r->power.start(2, 2);

    /* Advance past idleMs to enter slumber: CX_MISC_INT_0_MASK must be masked to 0 (not 0xffffffff). */
    r->power.tick(r->nowNs);
    r->nowNs += 300ull * 1000000ull;
    r->power.tick(r->nowNs);
    CHECK(r->power.phase() == A830PowerSlumber);
    CHECK(r->cxMask == 0u && !r->line112Enabled && !r->irq.cxGuard().off());

    /* Simulate pending non-GPU_CC CX_MISC status bits while asleep; wake must clear them, restore bit31 only,
     * and read back CX_MISC_INT_0_MASK to flush the posted write before re-enabling INTID 112. */
    const uint32_t readsBeforeWake = r->cxMaskReads;
    r->cxStatus = 0x00300000u;
    CHECK(r->power.acquire() == kIOReturnSuccess);
    CHECK(r->power.phase() == A830PowerActive);
    CHECK(r->cxStatus == 0u && r->cxMask == A8XX_CX_MISC_INT_GPU_CC_IRQ && r->line112Enabled);
    CHECK(r->cxMaskReads > readsBeforeWake);
    r->power.release();

    /* Also verify storm-tripped cxGuard is rearmed with bit31 restored and read-back flushed on restore(). */
    r->irq.cxGuard().trip();
    CHECK(r->irq.cxGuard().off() && r->cxMask == 0u && !r->line112Enabled);
    const uint32_t readsBeforeRearm = r->cxMaskReads;
    r->cxStatus = 0x00300000u;
    CHECK(r->irq.restore() == kIOReturnSuccess);
    CHECK(!r->irq.cxGuard().off() && r->cxStatus == 0u && r->cxMask == A8XX_CX_MISC_INT_GPU_CC_IRQ && r->line112Enabled);
    CHECK(r->cxMaskReads > readsBeforeRearm);
    activeRig = nullptr;
    std::puts("PASS: slumber masks CX_MISC_INT_0_MASK to 0 and wake restores GPU_CC bit31 only");
}

} // namespace

int main()
{
    testCulpritKeepsItsConnection();
    testRecoveringWaiterWakeup();
    testPlanUnavailable();
    testRepeatedHangsRecoverAndOnlyStepFailureLoses();
    testOrphanReclaimMountAndContextScopedClose();
    testSlumberCxMiscMaskAndRestore();
    a830HostShutdown();
    return 0;
}
