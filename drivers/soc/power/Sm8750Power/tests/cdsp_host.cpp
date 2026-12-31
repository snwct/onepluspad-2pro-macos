// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8750 CDSP FastRPC wire framing, per-call invoke buffer lifetime
// (orphan on timeout, late response reclaim, stop drain, generation guard), and compute-cb@2
// stage-1 SMMU planning/teardown.
#include "../Sm8750CdspWire.h"
#include "../QcomSmp2p.h"
#include "../Sm8750CdspInvoke.h"
#include <SmmuStage1Window.h>
#include <cstdio>
#include <vector>

static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct FakeSmmu {
    static constexpr uint32_t kPages = 64u, kBanks = 64u, kGroups = 64u;
    std::vector<uint32_t> regs;
    FakeSmmu() : regs((kPages + kBanks) * 1024u, 0u) {
        wr(sm8750smmu::stage1::kIdr0, sm8750smmu::stage1::kIdr0S1ts | kGroups);
        wr(sm8750smmu::stage1::kIdr1, (5u << 28) | (8u << 16) | kBanks);
        wr(sm8750smmu::stage1::kIdr2, sm8750smmu::stage1::kIdr2Ptfs4k | (1u << 4));
    }
    uint32_t rd(uint32_t off) const { return regs[off / 4u]; }
    void wr(uint32_t off, uint32_t val) {
        if ((off & 0xfffu) == sm8750smmu::stage1::kCbSctlr && off >= kPages * 4096u)
            val &= ~(1u << 12);   // SM8750 clears ASIDPNE
        regs[off / 4u] = val;
    }
};

static void testFastRpcWire()
{
    constexpr uint32_t kIova = 0x40000000u;
    uint8_t pkt[8192] = {};
    uint8_t msg[sm8750cdsp::kMessageBytes] = {};
    uint32_t offs[sm8750cdsp::kMaxArgs] = {};
    uint32_t msgSize = 0u;

    const uint32_t clientId = 1u;
    sm8750cdsp::WireArg attachArg;
    attachArg.inData = reinterpret_cast<const uint8_t *>(&clientId);
    attachArg.length = sizeof clientId;
    const uint64_t ctx = sm8750cdsp::makeCtx(7u, 1u, sm8750cdsp::kPdRoot);
    const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitAttach, 1u, 0u);
    CHECK(sm8750cdsp::estimatePacketBytes(sc, &attachArg, 1u) == 4096u);
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 0u, 1u, ctx, sm8750cdsp::kHandleInit, sc,
                                  &attachArg, 1u, msg, offs, &msgSize));
    CHECK(msgSize == 4096u && sm8750cdsp::slotOfCtx(ctx) == 1u);
    CHECK(sm8750cdsp::get32(msg + 0u) == 0u && sm8750cdsp::get32(msg + 4u) == 1u);
    CHECK(sm8750cdsp::get64(msg + 8u) == ctx && sm8750cdsp::get32(msg + 16u) == sm8750cdsp::kHandleInit);
    CHECK(sm8750cdsp::get32(msg + 20u) == 0x00010000u);
    CHECK(sm8750cdsp::get64(msg + 24u) == sm8750cdsp::bus(kIova) && sm8750cdsp::get64(msg + 32u) == 4096u);
    CHECK(offs[0] == 0x200u && sm8750cdsp::get32(pkt + offs[0]) == clientId);

    const uint32_t capCount = 255u;
    sm8750cdsp::WireArg infoArgs[2];
    infoArgs[0].inData = reinterpret_cast<const uint8_t *>(&capCount);
    infoArgs[0].length = sizeof capCount;
    infoArgs[1].length = 255u * 4u;
    const uint32_t infoSc = sm8750cdsp::makeScalars(0u, 0u, 1u, 1u);
    CHECK(sm8750cdsp::estimatePacketBytes(infoSc, infoArgs, 2u) == 4096u);
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 0u, 1u,
                                  sm8750cdsp::makeCtx(8u, 2u, sm8750cdsp::kPdRoot),
                                  sm8750cdsp::kHandleDspUtilities, infoSc, infoArgs, 2u, msg, offs, &msgSize));
    CHECK(msgSize == 4096u && offs[0] == 0x200u && offs[1] == 0x280u);

    sm8750cdsp::WireArg dmaArg;
    dmaArg.isDma = true;
    dmaArg.dmaIova = 0x40100000u;
    dmaArg.dmaOffset = 0x400u;
    dmaArg.length = 8192u;
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 1u, 2u,
                                  sm8750cdsp::makeCtx(9u, 3u, sm8750cdsp::kPdUser),
                                  21u, sm8750cdsp::makeScalars(0u, 1u, 1u, 0u), &dmaArg, 1u, msg, offs, &msgSize));
    CHECK(sm8750cdsp::get64(pkt + 0u) == 0x40100400ull);
    CHECK(sm8750cdsp::get64(pkt + 24u) == sm8750cdsp::bus(0x40100000u));
    CHECK(sm8750cdsp::get64(pkt + 32u) == 12288u);

    // Fixed capability count travels inline, the user only maps the output.
    infoArgs[1].isDma = true;
    infoArgs[1].dmaIova = 0x40100000u;
    infoArgs[1].dmaOffset = 4096u;
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 1u, 2u, ctx,
                                  sm8750cdsp::kHandleDspUtilities, infoSc, infoArgs, 2u, msg, offs, &msgSize));
    CHECK(offs[0] == 0x200u && sm8750cdsp::get32(pkt + offs[0]) == capCount);
    CHECK(sm8750cdsp::get64(pkt + 16u) == 0x40101000ull);

    uint8_t reply[16] = {};
    sm8750cdsp::put64(reply, ctx);
    sm8750cdsp::put32(reply + 8u, 0u);
    uint64_t rctx = 0;
    int32_t rval = -1;
    CHECK(sm8750cdsp::response(reply, 12u, &rctx, &rval) && rctx == ctx && rval == 0);
    CHECK(sm8750cdsp::response(reply, 16u, &rctx, &rval) && rctx == ctx && rval == 0);
    CHECK(!sm8750cdsp::response(reply, 11u, &rctx, &rval));
}

static void testPerCallInvokeLifecycle()
{
    using namespace sm8750cdsp::invoke;
    Table t;
    uint32_t slotA = 0, slotB = 0, slotC = 0;
    uint64_t ctxA = 0, ctxB = 0, ctxC = 0;
    Resources resA{}, resB{}, resC{}, outRes{};
    resA.pktFirstPage = 10u; resA.pktPageCount = 1u; resA.pinnedCount = 1u; resA.pinnedDmaIds[0] = 42u;
    resB.pktFirstPage = 20u; resB.pktPageCount = 2u; resB.pinnedCount = 1u; resB.pinnedDmaIds[0] = 43u;
    resC.pktFirstPage = 30u; resC.pktPageCount = 1u;

    // 1. Call A times out -> becomes Orphaned; its dedicated buffer (page 10) stays pinned and slot is NOT reused.
    CHECK(t.allocate(1u, sm8750cdsp::kPdUser, resA, &slotA, &ctxA));
    CHECK(t.inflight == 1u && t.orphaned == 0u);
    int32_t rv = -1;
    bool completed = true;
    CHECK(!t.finishOrOrphan(slotA, 1u, false, &rv, &completed, &outRes));
    CHECK(!completed && t.inflight == 0u && t.orphaned == 1u);

    // 2. Next call B gets an independent slot and its own buffer (page 20); call A's late response cannot corrupt B.
    CHECK(t.allocate(1u, sm8750cdsp::kPdUser, resB, &slotB, &ctxB));
    CHECK(slotB != slotA && ctxB != ctxA && t.inflight == 1u && t.orphaned == 1u);

    // 3. Stale generation response is ignored.
    CHECK(t.onResponse(ctxA, 2u, 0, &outRes) == ResponseOutcome::Ignored);
    CHECK(t.orphaned == 1u && t.lateResponses == 0u);

    // 4. Late response for A arrives in generation 1 -> reclaims A's resources cleanly while B stays InFlight.
    CHECK(t.onResponse(ctxA, 1u, 0x1234, &outRes) == ResponseOutcome::ReclaimOrphan);
    CHECK(outRes.pktFirstPage == 10u && outRes.pinnedCount == 1u && outRes.pinnedDmaIds[0] == 42u);
    CHECK(t.orphaned == 0u && t.lateResponses == 1u && t.inflight == 1u);
    CHECK(!t.isCompleted(slotB, 1u));

    // 5. Normal response for B wakes caller and lets caller reclaim B's resources.
    CHECK(t.onResponse(ctxB, 1u, 0, nullptr) == ResponseOutcome::WokeCaller);
    CHECK(t.isCompleted(slotB, 1u, &rv) && rv == 0);
    CHECK(t.finishOrOrphan(slotB, 1u, false, &rv, &completed, &outRes));
    CHECK(completed && rv == 0 && outRes.pktFirstPage == 20u && t.inflight == 0u);

    // 6. Orphaned call C is reclaimed safely when CDSP stops (TZ PAS shutdown), and stale caller finish is a no-op.
    CHECK(t.allocate(2u, sm8750cdsp::kPdRoot, resC, &slotC, &ctxC));
    CHECK(!t.finishOrOrphan(slotC, 2u, false, &rv, &completed, &outRes));
    CHECK(t.orphaned == 1u);
    Resources drained[kMaxSlots]{};
    CHECK(t.drainAllOnStop(drained) == 1u && drained[0].pktFirstPage == 30u);
    CHECK(t.inflight == 0u && t.orphaned == 0u);
    CHECK(!t.finishOrOrphan(slotC, 2u, true, &rv, &completed, &outRes));

    // 7. Unsent send failure immediately aborts and returns resources.
    CHECK(t.allocate(3u, sm8750cdsp::kPdRoot, resC, &slotC, &ctxC));
    CHECK(t.abortUnsent(slotC, 3u, &outRes) && outRes.pktFirstPage == 30u && t.inflight == 0u);
}

static void testAssignMem()
{
    uint8_t page[4096] = {};
    uint64_t regArgs[4] = {};
    constexpr uint64_t pagePhys = 0x89abc000ull;
    sm8750cdsp::buildAssignMemSharedPage(page, pagePhys, 0x82600000ull, 0x100000ull, sm8750cdsp::kVmidCdsp, regArgs);
    CHECK(sm8750cdsp::kMpAssignArginfo == 0x1117u);
    CHECK(regArgs[0] == pagePhys + 0x40u && regArgs[1] == 16u && regArgs[2] == pagePhys && regArgs[3] == pagePhys + 0x100u);
    CHECK(sm8750cdsp::get32(page + 0x00) == 3u);
    CHECK(sm8750cdsp::get64(page + 0x40) == 0x82600000ull && sm8750cdsp::get64(page + 0x48) == 0x100000ull);
    CHECK(sm8750cdsp::get32(page + 0x80) == 3u && sm8750cdsp::get32(page + 0x84) == 6u);
    CHECK(sm8750cdsp::get32(page + 0x98) == 0x1eu && sm8750cdsp::get32(page + 0x9c) == 6u);
}

static void testCdspSmmuCycle()
{
    using namespace sm8750smmu::stage1;
    FakeSmmu hw;
    const uint16_t streams[5] = {0x1962u, 0x0c02u, 0x0c22u, 0x0c42u, 0x19c2u};
    const DynamicWindowConfig cfg{0x40000000u, 128u};   // 256 MiB on-demand L3 window
    for (unsigned i = 0; i < 64u; ++i) hw.wr(s2crOffset(i), 0x0300006eu);   // SM8750 QHEE reset S2CR
    hw.wr(smrOffset(0u), 0x80000000u | (0x20u << 16) | 0x0c02u);
    hw.wr(s2crOffset(0u), 30u);
    hw.wr(cbarOffset(30u), kCbarStage1);
    hw.wr(cba2rOffset(30u), 1u);
    hw.wr(smrOffset(1u), 0x80000000u | 0x1401u);
    hw.wr(s2crOffset(1u), 63u);
    hw.wr((FakeSmmu::kPages + 63u) * kPage + kCbSctlr, 1u);
    hw.wr(cbarOffset(63u), kCbarStage1);
    hw.wr((FakeSmmu::kPages + 63u) * kPage + kCbTtbr0Hi, 63u << 16);

    auto rd = [&](uint32_t o) { return hw.rd(o); };
    auto wr = [&](uint32_t o, uint32_t v) { hw.wr(o, v); };
    auto never = [] { return false; };

    std::vector<uint64_t> root(cfg.rootTableBytes() / sizeof(uint64_t), 0ull);
    constexpr uint64_t kRootPa = 0x912340000ull;
    CHECK(initDynamicRootTables(cfg, root.data(), kRootPa, 1u));
    std::vector<uint64_t> l3Page(kL3Entries, 0ull);
    constexpr uint64_t kL3Pa = 0x912350000ull;
    CHECK(installDynamicL3(cfg, root.data(), 64u, kL3Pa, 1u));
    CHECK(mapDynamicPage(l3Page.data(), 4u, 0x920001000ull, 1u));
    std::vector<const uint64_t *> l3Vas(cfg.l3Tables, nullptr);
    std::vector<uint64_t> l3Pas(cfg.l3Tables, 0ull);
    l3Vas[64u] = l3Page.data();
    l3Pas[64u] = kL3Pa;
    CHECK(walkDynamic(cfg, root.data(), kRootPa, l3Vas.data(), l3Pas.data(), 0x48004123u) == 0x920001123ull);
    CHECK(walkDynamic(cfg, root.data(), kRootPa, l3Vas.data(), l3Pas.data(), 0x48005000u) == 0ull);

    // Repeat start -> teardown -> restart cleanly (on-demand CDSP cycle).
    for (int cycle = 0; cycle < 3; ++cycle) {
        const Plan p = plan(streams, 5u, (FakeSmmu::kPages + FakeSmmu::kBanks) * kPage, rd);
        CHECK(!p.error && p.bank == 62u && p.matchCount == 4u);
        CHECK(apply(p, kRootPa, cfg.rootTableBytes(), rd, wr, never) == nullptr);
        CHECK((hw.rd(p.cb + kCbSctlr) & kSctlrRequired) == kSctlrRequired);
        CHECK(teardown(p, rd, wr, never));
        CHECK((hw.rd(p.cb + kCbSctlr) & kSctlrM) == 0u);
        CHECK(hw.rd(s2crOffset(0u)) == 30u);
        for (unsigned i = 1; i < p.matchCount; ++i) {
            CHECK((hw.rd(smrOffset(p.matches[i].slot)) & 0x80000000u) == 0u);
            CHECK((hw.rd(s2crOffset(p.matches[i].slot)) & 0x300ffu) == p.bank);
        }
    }
}

static void testRetainedUntilStop()
{
    sm8750cdsp::invoke::Retired<unsigned, 4> pending;
    unsigned refs[4] = {1, 1, 1, 1};
    unsigned *tables[] = {refs + 1, refs + 2};
    pending.hold(refs, tables, 2);
    pending.hold(refs + 3, nullptr, 0);
    CHECK(pending.count == 4 && refs[0] && refs[1] && refs[2] && refs[3]);
    auto release = [](unsigned *p) { --*p; };
    pending.afterStop(release);
    pending.afterStop(release);
    CHECK(!pending.count && !refs[0] && !refs[1] && !refs[2] && !refs[3]);
}

int main()
{
    // The outgoing stop bit must change only on the request and its clear.
    QcomSmp2p link{};
    uint32_t out[QCOM_SMP2P_ITEM_BYTES / 4u]{};
    qcom_smp2p_init_out(&link, out, 0, 5);
    const int index = qcom_smp2p_add_entry(&link, "master-kernel");
    CHECK(index == 0);
    if (index == 0) {
        out[9] = 0x80u;
        CHECK(qcom_smp2p_update(&link, index, 1u, 1u) && out[9] == 0x81u);
        CHECK(!qcom_smp2p_update(&link, index, 1u, 1u));
        CHECK(qcom_smp2p_update(&link, index, 1u, 0u) && out[9] == 0x80u);
    }
    testRetainedUntilStop();
    testFastRpcWire();
    testPerCallInvokeLifecycle();
    testAssignMem();
    testCdspSmmuCycle();
    std::printf("cdsp_host: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
