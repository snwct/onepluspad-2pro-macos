// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for NativeAdrenoVm paged-mode sparse per-PFN cross-class alias index.
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoMeter.h"
#include "NativeAdrenoSmmuContext.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) { CHECK(out); *out = {}; return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t bytes, NativeAdrenoCacheOperation op) {
    ++fixture.cache_calls; fixture.cache_operations.push_back(unsigned(op)); (void)bytes; return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t bytes, NativeAdrenoCacheOperation) {
    ++fixture.physical_calls; fixture.physical_bytes += bytes; return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *s, size_t c, bool) { return s && c ? kIOReturnSuccess : kIOReturnBadArgument; }
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *s, size_t c, uint32_t *r) { if (r) *r = 0; return s && c ? kIOReturnSuccess : kIOReturnBadArgument; }

namespace {
constexpr uint64_t PG = 4096;
constexpr uint64_t MiB = 1024ULL * 1024ULL;
constexpr uint64_t GiB = 1024ULL * MiB;

A830SmmuModel gModel;
ArmSmmu4KIo gTableIo;
NativeAdrenoSmmuProgrammer gProg;
const ArmSmmu4KStream gRoutes[2] = {{0, 0}, {3, 1}};

IOReturn pVerify(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
IOReturn pFault(void *, unsigned, const ArmSmmu4KStream *, size_t) { return kIOReturnSuccess; }
IOReturn pUnused(void *, unsigned, const ArmSmmu4KStream *) { CHECK(0); return kIOReturnUnsupported; }
IOReturn pUnusedProg(void *, unsigned, const ArmSmmu4KContextImage *, uint64_t, NativeAdrenoSmmuProgramReport *) { CHECK(0); return 1; }
IOReturn pUnusedDis(void *, unsigned) { CHECK(0); return kIOReturnUnsupported; }

struct PagedVmHarness {
    NativeAdrenoVm vm;
    NativeAdrenoSmmuContext smmu;
    uint64_t root = 0;

    void up(uint64_t cap = 4ULL * GiB) {
        gModel.boot(91);
        gTableIo = gModel.io;
        gProg = {nullptr, &gTableIo, 0x4C017E18, 0x40000015, 0x5511, pUnused, pUnusedProg, pUnused, pVerify, pFault, pUnusedDis};
        NativeAdrenoVmPagedConfig c;
        c.input_bits = 36;
        c.output_bits = 36;
        c.aperture = 64ULL * GiB;
        c.cap_bytes = cap;
        c.reserve_bytes = 256ULL * MiB;
        // Production NativeAdrenoGpuContext leaves alias_scratch null in paged mode (reclaiming 2 MiB permanent heap).
        c.alias_scratch = nullptr;
        c.alias_scratch_entries = 0;
        CHECK(vm.preparePaged(c, &root) == kIOReturnSuccess);
        CHECK(smmu.preparePaged(root, c.aperture, size_t(c.aperture / PG), 0, 1, 4000, c.output_bits, c.input_bits) == kIOReturnSuccess);
        NativeAdrenoSmmuBinding b{&gProg, smmu.configHandle(), 0, A830SmmuModel::cb(0), gRoutes, 2};
        CHECK(vm.attachPaged(b, 1000) == kIOReturnSuccess);
        CHECK(vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);
    }
    void down() {
        CHECK(vm.detach() == kIOReturnSuccess);
        CHECK(vm.releasePaged() == kIOReturnSuccess);
    }
};

void resetFixture(uint64_t basePa = 0x800000000ULL) {
    fixture = MemoryFixture{};
    fixture.next_physical = basePa;
    fixture.mode = ScatterUnlessContiguous;
}

void importAt(NativeAdrenoMemory &mem, uint64_t basePa, size_t pages) {
    const uint64_t saved = fixture.next_physical;
    fixture.next_physical = basePa;
    CHECK(mem.importTask(reinterpret_cast<void *>(0x2), 0x100000000ULL, pages * PG, 36, pages * PG) == kIOReturnSuccess);
    if (fixture.next_physical < saved) fixture.next_physical = saved;
}

IOMemoryDescriptor *makeScanoutDesc(uint64_t pa, size_t bytes) {
    const uint64_t saved = fixture.next_physical;
    fixture.next_physical = pa;
    auto *d = IOMemoryDescriptor::withAddressRange(0x200000000ULL, bytes, kIOMemoryMapperNone, reinterpret_cast<void *>(0x2));
    CHECK(d != nullptr);
    if (fixture.next_physical < saved) fixture.next_physical = saved;
    return d;
}

void testCrossClassAndRefcounting() {
    resetFixture(0x800000000ULL);
    PagedVmHarness h;
    h.up();
    NativeAdrenoVm::setCoherence(2);

    // 1. Own BO (cls=4) vs coherent import (cls=7) overlapping one page -> refused with exact PA and IOVA.
    NativeAdrenoMemory own1, impConflict;
    CHECK(own1.allocate(16 * PG, 36, false, 16 * PG) == kIOReturnSuccess);
    CHECK(own1.spanCount() == 16);
    uint64_t hOwn1 = 0;
    CHECK(h.vm.mapClient(&own1, 0x20000000ULL, 3, 0, 2, &hOwn1) == kIOReturnSuccess);

    importAt(impConflict, own1.spans()[7].physical, 4);
    uint64_t hImp = 0;
    NativeAdrenoVmRefusal ref{};
    CHECK(h.vm.mapClient(&impConflict, 0x30000000ULL, 3, 1, 3, &hImp, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    CHECK(ref.a == own1.spans()[7].physical);
    CHECK(ref.b == 0x20000000ULL);

    // 2. Reverse order (BoCpuMap -> BoImport -> BoMap(import, cls=7) -> BoMap(ownBo, cls=4)):
    // own BO overlapping an already-mapped cross-class import MUST also be refused (preserves single-class invariant).
    NativeAdrenoMemory impFirst, ownOverlap;
    const uint64_t revPa = 0x8F0000000ULL;
    importAt(impFirst, revPa, 2);
    const uint64_t savedForOwn = fixture.next_physical;
    fixture.next_physical = revPa;
    CHECK(ownOverlap.allocate(PG, 36, true, PG) == kIOReturnSuccess);
    fixture.next_physical = savedForOwn;
    uint64_t hImpFirst = 0, hOwnBad = 0;
    CHECK(h.vm.mapClient(&impFirst, 0x20800000ULL, 3, 1, 3, &hImpFirst) == kIOReturnSuccess);
    ref = {};
    CHECK(h.vm.mapClient(&ownOverlap, 0x20900000ULL, 3, 0, 2, &hOwnBad, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    CHECK(ref.a == revPa);
    CHECK(ref.b == 0x20800000ULL);
    CHECK(h.vm.unmap(hImpFirst) == kIOReturnSuccess);
    // Once the import unmaps, own BO at revPa succeeds cleanly.
    CHECK(h.vm.mapClient(&ownOverlap, 0x20900000ULL, 3, 0, 2, &hOwnBad) == kIOReturnSuccess);
    CHECK(h.vm.unmap(hOwnBad) == kIOReturnSuccess);
    CHECK(impFirst.release() == kIOReturnSuccess);
    CHECK(ownOverlap.release() == kIOReturnSuccess);

    // 3. Contiguous own BO crossing a 4 MiB leaf boundary (0x8003FF000..0x800402000).
    NativeAdrenoMemory crossBoundary, crossImp;
    const uint64_t savedNext = fixture.next_physical;
    fixture.next_physical = 0x8003FF000ULL;
    CHECK(crossBoundary.allocate(3 * PG, 36, true, 3 * PG) == kIOReturnSuccess);
    CHECK(crossBoundary.spanCount() == 1);
    fixture.next_physical = savedNext;
    uint64_t hCross = 0;
    CHECK(h.vm.mapClient(&crossBoundary, 0x21000000ULL, 3, 0, 2, &hCross) == kIOReturnSuccess);

    importAt(crossImp, 0x800400000ULL, 2);
    ref = {};
    CHECK(h.vm.mapClient(&crossImp, 0x30100000ULL, 3, 1, 3, &hImp, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    CHECK(ref.a == 0x800400000ULL);
    CHECK(ref.b == 0x21000000ULL);
    CHECK(h.vm.unmap(hCross) == kIOReturnSuccess);
    CHECK(crossBoundary.release() == kIOReturnSuccess);
    CHECK(crossImp.release() == kIOReturnSuccess);

    // 4. Same-class overlapping imports: allowed; partial unmap preserves alias protection; full unmap clears it.
    NativeAdrenoMemory imp1, imp2;
    const uint64_t sharedBase = 0x910000000ULL;
    importAt(imp1, sharedBase, 4);
    importAt(imp2, sharedBase + 2 * PG, 4);
    uint64_t hS1 = 0, hS2 = 0;
    CHECK(h.vm.mapClient(&imp1, 0x31000000ULL, 3, 1, 3, &hS1) == kIOReturnSuccess);
    CHECK(h.vm.mapClient(&imp2, 0x32000000ULL, 3, 1, 3, &hS2) == kIOReturnSuccess);

    CHECK(h.vm.unmap(hS1) == kIOReturnSuccess);
    NativeAdrenoMemory scan;
    auto *scanDesc = makeScanoutDesc(sharedBase + 2 * PG, PG);
    CHECK(scan.importDevice(scanDesc, 0, PG) == kIOReturnSuccess);
    uint64_t hScan = 0;
    ref = {};
    CHECK(h.vm.mapClient(&scan, 0x33000000ULL, 3, 0, 2, &hScan, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    CHECK(ref.a == sharedBase + 2 * PG);
    CHECK(ref.b == 0x32000000ULL);

    CHECK(h.vm.unmap(hS2) == kIOReturnSuccess);
    CHECK(h.vm.mapClient(&scan, 0x33000000ULL, 3, 0, 2, &hScan) == kIOReturnSuccess);

    ref = {};
    CHECK(h.vm.mapClient(&imp2, 0x34000000ULL, 3, 1, 3, &hS2, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    CHECK(ref.a == sharedBase + 2 * PG);
    CHECK(ref.b == 0x33000000ULL);
    CHECK(h.vm.unmap(hScan) == kIOReturnSuccess);
    CHECK(scan.release() == kIOReturnSuccess);
    scanDesc->release();

    // 5. Privileged mapping (ArmSmmu4KPrivileged) is excluded from unprivileged alias tracking.
    NativeAdrenoMemory priv, unprivImp;
    const uint64_t privPa = 0x920000000ULL;
    fixture.next_physical = privPa;
    CHECK(priv.allocate(PG, 36, true, PG) == kIOReturnSuccess);
    uint64_t hPriv = 0;
    CHECK(h.vm.map(&priv, 0, 0x35000000ULL, ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged, 0, 2, &hPriv) == kIOReturnSuccess);
    importAt(unprivImp, privPa, 1);
    CHECK(h.vm.mapClient(&unprivImp, 0x36000000ULL, 3, 1, 3, &hImp) == kIOReturnSuccess);
    CHECK(h.vm.unmap(hImp) == kIOReturnSuccess);
    CHECK(h.vm.unmap(hPriv) == kIOReturnSuccess);
    CHECK(priv.release() == kIOReturnSuccess);
    CHECK(unprivImp.release() == kIOReturnSuccess);

    // 6. 35 simultaneous same-class mappings of one page (verifying 30-bit refcount accuracy across all maps/unmaps).
    constexpr unsigned kMany = 35;
    NativeAdrenoMemory many[kMany];
    uint64_t hMany[kMany]{};
    const uint64_t overPa = 0x950000000ULL;
    for (unsigned i = 0; i < kMany; ++i) {
        importAt(many[i], overPa, 1);
        CHECK(h.vm.mapClient(&many[i], 0x40000000ULL + uint64_t(i) * 0x10000ULL, 3, 1, 3, &hMany[i]) == kIOReturnSuccess);
    }
    NativeAdrenoMemory scanMulti;
    auto *ovDesc = makeScanoutDesc(overPa, PG);
    CHECK(scanMulti.importDevice(ovDesc, 0, PG) == kIOReturnSuccess);
    ref = {};
    CHECK(h.vm.mapClient(&scanMulti, 0x50000000ULL, 3, 0, 2, &hScan, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);
    for (unsigned i = 0; i < kMany; ++i) {
        CHECK(h.vm.unmap(hMany[i]) == kIOReturnSuccess);
        CHECK(many[i].release() == kIOReturnSuccess);
    }
    CHECK(h.vm.mapClient(&scanMulti, 0x50000000ULL, 3, 0, 2, &hScan) == kIOReturnSuccess);
    CHECK(h.vm.unmap(hScan) == kIOReturnSuccess);
    CHECK(scanMulti.release() == kIOReturnSuccess);
    ovDesc->release();

    CHECK(h.vm.unmap(hOwn1) == kIOReturnSuccess);
    CHECK(own1.release() == kIOReturnSuccess);
    CHECK(impConflict.release() == kIOReturnSuccess);
    CHECK(imp1.release() == kIOReturnSuccess);
    CHECK(imp2.release() == kIOReturnSuccess);
    h.down();
}

void testOomCleanFailure() {
    resetFixture(0x800000000ULL);
    PagedVmHarness h;
    h.up();
    NativeAdrenoVm::setCoherence(2);

    NativeAdrenoMemory own1, impConflict;
    CHECK(own1.allocate(4 * PG, 36, false, 4 * PG) == kIOReturnSuccess);
    importAt(impConflict, own1.spans()[2].physical, 2);

    // Force metadata OOM during growAlias: map must fail cleanly with kIOReturnNoMemory, populate *refusal
    // with memory and VM snapshot, leave VM unpoisoned, and recover completely once memory is available.
    uint64_t hOwn1 = 0, hBad = 0;
    NativeAdrenoVmRefusal ref{};
    fixture.metadata_fail = true;
    CHECK(h.vm.mapClient(&own1, 0x20000000ULL, 3, 0, 2, &hOwn1, 0, 0, &ref) == kIOReturnNoMemory);
    CHECK(hOwn1 == 0);
    CHECK(ref.why == NativeAdrenoVmWhyTables);
    CHECK(ref.memory == &own1);
    CHECK(ref.capacity == NativeAdrenoVmMaxObjects);
    fixture.metadata_fail = false;

    CHECK(h.vm.mapClient(&own1, 0x20000000ULL, 3, 0, 2, &hOwn1) == kIOReturnSuccess);
    ref = {};
    CHECK(h.vm.mapClient(&impConflict, 0x31000000ULL, 3, 1, 3, &hBad, 0, 0, &ref) == kIOReturnBadArgument);
    CHECK(ref.why == NativeAdrenoVmWhyAlias);

    CHECK(h.vm.unmap(hOwn1) == kIOReturnSuccess);
    CHECK(own1.release() == kIOReturnSuccess);
    CHECK(impConflict.release() == kIOReturnSuccess);
    h.down();
}

void testConcurrentGrowAlias() {
    resetFixture(0x800000000ULL);
    PagedVmHarness h;
    h.up(4ULL * GiB);
    NativeAdrenoVm::setCoherence(2);

    // Pre-allocate distinct BOs across separate 4 MiB physical regions (well past the table chunks at 0x800000000)
    // for 4 concurrent worker threads, exercising concurrent growAlias() bucket resizes and VM_LOCKED readers/writers.
    constexpr size_t kThreads = 4, kPerThread = 24;
    std::vector<NativeAdrenoMemory> bos(kThreads * kPerThread);
    for (size_t t = 0; t < kThreads; ++t) {
        for (size_t i = 0; i < kPerThread; ++i) {
            const uint64_t pa = 0x900000000ULL + (t * kPerThread + i) * (4ULL * MiB);
            if (t % 2 == 0) {
                fixture.next_physical = pa;
                CHECK(bos[t * kPerThread + i].allocate(4 * PG, 36, false, 4 * PG) == kIOReturnSuccess);
            } else {
                importAt(bos[t * kPerThread + i], pa, 4);
            }
        }
    }

    std::atomic<bool> start{false};
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (size_t t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {}
            const uint64_t baseIova = 0x100000000ULL + uint64_t(t) * (256ULL * MiB);
            for (int pass = 0; pass < 3; ++pass) {
                uint64_t handles[kPerThread]{};
                for (size_t i = 0; i < kPerThread; ++i) {
                    const unsigned wb = (t % 2 == 0) ? 0u : 1u;
                    const unsigned sh = (t % 2 == 0) ? 2u : 3u;
                    if (h.vm.mapClient(&bos[t * kPerThread + i], baseIova + uint64_t(i) * (4ULL * MiB), 3, wb, sh, &handles[i]) != kIOReturnSuccess)
                        failures.fetch_add(1, std::memory_order_relaxed);
                }
                for (size_t i = 0; i < kPerThread; ++i) {
                    if (handles[i] && h.vm.unmap(handles[i]) != kIOReturnSuccess)
                        failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto &w : workers) w.join();
    CHECK(failures.load() == 0);
    for (auto &b : bos) CHECK(b.release() == kIOReturnSuccess);
    h.down();
}

void testScaleNoLinearScan() {
    resetFixture(0x800000000ULL);
    PagedVmHarness h;
    h.up(4ULL * GiB);
    NativeAdrenoVm::setCoherence(2);

    // Measure 4,000-page coherent import latency with 1 own BO (4,096 spans) vs 64 own BOs (262,144 spans across
    // distinct 4 MiB leaves). With O(N) per-PFN indexing, map latency stays independent of total own-BO span count;
    // the previous O(total_vm_spans * log N) scan slows down >20x at 64 own BOs and fails this assertion.
    constexpr size_t kOwnCount = 64;
    constexpr size_t kOwnPages = 4096;
    std::vector<NativeAdrenoMemory> owns(kOwnCount);
    std::vector<uint64_t> hOwns(kOwnCount, 0);
    NativeAdrenoMemory imp;
    importAt(imp, 0xC00000000ULL, 4000);

    CHECK(owns[0].allocate(kOwnPages * PG, 36, false, kOwnPages * PG) == kIOReturnSuccess);
    CHECK(h.vm.mapClient(&owns[0], 0x100000000ULL, 3, 0, 2, &hOwns[0]) == kIOReturnSuccess);

    auto measureImportMs = [&]() -> double {
        uint64_t hImp = 0;
        CHECK(h.vm.mapClient(&imp, 0x80000000ULL, 3, 1, 3, &hImp) == kIOReturnSuccess);
        CHECK(h.vm.unmap(hImp) == kIOReturnSuccess);
        constexpr int kRounds = 10;
        uint64_t mapUs = 0;
        for (int r = 0; r < kRounds; ++r) {
            auto t0 = std::chrono::steady_clock::now();
            CHECK(h.vm.mapClient(&imp, 0x80000000ULL, 3, 1, 3, &hImp) == kIOReturnSuccess);
            auto t1 = std::chrono::steady_clock::now();
            CHECK(h.vm.unmap(hImp) == kIOReturnSuccess);
            mapUs += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        }
        return double(mapUs) / 1000.0 / kRounds;
    };

    const double avg1 = measureImportMs();

    for (size_t i = 1; i < kOwnCount; ++i) {
        CHECK(owns[i].allocate(kOwnPages * PG, 36, false, kOwnPages * PG) == kIOReturnSuccess);
        CHECK(h.vm.mapClient(&owns[i], 0x100000000ULL + uint64_t(i) * (32ULL * MiB), 3, 0, 2, &hOwns[i]) == kIOReturnSuccess);
    }

    const double avg64 = measureImportMs();
    CHECK(avg64 <= avg1 * 5.0 + 1.0);
    std::printf("PASS: paged-alias-index (cross-class own+import, 4MiB boundary, 35x refcount, priv, OOM refusal, 4-thread grow; scale 1->64 own BOs: %.3f -> %.3f ms/map)\n",
        avg1, avg64);

    CHECK(imp.release() == kIOReturnSuccess);
    for (size_t i = 0; i < kOwnCount; ++i) {
        CHECK(h.vm.unmap(hOwns[i]) == kIOReturnSuccess);
        CHECK(owns[i].release() == kIOReturnSuccess);
    }
    h.down();
}

void testNonPagedOnDemandAliasScratch() {
    // Non-paged VM without permanent alias_scratch allocates transient scratch on demand sized to actual spans,
    // restores arena->alias_scratch to nullptr after every check, and falls back safely under metadata OOM.
    for (const bool oomFallback : {false, true}) {
        for (const uint32_t kopt : {uint32_t(NativeAdrenoKoptAll), uint32_t(NativeAdrenoKoptAll & ~NativeAdrenoKoptAliasOnce)}) {
            native_adreno_kopt = kopt;
            resetFixture(0x800000000ULL);
            gModel.boot(91);
            gTableIo = gModel.io;
            gProg = {nullptr, &gTableIo, 0x4C017E18, 0x40000015, 0x5511, pUnused, pUnusedProg, pUnused, pVerify, pFault, pUnusedDis};

            NativeAdrenoMemory tables;
            CHECK(tables.allocate(1027u * PG, 36, true, 1027u * PG) == kIOReturnSuccess);
            NativeAdrenoSmmuContext smmu;
            CHECK(smmu.prepare(&tables, 0, 0, 2ULL * GiB, (2ULL * GiB) / PG, 0, 1, 4000, 36, 32) == kIOReturnSuccess);
            CHECK(smmu.arena()->alias_scratch == nullptr && smmu.arena()->alias_scratch_entries == 0);
            NativeAdrenoSmmuBinding binding{&gProg, smmu.configHandle(), 0, A830SmmuModel::cb(0), gRoutes, 2};
            NativeAdrenoVmRegion lower{&tables, smmu.arenaHandle(), smmu.stateHandle()};
            NativeAdrenoVm vm;
            CHECK(vm.attach(binding, &lower, nullptr, 1024, 1024) == kIOReturnSuccess);
            CHECK(vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);

            NativeAdrenoMemory imp1, impConflict, impDisjoint, impBig;
            importAt(imp1, 0x900000000ULL, 16);
            importAt(impConflict, imp1.spans()[5].physical, 8);
            importAt(impDisjoint, 0x920000000ULL, 16);
            importAt(impBig, 0x940000000ULL, 32);   // > imp1.spanCount(): exercises !indexNew (indexing existing ranges)

            uint64_t h1 = 0, hBad = 0, hGood = 0, hBig = 0;
            CHECK(vm.map(&imp1, 0, 0x20000000ULL, 3, 0, 2, &h1) == kIOReturnSuccess);

            fixture.metadata_fail = oomFallback;
            CHECK(vm.map(&impConflict, 0, 0x21000000ULL, 3, 1, 3, &hBad) == kIOReturnBadArgument);
            CHECK(hBad == 0 && !vm.poisoned());
            CHECK(smmu.arena()->alias_scratch == nullptr && smmu.arena()->alias_scratch_entries == 0);

            CHECK(vm.map(&impDisjoint, 0, 0x22000000ULL, 3, 1, 3, &hGood) == kIOReturnSuccess);
            CHECK(hGood != 0 && !vm.poisoned());
            CHECK(smmu.arena()->alias_scratch == nullptr && smmu.arena()->alias_scratch_entries == 0);

            CHECK(vm.map(&impBig, 0, 0x23000000ULL, 3, 1, 3, &hBig) == kIOReturnSuccess);
            CHECK(hBig != 0 && !vm.poisoned());
            CHECK(smmu.arena()->alias_scratch == nullptr && smmu.arena()->alias_scratch_entries == 0);
            fixture.metadata_fail = false;

            CHECK(vm.unmap(hBig) == kIOReturnSuccess);
            CHECK(vm.unmap(hGood) == kIOReturnSuccess);
            CHECK(vm.unmap(h1) == kIOReturnSuccess);
            CHECK(vm.detach() == kIOReturnSuccess);
            CHECK(impBig.release() == kIOReturnSuccess);
            CHECK(impDisjoint.release() == kIOReturnSuccess);
            CHECK(impConflict.release() == kIOReturnSuccess);
            CHECK(imp1.release() == kIOReturnSuccess);
            CHECK(tables.retireAfterQuiescence() == kIOReturnSuccess);
            CHECK(tables.release() == kIOReturnSuccess);
        }
    }
    native_adreno_kopt = NativeAdrenoKoptAll;
}
} // namespace

int main() {
    testCrossClassAndRefcounting();
    testOomCleanFailure();
    testConcurrentGrowAlias();
    testScaleNoLinearScan();
    testNonPagedOnDemandAliasScratch();
    return 0;
}
