// SPDX-License-Identifier: MIT
// Host test for 2 MiB L2 block superpages, stride-aware TLBIVAL (4 KiB / 2 MiB only),
// strict pre-validated zero-mutation refusals, Audit/Trim/TrimRange/Teardown, and
// NativeAdrenoVm O(1) ArmSmmu4KPagedWorstCase fast-path.

#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr uint64_t kPage = 4096ull;
constexpr uint64_t kBlock2M = 512ull * kPage;
constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
constexpr uint64_t kPaMask = 0x0000fffffffff000ull;

struct TablePool {
    static constexpr uint64_t kBase = 0xF00000000ull;
    size_t capacity = 0;
    size_t bump = 0;
    size_t outstanding = 0;
    uint64_t *arena = nullptr;
    std::vector<uint32_t> freeList;
    std::vector<uint8_t> state;
    uint32_t violations = 0;

    explicit TablePool(size_t cap)
        : capacity(cap),
          arena(static_cast<uint64_t *>(std::aligned_alloc(4096, cap * 4096))),
          state(cap, 0)
    {
        CHECK(arena != nullptr);
        std::memset(arena, 0xA5, cap * 4096);
    }
    ~TablePool() { std::free(arena); }
    TablePool(const TablePool &) = delete;
    TablePool &operator=(const TablePool &) = delete;

    bool inArena(uint64_t pa) const
    {
        return pa >= kBase && pa < kBase + capacity * kPage && !(pa & (kPage - 1));
    }
    size_t index(uint64_t pa) const { return size_t((pa - kBase) / kPage); }
    uint64_t *page(uint64_t pa) { return arena + index(pa) * 512; }
    std::vector<uint64_t> snapshot() const { return std::vector<uint64_t>(arena, arena + bump * 512); }
    bool same(const std::vector<uint64_t> &snap) const
    {
        return snap.size() == bump * 512 && std::memcmp(snap.data(), arena, snap.size() * 8) == 0;
    }

    static int alloc(void *c, uint64_t *pa, volatile uint64_t **cpu)
    {
        auto *p = static_cast<TablePool *>(c);
        size_t i = 0;
        if (!p->freeList.empty()) {
            i = p->freeList.back();
            p->freeList.pop_back();
        } else if (p->bump < p->capacity) {
            i = p->bump++;
        } else {
            return 1;
        }
        p->state[i] = 1;
        ++p->outstanding;
        for (size_t k = 0; k < 512; ++k) p->arena[i * 512 + k] = 0xA5A5A5A5A5A5A5A5ull;
        *pa = kBase + i * kPage;
        *cpu = p->arena + i * 512;
        return 0;
    }

    static void release(void *c, uint64_t pa, volatile uint64_t *cpu)
    {
        auto *p = static_cast<TablePool *>(c);
        if (!p->inArena(pa) || p->state[p->index(pa)] != 1 || cpu != p->arena + p->index(pa) * 512) {
            ++p->violations;
            return;
        }
        const size_t i = p->index(pa);
        p->state[i] = 2;
        --p->outstanding;
        p->freeList.push_back(uint32_t(i));
    }

    static volatile uint64_t *cpuOf(void *c, uint64_t pa)
    {
        auto *p = static_cast<TablePool *>(c);
        if (!p->inArena(pa) || p->state[p->index(pa)] != 1) return nullptr;
        return p->arena + p->index(pa) * 512;
    }

    static int publish(void *, volatile uint64_t *, size_t) { return 0; }

    static int owns(void *c, uint64_t pa, uint64_t bytes)
    {
        auto *p = static_cast<TablePool *>(c);
        return pa < kBase + p->capacity * kPage && kBase < pa + bytes;
    }

    ArmSmmu4KPagedPages hooks() { return {this, alloc, release, cpuOf, publish, owns}; }
};

struct LinearRun {
    uint64_t basePa = 0;
    uint64_t totalBytes = 0;
    int64_t badAtOffset = -1;

    static int get(void *c, uint64_t offset, uint64_t *pa, uint64_t *bytes)
    {
        auto *r = static_cast<LinearRun *>(c);
        if (offset >= r->totalBytes || (offset & (kPage - 1))) return 1;
        if (r->badAtOffset >= 0 && offset == uint64_t(r->badAtOffset)) {
            *pa = r->basePa + offset + 8;  // unaligned PA -> ArmSmmu4KBadRange
            *bytes = kPage;
            return 0;
        }
        *pa = r->basePa + offset;
        uint64_t len = r->totalBytes - offset;
        if (r->badAtOffset >= 0 && offset < uint64_t(r->badAtOffset)) {
            const uint64_t toBad = uint64_t(r->badAtOffset) - offset;
            if (toBad < len) len = toBad;
        }
        *bytes = len;
        return 0;
    }
};

struct FakeTlbIo {
    std::vector<uint64_t> tlbivalWrites;
    uint32_t tlbsyncWrites = 0;

    static int rd32(void *, size_t off, uint32_t *val)
    {
        if ((off & 0xfffu) == 0x7f4u) *val = 0;  // TLBSTATUS.SACTIVE == 0
        else *val = 0;
        return 0;
    }
    static int rd64(void *, size_t, uint64_t *val) { *val = 0; return 0; }
    static int wr32(void *c, size_t off, uint32_t)
    {
        auto *f = static_cast<FakeTlbIo *>(c);
        if ((off & 0xfffu) == 0x7f0u) ++f->tlbsyncWrites;
        return 0;
    }
    static int wr64(void *c, size_t off, uint64_t val)
    {
        auto *f = static_cast<FakeTlbIo *>(c);
        if ((off & 0xfffu) == 0x620u) f->tlbivalWrites.push_back(val);
        return 0;
    }
    static int barrier(void *) { return 0; }

    ArmSmmu4KIo io() { return {this, 0x40000, rd32, rd64, wr32, wr64, barrier}; }
};

ArmSmmu4KPagedSpace makeSpace(TablePool &pool, unsigned inputBits = 36)
{
    ArmSmmu4KPagedSpace s{};
    const ArmSmmu4KPagedConfig cfg = {inputBits, 40, 0, 0};
    const ArmSmmu4KPagedPages hooks = pool.hooks();
    CHECK(ArmSmmu4KPagedInit(&s, &cfg, &hooks) == ArmSmmu4KSuccess);
    return s;
}

void testAligned2MiBSuperpagesAndTlbSteps()
{
    TablePool pool(256);
    ArmSmmu4KPagedSpace s = makeSpace(pool, 36);
    ArmSmmu4KPagedReservation r{};
    ArmSmmu4KPagedPlan plan{};
    const ArmSmmu4KPagedAttrs attrs = {ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};

    // Map 16 MiB contiguous 2 MiB-aligned BO using WorstCase reservation (as NativeAdrenoVm does).
    const uint64_t iova = 0x20000000ull;
    const uint64_t pa = 0x100000000ull;
    const uint64_t bytes = 8 * kBlock2M;
    LinearRun lr{pa, bytes, -1};
    const ArmSmmu4KPagedRuns runs = {&lr, LinearRun::get};

    const size_t wc = ArmSmmu4KPagedWorstCase(&s, iova, bytes);
    CHECK(wc == 9);  // 1 L2 + 8 worst-case L3
    CHECK(ArmSmmu4KPagedReserve(&s, wc, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, iova, bytes, &runs, &attrs, &plan) == ArmSmmu4KSuccess);

    // 8 L2 blocks written, ONLY 1 new table page (L2), ZERO L3 tables allocated, 8 unused L3 pages left in reservation!
    CHECK(plan.blocks_2m == 8);
    CHECK(plan.leaves == 8 * 512);
    CHECK(plan.tables_new == 1);
    CHECK(s.counters.level_pages[3] == 0);
    CHECK(s.counters.level_pages[2] == 1);
    CHECK(r.pages == 8);
    ArmSmmu4KPagedCancel(&s, &r);
    CHECK(r.pages == 0);

    // Lookup across start, middle, and end of blocks returns the exact L2 block descriptor (bits[1:0] == 0b01, no bit 52).
    for (uint64_t b = 0; b < 8; ++b) {
        const uint64_t expect = ArmSmmu4KPagedBlock(&attrs, pa + b * kBlock2M);
        CHECK((expect & 3u) == 1u);
        CHECK((expect & (1ull << 52)) == 0);
        for (uint64_t off : {uint64_t(0), kPage, 255 * kPage, kBlock2M - kPage}) {
            uint64_t desc = 0;
            CHECK(ArmSmmu4KPagedLookup(&s, iova + b * kBlock2M + off, &desc) == ArmSmmu4KSuccess);
            CHECK(desc == expect);
        }
    }

    // Audit accepts 2 MiB L2 blocks cleanly.
    const ArmSmmu4KPagedRecord rec = {iova, bytes, attrs, &runs};
    ArmSmmu4KPagedAuditResult audit{};
    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KSuccess && audit.why == ArmSmmu4KPagedAuditOk);
    CHECK(audit.leaves == 8 * 512 && audit.tables == 2);

    // Unmap without retirement -> 1 coalesced 2 MiB TLB run with 8 TLBIVAL ops (512x reduction vs 4096 pages, no TLBIASID!).
    CHECK(ArmSmmu4KPagedUnmap(&s, iova, bytes, &attrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    CHECK(plan.kind == ArmSmmu4KPagedTlbPages);
    CHECK(plan.blocks_2m == 8 && plan.leaves == 8 * 512);
    CHECK(plan.tlb_run_count == 1 && plan.tlb_ops == 8);
    CHECK(plan.tlb_runs[0].iova == iova && plan.tlb_runs[0].bytes == bytes && plan.tlb_runs[0].stride == kBlock2M);
    CHECK(plan.kept_empty == 1);

    // ArmSmmu4KSyncContextTlbSteps emits exactly 8 CBn_TLBIVAL writes spaced by 2 MiB + 1 TLBSYNC.
    FakeTlbIo fakeIo;
    const ArmSmmu4KIo io = fakeIo.io();
    ArmSmmu4KProgramResult prog{};
    CHECK(ArmSmmu4KSyncContextTlbSteps(&io, 0x10000, 7, plan.tlb_runs, plan.tlb_run_count, 16, &prog) == ArmSmmu4KSuccess);
    CHECK(prog.tlb_synchronized == 1);
    CHECK(fakeIo.tlbsyncWrites == 1);
    CHECK(fakeIo.tlbivalWrites.size() == 8);
    for (uint64_t b = 0; b < 8; ++b) {
        const uint64_t want = (((iova + b * kBlock2M) >> 12) & ((1ull << 44) - 1)) | (7ull << 48);
        CHECK(fakeIo.tlbivalWrites[b] == want);
    }

    // ArmSmmu4KSyncContextTlbSteps MUST reject 64 KiB stride (only 4 KiB and 2 MiB true leaf strides are legal!).
    const ArmSmmu4KTlbRun badStride = {iova, 64 * 1024, 64 * 1024};
    CHECK(ArmSmmu4KSyncContextTlbSteps(&io, 0x10000, 7, &badStride, 1, 16, &prog) == ArmSmmu4KArgument);
    CHECK(fakeIo.tlbivalWrites.size() == 8);

    // TrimRange reclaims the empty L2 table cleanly.
    uint64_t retired[16]{};
    ArmSmmu4KPagedPlan trimPlan{};
    CHECK(ArmSmmu4KPagedTrimRange(&s, iova, bytes, retired, 16, &trimPlan) == ArmSmmu4KSuccess);
    CHECK(trimPlan.retired == 1 && trimPlan.walk == 1 && trimPlan.kind == ArmSmmu4KPagedTlbAsid);
    ArmSmmu4KPagedRelease(&s, retired, trimPlan.retired);
    CHECK(s.counters.table_pages == 1 && s.counters.leaves == 0);
    CHECK(ArmSmmu4KPagedTeardown(&s) == ArmSmmu4KSuccess && pool.outstanding == 0 && pool.violations == 0);
}

void testMixed4KAnd2MBoundariesAndNon2MPa()
{
    TablePool pool(256);
    ArmSmmu4KPagedSpace s = makeSpace(pool, 36);
    ArmSmmu4KPagedReservation r{};
    ArmSmmu4KPagedPlan plan{};
    const ArmSmmu4KPagedAttrs attrs = {ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};

    // 4 KiB head before 2 MiB boundary + 2 x 2 MiB aligned middle + 4 KiB tail after.
    const uint64_t iova = 0x20000000ull + kBlock2M - kPage;
    const uint64_t pa = 0x100000000ull + kBlock2M - kPage;
    const uint64_t bytes = kPage + 2 * kBlock2M + kPage;
    LinearRun lr{pa, bytes, -1};
    const ArmSmmu4KPagedRuns runs = {&lr, LinearRun::get};

    size_t need = 0;
    CHECK(ArmSmmu4KPagedNeed(&s, iova, bytes, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, iova, bytes, &runs, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&s, &r);

    CHECK(plan.blocks_2m == 2);
    CHECK(plan.leaves == 1026);
    CHECK(s.counters.level_pages[3] == 2);  // head L3 + tail L3 only; middle 2 slots are L2 blocks

    // Verify no bit 52 (contiguous hint) is ever set on any 4 KiB L3 leaf, even for 64 KiB aligned runs.
    const uint64_t iova64k = 0x30000000ull;
    const uint64_t pa64k = 0x120010000ull;  // 64 KiB aligned, NOT 2 MiB aligned
    LinearRun lr64k{pa64k, kBlock2M, -1};
    const ArmSmmu4KPagedRuns runs64k = {&lr64k, LinearRun::get};
    CHECK(ArmSmmu4KPagedNeed(&s, iova64k, kBlock2M, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, iova64k, kBlock2M, &runs64k, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&s, &r);
    CHECK(plan.blocks_2m == 0);
    for (uint64_t p = 0; p < 512; ++p) {
        uint64_t d = 0;
        CHECK(ArmSmmu4KPagedLookup(&s, iova64k + p * kPage, &d) == ArmSmmu4KSuccess);
        CHECK((d & 3u) == 3u);
        CHECK((d & (1ull << 52)) == 0);
    }

    // Audit both mixed and non-2M-aligned records.
    const ArmSmmu4KPagedRecord recs[2] = {
        {iova, bytes, attrs, &runs},
        {iova64k, kBlock2M, attrs, &runs64k},
    };
    ArmSmmu4KPagedAuditResult audit{};
    CHECK(ArmSmmu4KPagedAudit(&s, recs, 2, &audit) == ArmSmmu4KSuccess && audit.why == ArmSmmu4KPagedAuditOk);

    // Unmap mixed BO -> 3 TLB runs (4 KiB + 4 MiB @ 2 MiB stride + 4 KiB) -> only 4 TLBIVAL ops!
    CHECK(ArmSmmu4KPagedUnmap(&s, iova, bytes, &attrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    CHECK(plan.kind == ArmSmmu4KPagedTlbPages);
    CHECK(plan.tlb_run_count == 3 && plan.tlb_ops == 4);
    CHECK(plan.tlb_runs[0].stride == kPage && plan.tlb_runs[0].bytes == kPage);
    CHECK(plan.tlb_runs[1].stride == kBlock2M && plan.tlb_runs[1].bytes == 2 * kBlock2M);
    CHECK(plan.tlb_runs[2].stride == kPage && plan.tlb_runs[2].bytes == kPage);

    // Unmap the 4K-backed 2 MiB BO with eager retirement -> retires L3 and L2.
    uint64_t retired[16]{};
    CHECK(ArmSmmu4KPagedUnmap(&s, iova64k, kBlock2M, &attrs, retired, 16, &plan) == ArmSmmu4KSuccess);
    CHECK(plan.walk == 1 && plan.kind == ArmSmmu4KPagedTlbAsid && plan.retired == 1);  // L3 retired (L2 still holds empty L3s from mixed BO)
    ArmSmmu4KPagedRelease(&s, retired, plan.retired);
    CHECK(ArmSmmu4KPagedTrim(&s, retired, 16, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedRelease(&s, retired, plan.retired);
    CHECK(s.counters.table_pages == 1 && s.counters.leaves == 0);
    CHECK(ArmSmmu4KPagedTeardown(&s) == ArmSmmu4KSuccess && pool.outstanding == 0 && pool.violations == 0);
}

void testZeroMutationRefusalsAndRollback()
{
    TablePool pool(256);
    ArmSmmu4KPagedSpace s = makeSpace(pool, 36);
    ArmSmmu4KPagedReservation r{};
    ArmSmmu4KPagedPlan plan{};
    const ArmSmmu4KPagedAttrs rw = {ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
    const ArmSmmu4KPagedAttrs ro = {ArmSmmu4KRead, 1, 3};

    // Map a 2 MiB block at end of L1[0] (0x3FE00000) and a 2 MiB block at start of L1[1] (0x40000000).
    LinearRun lr0{0x100000000ull, kBlock2M, -1};
    LinearRun lr1{0x100200000ull, kBlock2M, -1};
    const ArmSmmu4KPagedRuns runs0 = {&lr0, LinearRun::get};
    const ArmSmmu4KPagedRuns runs1 = {&lr1, LinearRun::get};

    size_t need = 0;
    CHECK(ArmSmmu4KPagedNeed(&s, kGiB - kBlock2M, kBlock2M, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, kGiB - kBlock2M, kBlock2M, &runs0, &rw, &plan) == ArmSmmu4KSuccess && plan.blocks_2m == 1);
    ArmSmmu4KPagedCancel(&s, &r);

    CHECK(ArmSmmu4KPagedNeed(&s, kGiB, kBlock2M, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, kGiB, kBlock2M, &runs1, &rw, &plan) == ArmSmmu4KSuccess && plan.blocks_2m == 1);
    ArmSmmu4KPagedCancel(&s, &r);

    const uint64_t genBefore = s.generation;
    const auto snap = pool.snapshot();

    // 1. Cross-L1 partial 2 MiB block unmap: [1 GiB - 2 MiB, 1 GiB + 1 MiB) covers all of L1[0]'s block
    //    and half of L1[1]'s block. MUST fail cleanly BEFORE any mutation, leaving L1[0] intact and poisoned == 0!
    CHECK(ArmSmmu4KPagedUnmap(&s, kGiB - kBlock2M, kBlock2M + kBlock2M / 2, &rw, nullptr, 0, &plan) == ArmSmmu4KStateMismatch);
    CHECK(s.poisoned == 0);
    CHECK(s.generation == genBefore);
    CHECK(pool.same(snap));

    // 2. Single-block partial unmap (first 4 KiB or middle 4 KiB) -> zero mutation, poisoned == 0.
    CHECK(ArmSmmu4KPagedUnmap(&s, kGiB, kPage, &rw, nullptr, 0, &plan) == ArmSmmu4KStateMismatch);
    CHECK(ArmSmmu4KPagedUnmap(&s, kGiB + kPage, kBlock2M - kPage, &rw, nullptr, 0, &plan) == ArmSmmu4KStateMismatch);
    CHECK(s.poisoned == 0 && s.generation == genBefore && pool.same(snap));

    // 3. Attribute mismatch on 2 MiB L2 block -> zero mutation, poisoned == 0.
    CHECK(ArmSmmu4KPagedUnmap(&s, kGiB, kBlock2M, &ro, nullptr, 0, &plan) == ArmSmmu4KStateMismatch);
    CHECK(s.poisoned == 0 && s.generation == genBefore && pool.same(snap));

    // 4. Overlap refusal against existing 2 MiB L2 block (start and interior) -> zero mutation, rolled_back == 0.
    LinearRun lrOver{0x100400000ull, kPage, -1};
    const ArmSmmu4KPagedRuns runsOver = {&lrOver, LinearRun::get};
    CHECK(ArmSmmu4KPagedMap(&s, &r, kGiB + 64 * kPage, kPage, &runsOver, &rw, &plan) == ArmSmmu4KOverlap);
    CHECK(plan.rolled_back == 0 && s.poisoned == 0 && s.generation == genBefore && pool.same(snap));

    // 5. Mid-map capacity refusal (reservation 1 page short across multiple L1/L2 slots) ->
    //    zero mutation, rolled_back == 0, poisoned == 0, reservation intact!
    const uint64_t capIova = 2 * kGiB - kPage;
    const uint64_t capBytes = 3 * kBlock2M;
    LinearRun lrCap{0x110000000ull, capBytes, -1};
    const ArmSmmu4KPagedRuns runsCap = {&lrCap, LinearRun::get};
    CHECK(ArmSmmu4KPagedNeed(&s, capIova, capBytes, &need) == ArmSmmu4KSuccess && need >= 4);
    CHECK(ArmSmmu4KPagedReserve(&s, need - 1, &r) == ArmSmmu4KSuccess && r.pages == need - 1);
    const auto snapCap = pool.snapshot();
    CHECK(ArmSmmu4KPagedMap(&s, &r, capIova, capBytes, &runsCap, &rw, &plan) == ArmSmmu4KCapacity);
    CHECK(plan.rolled_back == 0 && s.poisoned == 0 && s.generation == genBefore);
    CHECK(r.pages == need - 1);
    CHECK(pool.same(snapCap));
    ArmSmmu4KPagedCancel(&s, &r);

    // 6. Malformed physical run AFTER writing a 2 MiB L2 block rolls back cleanly (clears L2 block, leaves tables auditable).
    LinearRun lrBad{0x120000000ull, 2 * kBlock2M, int64_t(kBlock2M)};
    const ArmSmmu4KPagedRuns runsBad = {&lrBad, LinearRun::get};
    CHECK(ArmSmmu4KPagedNeed(&s, 4 * kGiB, 2 * kBlock2M, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, 4 * kGiB, 2 * kBlock2M, &runsBad, &rw, &plan) == ArmSmmu4KBadRange);
    CHECK(plan.rolled_back == 1 && plan.kind == ArmSmmu4KPagedTlbAsid && s.poisoned == 0);
    ArmSmmu4KPagedCancel(&s, &r);
    uint64_t desc = 1;
    CHECK(ArmSmmu4KPagedLookup(&s, 4 * kGiB, &desc) == ArmSmmu4KSuccess && desc == 0);

    // Existing L1[0] and L1[1] 2 MiB blocks are still completely intact, auditable, and unmappable!
    const ArmSmmu4KPagedRecord recs[2] = {
        {kGiB - kBlock2M, kBlock2M, rw, &runs0},
        {kGiB, kBlock2M, rw, &runs1},
    };
    ArmSmmu4KPagedAuditResult audit{};
    CHECK(ArmSmmu4KPagedAudit(&s, recs, 2, &audit) == ArmSmmu4KSuccess && audit.why == ArmSmmu4KPagedAuditOk);

    uint64_t retired[16]{};
    CHECK(ArmSmmu4KPagedUnmap(&s, kGiB - kBlock2M, 2 * kBlock2M, &rw, retired, 16, &plan) == ArmSmmu4KSuccess);
    CHECK(plan.blocks_2m == 2 && plan.retired == 2 && plan.walk == 1 && plan.kind == ArmSmmu4KPagedTlbAsid);
    ArmSmmu4KPagedRelease(&s, retired, plan.retired);
    CHECK(ArmSmmu4KPagedTrim(&s, retired, 16, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedRelease(&s, retired, plan.retired);
    CHECK(s.counters.table_pages == 1 && s.counters.leaves == 0);
    CHECK(ArmSmmu4KPagedTeardown(&s) == ArmSmmu4KSuccess && pool.outstanding == 0 && pool.violations == 0);
}

void testAuditNegativeL2BlockCases()
{
    TablePool pool(128);
    ArmSmmu4KPagedSpace s = makeSpace(pool, 36);
    ArmSmmu4KPagedReservation r{};
    ArmSmmu4KPagedPlan plan{};
    const ArmSmmu4KPagedAttrs rw = {ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};

    const uint64_t iova = 0x40000000ull;
    const uint64_t pa = 0x100000000ull;
    LinearRun lr{pa, kBlock2M, -1};
    const ArmSmmu4KPagedRuns runs = {&lr, LinearRun::get};
    size_t need = 0;
    CHECK(ArmSmmu4KPagedNeed(&s, iova, kBlock2M, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&s, need, &r) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&s, &r, iova, kBlock2M, &runs, &rw, &plan) == ArmSmmu4KSuccess && plan.blocks_2m == 1);
    ArmSmmu4KPagedCancel(&s, &r);

    const uint64_t l2Pa = s.root[1] & kPaMask;
    uint64_t *l2 = pool.page(l2Pa);
    const uint64_t orig = l2[0];
    const ArmSmmu4KPagedRecord rec = {iova, kBlock2M, rw, &runs};
    ArmSmmu4KPagedAuditResult audit{};

    // Misaligned output address bits [20:12] in an L2 block -> AuditWrongLeaf.
    l2[0] = orig | kPage;
    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KStateMismatch && audit.why == ArmSmmu4KPagedAuditWrongLeaf);
    l2[0] = orig;

    // Corrupted attribute bit (AP[2] read-only bit) -> AuditWrongLeaf.
    l2[0] = orig ^ (1ull << 7);
    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KStateMismatch && audit.why == ArmSmmu4KPagedAuditWrongLeaf);
    l2[0] = orig;

    // Stray L2 block outside any record -> AuditStrayLeaf.
    l2[1] = ArmSmmu4KPagedBlock(&rw, pa + kBlock2M);
    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KStateMismatch &&
          audit.why == ArmSmmu4KPagedAuditStrayLeaf && audit.iova == iova + kBlock2M);
    l2[1] = 0;

    // Unsupported L1 1 GiB block descriptor -> AuditBadTable.
    s.root[2] = ArmSmmu4KPagedBlock(&rw, pa + 2 * kBlock2M);
    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KStateMismatch &&
          audit.why == ArmSmmu4KPagedAuditBadTable && audit.iova == 2 * kGiB);
    s.root[2] = 0;

    CHECK(ArmSmmu4KPagedAudit(&s, &rec, 1, &audit) == ArmSmmu4KSuccess && audit.why == ArmSmmu4KPagedAuditOk);
    CHECK(ArmSmmu4KPagedTeardown(&s) == ArmSmmu4KSuccess && pool.outstanding == 0 && pool.violations == 0);
}

}  // namespace

int main()
{
    testAligned2MiBSuperpagesAndTlbSteps();
    testMixed4KAnd2MBoundariesAndNon2MPa();
    testZeroMutationRefusalsAndRollback();
    testAuditNegativeL2BlockCases();
    std::printf("PASS: gpu paged-superpages (2 MiB L2 blocks, 512x TLBIVAL steps, mixed 4K+2M, "
                "zero-mutation cross-L1/capacity refusals, rollback, audit, trim & teardown)\n");
    return 0;
}
