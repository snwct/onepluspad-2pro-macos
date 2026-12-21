/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../Sm8750CdspWire.h"
#include "../Sm8750CdspSmmu.h"
#include <cstdio>
#include <vector>

static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

struct FakeSmmu {
    static constexpr uint32_t kPages = 64u, kBanks = 64u, kGroups = 64u;
    std::vector<uint32_t> regs;
    FakeSmmu() : regs((kPages + kBanks) * 1024u, 0u) {
        wr(sm8750cdsp::smmu::kIdr0, sm8750cdsp::smmu::kIdr0S1ts | kGroups);
        wr(sm8750cdsp::smmu::kIdr1, (5u << 28) | (8u << 16) | kBanks); /* 64 pages, firstS1=8, 64 banks */
        wr(sm8750cdsp::smmu::kIdr2, sm8750cdsp::smmu::kIdr2Ptfs4k | (1u << 4)); /* 4K, OAS=36 */
    }
    uint32_t rd(uint32_t off) const { return regs[off / 4u]; }
    void wr(uint32_t off, uint32_t val) {
        if ((off & 0xfffu) == sm8750cdsp::smmu::kCbSctlr && off >= kPages * 4096u) {
            /* Emulate SM8750 SMMU clearing ASIDPNE bit 12 on readback. */
            val &= ~(1u << 12);
        }
        regs[off / 4u] = val;
    }
};

static void testFastRpcWire()
{
    constexpr uint32_t kIova = 0x40000000u;
    uint8_t pkt[8192] = {};
    uint8_t msg[sm8750cdsp::kMessageBytes] = {};
    uint32_t offs[sm8750cdsp::kMaxArgs] = {};
    uint32_t msgSize = 0;

    /* 1. Root PD INIT_ATTACH (kernel=true -> msg client_id=0, payload client_id=1, pd=ROOT_PD=0). */
    const uint32_t clientId = 1u;
    sm8750cdsp::WireArg attachArg;
    attachArg.inData = reinterpret_cast<const uint8_t *>(&clientId);
    attachArg.length = sizeof clientId;
    const uint64_t ctx = sm8750cdsp::makeCtx(7u, 1u, sm8750cdsp::kPdRoot);
    const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitAttach, 1u, 0u);
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 0u, 1u, ctx, sm8750cdsp::kHandleInit, sc,
                                  &attachArg, 1u, msg, offs, &msgSize));
    CHECK(msgSize == 4096u);
    CHECK(sm8750cdsp::get32(msg + 0u) == 0u);
    CHECK(sm8750cdsp::get32(msg + 4u) == 1u);
    CHECK(sm8750cdsp::get64(msg + 8u) == ctx);
    CHECK((ctx & 0xfu) == sm8750cdsp::kPdRoot);
    CHECK(sm8750cdsp::get32(msg + 16u) == sm8750cdsp::kHandleInit);
    CHECK(sm8750cdsp::get32(msg + 20u) == 0x00010000u);
    CHECK(sm8750cdsp::get64(msg + 24u) == sm8750cdsp::bus(kIova));
    CHECK(sm8750cdsp::get64(msg + 32u) == 4096u);
    /* Inline payload sits inside page 0 at FASTRPC_ALIGN=128 boundary (offset 0x200). */
    CHECK(offs[0] == 0x200u);
    CHECK(sm8750cdsp::get32(pkt + offs[0]) == clientId);
    CHECK(sm8750cdsp::get64(pkt + 0u) == uint64_t(kIova) + 0x200u);
    CHECK(sm8750cdsp::get64(pkt + 8u) == 4u);
    CHECK(sm8750cdsp::get32(pkt + 16u) == 1u && sm8750cdsp::get32(pkt + 20u) == 0u);
    CHECK(sm8750cdsp::get64(pkt + 24u) == sm8750cdsp::bus(kIova));
    CHECK(sm8750cdsp::get64(pkt + 32u) == 4096u);

    /* 2. GET_DSP_INFO (1 inline in + 1 inline out of 1020 bytes -> 2 args). */
    const uint32_t capCount = 255u;
    sm8750cdsp::WireArg infoArgs[2];
    infoArgs[0].inData = reinterpret_cast<const uint8_t *>(&capCount);
    infoArgs[0].length = sizeof capCount;
    infoArgs[1].length = 255u * 4u;
    const uint32_t infoSc = sm8750cdsp::makeScalars(0u, 0u, 1u, 1u);
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 0u, 1u,
                                  sm8750cdsp::makeCtx(8u, 1u, sm8750cdsp::kPdRoot),
                                  sm8750cdsp::kHandleDspUtilities, infoSc, infoArgs, 2u, msg, offs, &msgSize));
    CHECK(msgSize == 4096u);
    CHECK(offs[0] == 0x200u && offs[1] == 0x280u);
    CHECK(sm8750cdsp::get32(pkt + offs[0]) == 255u);
    CHECK(sm8750cdsp::get64(pkt + 16u) == uint64_t(kIova) + 0x280u);
    CHECK(sm8750cdsp::get64(pkt + 24u) == 1020u);

    /* 3. DMA buffer argument passes external IOVA directly without consuming inline space. */
    sm8750cdsp::WireArg dmaArg;
    dmaArg.isDma = true;
    dmaArg.dmaIova = 0x40100000u;
    dmaArg.dmaOffset = 0x400u;
    dmaArg.length = 8192u;
    CHECK(sm8750cdsp::buildInvoke(pkt, sizeof pkt, kIova, 1u, 2u,
                                  sm8750cdsp::makeCtx(9u, 1u, sm8750cdsp::kPdUser),
                                  21u, sm8750cdsp::makeScalars(0u, 1u, 1u, 0u), &dmaArg, 1u, msg, offs, &msgSize));
    CHECK(sm8750cdsp::get64(pkt + 0u) == 0x40100400ull);
    CHECK(sm8750cdsp::get64(pkt + 24u) == sm8750cdsp::bus(0x40100000u));
    CHECK(sm8750cdsp::get64(pkt + 32u) == 12288u); /* spans 3 pages due to 0x400 offset */

    /* 4. Response parsing accepts both 12-byte and 16-byte wire responses. */
    uint8_t reply[16] = {};
    sm8750cdsp::put64(reply, ctx);
    sm8750cdsp::put32(reply + 8u, 0u);
    uint64_t rctx = 0;
    int32_t rval = -1;
    CHECK(sm8750cdsp::response(reply, 12u, &rctx, &rval) && rctx == ctx && rval == 0);
    CHECK(sm8750cdsp::response(reply, 16u, &rctx, &rval) && rctx == ctx && rval == 0);
    CHECK(!sm8750cdsp::response(reply, 11u, &rctx, &rval));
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
    CHECK(sm8750cdsp::get64(page + 0x100) == 4u && sm8750cdsp::get64(page + 0x108) == pagePhys + 0x80u &&
          sm8750cdsp::get64(page + 0x110) == 48u && sm8750cdsp::get64(page + 0x118) == 0u);
}

static void testSmmuStage1()
{
    using namespace sm8750cdsp::smmu;
    FakeSmmu hw;
    /* Pre-populate a masked firmware SMR (0x0c02, mask 0x20 -> covers 0x0c02 and 0x0c22) in bypass,
     * plus an active bank 63 owned by another driver (with ASID 63). */
    hw.wr(smrOffset(0u), 0x80000000u | (0x20u << 16) | 0x0c02u);
    hw.wr(s2crOffset(0u), 1u << 16); /* bypass */
    hw.wr(smrOffset(1u), 0x80000000u | 0x1401u);
    hw.wr(s2crOffset(1u), 63u);
    hw.wr((FakeSmmu::kPages + 63u) * kPage + kCbSctlr, 1u);
    hw.wr(cbarOffset(63u), kCbarStage1);
    hw.wr((FakeSmmu::kPages + 63u) * kPage + kCbTtbr0Hi, 63u << 16);

    const Plan p = plan((FakeSmmu::kPages + FakeSmmu::kBanks) * kPage, [&](uint32_t o) { return hw.rd(o); });
    CHECK(!p.error);
    CHECK(p.bank == 62u); /* skipped bank 63 */
    CHECK(p.matchCount == 4u); /* 1 masked SMR for {0x0c02,0x0c22} + 3 fresh exact SMRs */

    std::vector<uint64_t> tables(kTableBytes / sizeof(uint64_t), 0ull);
    constexpr uint64_t kTablePa = 0x912340000ull; /* above 4 GiB, inside 36-bit OAS */
    CHECK(initPageTables(tables.data(), kTablePa));
    const uint64_t phys[3] = {0x920001000ull, 0x920005000ull, 0x920009000ull};
    CHECK(mapPages(tables.data(), 4u, phys, 3u, p.pasize));
    CHECK(walk(tables.data(), kTablePa, kIovaBase + 4u * kPage + 0x123u) == 0x920001123ull);
    CHECK(walk(tables.data(), kTablePa, kIovaBase + 5u * kPage + 0x456u) == 0x920005456ull);
    CHECK(walk(tables.data(), kTablePa, kIovaBase + 6u * kPage + 0xfffu) == 0x920009fffull);
    CHECK(walk(tables.data(), kTablePa, kIovaBase + 7u * kPage) == 0ull); /* unmapped guard page */
    unmapPages(tables.data(), 4u, 3u);
    CHECK(walk(tables.data(), kTablePa, kIovaBase + 4u * kPage) == 0ull);

    const char *err = apply(p, kTablePa, [&](uint32_t o) { return hw.rd(o); },
                            [&](uint32_t o, uint32_t v) { hw.wr(o, v); }, [] { return false; });
    CHECK(!err);
    CHECK((hw.rd(p.cb + kCbSctlr) & kSctlrRequired) == kSctlrRequired);
    CHECK(hw.rd(s2crOffset(0u)) == 62u);

    /* IovaPool guard page & release safety. */
    IovaPool pool;
    uint32_t a = 0, b = 0;
    CHECK(pool.alloc(4u, &a, 64u) && a == 64u);
    CHECK(pool.alloc(2u, &b, 64u) && b == 69u); /* 64..67 + guard 68 -> next at 69 */
    CHECK(pool.release(a, 4u));
    CHECK(!pool.release(a, 4u)); /* double free rejected */
    CHECK(pool.alloc(4u, &a, 64u) && a == 64u); /* reused cleanly */
}

int main()
{
    testFastRpcWire();
    testAssignMem();
    testSmmuStage1();
    std::printf("cdsp_host: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
