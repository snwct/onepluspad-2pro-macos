// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "XnuMemoryFixture.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPoolBypass.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoVm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        std::exit(1); \
    } \
} while (0)

extern "C" int proc_selfpid(void) { return 3001; }
extern "C" volatile uint32_t native_adreno_coherent_skips[4];

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    CHECK(out);
    *out = {};
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMaintainOwnedPages(void *mapping, size_t bytes, NativeAdrenoCacheOperation)
{
    CHECK(mapping && bytes);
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
        return kIOReturnBadArgument;
    ++fixture.physical_calls;
    fixture.physical_bytes += bytes;
    return kIOReturnSuccess;
}

namespace {

constexpr size_t kSmmuBytes = 0x40000;
constexpr size_t kContextBank = 0x22000;
constexpr uint64_t kBase = 0x800000;
constexpr uint64_t kRingIova = 0x100000;
constexpr uint64_t kMemptrsIova = 0x108000;

uint32_t gSmmuMmio[kSmmuBytes / 4];
int gSmmuCookie;
const ArmSmmu4KStream gRoutes[2] = {{2, 0}, {4, 1}};

int smmuRead32(void *c, size_t at, uint32_t *v)
{
    CHECK(c == &gSmmuCookie && v && !(at & 3) && at <= kSmmuBytes - 4);
    *v = gSmmuMmio[at / 4];
    return 0;
}

int smmuRead64(void *c, size_t at, uint64_t *v)
{
    CHECK(c == &gSmmuCookie && v && !(at & 7) && at <= kSmmuBytes - 8);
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

int smmuBarrier(void *c) { CHECK(c == &gSmmuCookie); return 0; }

struct RingPeer {
    std::vector<uint32_t> regs;
    uint64_t clock_us = 0;
    RingPeer() : regs(0x10000, 0) {}
};
RingPeer gRingPeer;

int ringWrite(void *c, uint32_t reg, uint32_t v)
{
    auto *p = static_cast<RingPeer *>(c);
    CHECK(reg < p->regs.size());
    p->regs[reg] = v;
    return 0;
}
int ringRead(void *c, uint32_t reg, uint32_t *v)
{
    auto *p = static_cast<RingPeer *>(c);
    CHECK(v && reg < p->regs.size());
    *v = p->regs[reg];
    return 0;
}
int ringBarrier(void *) { return 0; }
int ringPublish(void *, const volatile uint32_t *, size_t) { return 0; }
int ringAcquire(void *, volatile uint32_t *, size_t) { return 0; }

struct Rig {
    NativeAdrenoMemory tables;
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
    NativeAdrenoUserClient client;
    uint32_t ringMem[8192]{};
    uint32_t memptrs[1024]{};
    NativeAdrenoRingIo ringIo{&gRingPeer, ringWrite, ringRead, ringBarrier, nullptr, nullptr, nullptr};
    NativeAdrenoRingCache ringCache{&gRingPeer, ringPublish, ringAcquire};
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
    gRingPeer = RingPeer{};

    CHECK(r.tables.allocate(32 * 4096, 40, true, 32 * 4096) == kIOReturnSuccess);
    CHECK(NativeAdrenoPrepareSmmuMemory(&r.tables, 32, 40, kBase, 65536, 0, 16, &r.arena, &r.smmuState, &r.vis) == kIOReturnSuccess);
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
    CHECK(r.client.open(NativeAdrenoAbiVersion, &r.vm, &r.submit, &r.ring, 32, 36) == kIOReturnSuccess);
}

void teardownRig(Rig &r)
{
    CHECK(r.client.close() == kIOReturnSuccess);
    CHECK(r.submit.detach() == kIOReturnSuccess);
    CHECK(r.ring.detach() == kIOReturnSuccess);
    CHECK(r.vm.detach() == kIOReturnSuccess);
    CHECK(r.tables.retireAfterQuiescence() == kIOReturnSuccess);
    CHECK(r.tables.release() == kIOReturnSuccess);
}

}  // namespace

int main()
{
    fixture = MemoryFixture{};
    Rig r;
    setupRig(r);

    /* Reserve a write-combined BO pool to prove cached BOs never pull WC pool pages. */
    CHECK(NativeAdrenoMemory::reservePool(36, 64u << 10) == kIOReturnSuccess);
    CHECK(NativeAdrenoMemory::writeCombinePool() == kIOReturnSuccess);
    native_adreno_pool_bypass = 0;

    /* 1. Invalid mode combinations are refused cleanly. */
    const NativeAdrenoAbiBoAlloc bad[] = {
        {4096, 12, 2u},
        {4096, 12, NativeAdrenoBoAllocCached | NativeAdrenoBoAllocGpuPrivate},
        {4096, 12, NativeAdrenoBoAllocCached | 2u},
        {4096, 12, 16u},
    };
    for (const auto &req : bad) {
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(r.client.allocBo(&req, &rep) == kIOReturnBadArgument && !rep.handle);
    }

    /* 2. Coherence 0 and 1: NativeAdrenoBoAllocCached fails closed to WC + non-cacheable GPU mapping. */
    constexpr IOOptionBits kDefaultCache = 0x00000000u;
    constexpr IOOptionBits kInhibitCache = 0x00000100u;
    constexpr IOOptionBits kWriteCombineCache = kIOMapWriteCombineCache;
    for (unsigned level : {0u, 1u}) {
        NativeAdrenoVm::setCoherence(level);
        const IOOptionBits deviceCache = kInhibitCache; /* NativeAdrenoDeviceCachedCoherent absent */
        for (bool unmappedMode : {false, true}) {
            NativeAdrenoMemory::setUnmappedUser(unmappedMode);
            const NativeAdrenoAbiBoAlloc req{4096, 12, NativeAdrenoBoAllocCached};
            NativeAdrenoAbiBoAllocReply rep{};
            CHECK(r.client.allocBo(&req, &rep) == kIOReturnSuccess && rep.handle);
            NativeAdrenoMemory *backing = r.client.memoryOf(rep.handle);
            CHECK(backing && backing->writeCombined());

            NativeAdrenoAbiBoCpuMap cm{rep.handle};
            NativeAdrenoAbiBoCpuMapReply cr{};
            CHECK(r.client.cpuMap(&cm, &cr) == kIOReturnSuccess);
            NativeAdrenoMemory *tokMem = r.client.memoryForToken(cr.token);
            CHECK(tokMem == backing && tokMem->writeCombined());
            CHECK(NativeAdrenoClientMapCacheOption(tokMem->writeCombined(), tokMem->unmapped(), deviceCache,
                                                   kDefaultCache, kWriteCombineCache) == kWriteCombineCache);
            NativeAdrenoAbiBoCpuUnmap cu{rep.handle, cr.token, 0};
            CHECK(r.client.cpuUnmap(&cu) == kIOReturnSuccess);

            const uint32_t skipsBefore = native_adreno_coherent_skips[0];
            NativeAdrenoAbiBoMap bm{rep.handle, kBase, 3, 1, 3, 0};
            NativeAdrenoAbiBoMapReply bmr{};
            CHECK(r.client.mapBo(&bm, &bmr) == kIOReturnSuccess && bmr.iova == kBase);
            CHECK(native_adreno_coherent_skips[0] == skipsBefore);

            NativeAdrenoAbiBoFree fr{rep.handle};
            CHECK(r.client.freeBo(&fr) == kIOReturnSuccess);
        }
    }

    /* 3. Coherence 2 (proven full IO coherence): NativeAdrenoBoAllocCached stays cacheable, bypasses WC pool, maps WB/IS. */
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceCached);
    for (bool unmappedMode : {false, true}) {
        const IOOptionBits deviceCache = kDefaultCache; /* NativeAdrenoDeviceCachedCoherent published */
        NativeAdrenoMemory::setUnmappedUser(unmappedMode);
        const NativeAdrenoAbiBoAlloc req{4096, 12, NativeAdrenoBoAllocCached};
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(r.client.allocBo(&req, &rep) == kIOReturnSuccess && rep.handle);
        NativeAdrenoMemory *backing = r.client.memoryOf(rep.handle);
        CHECK(backing && !backing->writeCombined() && !backing->pooled() && backing->unmapped() == unmappedMode);

        NativeAdrenoAbiBoCpuMap cm{rep.handle};
        NativeAdrenoAbiBoCpuMapReply cr{};
        CHECK(r.client.cpuMap(&cm, &cr) == kIOReturnSuccess);
        NativeAdrenoMemory *tokMem = r.client.memoryForToken(cr.token);
        CHECK(tokMem == backing && !tokMem->writeCombined());
        CHECK(NativeAdrenoClientMapCacheOption(tokMem->writeCombined(), tokMem->unmapped(), deviceCache,
                                               kDefaultCache, kWriteCombineCache) == kDefaultCache);
        NativeAdrenoAbiBoCpuUnmap cu{rep.handle, cr.token, 0};
        CHECK(r.client.cpuUnmap(&cu) == kIOReturnSuccess);

        const uint32_t skipsMap = native_adreno_coherent_skips[0];
        const uint32_t skipsUnmap = native_adreno_coherent_skips[1];
        NativeAdrenoAbiBoMap bm{rep.handle, kBase, 3, 1, 3, 0};
        NativeAdrenoAbiBoMapReply bmr{};
        CHECK(r.client.mapBo(&bm, &bmr) == kIOReturnSuccess && bmr.iova == kBase);
        CHECK(native_adreno_coherent_skips[0] == skipsMap + 1);

        /* Ordinary WC BO under full coherence stays WC, maps non-cacheable even if caller passes writeback=1,
         * and clientMemoryForType selects kIOMapWriteCombineCache (never kIOMapDefaultCache). */
        const NativeAdrenoAbiBoAlloc wcReq{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply wcRep{};
        CHECK(r.client.allocBo(&wcReq, &wcRep) == kIOReturnSuccess && wcRep.handle);
        NativeAdrenoMemory *wcBacking = r.client.memoryOf(wcRep.handle);
        CHECK(wcBacking && wcBacking->writeCombined());
        NativeAdrenoAbiBoCpuMap wcCm{wcRep.handle};
        NativeAdrenoAbiBoCpuMapReply wcCr{};
        CHECK(r.client.cpuMap(&wcCm, &wcCr) == kIOReturnSuccess);
        NativeAdrenoMemory *wcTokMem = r.client.memoryForToken(wcCr.token);
        CHECK(wcTokMem == wcBacking && wcTokMem->writeCombined());
        CHECK(NativeAdrenoClientMapCacheOption(wcTokMem->writeCombined(), wcTokMem->unmapped(), deviceCache,
                                               kDefaultCache, kWriteCombineCache) == kWriteCombineCache);
        NativeAdrenoAbiBoCpuUnmap wcCu{wcRep.handle, wcCr.token, 0};
        CHECK(r.client.cpuUnmap(&wcCu) == kIOReturnSuccess);

        const uint32_t wcSkipsBefore = native_adreno_coherent_skips[0];
        NativeAdrenoAbiBoMap wcBm{wcRep.handle, kBase + 0x2000, 3, 1, 3, 0};
        NativeAdrenoAbiBoMapReply wcBmr{};
        CHECK(r.client.mapBo(&wcBm, &wcBmr) == kIOReturnSuccess && wcBmr.iova == kBase + 0x2000);
        CHECK(native_adreno_coherent_skips[0] == wcSkipsBefore);

        NativeAdrenoAbiBoFree frWc{wcRep.handle}, frCached{rep.handle};
        CHECK(r.client.freeBo(&frWc) == kIOReturnSuccess);
        CHECK(r.client.freeBo(&frCached) == kIOReturnSuccess);
        CHECK(native_adreno_coherent_skips[1] == skipsUnmap + 1);
    }

    /* 4. Contiguous + cached flag (NativeAdrenoBoAllocCached | 1) works and stays cacheable + contiguous. */
    {
        NativeAdrenoMemory::setUnmappedUser(true);
        const NativeAdrenoAbiBoAlloc req{8192, 12, NativeAdrenoBoAllocCached | 1u};
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(r.client.allocBo(&req, &rep) == kIOReturnSuccess && rep.handle);
        NativeAdrenoMemory *backing = r.client.memoryOf(rep.handle);
        CHECK(backing && !backing->writeCombined() && !backing->pooled() && backing->spanCount() == 1);
        NativeAdrenoAbiBoCpuMap cm{rep.handle};
        NativeAdrenoAbiBoCpuMapReply cr{};
        CHECK(r.client.cpuMap(&cm, &cr) == kIOReturnSuccess);
        NativeAdrenoMemory *tokMem = r.client.memoryForToken(cr.token);
        CHECK(tokMem == backing && !tokMem->writeCombined() && !tokMem->unmapped());
        CHECK(NativeAdrenoClientMapCacheOption(tokMem->writeCombined(), tokMem->unmapped(), kDefaultCache,
                                               kDefaultCache, kWriteCombineCache) == kDefaultCache);
        NativeAdrenoAbiBoCpuUnmap cu{rep.handle, cr.token, 0};
        CHECK(r.client.cpuUnmap(&cu) == kIOReturnSuccess);
        NativeAdrenoAbiBoFree fr{rep.handle};
        CHECK(r.client.freeBo(&fr) == kIOReturnSuccess);
    }

    NativeAdrenoVm::setCoherence(0);
    teardownRig(r);
    std::puts("PASS: gpu cached-coherent own BOs (coherence-2 WB/IS, coherence-0/1 fail-closed WC, WC pool bypass, flag validation)");
    return 0;
}
