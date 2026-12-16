// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for GPU submit pipelining, contiguous physical segment walks, and DCVS AB voting:
// 1. Non-WindowServer multi-job pipelining in NativeAdrenoSubmit (per-client 4-job cap,
//    WindowServer reserved 12-slot shared floor, zero-in-flight guarantee, replay/culprit).
// 2. Contiguous getPhysicalSegment() stepping in NativeAdrenoMemory (allocateBacking,
//    allocateParts, importTask, importDevice) and tier-range overlap denial.
// 3. A830Dcvs AB bandwidth voting (bw-change voting at same level/bus, non-zero AB floor
//    on wake/touch/fixed boost when busy==0, AB=0 release only when truly idle).
#include "XnuMemoryFixture.h"
#include "A830PowerFakes.h"
#include "A830GpuTier.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPoolBypass.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoVm.h"
#include "erhai/ErhaiGpuInputs.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define SMMU_BYTES 0x40000
#define CB 0x22000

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
    ++fixture.cache_calls;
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
    if (!physical || !bytes || ((physical | bytes) & 4095) || op > NativeAdrenoInvalidate) std::abort();
    ++fixture.physical_calls;
    fixture.physical_bytes += bytes;
    return kIOReturnSuccess;
}

namespace {

uint32_t smmuMmio[SMMU_BYTES / 4];
struct { unsigned calls; } smmuMf;
ArmSmmu4KIo smmuIo;
ArmSmmu4KStreamState smmuStreams;
ArmSmmu4KStream smmuRoutes[2] = {{2, 0}, {4, 1}};
ArmSmmu4KStreamResult smmuRouteResult;
ArmSmmu4KContextConfig smmuCtx;
ArmSmmu4KContextImage smmuImg;

int smmuRead32(void *c, size_t at, uint32_t *v)
{
    CHECK(c == &smmuMf && at % 4 == 0 && at <= SMMU_BYTES - 4);
    ++smmuMf.calls;
    *v = smmuMmio[at / 4];
    return 0;
}
int smmuRead64(void *c, size_t at, uint64_t *v)
{
    CHECK(c == &smmuMf && at % 8 == 0 && at <= SMMU_BYTES - 8);
    ++smmuMf.calls;
    std::memcpy(v, smmuMmio + at / 4, 8);
    return 0;
}
int smmuWrite32(void *c, size_t at, uint32_t v)
{
    CHECK(c == &smmuMf && at % 4 == 0 && at <= SMMU_BYTES - 4);
    ++smmuMf.calls;
    smmuMmio[at / 4] = v;
    return 0;
}
int smmuWrite64(void *c, size_t at, uint64_t v)
{
    CHECK(c == &smmuMf && at % 8 == 0 && at <= SMMU_BYTES - 8);
    ++smmuMf.calls;
    std::memcpy(smmuMmio + at / 4, &v, 8);
    return 0;
}
int smmuBarrier(void *c)
{
    CHECK(c == &smmuMf);
    ++smmuMf.calls;
    return 0;
}

struct CpPeer {
    std::vector<uint32_t> regs;
    CpPeer() : regs(0x10000, 0) {}
} cp;

uint64_t cpClockUs = 0;
int cpWrite(void *c, uint32_t reg, uint32_t v) { CHECK(c == &cp && reg < cp.regs.size()); cp.regs[reg] = v; return 0; }
int cpRead(void *c, uint32_t reg, uint32_t *v) { CHECK(c == &cp && v && reg < cp.regs.size()); *v = cp.regs[reg]; return 0; }
int cpBarrier(void *c) { CHECK(c == &cp); return 0; }
int cpPublish(void *c, const volatile uint32_t *, size_t) { CHECK(c == &cp); return 0; }
int cpAcquire(void *c, volatile uint32_t *, size_t) { CHECK(c == &cp); return 0; }
uint64_t cpNow(void *c) { CHECK(c == &cp); return cpClockUs; }
int cpIdle(void *c) { CHECK(c == &cp); cpClockUs += 1000; return 0; }

uint32_t ringMem[8192], fenceMem[1024];
uint32_t replayStore[NativeAdrenoSubmitReplayStoreWords];
NativeAdrenoRingIo ringIo{&cp, cpWrite, cpRead, cpBarrier, nullptr, nullptr, nullptr};
NativeAdrenoRingCache ringCache{&cp, cpPublish, cpAcquire};
NativeAdrenoRingClock ringClock{&cp, cpNow, cpIdle};

struct SubmitRig {
    NativeAdrenoMemory tables, object;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility vis{};
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    uint64_t handle = 0;
};

void initRig(SubmitRig &r)
{
    fixture = MemoryFixture{};
    std::memset(smmuMmio, 0, sizeof(smmuMmio));
    smmuMf = {};
    smmuStreams = {};
    smmuIo = {&smmuMf, SMMU_BYTES, smmuRead32, smmuRead64, smmuWrite32, smmuWrite64, smmuBarrier};
    smmuMmio[0x20 / 4] = (1u << 30) | (1u << 27) | (4u << 9) | 8;
    smmuMmio[0x24 / 4] = 0x40000010;
    smmuMmio[0x28 / 4] = 0x1433;
    smmuMmio[0] = 0x436;
    for (unsigned i = 0; i < 8; ++i) smmuMmio[(0xc00 + 4 * i) / 4] = 0x20000;
    smmuMmio[0x800 / 4] = (1u << 31) | 9;
    smmuMmio[0xc00 / 4] = 3;
    cp = CpPeer{};
    cpClockUs = 0;
    std::memset(ringMem, 0, sizeof(ringMem));
    std::memset(fenceMem, 0, sizeof(fenceMem));
    std::memset(replayStore, 0, sizeof(replayStore));

    CHECK(r.tables.allocate(32 * 4096, 40, true, 32 * 4096) == kIOReturnSuccess);
    CHECK(NativeAdrenoPrepareSmmuMemory(&r.tables, 32, 40, 0x800000, 65536, 0, 16, &r.arena, &r.state, &r.vis) == kIOReturnSuccess);
    smmuCtx = ArmSmmu4KContextConfig{};
    smmuCtx.lower = &r.arena.config;
    smmuCtx.lower_tables = &r.state.tables;
    smmuCtx.id0 = smmuMmio[0x20 / 4];
    smmuCtx.id2 = smmuMmio[0x28 / 4];
    smmuCtx.asid = 1;
    smmuCtx.coherent_walk = 1;
    smmuCtx.continue_after_fault = 1;
    ArmSmmu4KContextConfig actual = smmuCtx;
    CHECK(ArmSmmu4KEncodeContext(&actual, &smmuImg) == ArmSmmu4KSuccess);
    smmuMmio[0x1008 / 4] = smmuImg.cbar;
    smmuMmio[0x1808 / 4] = smmuImg.cba2r;
    smmuMmio[CB / 4] = smmuImg.sctlr;
    smmuMmio[(CB + 0x10) / 4] = smmuImg.tcr2;
    smmuMmio[(CB + 0x30) / 4] = smmuImg.tcr;
    std::memcpy(smmuMmio + (CB + 0x20) / 4, &smmuImg.ttbr0, 8);
    std::memcpy(smmuMmio + (CB + 0x28) / 4, &smmuImg.ttbr1, 8);
    smmuMmio[(CB + 0x38) / 4] = smmuImg.mair0;
    CHECK(ArmSmmu4KAttachStreams(&smmuIo, &smmuStreams, smmuRoutes, 2, 2, &smmuCtx, &smmuRouteResult) == ArmSmmu4KSuccess);
    NativeAdrenoVmRegion lower = {&r.tables, &r.arena, &r.state};
    CHECK(r.vm.attach(&smmuIo, &smmuCtx, &smmuStreams, &lower, nullptr, 32, 1000) == kIOReturnSuccess);
    r.vm.setFenceSource(&fenceMem[1]);
    CHECK(r.object.allocate(8192, 40, false, 8192) == kIOReturnSuccess);
    CHECK(r.object.makeWriteCombined() == kIOReturnSuccess);
    CHECK(r.vm.map(&r.object, 0, 0x800000, 3, 0, 2, &r.handle) == kIOReturnSuccess);
    CHECK(r.ring.attach(&ringIo, &ringCache, ringMem, sizeof(ringMem), 0x100000, fenceMem, sizeof(fenceMem), 0x108000) == kIOReturnSuccess);
    CHECK(r.submit.attach(&r.vm, &r.ring) == kIOReturnSuccess);
    CHECK(r.submit.attachReplayStore(replayStore, NativeAdrenoSubmitReplayStoreWords) == kIOReturnSuccess);
}

void completeTo(uint32_t fence)
{
    fenceMem[1] = fence;
    fenceMem[0] = cp.regs[0x0807];
}

void testNonWsPipeliningAndWsIsolation()
{
    SubmitRig r;
    initRig(r);
    NativeAdrenoSubmitBuffer buf{r.handle, 0x800000, 256};

    // 1. Single non-WS range (range 1) can pipeline up to 4 concurrent jobs; 5th returns Busy.
    uint32_t f[6] = {};
    for (unsigned i = 0; i < NativeAdrenoSubmitClientMaxInFlight; ++i) {
        CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues + (i % 8), &f[i], nullptr, 101) == kIOReturnSuccess);
        CHECK(f[i] == i + 1);
    }
    CHECK(r.submit.outstanding() == 4);
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &f[4], nullptr, 101) == kIOReturnBusy);

    // 2. Retiring the 1st job frees jobs_[1] while 3 jobs remain in client-shared slots;
    //    range 1 can submit 1 more (back to 4), and the next returns Busy (cap enforced even with jobs_[1] reused).
    completeTo(f[0]);
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &f[4], nullptr, 101) == kIOReturnSuccess);
    CHECK(r.submit.outstanding() == 4);
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &f[5], nullptr, 101) == kIOReturnBusy);

    // 3. Saturate all 9 client-shared slots across ranges 1..3 (each at 4 in flight = 1 reserved + 3 client-shared).
    for (uint32_t range = 2; range <= 3; ++range) {
        for (unsigned j = 0; j < NativeAdrenoSubmitClientMaxInFlight; ++j) {
            uint32_t fence = 0;
            CHECK(r.submit.submit(&buf, 1, range * NativeAdrenoSubmitRangeQueues, &fence, nullptr, 100 + range) == kIOReturnSuccess);
        }
    }
    CHECK(r.submit.outstanding() == 12);

    // 4. Even with client-shared pool 100% full, range 4 (0 in flight) STILL gets its own reserved slot,
    //    and its 2nd job returns Busy (safe because range 4 already has work in flight).
    uint32_t f4 = 0, f4b = 0;
    CHECK(r.submit.submit(&buf, 1, 4 * NativeAdrenoSubmitRangeQueues, &f4, nullptr, 104) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 4 * NativeAdrenoSubmitRangeQueues, &f4b, nullptr, 104) == kIOReturnBusy);

    // 5. WindowServer (range 0) can NEVER be starved by apps: all 1 + 12 = 13 WS slots succeed!
    uint32_t wsLast = 0;
    for (uint32_t n = 0; n < 1 + NativeAdrenoSubmitSharedJobs; ++n) {
        CHECK(r.submit.submit(&buf, 1, n % NativeAdrenoSubmitRangeQueues, &wsLast, nullptr, 50) == kIOReturnSuccess);
    }
    uint32_t wsExtra = 0;
    CHECK(r.submit.submit(&buf, 1, 0, &wsExtra, nullptr, 50) == kIOReturnBusy);

    completeTo(wsLast);
    CHECK(r.submit.waitAll(&ringClock, 1000) == kIOReturnSuccess && r.submit.outstanding() == 0);

    // 6. Replay & culprit accounting when a non-WS client has multiple jobs in flight.
    uint32_t c1 = 0, c2 = 0, c3 = 0, ws1 = 0;
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &c1, nullptr, 202) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &c2, nullptr, 202) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &c3, nullptr, 202) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 0, &ws1, nullptr, 50) == kIOReturnSuccess);

    NativeAdrenoRangeMask ranges = 0;
    uint32_t oldest = 0;
    CHECK(r.submit.halt(&ranges, &oldest) == kIOReturnSuccess);
    CHECK(ranges == (NativeAdrenoRangeBit(2) | NativeAdrenoRangeBit(0)));
    CHECK(oldest == 2);

    NativeAdrenoSubmitPlan plan{};
    CHECK(r.submit.plan(true, &plan) == kIOReturnSuccess);
    CHECK(plan.mode == NativeAdrenoSubmitPlanReplay);
    CHECK(plan.culprit_range == 2 && plan.culprit_fence == c1 && plan.culprit_context == 202);
    CHECK(plan.restart == c1 && plan.failed == 1 && plan.replay_jobs == 3);
    CHECK(plan.replay_count[2] == 2 && plan.replay_count[0] == 1);

    uint32_t last = 0;
    CHECK(r.ring.recover(&last, &plan.restart) == kIOReturnSuccess);
    uint32_t replayed = 0;
    CHECK(r.submit.replay(&replayed) == kIOReturnSuccess && replayed == 3);
    r.submit.resume();

    // 7. Context cancellation across multiple in-flight jobs of the same non-WS client turns all into CP_NOP.
    CHECK(r.submit.cancelContext(202));
    CHECK(r.submit.halt(&ranges, &oldest) == kIOReturnSuccess);
    NativeAdrenoSubmitPlan plan2{};
    CHECK(r.submit.plan(false, &plan2) == kIOReturnSuccess);
    CHECK(plan2.mode == NativeAdrenoSubmitPlanReplay && plan2.failed == 2 && plan2.replay_jobs == 1);
    CHECK(plan2.replay_count[2] == 0 && plan2.replay_count[0] == 1);
    CHECK(r.ring.recover(&last, &plan2.restart) == kIOReturnSuccess);
    replayed = 0;
    CHECK(r.submit.replay(&replayed) == kIOReturnSuccess && replayed == 1);
    r.submit.resume();

    completeTo(ws1);
    CHECK(r.submit.waitAll(&ringClock, 1000) == kIOReturnSuccess && r.submit.outstanding() == 0);
    CHECK(r.submit.detach() == kIOReturnSuccess);
}

void testContiguousPhysicalSegmentStepping()
{
    // 1. allocateBacking: Contiguous 64 KiB (16 pages) -> 1 getPhysicalSegment call, 1 span.
    {
        fixture = MemoryFixture{};
        fixture.mode = Contiguous;
        const uint64_t lookupBefore = native_adreno_p0b_lookup[1][1];
        NativeAdrenoMemory m;
        CHECK(m.allocate(65536, 40, true, 65536) == kIOReturnSuccess);
        CHECK(m.spanCount() == 1 && m.spans()[0].offset == 0 && m.spans()[0].bytes == 65536);
        CHECK(fixture.segment_calls == 1);
        CHECK(native_adreno_p0b_lookup[1][1] == lookupBefore + 1);
        CHECK(m.release() == kIOReturnSuccess);
    }

    // 2. allocateBacking: Paired 64 KiB -> 8 calls (8 KiB each), 8 spans; Scattered -> 16 calls, 16 spans.
    {
        fixture = MemoryFixture{};
        fixture.mode = Paired;
        NativeAdrenoMemory m;
        CHECK(m.allocate(65536, 40, false, 65536) == kIOReturnSuccess);
        CHECK(m.spanCount() == 8 && fixture.segment_calls == 8);
        for (size_t i = 0; i < 8; ++i) CHECK(m.spans()[i].offset == i * 8192 && m.spans()[i].bytes == 8192);
        CHECK(m.release() == kIOReturnSuccess);

        fixture = MemoryFixture{};
        fixture.mode = Scattered;
        NativeAdrenoMemory m2;
        CHECK(m2.allocate(65536, 40, false, 65536) == kIOReturnSuccess);
        CHECK(m2.spanCount() == 16 && fixture.segment_calls == 16);
        CHECK(m2.release() == kIOReturnSuccess);
    }

    // 3. allocateParts: 2 MiB contiguous across 4 parts -> 4 getPhysicalSegment calls (not 512!).
    {
        fixture = MemoryFixture{};
        fixture.mode = Contiguous;
        native_adreno_wire_workers = 3;
        const uint64_t lookupBefore = native_adreno_p0b_lookup[0][1];
        NativeAdrenoMemory m;
        CHECK(m.allocateUser(2u << 20, 40, 2u << 20, true) == kIOReturnSuccess);
        CHECK(m.partCount() == 4);
        CHECK(fixture.segment_calls == 4);
        CHECK(native_adreno_p0b_lookup[0][1] == lookupBefore + 4);
        size_t total = 0;
        for (size_t i = 0; i < m.spanCount(); ++i) total += m.spans()[i].bytes;
        CHECK(total == (2u << 20));
        CHECK(m.release() == kIOReturnSuccess);
        native_adreno_wire_workers = 0;
    }

    // 4. importDevice and importTask: multi-page contiguous segments step by contiguous length.
    {
        // 4a. importDevice: 64 KiB single contiguous segment -> 1 getPhysicalSegment call, 1 span.
        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(
            0x100000, 65536, kIODirectionInOut | kIOMemoryMapperNone, reinterpret_cast<void *>(0x22));
        CHECK(desc != nullptr);
        NativeAdrenoMemory m;
        CHECK(m.importDevice(desc, 0, 65536) == kIOReturnSuccess);
        CHECK(m.spanCount() == 1 && m.spans()[0].offset == 0 && m.spans()[0].bytes == 65536);
        CHECK(fixture.segment_calls == 1);
        CHECK(m.release() == kIOReturnSuccess);
        desc->release();

        // 4b. importDevice: 64 KiB in 16 KiB contiguous chunks -> 4 calls, coalesced to 1 span.
        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        fixture.import_segment_bytes = 16384;
        desc = IOMemoryDescriptor::withAddressRange(
            0x200000, 65536, kIODirectionInOut | kIOMemoryMapperNone, reinterpret_cast<void *>(0x22));
        CHECK(desc != nullptr);
        NativeAdrenoMemory mChunks;
        CHECK(mChunks.importDevice(desc, 0, 65536) == kIOReturnSuccess);
        CHECK(mChunks.spanCount() == 1 && mChunks.spans()[0].bytes == 65536);
        CHECK(fixture.segment_calls == 4);
        CHECK(mChunks.release() == kIOReturnSuccess);
        desc->release();

        // 4c. importTask: 64 KiB single contiguous segment -> 1 call, 1 span; 16 KiB chunks -> 4 calls.
        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        NativeAdrenoMemory t1;
        CHECK(t1.importTask(reinterpret_cast<void *>(0x33), 0x300000, 65536, 40, 65536) == kIOReturnSuccess);
        CHECK(t1.spanCount() == 1 && t1.spans()[0].offset == 0 && t1.spans()[0].bytes == 65536);
        CHECK(fixture.segment_calls == 1);
        CHECK(t1.release() == kIOReturnSuccess);

        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        fixture.import_segment_bytes = 16384;
        NativeAdrenoMemory t2;
        CHECK(t2.importTask(reinterpret_cast<void *>(0x33), 0x400000, 65536, 40, 65536) == kIOReturnSuccess);
        CHECK(t2.spanCount() == 1 && t2.spans()[0].bytes == 65536);
        CHECK(fixture.segment_calls == 4);
        CHECK(t2.release() == kIOReturnSuccess);
    }

    // 5. tierOwnsRange() overlap-denial on multi-page contiguous runs (page 0 outside GPU tier,
    //    page 4 inside GPU tier) AND alignment check before tier denial.
    {
        constexpr uint64_t kTierBase = 0x890000000ull;
        constexpr uint64_t kTierSize = 4u << 20;   // 4 MiB (2 slabs inside Region1 [0x880000000, 0x8c0000000))
        uint8_t prop[sm8750xram::kMaxRuns * sm8750xram::kRecordBytes] = {};
        for (unsigned b = 0; b < 8; ++b) {
            prop[b] = uint8_t(kTierBase >> (8 * b));
            prop[8 + b] = uint8_t(kTierSize >> (8 * b));
        }
        prop[16] = sm8750xram::Region1;
        prop[20] = sm8750xram::UseGpu;
        CHECK(NativeAdrenoMemory::configureTier(1, prop, sizeof(prop), 0x8c0004000ull, 0x33fe00000ull) == a830tier::Parse::ok);
        NativeAdrenoMemory::qualifyTier(36, true, false, [](uint64_t, unsigned, void *) { return true; }, nullptr, nullptr);
        CHECK(NativeAdrenoMemory::tierStats().free_bytes == kTierSize);

        // 5a. 64 KiB contiguous segment starting 16 KiB below kTierBase: page 0 is outside tier,
        //     pages 4..15 overlap tier -> BOTH importTask and importDevice MUST deny and count ImportDenied.
        const uint64_t denied0 = NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied];
        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        fixture.import_physical_override = kTierBase - 16384;
        NativeAdrenoMemory badTask;
        CHECK(badTask.importTask(reinterpret_cast<void *>(0x44), 0x500000, 65536, 40, 65536) == kIOReturnUnsupported);
        CHECK(fixture.segment_calls == 1);
        CHECK(NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied] == denied0 + 1);

        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        fixture.import_physical_override = kTierBase - 16384;
        IOMemoryDescriptor *overlapDesc = IOMemoryDescriptor::withAddressRange(
            0x600000, 65536, kIODirectionInOut | kIOMemoryMapperNone, reinterpret_cast<void *>(0x44));
        CHECK(overlapDesc != nullptr);
        NativeAdrenoMemory badDev;
        CHECK(badDev.importDevice(overlapDesc, 0, 65536) == kIOReturnUnsupported);
        CHECK(fixture.segment_calls == 1);
        CHECK(NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied] == denied0 + 2);
        overlapDesc->release();

        // 5b. Unaligned physical address inside tier must fail as bad segment WITHOUT incrementing ImportDenied.
        fixture = MemoryFixture{};
        fixture.import_contiguous = true;
        fixture.import_physical_override = kTierBase;
        fixture.import_unaligned_physical = true;
        NativeAdrenoMemory unalignedTask;
        CHECK(unalignedTask.importTask(reinterpret_cast<void *>(0x44), 0x700000, 16384, 40, 16384) == kIOReturnUnsupported);
        CHECK(NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied] == denied0 + 2);

        IOMemoryDescriptor *unalignedDesc = IOMemoryDescriptor::withAddressRange(
            0x800000, 16384, kIODirectionInOut | kIOMemoryMapperNone, reinterpret_cast<void *>(0x44));
        CHECK(unalignedDesc != nullptr);
        NativeAdrenoMemory unalignedDev;
        CHECK(unalignedDev.importDevice(unalignedDesc, 0, 16384) == kIOReturnUnsupported);
        CHECK(NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied] == denied0 + 2);
        unalignedDesc->release();

        // Deactivate tier cleanly for subsequent tests.
        uint8_t emptyProp[sm8750xram::kMaxRuns * sm8750xram::kRecordBytes] = {};
        (void)NativeAdrenoMemory::configureTier(1, emptyProp, sizeof(emptyProp), 0x8c0004000ull, 0x33fe00000ull);
        CHECK(NativeAdrenoMemory::tierStats().free_bytes == 0);
    }

    // 6. HighPhysical / ShortSegment / UnalignedPhysical / ZeroPhysical still rejected cleanly.
    for (SegmentMode bad : {ZeroPhysical, UnalignedPhysical, ShortSegment, HighPhysical}) {
        fixture = MemoryFixture{};
        fixture.mode = bad;
        NativeAdrenoMemory m;
        CHECK(m.allocate(16384, 32, false, 16384) == kIOReturnUnsupported);
        CHECK(!m.backed() && fixture.live.empty());
    }
}

static const Adreno830Level kBin2Levels[] = SM8750_GPU_BIN2_LEVELS;
static uint32_t tsensFake(void *, uint32_t) { return 450u | (1u << 21); }

struct VoteRecord {
    uint8_t level;
    uint32_t bw;
};
std::vector<VoteRecord> gVotes;

IOReturn recordingPerfVote(void *c, uint8_t level, uint32_t bw)
{
    gVotes.push_back({level, bw});
    return gDcvsOps.perfVote(c, level, bw);
}

void testDcvsAbVoting()
{
    constexpr uint64_t Ms = 1000000ull;
    const uint32_t topKbps = kDdr[11];

    // 1. Fixed mode start with abVote=true: must NOT vote AB=0 MB/s with ab_valid=1.
    {
        resetAll();
        gVotes.clear();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        gQueuePower = &power;
        CHECK(power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &power) == kIOReturnSuccess);
        power.start(2, 2);
        A830DcvsTable table = {kBin2Levels, uint8_t(SM8750_GPU_BIN2_COUNT), kDdr, 12};
        Sm8750TsensIo sensors = {nullptr, tsensFake};
        A830DcvsOps ops = gDcvsOps;
        ops.perfVote = recordingPerfVote;
        A830DcvsConfig cfg;
        cfg.governor = false;
        cfg.fixedLevel = 4;
        cfg.acd = true;
        cfg.abVote = true;
        cfg.initialLevel = 2;
        cfg.initialBus = 2;
        CHECK(dcvs.init(cfg, table, gIo, gPowerEnv, ops, &power, &recovery, &sensors) == kIOReturnSuccess);
        CHECK(dcvs.start() == kIOReturnSuccess);
        CHECK(gVotes.size() == 1);
        CHECK(gVotes[0].level == 4);
        CHECK((gVotes[0].bw & 0x100u) != 0);       // ab_valid = 1
        CHECK((gVotes[0].bw >> 16) > 0u);          // non-zero AB floor, never 0 MB/s!
    }

    // 2. Governor mode with abVote=true:
    //    - Idle releases AB to 0 (ab_valid=1, ab=0), then stops voting while unchanged.
    //    - Wake boost from idle (lastBusyPermille_ == 0) votes NON-ZERO AB floor!
    //    - Changing busyPermille at the SAME (level, bus) emits a new vote with updated quantized AB!
    //    - Unchanged (level, bus, bw) short-circuits cleanly!
    {
        resetAll();
        gVotes.clear();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        gQueuePower = &power;
        CHECK(power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &power) == kIOReturnSuccess);
        power.start(1, 2);
        A830DcvsTable table = {kBin2Levels, uint8_t(SM8750_GPU_BIN2_COUNT), kDdr, 12};
        Sm8750TsensIo sensors = {nullptr, tsensFake};
        A830DcvsOps ops = gDcvsOps;
        ops.perfVote = recordingPerfVote;
        A830DcvsConfig cfg;
        cfg.governor = true;
        cfg.acd = true;
        cfg.abVote = true;
        cfg.initialLevel = 1;
        cfg.initialBus = 2;
        cfg.sustainKhz = 0;
        CHECK(dcvs.init(cfg, table, gIo, gPowerEnv, ops, &power, &recovery, &sensors) == kIOReturnSuccess);
        CHECK(dcvs.start() == kIOReturnSuccess);

        // Prime sample and go idle (> 64 ms without submits).
        dcvs.serviceTick(gEnv.now);
        gEnv.now += 80 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.isIdle() && dcvs.level() == 1 && dcvs.bus() == 2);
        CHECK(!gVotes.empty());
        const uint32_t idleBw = gVotes.back().bw;
        CHECK((idleBw & 0xffu) == 2u);
        CHECK((idleBw & 0x100u) != 0);
        CHECK((idleBw >> 16) == 0u);  // truly idle at floor -> AB=0 release

        // Repeated idle tick with same (level=1, bus=1, bw=idleBw) must NOT re-vote.
        const size_t idleCount = gVotes.size();
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == idleCount);

        // Touch boost while idle_ == true and lastBusyPermille_ == 0 -> must vote non-zero AB floor!
        dcvs.noteInput();
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == idleCount + 1);
        const VoteRecord touchVote = gVotes.back();
        CHECK(touchVote.level == dcvs.levelAtLeast(cfg.touchBoostKhz));
        CHECK((touchVote.bw & 0x100u) != 0);
        CHECK((touchVote.bw >> 16) > 0u);
        const uint32_t expectedTouchAb = A830Dcvs::abQuantize(
            uint32_t(uint64_t(kDdr[touchVote.bw & 0xffu]) * A830_DDR_CHANNELS * cfg.targetBusyPermille / 1000),
            topKbps) | (touchVote.bw & 0xffu);
        CHECK(touchVote.bw == expectedTouchAb);

        // Return to idle after touch hold expires.
        gEnv.now += 400 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.isIdle() && dcvs.level() == 1);
        CHECK((gVotes.back().bw >> 16) == 0u);

        // Wake boost on submission after idle (lastBusyPermille_ == 0) -> non-zero AB floor!
        gOps.lastSubmitted = 1;
        dcvs.noteSubmit();
        const size_t beforeWake = gVotes.size();
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == beforeWake + 1);
        const VoteRecord wakeVote = gVotes.back();
        CHECK(!dcvs.isIdle());
        CHECK(wakeVote.level == dcvs.levelAtLeast(cfg.wakeBoostKhz));
        CHECK((wakeVote.bw & 0x100u) != 0);
        CHECK((wakeVote.bw >> 16) > 0u);

        // At the SAME (level, bus) held by touch boost (300 ms), stepping AB DOWN from 750‰ to 25% takes
        // cfg.downWindows (4) sustained low windows, while stepping AB UP from 25% to 65% (750‰) is immediate!
        dcvs.noteInput();
        dcvs.serviceTick(gEnv.now);
        const uint8_t heldLevel = dcvs.level();
        const uint8_t heldBus = dcvs.bus();
        uint64_t ticks = 0;
        const size_t beforeDown = gVotes.size();
        for (uint16_t w = 0; w < cfg.downWindows; ++w) {
            gOps.lastSubmitted = 2 + w;
            dcvs.noteSubmit();
            gEnv.now += 16 * Ms;
            ticks += 76800ull;  // 25% busy = 4 ms of 19.2 MHz XO ticks
            gHw.busyTicks = ticks;
            dcvs.serviceTick(gEnv.now);
            CHECK(dcvs.level() == heldLevel && dcvs.bus() == heldBus);
            CHECK(gVotes.size() == (w + 1u < cfg.downWindows ? beforeDown : beforeDown + 1u));
        }
        const uint32_t bw25 = gVotes.back().bw;
        CHECK((bw25 & 0x100u) != 0 && (bw25 >> 16) > 0u && bw25 != wakeVote.bw);

        // Next window: 16 ms, 65% busy = 10.4 ms of 19.2 MHz XO ticks (+199680 ticks) -> immediate step UP!
        gOps.lastSubmitted = 10;
        dcvs.noteSubmit();
        gEnv.now += 16 * Ms;
        ticks += 199680ull;
        gHw.busyTicks = ticks;
        const size_t beforeW2 = gVotes.size();
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level() == heldLevel && dcvs.bus() == heldBus);
        CHECK(gVotes.size() == beforeW2 + 1);
        const uint32_t bw65 = gVotes.back().bw;
        CHECK((bw65 & 0x100u) != 0 && (bw65 >> 16) > (bw25 >> 16));

        // Next window: 16 ms, jittering within the 750-permille bucket (690‰) -> NO redundant jitter vote!
        gOps.lastSubmitted = 11;
        dcvs.noteSubmit();
        gEnv.now += 16 * Ms;
        ticks += uint64_t(16 * 19200) * 690 / 1000;
        gHw.busyTicks = ticks;
        const size_t beforeW3 = gVotes.size();
        dcvs.serviceTick(gEnv.now);
        CHECK(dcvs.level() == heldLevel && dcvs.bus() == heldBus);
        CHECK(gVotes.size() == beforeW3);

        // Wait for touch boost to expire before verifying inputActive() monotonicity below.
        gEnv.now += cfg.touchHoldMs * Ms;

        // Input-active tracking reflects touchHoldMs accurately and never clobbers backwards
        // when serviceTick() runs sampleTouch() with a timestamp earlier than a concurrent noteInput().
        CHECK(!dcvs.inputActive());
        const uint64_t tickNow = gEnv.now;
        gEnv.now = tickNow + 50 * Ms;
        dcvs.noteInput();
        CHECK(dcvs.inputActive());
        dcvs.serviceTick(tickNow);   // sampleTouch(tickNow) must not overwrite newer touchUntilAtomic_
        gEnv.now = tickNow + cfg.touchHoldMs * Ms + 10 * Ms;
        CHECK(dcvs.inputActive());
        gEnv.now = tickNow + 50 * Ms + cfg.touchHoldMs * Ms;
        CHECK(!dcvs.inputActive());
    }

    // 3. Recovery and IFPC cycle at unchanged (level_, bus_): GMU restarts without prior AB vote,
    //    so A830Dcvs::serviceTick() must reset bw_ and re-vote AB even when (level_, bus_) is unchanged.
    {
        resetAll();
        gVotes.clear();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        gQueuePower = &power;
        CHECK(power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &power) == kIOReturnSuccess);
        const uint8_t fixBus = kBin2Levels[3].bus;
        power.start(4, fixBus);
        A830DcvsTable table = {kBin2Levels, uint8_t(SM8750_GPU_BIN2_COUNT), kDdr, 12};
        Sm8750TsensIo sensors = {nullptr, tsensFake};
        A830DcvsOps ops = gDcvsOps;
        ops.perfVote = recordingPerfVote;
        A830DcvsConfig cfg;
        cfg.governor = false;
        cfg.fixedLevel = 4;
        cfg.acd = true;
        cfg.abVote = true;
        cfg.initialLevel = 4;
        cfg.initialBus = fixBus;
        CHECK(dcvs.init(cfg, table, gIo, gPowerEnv, ops, &power, &recovery, &sensors) == kIOReturnSuccess);
        CHECK(dcvs.start() == kIOReturnSuccess);
        CHECK(gVotes.size() == 1 && gVotes.back().level == 4 && (gVotes.back().bw >> 16) > 0u);

        // Steady-state tick at unchanged (level=4, bus=fixBus) does NOT re-vote.
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == 1);

        // 3a. GPU recovery at unchanged (level=4, bus=fixBus): must re-vote AB!
        recovery.report(A830FaultWatchdog, 0);
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(recovery.stats().recoveries == 1);
        CHECK(power.votedLevel() == 4 && power.votedBus() == fixBus);
        CHECK(gVotes.size() == 2);
        CHECK(gVotes.back().level == 4 && (gVotes.back().bw & 0x100u) != 0 && (gVotes.back().bw >> 16) > 0u);

        // Next steady tick does NOT re-vote.
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == 2);

        // 3b. IFPC toggle cycle (ifpcCycles + wakes advance) at unchanged (level=4, bus=fixBus): must re-vote AB!
        const uint32_t ifpcBefore = power.stats().ifpcCycles;
        power.setIfpc(true);
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(power.stats().ifpcCycles == ifpcBefore + 1);
        CHECK(power.votedLevel() == 4 && power.votedBus() == fixBus);
        CHECK(gVotes.size() == 3);
        CHECK(gVotes.back().level == 4 && (gVotes.back().bw & 0x100u) != 0 && (gVotes.back().bw >> 16) > 0u);

        // Next steady tick does NOT re-vote.
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == 3);

        // 3c. AB bucketing + 62-permille downward hysteresis + downWindows hold at unchanged (level=4, bus=fixBus):
        //     820‰ steps up once to the 875‰ bucket; sub-step jitter AND alternating 30 Hz busy/idle windows
        //     (200‰ -> 830‰ -> 200‰) fire ZERO redundant HFI votes; sustained drop (600‰ for downWindows windows) steps down once.
        gEnv.now += 16 * Ms;
        gHw.busyTicks += uint64_t(16 * 19200) * 820 / 1000;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == 4);
        for (uint32_t permille : {860u, 810u, 740u, 830u, 200u, 830u, 200u, 790u}) {
            gEnv.now += 16 * Ms;
            gHw.busyTicks += uint64_t(16 * 19200) * permille / 1000;
            dcvs.serviceTick(gEnv.now);
            CHECK(gVotes.size() == 4);
        }
        // Multiple inter-window serviceTick() wakes inside ONE low window (stats_.windows unchanged)
        // must only count that window ONCE and must NOT prematurely exhaust downWindows!
        gEnv.now += 16 * Ms;
        gHw.busyTicks += uint64_t(16 * 19200) * 600 / 1000;
        dcvs.serviceTick(gEnv.now);
        CHECK(gVotes.size() == 4);
        for (unsigned wake = 0; wake < 6; ++wake) {
            gEnv.now += 1 * Ms;
            dcvs.serviceTick(gEnv.now);
            CHECK(gVotes.size() == 4);
        }
        // Remaining (downWindows - 1) full low windows complete the sustained step-down cleanly.
        for (uint16_t w = 1; w < cfg.downWindows; ++w) {
            gEnv.now += 16 * Ms;
            gHw.busyTicks += uint64_t(16 * 19200) * 600 / 1000;
            dcvs.serviceTick(gEnv.now);
            CHECK(gVotes.size() == (w + 1u < cfg.downWindows ? 4u : 5u));
        }

        // 3d. Recovery resets abBucket_ so pre-recovery 875‰ hysteresis never pins a post-recovery 740‰ window.
        gEnv.now += 16 * Ms;
        gHw.busyTicks += uint64_t(16 * 19200) * 820 / 1000;
        dcvs.serviceTick(gEnv.now);
        const uint32_t bw875 = gVotes.back().bw;
        CHECK(gVotes.size() == 6);
        recovery.report(A830FaultWatchdog, 0);
        gEnv.now += 16 * Ms;
        dcvs.serviceTick(gEnv.now);
        CHECK(recovery.stats().recoveries == 2);
        // After recovery, a 740‰ window must vote the 750‰ bucket (strictly below bw875), not stay pinned at 875‰.
        gEnv.now += 16 * Ms;
        gHw.busyTicks += uint64_t(16 * 19200) * 740 / 1000;
        dcvs.serviceTick(gEnv.now);
        CHECK((gVotes.back().bw >> 16) < (bw875 >> 16));
    }
}

void testAdaptivePipeliningAndHeavyClientPacing()
{
    SubmitRig r;
    initRig(r);
    uint64_t fakeUs = 1000000;
    auto fakeClock = [](void *c) -> uint64_t { return *static_cast<uint64_t *>(c); };
    r.submit.attachClock(fakeClock, &fakeUs);
    NativeAdrenoSubmitBuffer buf{r.handle, 0x800000, 256};

    // 1. Short interactive app (range 1, 2 ms jobs <= 4 ms): keeps full 4-job pipelining and is NEVER paced.
    uint32_t fShort = 0;
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &fShort, nullptr, 101) == kIOReturnSuccess);
    fakeUs += 2000;
    completeTo(fShort);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) == 2000u);
    CHECK(!r.submit.shouldPaceHeavyClient(1, true));
    uint32_t s[4] = {};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &s[i], nullptr, 101) == kIOReturnSuccess);
    }
    completeTo(s[3]);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);

    // 2. Medium-load foreground game (range 2, 16 ms jobs: > 4 ms pipeline gate, < 32 ms heavy pace gate):
    //    strictly capped at 1 in-flight (cannot stack 4 x 16 ms ahead of WS) yet NEVER paced during touch/WS.
    uint32_t fMed = 0, fMed2 = 0, fMed3 = 0;
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &fMed, nullptr, 102) == kIOReturnSuccess);
    fakeUs += 16000;
    completeTo(fMed);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(2) == 16000u);
    CHECK(!r.submit.shouldPaceHeavyClient(2, true));
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &fMed2, nullptr, 102) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 2 * NativeAdrenoSubmitRangeQueues, &fMed3, nullptr, 102) == kIOReturnBusy);
    fakeUs += 16000;
    completeTo(fMed2);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);

    // 3. Heavy background compute hog (range 3, e.g. mediaanalysisd 80 ms jobs):
    //    capped at 1 in-flight AND paced whenever WindowServer has work in flight, submitted or retired within 48 ms, or touch is active.
    uint32_t fBg1 = 0, fBg2 = 0, fBg3 = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fBg1, nullptr, 103) == kIOReturnSuccess);
    fakeUs += 80000;
    completeTo(fBg1);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(3) == 80000u);

    // Strictly capped at 1 in-flight.
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fBg2, nullptr, 103) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fBg3, nullptr, 103) == kIOReturnBusy);
    fakeUs += 80000;
    completeTo(fBg2);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);

    // Quiet desktop (no WS, no touch): NOT paced -> runs at full speed!
    uint32_t wsFenceOut = 999;
    CHECK(!r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == 0);

    // Touch active: paced!
    CHECK(r.submit.shouldPaceHeavyClient(3, true, &wsFenceOut) && wsFenceOut == 0);

    // WindowServer submits a frame: paced with exact WS fence returned!
    uint32_t fWs = 0;
    CHECK(r.submit.submit(&buf, 1, 0, &fWs, nullptr, 50) == kIOReturnSuccess);
    CHECK(r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == fWs);

    // WindowServer completes 5 ms later: still paced within 48 ms active compositor window, clears at +49 ms.
    fakeUs += 5000;
    completeTo(fWs);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == 0);
    fakeUs += 44000;   // 44 ms since WS retire (< 48 ms window -> still paced!)
    CHECK(r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == 0);
    fakeUs += 5000;    // 49 ms since WS retire (> 48 ms window -> cleared!)
    CHECK(!r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut));

    // Post-heavy-job WS retire refresh: if a WS frame was queued behind an 80 ms heavy job (so submit time
    // is > 48 ms old by completion), retiring that WS frame MUST refresh last_ws_activity_us_ so the heavy
    // client still yields during WS's next-frame encode turnaround instead of immediately grabbing the ring!
    uint32_t fHog = 0, fWsBehind = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fHog, nullptr, 103) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 0, &fWsBehind, nullptr, 50) == kIOReturnSuccess);
    fakeUs += 85000;   // 85 ms later (> 48 ms since submit!)
    completeTo(fWsBehind);
    // Pre-retirement race: hardware fence passed before retireCompleted() runs — must STILL pace (with wsFenceOut == 0)
    // so heavy client yields 1 ms while retire_call_ / WS retires the job and refreshes last_ws_activity_us_!
    CHECK(r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == 0);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut) && wsFenceOut == 0);
    fakeUs += 49000;
    CHECK(!r.submit.shouldPaceHeavyClient(3, false, &wsFenceOut));

    // After > 1 s idle, range 3's stale EMA decays so a later short workload regains pipelining.
    fakeUs += NativeAdrenoSubmitHeavyDecayUs + 1000;
    CHECK(!r.submit.shouldPaceHeavyClient(3, true));
    uint32_t d[4] = {};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &d[i], nullptr, 103) == kIOReturnSuccess);
    }
    completeTo(d[3]);
    CHECK(r.submit.waitAll(&ringClock, 1000) == kIOReturnSuccess);

    // 4. Coalesced same-range batch (4 x 2 ms pipelined jobs retiring together in 8 ms):
    //    must record 2 ms/job (not 8 ms/job) and keep full 4-job pipelining!
    r.submit.resetRangeTiming(1);
    uint32_t p[4] = {};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &p[i], nullptr, 101) == kIOReturnSuccess);
        fakeUs += 100;
    }
    fakeUs += 7600;   // total 8000 us across 4 jobs -> 2000 us/job
    completeTo(p[3]);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) == 2000u);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &p[i], nullptr, 101) == kIOReturnSuccess);
    }
    completeTo(p[3]);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);

    // 5. Mixed-range coalesced retirement (heavy range 3 80 ms + short range 1 1 ms retiring in one sweep):
    //    must NOT poison range 1's EMA!
    uint32_t mixHeavy = 0, mixShort = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &mixHeavy, nullptr, 103) == kIOReturnSuccess);
    fakeUs += 1000;
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &mixShort, nullptr, 101) == kIOReturnSuccess);
    fakeUs += 80000;
    completeTo(mixShort);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) <= NativeAdrenoSubmitPipelineMaxExecUs);

    // 6. Out-of-order wait() on newer range 1 fence when older range 3 heavy job also finished:
    //    wait() retires older fences first in the same sweep and must NOT poison range 1!
    uint32_t wHeavy = 0, wShort = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &wHeavy, nullptr, 103) == kIOReturnSuccess);
    fakeUs += 1000;
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &wShort, nullptr, 101) == kIOReturnSuccess);
    fakeUs += 80000;
    completeTo(wShort);
    CHECK(r.submit.wait(wShort, &ringClock, 0) == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) <= NativeAdrenoSubmitPipelineMaxExecUs);

    // 7. Hang recovery + replay (1.5 s hang delay): replayed innocent range 1 job must NOT poison EMA!
    uint32_t hCulprit = 0, hInnocent = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &hCulprit, nullptr, 103) == kIOReturnSuccess);
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &hInnocent, nullptr, 101) == kIOReturnSuccess);
    NativeAdrenoRangeMask inFlight = 0;
    uint32_t oldest = 0;
    CHECK(r.submit.halt(&inFlight, &oldest) == kIOReturnSuccess);
    NativeAdrenoSubmitPlan plan{};
    CHECK(r.submit.plan(true, &plan) == kIOReturnSuccess && plan.mode == NativeAdrenoSubmitPlanReplay);
    uint32_t last = 0, replayed = 0;
    CHECK(r.ring.recover(&last, &plan.restart) == kIOReturnSuccess);
    CHECK(r.submit.replay(&replayed) == kIOReturnSuccess && replayed == 1);
    r.submit.resume();
    fakeUs += 1500000;   // 1.5 s recovery + replay wall time
    completeTo(hInnocent);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) <= NativeAdrenoSubmitPipelineMaxExecUs);
    CHECK(!r.submit.shouldPaceHeavyClient(1, true));

    // 8. resetRangeTiming() clears heavy EMA on slot close/reuse; recover() clears all range EMAs.
    uint32_t fHeavy = 0;
    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fHeavy, nullptr, 103) == kIOReturnSuccess);
    fakeUs += 80000;
    completeTo(fHeavy);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(3) >= NativeAdrenoSubmitHeavyExecUs);
    r.submit.resetRangeTiming(3);
    CHECK(r.submit.rangeExecEmaUs(3) == 0u && !r.submit.shouldPaceHeavyClient(3, true));

    CHECK(r.submit.submit(&buf, 1, 3 * NativeAdrenoSubmitRangeQueues, &fHeavy, nullptr, 103) == kIOReturnSuccess);
    fakeUs += 80000;
    completeTo(fHeavy);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(3) >= NativeAdrenoSubmitHeavyExecUs);
    NativeAdrenoRangeMask abandoned = 0;
    CHECK(r.submit.recover(&abandoned) == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(3) == 0u);

    // 9. 32-bit submit_us_lo wraparound (0xFFFFFFF0 -> 0x1000007D0 = +2016 us) reconstructs exact 64-bit duration.
    fakeUs = 0xFFFFFFF0ull;
    uint32_t fWrap = 0;
    CHECK(r.submit.submit(&buf, 1, 1 * NativeAdrenoSubmitRangeQueues, &fWrap, nullptr, 101) == kIOReturnSuccess);
    fakeUs += 2016;
    completeTo(fWrap);
    CHECK(r.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(r.submit.rangeExecEmaUs(1) == 2016u);
}

}  // namespace

int main()
{
    testNonWsPipeliningAndWsIsolation();
    testAdaptivePipeliningAndHeavyClientPacing();
    testContiguousPhysicalSegmentStepping();
    testDcvsAbVoting();
    std::printf("PASS: gpu submit-dcvs-opt (adaptive non-WS pipelining + heavy-client WS/touch pacing + "
                "contiguous getPhysicalSegment stepping + DCVS AB voting bucketing/hysteresis)\n");
    return 0;
}
