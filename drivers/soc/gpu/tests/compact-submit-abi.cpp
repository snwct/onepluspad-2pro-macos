// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan test for variable-length NativeAdrenoMethodSubmit ABI:
// verifies compact payloads (exact-sized heap buffers to catch any over-read),
// backward-compatible full-size (3,104-byte) payloads, and truncated/overflow refusals.
#include "XnuMemoryFixture.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoVm.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
#define SMMU_BYTES 0x40000
#define CB 0x22000

extern "C" int proc_selfpid(void) { return 100; }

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
int smmuBarrier(void *c) { CHECK(c == &smmuMf); ++smmuMf.calls; return 0; }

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
NativeAdrenoRingIo ringIo{&cp, cpWrite, cpRead, cpBarrier, nullptr, nullptr, nullptr};
NativeAdrenoRingCache ringCache{&cp, cpPublish, cpAcquire};
NativeAdrenoRingClock ringClock{&cp, cpNow, cpIdle};

struct Rig {
    NativeAdrenoMemory tables;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility vis{};
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    NativeAdrenoUserClient client;
    uint64_t boHandle = 0;
    uint64_t boIova = 0x800000;
};

void completeTo(uint32_t fence)
{
    fenceMem[1] = fence;
    fenceMem[0] = cp.regs[0x0807];
}

void initRig(Rig &r)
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
    CHECK(r.ring.attach(&ringIo, &ringCache, ringMem, sizeof(ringMem), 0x100000, fenceMem, sizeof(fenceMem), 0x108000) == kIOReturnSuccess);
    CHECK(r.submit.attach(&r.vm, &r.ring) == kIOReturnSuccess);
    CHECK(r.client.open(NativeAdrenoAbiVersion, &r.vm, &r.submit, &r.ring, 32, 40) == kIOReturnSuccess);

    NativeAdrenoAbiBoAlloc alloc{8192, 12, 0};
    NativeAdrenoAbiBoAllocReply allocRep{};
    CHECK(r.client.allocBo(&alloc, &allocRep, &ringClock) == kIOReturnSuccess && allocRep.handle);
    r.boHandle = allocRep.handle;

    NativeAdrenoAbiBoMap map{r.boHandle, r.boIova, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mapRep{};
    CHECK(r.client.mapBo(&map, &mapRep) == kIOReturnSuccess && mapRep.iova == r.boIova);
}

std::vector<uint8_t> makeCompactSubmit(uint32_t count, uint64_t handle, uint64_t iova, size_t allocBytes)
{
    std::vector<uint8_t> buf(allocBytes, 0);
    if (allocBytes >= NativeAdrenoAbiSubmitHeaderBytes()) {
        std::memcpy(buf.data(), &count, sizeof(count));
    }
    const uint32_t fill = count <= NativeAdrenoAbiMaxBuffers ? count : 0u;
    for (uint32_t i = 0; i < fill; ++i) {
        const size_t off = NativeAdrenoAbiSubmitHeaderBytes() + size_t(i) * sizeof(NativeAdrenoAbiSubmitBuffer);
        if (off + sizeof(NativeAdrenoAbiSubmitBuffer) > allocBytes) break;
        NativeAdrenoAbiSubmitBuffer entry{handle, iova, 64};
        std::memcpy(buf.data() + off, &entry, sizeof(entry));
    }
    return buf;
}

}  // namespace

int main()
{
    CHECK(NativeAdrenoAbiSubmitHeaderBytes() == 32);
    CHECK(NativeAdrenoAbiSubmitBytes(1) == 56);
    CHECK(NativeAdrenoAbiSubmitBytes(4) == 128);
    CHECK(NativeAdrenoAbiSubmitBytes(NativeAdrenoAbiMaxBuffers) == sizeof(NativeAdrenoAbiSubmit));
    CHECK(sizeof(NativeAdrenoAbiSubmit) == 3104);

    Rig r;
    initRig(r);

    // 1. Exact compact 1-IB submit (56 bytes in exact heap buffer -> ASan catches any over-read).
    {
        auto payload = makeCompactSubmit(1, r.boHandle, r.boIova, 56);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, payload.data(), payload.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnSuccess);
        CHECK(reply.fence == 1);
    }

    // 2. Exact compact 4-IB submit (128 bytes in exact heap buffer).
    {
        auto payload = makeCompactSubmit(4, r.boHandle, r.boIova, 128);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, payload.data(), payload.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnSuccess);
        CHECK(reply.fence == 2);
    }

    // 3. Exact max-IB compact submit (128 IBs = 3,104 bytes).
    {
        auto payload = makeCompactSubmit(NativeAdrenoAbiMaxBuffers, r.boHandle, r.boIova,
                                         sizeof(NativeAdrenoAbiSubmit));
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, payload.data(), payload.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnSuccess);
        CHECK(reply.fence == 3);
    }

    // 4. Legacy fixed-size 3,104-byte submit with buffer_count = 1 (backward compatibility).
    {
        auto payload = makeCompactSubmit(1, r.boHandle, r.boIova, sizeof(NativeAdrenoAbiSubmit));
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, payload.data(), payload.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnSuccess);
        CHECK(reply.fence == 4);
    }

    // 5. Padded intermediate size (buffer_count = 1, input_size = 80) accepted cleanly.
    {
        auto payload = makeCompactSubmit(1, r.boHandle, r.boIova, 80);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, payload.data(), payload.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnSuccess);
        CHECK(reply.fence == 5);
    }

    const uint32_t issuedBeforeRefusals = r.submit.lastSubmitted();
    CHECK(issuedBeforeRefusals == 5);

    // 6. Truncated header (< 32 bytes) rejected.
    for (size_t badLen : {size_t(0), size_t(16), size_t(31)}) {
        std::vector<uint8_t> buf(badLen ? badLen : 1, 0);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, buf.data(), badLen,
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        CHECK(reply.fence == 0);
    }

    // 7. Truncated buffer array (input_size < 32 + buffer_count * 24) rejected without over-read.
    {
        auto p1 = makeCompactSubmit(1, r.boHandle, r.boIova, 32);
        auto p2 = makeCompactSubmit(1, r.boHandle, r.boIova, 55);
        auto p3 = makeCompactSubmit(3, r.boHandle, r.boIova, 103);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p1.data(), p1.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p2.data(), p2.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p3.data(), p3.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
    }

    // 8. Zero buffer_count rejected for both compact (32 B) and legacy (3,104 B).
    for (size_t sz : {size_t(32), sizeof(NativeAdrenoAbiSubmit)}) {
        auto p = makeCompactSubmit(0, r.boHandle, r.boIova, sz);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p.data(), p.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
    }

    // 9. Overflow buffer_count (129, UINT32_MAX) rejected without integer overflow or OOB read.
    for (uint32_t badCount : {uint32_t(NativeAdrenoAbiMaxBuffers + 1), uint32_t(0xffffffffu)}) {
        for (size_t sz : {size_t(32), sizeof(NativeAdrenoAbiSubmit)}) {
            auto p = makeCompactSubmit(badCount, r.boHandle, r.boIova, sz);
            NativeAdrenoAbiSubmitReply reply{};
            CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p.data(), p.size(),
                                    &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        }
    }

    // 10. Oversized input (> sizeof(NativeAdrenoAbiSubmit)) rejected.
    {
        auto p = makeCompactSubmit(1, r.boHandle, r.boIova, sizeof(NativeAdrenoAbiSubmit) + 1);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p.data(), p.size(),
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
    }

    // 11. Null input/output or wrong output_size rejected.
    {
        auto p = makeCompactSubmit(1, r.boHandle, r.boIova, 56);
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, nullptr, 56,
                                &reply, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p.data(), p.size(),
                                nullptr, sizeof(reply), &ringClock) == kIOReturnBadArgument);
        CHECK(r.client.dispatch(NativeAdrenoMethodSubmit, p.data(), p.size(),
                                &reply, sizeof(reply) - 1, &ringClock) == kIOReturnBadArgument);
    }

    CHECK(r.submit.lastSubmitted() == issuedBeforeRefusals);
    completeTo(issuedBeforeRefusals);
    CHECK(r.client.releaseAll(&ringClock, 1000) == kIOReturnSuccess);
    CHECK(r.submit.outstanding() == 0 && r.submit.detach() == kIOReturnSuccess);

    std::printf("PASS: gpu compact-submit-abi (56B/128B/3104B compact, legacy 3104B, truncated/overflow/oversized refusals)\n");
    return 0;
}
