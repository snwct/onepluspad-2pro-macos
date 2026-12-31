// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for SmmuStage1Window.h: page tables, multi-stream planning, ASID isolation,
// rollback on partial apply failure, symmetric teardown/reapply, and IOVA guard-page pool.
#include "SmmuStage1Window.h"
#include <cassert>
#include <cstdio>
#include <unordered_map>
#include <vector>

using namespace sm8750smmu::stage1;

namespace {

struct FakeSmmu {
    static constexpr unsigned kPages = 128u;
    static constexpr unsigned kBanks = 96u;
    static constexpr unsigned kFirstS1 = 16u;
    static constexpr unsigned kGroups = 128u;
    static constexpr uint64_t kWindowBytes = uint64_t(kPages + kBanks) * kPage;
    std::unordered_map<uint32_t, uint32_t> regs;
    uint32_t failWriteOffset = 0xffffffffu;
    bool globalSyncTimeout = false;

    FakeSmmu() {
        regs[kScr0] = 0u;
        regs[kIdr0] = kIdr0S1ts | kGroups;
        regs[kIdr1] = (6u << 28) | (kFirstS1 << 16) | kBanks;   // pages = 1 << (6 + 1) = 128
        regs[kIdr2] = kIdr2Ptfs4k | (2u << 4) | 1u;             // OAS = 40-bit (idx 2), IAS = 36-bit
        // Mirror Qualcomm SM8750 QHEE unused S2CR reset word (CBNDX=0x6e=110 >= kBanks=96).
        for (unsigned i = 0; i < kGroups; ++i) regs[s2crOffset(i)] = 0x0300006eu;
    }

    uint32_t cb(unsigned bank) const { return (kPages + bank) * kPage; }

    uint32_t read(uint32_t off) const {
        if (off == kTlbGStatus && globalSyncTimeout) return 1u;
        auto it = regs.find(off);
        return it == regs.end() ? 0u : it->second;
    }

    void write(uint32_t off, uint32_t val) {
        if (off == failWriteOffset) return;   // simulate readback mismatch
        // QHEE trapped MMIO rejects FAULT/BYPASS probes and out-of-range CBNDX writes to S2CR.
        if (off >= s2crOffset(0u) && off < s2crOffset(kGroups)) {
            const unsigned type = (val >> 16) & 3u;
            const unsigned bank = val & 0xffu;
            assert(type == 0u && bank < kBanks);
        }
        if (off >= kPages * kPage) {
            const uint32_t reg = off & 0xfffu;
            if (reg == kCbSctlr) val &= ~uint32_t(1u << 12);   // SM8750 clears ASIDPNE
            if (reg == kCbFsr) { regs[off] &= ~val; return; }
        }
        regs[off] = val;
    }
};

void testPageTablesAndWalk()
{
    // 8 MiB sensors window (4 L3 tables, 6 pages total) with non-contiguous PAs above 4 GiB.
    const WindowConfig sensCfg{0x40000000u, 4u};
    assert(sensCfg.valid());
    assert(sensCfg.tablePages() == 6u && sensCfg.totalPages() == 2048u && sensCfg.windowBytes() == 0x800000u);

    std::vector<uint64_t> tables(sensCfg.tableBytes() / sizeof(uint64_t), 0xdeadbeefull);
    const uint64_t tablePa = 0x8c1234000ull;
    assert(initPageTables(sensCfg, tables.data(), tablePa, 1u));
    // Misaligned / outside OAS rejected.
    assert(!initPageTables(sensCfg, tables.data(), tablePa + 0x100u, 1u));
    assert(!initPageTables(sensCfg, tables.data(), 0x1000000000ull, 1u));
    // Invalid configs rejected.
    const WindowConfig badCross{0x3fe00000u, 2u};   // crosses 1 GiB boundary
    assert(!badCross.valid());
    const WindowConfig badZero{0x40000000u, 0u};
    assert(!badZero.valid());

    // Map scattered non-contiguous pages above 4 GiB.
    std::vector<uint64_t> pas(sensCfg.totalPages());
    for (uint32_t i = 0; i < sensCfg.totalPages(); ++i)
        pas[i] = 0x8e0000000ull + uint64_t((i * 7u) % 4096u) * kPage;
    assert(mapPages(sensCfg, tables.data(), 0u, pas.data(), sensCfg.totalPages(), 1u));
    for (uint32_t i = 0; i < sensCfg.totalPages(); ++i) {
        const uint32_t iova = sensCfg.iovaBase + i * kPage + (i & 0xfffu);
        assert(walk(sensCfg, tables.data(), tablePa, iova) == (pas[i] | (i & 0xfffu)));
    }
    // Unmapped pages below and above the window fault (walk == 0).
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase - kPage) == 0u);
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + sensCfg.windowBytes()) == 0u);
    // Unmap slice and verify.
    unmapPages(sensCfg, tables.data(), 100u, 8u);
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + 99u * kPage) == pas[99u]);
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + 100u * kPage) == 0u);
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + 107u * kPage) == 0u);
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + 108u * kPage) == pas[108u]);
    assert(mapPage(sensCfg, tables.data(), 100u, 0x8f0000000ull, 1u));
    assert(walk(sensCfg, tables.data(), tablePa, sensCfg.iovaBase + 100u * kPage) == 0x8f0000000ull);
}

void testPlanApplyTeardownAndMaskedSmr()
{
    FakeSmmu smmu;
    // Sensors streams: compute-cb@3 -> 0x1003/mask 0x80 (0x1003, 0x1083) and 0x1043/mask 0x20 (0x1043, 0x1063).
    const uint16_t sensorSids[4] = {0x1003u, 0x1083u, 0x1043u, 0x1063u};
    // Pre-existing firmware masked entry covering {0x1003, 0x1083} pointing at a legal inactive S1 bank 40.
    smmu.regs[smrOffset(5u)] = 0x80000000u | (0x80u << 16) | 0x1003u;
    smmu.regs[s2crOffset(5u)] = 40u;
    smmu.regs[cbarOffset(40u)] = kCbarStage1;
    smmu.regs[cba2rOffset(40u)] = 1u;
    // Bank 95 is in use by another driver (active S1 with ASID 95), bank 94 has ASID 94 stolen by bank 20!
    smmu.regs[smrOffset(1u)] = 0x80000000u | 0x1401u;
    smmu.regs[s2crOffset(1u)] = 95u;
    smmu.regs[smmu.cb(95u) + kCbSctlr] = kSctlrRequired;
    smmu.regs[cbarOffset(95u)] = kCbarStage1;
    smmu.regs[smmu.cb(95u) + kCbTtbr0Hi] = 95u << 16;

    smmu.regs[smmu.cb(20u) + kCbSctlr] = kSctlrRequired;
    smmu.regs[cbarOffset(20u)] = kCbarStage1;
    smmu.regs[smmu.cb(20u) + kCbTtbr0Hi] = 94u << 16;   // active bank 20 uses ASID 94

    auto rd = [&](uint32_t off) { return smmu.read(off); };
    auto wr = [&](uint32_t off, uint32_t val) { smmu.write(off, val); };
    auto never = [] { return false; };

    const Plan p = plan(sensorSids, 4u, FakeSmmu::kWindowBytes, rd);
    assert(!p.error);
    assert(p.bank == 93u);   // skipped 95 (used) and 94 (ASID held by active bank 20)
    assert(p.matchCount == 3u);   // 1 masked reuse (slot 5) + 2 exact free slots (0x1043, 0x1063)

    const WindowConfig cfg{0x40000000u, 4u};
    const uint64_t tablePa = 0x8c0010000ull;
    bool rb = false;
    assert(apply(p, tablePa, cfg.tableBytes(), rd, wr, never, &rb) == nullptr);
    assert((smmu.read(p.cb + kCbSctlr) & kSctlrRequired) == kSctlrRequired);
    assert((smmu.read(s2crOffset(5u)) & 0x300ffu) == 93u);
    smmu.regs[p.cb + kCbFsr] = 0x40000002u;
    smmu.regs[p.cb + kCbFarLo] = 0x40800000u;
    const Fault f = readFault(p, rd);
    assert(f.fsr == 0x40000002u && f.farLo == 0x40800000u);

    // Symmetric teardown restores slot 5 to bank 40, invalidates newly created slots, and disables bank 93.
    assert(teardown(p, rd, wr, never));
    assert((smmu.read(p.cb + kCbSctlr) & kSctlrM) == 0u);
    assert(smmu.read(smrOffset(5u)) == (0x80000000u | (0x80u << 16) | 0x1003u));
    assert(smmu.read(s2crOffset(5u)) == 40u);
    for (unsigned i = 1; i < p.matchCount; ++i)
        assert((smmu.read(smrOffset(p.matches[i].slot)) & 0x80000000u) == 0u);

    // Re-planning and re-applying succeeds identically after teardown (even when unused slots keep last legal S2CR).
    const Plan p2 = plan(sensorSids, 4u, FakeSmmu::kWindowBytes, rd);
    assert(!p2.error && p2.bank == 93u);
    assert(apply(p2, tablePa, cfg.tableBytes(), rd, wr, never, &rb) == nullptr);
    assert(teardown(p2, rd, wr, never));

    // If QHEE refuses to restore an old S2CR, never republish its SMR against the new bank.
    const Plan p3 = plan(sensorSids, 4u, FakeSmmu::kWindowBytes, rd);
    assert(!p3.error && apply(p3, tablePa, cfg.tableBytes(), rd, wr, never, &rb) == nullptr);
    smmu.failWriteOffset = s2crOffset(5u);
    assert(!teardown(p3, rd, wr, never));
    assert(!(smmu.read(smrOffset(5u)) & 0x80000000u));
    smmu.failWriteOffset = ~0u;

    // Fresh unused slots with QHEE out-of-range reset S2CR (0x0300006e) tear down & reapply across multiple cycles.
    const uint16_t cdspSids[5] = {0x1962u, 0x0c02u, 0x0c22u, 0x0c42u, 0x19c2u};
    for (unsigned cycle = 0; cycle < 3u; ++cycle) {
        const Plan cp = plan(cdspSids, 5u, FakeSmmu::kWindowBytes, rd);
        assert(!cp.error && cp.matchCount == 5u && cp.bank == 93u);
        assert(apply(cp, tablePa, cfg.tableBytes(), rd, wr, never, &rb) == nullptr);
        assert(teardown(cp, rd, wr, never));
        for (unsigned i = 0; i < cp.matchCount; ++i) {
            assert((smmu.read(smrOffset(cp.matches[i].slot)) & 0x80000000u) == 0u);
            assert((smmu.read(s2crOffset(cp.matches[i].slot)) & 0x300ffu) == cp.bank);
        }
        assert((smmu.read(cp.cb + kCbSctlr) & kSctlrM) == 0u);
    }
}

void testForeignMaskRejectedAndPartialRollback()
{
    FakeSmmu smmu;
    const uint16_t sensorSids[4] = {0x1003u, 0x1083u, 0x1043u, 0x1063u};
    auto rd = [&](uint32_t off) { return smmu.read(off); };
    auto wr = [&](uint32_t off, uint32_t val) { smmu.write(off, val); };
    auto never = [] { return false; };

    // A masked entry covering 0x1003 + 0x1002 (foreign SID) must be rejected.
    smmu.regs[smrOffset(9u)] = 0x80000000u | (0x1u << 16) | 0x1002u;
    smmu.regs[s2crOffset(9u)] = 40u;
    const Plan bad = plan(sensorSids, 4u, FakeSmmu::kWindowBytes, rd);
    assert(bad.error != nullptr);

    // Remove foreign mask; simulate failure on 2nd stream SMR write -> automatic rollback restores 1st slot & disables bank.
    smmu.regs[smrOffset(9u)] = 0u;
    const Plan p = plan(sensorSids, 4u, FakeSmmu::kWindowBytes, rd);
    assert(!p.error && p.matchCount == 4u);
    smmu.failWriteOffset = p.cb + kCbTcr2;
    assert(apply(p, 0x8c0020000ull, 6u * kPage, rd, wr, never) != nullptr);
    assert(!(rd(p.cb + kCbSctlr) & kSctlrM));

    const unsigned first = p.matches[0].slot;
    smmu.failWriteOffset = s2crOffset(first);
    auto noTransientBind = [&](uint32_t off, uint32_t val) {
        assert(off != smrOffset(first) || !(val & 0x80000000u));
        smmu.write(off, val);
    };
    assert(apply(p, 0x8c0020000ull, 6u * kPage, rd, noTransientBind, never) != nullptr);

    smmu.failWriteOffset = smrOffset(p.matches[1].slot);
    bool rb = false;
    const char *err = apply(p, 0x8c0020000ull, 6u * kPage, rd, wr, never, &rb);
    assert(err != nullptr && rb);
    assert((smmu.read(p.cb + kCbSctlr) & kSctlrM) == 0u);
    assert((smmu.read(smrOffset(p.matches[0].slot)) & 0x80000000u) == 0u);
}

void testIovaPool()
{
    IovaPool<64u> pool;
    uint32_t a = 99u, b = 99u, c = 99u;
    assert(pool.alloc(4u, &a) && a == 0u);       // pages 0..3 + guard 4
    assert(pool.alloc(3u, &b) && b == 5u);       // pages 5..7 + guard 8
    assert(!pool.release(20u, 2u));              // unallocated range rejected
    assert(pool.release(0u, 4u));      // frees 0..3 + guard 4
    assert(!pool.release(a, 4u));                // double release rejected
    assert(pool.alloc(4u, &c) && c == 0u);       // reuses freed run
    assert(pool.release(b, 3u));
    assert(pool.release(c, 4u));
    assert(!pool.alloc(64u, &c));                // needs +1 guard page

    // Aligned allocation (e.g. 1 MiB alignment inside a 256 MiB pool).
    IovaPool<1024u> bigPool;
    uint32_t p0 = 99u, p1 = 99u, p2 = 99u;
    assert(bigPool.alloc(5u, &p0) && p0 == 0u);                  // pages 0..4 + guard 5
    assert(bigPool.allocAligned(10u, 256u, &p1) && p1 == 256u);  // aligned to 256
    assert(bigPool.allocAligned(300u, 256u, &p2) && p2 == 512u); // skips occupied 256..266 -> 512
    assert(!bigPool.allocAligned(10u, 3u, &p0));                 // non-power-of-two rejected
    assert(bigPool.release(p0, 5u));
    assert(bigPool.release(p1, 10u));
    assert(bigPool.release(p2, 300u));

    // Bounded sub-range partitioning (e.g., DMA pool [0..512) vs dedicated packet pool [512..1024)).
    uint32_t d0 = 0u, d1 = 0u, k0 = 0u;
    assert(bigPool.allocAligned(255u, 256u, &d0, 0u, 512u) && d0 == 0u);
    assert(bigPool.allocAligned(255u, 256u, &d1, 256u, 512u) && d1 == 256u);
    assert(!bigPool.allocAligned(1u, 1u, &k0, 0u, 512u));                // lower partition full
    assert(bigPool.alloc(1u, &k0, 512u, 1024u) && k0 == 512u);           // upper partition isolated
    assert(bigPool.release(d0, 255u));
    assert(bigPool.release(d1, 255u));
    assert(bigPool.release(k0, 1u));
}

void testDynamicOnDemandL3Window()
{
    const DynamicWindowConfig cfg{0x40000000u, 128u};   // 256 MiB dynamic window
    assert(cfg.valid());
    assert(cfg.rootTablePages() == 2u && cfg.rootTableBytes() == 8192u);
    assert(cfg.totalPages() == 65536u && cfg.windowBytes() == 0x10000000u);
    const DynamicWindowConfig badCross{0x3fe00000u, 2u};
    assert(!badCross.valid());

    std::vector<uint64_t> root(cfg.rootTableBytes() / sizeof(uint64_t), 0xdeadbeefull);
    const uint64_t rootPa = 0x8c1000000ull;
    assert(initDynamicRootTables(cfg, root.data(), rootPa, 1u));

    std::vector<const uint64_t *> l3Vas(cfg.l3Tables, nullptr);
    std::vector<uint64_t> l3Pas(cfg.l3Tables, 0ull);
    // Initially all 256 MiB unmapped (0 L3 tables allocated).
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x40000000u) == 0ull);
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x4ffff000u) == 0ull);

    // Allocate two L3 tables spanning a 2 MiB boundary (slots 0 and 1) and one near the top (slot 127).
    std::vector<uint64_t> t0(kL3Entries, 0ull), t1(kL3Entries, 0ull), t127(kL3Entries, 0ull);
    const uint64_t pa0 = 0x8c2001000ull, pa1 = 0x8c2002000ull, pa127 = 0x8c207f000ull;
    assert(installDynamicL3(cfg, root.data(), 0u, pa0, 1u));
    assert(installDynamicL3(cfg, root.data(), 1u, pa1, 1u));
    assert(installDynamicL3(cfg, root.data(), 127u, pa127, 1u));
    l3Vas[0] = t0.data(); l3Pas[0] = pa0;
    l3Vas[1] = t1.data(); l3Pas[1] = pa1;
    l3Vas[127] = t127.data(); l3Pas[127] = pa127;

    assert(mapDynamicPage(t0.data(), 511u, 0x910000000ull, 1u));
    assert(mapDynamicPage(t1.data(), 0u, 0x910001000ull, 1u));
    assert(mapDynamicPage(t127.data(), 511u, 0x9100ff000ull, 1u));
    assert((t0[511u] & ((1ull << 54) | (1ull << 53))) == ((1ull << 54) | (1ull << 53)));
    assert((t1[0u] & ((1ull << 54) | (1ull << 53))) == ((1ull << 54) | (1ull << 53)));
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x401ff123u) == 0x910000123ull);
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x40200456u) == 0x910001456ull);
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x4ffff789u) == 0x9100ff789ull);
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x50000000u) == 0ull);

    // Unmap and clear slot 127 -> returns to unmapped.
    unmapDynamicPage(t127.data(), 511u);
    clearDynamicL3(cfg, root.data(), 127u);
    l3Vas[127] = nullptr; l3Pas[127] = 0ull;
    assert(walkDynamic(cfg, root.data(), rootPa, l3Vas.data(), l3Pas.data(), 0x4ffff000u) == 0ull);
}

}  // namespace

int main()
{
    testPageTablesAndWalk();
    testPlanApplyTeardownAndMaskedSmr();
    testForeignMaskRejectedAndPartialRollback();
    testIovaPool();
    testDynamicOnDemandL3Window();
    std::printf("PASS SmmuStage1Window host tests\n");
    return 0;
}
