// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Sm8750MemBw.h (cmd-db parsing, sun-v2.dtsi tables, BCM vote math,
// delta-only per-VCD RPMh emission, suspend/withdraw/resume, and error non-caching).
#include <cstdio>
#include <cstring>
#include <vector>
#include "ErhaiThermalBoard.h"
#include "ErhaiThermalConnectors.h"
#include "Sm8750MemBw.h"

using namespace sm8750thermal::membw;

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

void put16(std::vector<uint8_t> &b, size_t off, uint16_t v) {
    b[off] = uint8_t(v & 0xffu);
    b[off + 1] = uint8_t(v >> 8);
}

void put32(std::vector<uint8_t> &b, size_t off, uint32_t v) {
    put16(b, off, uint16_t(v & 0xffffu));
    put16(b, off + 2, uint16_t(v >> 16));
}

struct CmdDbEntrySpec {
    const char *name;
    uint32_t addr;
    std::vector<uint8_t> aux;
};

std::vector<uint8_t> makeBcmAux(uint32_t unit, uint16_t width, uint8_t vcd, size_t len = 8) {
    std::vector<uint8_t> a(len, 0);
    if (len >= 4) put32(a, 0, unit);
    if (len >= 6) put16(a, 4, width);
    if (len >= 7) a[6] = vcd;
    return a;
}

std::vector<uint8_t> buildCmdDb(const std::vector<CmdDbEntrySpec> &bcms,
                                const std::vector<CmdDbEntrySpec> &arcs = {}) {
    std::vector<uint8_t> db(4096, 0);
    put32(db, 0, 1u);
    put32(db, 4, 0x0c0330dbu);

    uint16_t hdrCursor = 0;
    uint16_t dataCursor = 1024;
    unsigned slvSlot = 0;

    auto addSlave = [&](uint16_t slvId, const std::vector<CmdDbEntrySpec> &entries) {
        if (entries.empty()) return;
        const size_t rsc = 8 + 16 * slvSlot++;
        const uint16_t hdrStart = hdrCursor;
        const uint16_t dataStart = dataCursor;
        put16(db, rsc + 0, slvId);
        put16(db, rsc + 2, hdrStart);
        put16(db, rsc + 4, dataStart);
        put16(db, rsc + 6, uint16_t(entries.size()));
        for (const auto &e : entries) {
            const size_t ent = 144 + hdrCursor;
            for (size_t i = 0; i < 8 && e.name[i]; ++i) db[ent + i] = uint8_t(e.name[i]);
            put32(db, ent + 16, e.addr);
            put16(db, ent + 20, uint16_t(e.aux.size()));
            put16(db, ent + 22, uint16_t(dataCursor - dataStart));
            if (!e.aux.empty()) std::memcpy(db.data() + 144 + dataCursor, e.aux.data(), e.aux.size());
            hdrCursor = uint16_t(hdrCursor + 24);
            dataCursor = uint16_t(dataCursor + ((e.aux.size() + 3) & ~size_t(3)));
        }
    };

    addSlave(3, arcs);
    addSlave(5, bcms);
    return db;
}

std::vector<uint8_t> buildValidOpd2413Db() {
    return buildCmdDb(
        {
            {"MC0", 0x50000u, makeBcmAux(4800000u, 16u, 0u)},
            {"SH0", 0x50004u, makeBcmAux(4800000u, 64u, 1u)},
            {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)},
            {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
            {"SN4", 0x50020u, makeBcmAux(1000u, 16u, 3u)},
        },
        {
            {"cx.lvl", 0x30000u, {0x40, 0x00, 0x80, 0x00}},
        });
}

struct MockRpmh {
    struct Tx {
        uint32_t state;
        uint32_t addr;
        uint32_t data;
        uint32_t wait;
    };
    std::vector<Tx> log;
    uint32_t failAddr = 0;
    int failCode = 0;
    bool badBatchSeen = false;

    static int write(void *ctx, uint32_t state, const RpmhCmd *cmds, uint32_t count) {
        auto *m = static_cast<MockRpmh *>(ctx);
        if (!cmds || count != 1u || state != kRpmhActive || cmds[0].wait != 1u) {
            m->badBatchSeen = true;
            return -22;
        }
        m->log.push_back({state, cmds[0].addr, cmds[0].data, cmds[0].wait});
        if (m->failCode && (!m->failAddr || m->failAddr == cmds[0].addr)) return m->failCode;
        return 0;
    }
};

void testBoardHeader() {
    check(kCmdDbPa != 0ULL && (kCmdDbPa & 3ULL) == 0ULL, "board header kCmdDbPa 4-byte aligned");
    check(kCmdDbBytes >= 144u && (kCmdDbBytes & 3u) == 0u, "board header kCmdDbBytes valid size");
}

void testCmdDbParser() {
    const auto valid = buildValidOpd2413Db();
    Controller c{};
    check(c.init(valid.data(), valid.size()) == 0, "valid cmd-db init");
    check(c.ready, "valid cmd-db ready");
    check(c.mc4.addr == 0x5005cu && c.mc4.unit == 4800000u && c.mc4.width == 16u && c.mc4.vcd == 0u,
          "MC4 parsed fields");
    check(c.sh5.addr == 0x50060u && c.sh5.unit == 4800000u && c.sh5.width == 64u && c.sh5.vcd == 1u,
          "SH5 parsed fields");

    // Corrupt magic.
    auto badMagic = valid;
    badMagic[4] ^= 0xffu;
    check(c.init(badMagic.data(), badMagic.size()) == -1 && !c.ready, "corrupt magic fails closed");

    // Null & truncated buffers.
    check(c.init(nullptr, valid.size()) == -1 && !c.ready, "null buffer fails closed");
    check(c.init(valid.data(), 143) == -1 && !c.ready, "truncated header fails closed");
    check(c.init(valid.data(), 160) == -3 && !c.ready, "truncated entry table fails closed");

    // Missing MC4 or SH5.
    const auto noMc4 = buildCmdDb({{"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)}});
    check(c.init(noMc4.data(), noMc4.size()) == -2 && !c.ready, "missing MC4 fails closed");
    const auto noSh5 = buildCmdDb({{"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)}});
    check(c.init(noSh5.data(), noSh5.size()) == -2 && !c.ready, "missing SH5 fails closed");

    // Truncated aux record (< 8 bytes, sizeof(struct bcm_db)).
    const auto shortAux = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u, 7)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u, 8)},
    });
    check(c.init(shortAux.data(), shortAux.size()) == -3 && !c.ready, "truncated BCM aux fails closed");

    // Zero unit, non-1000-multiple unit, zero width, zero/bad addr.
    const auto zeroUnit = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(0u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(zeroUnit.data(), zeroUnit.size()) == -3 && !c.ready, "zero unit fails closed");

    const auto smallUnit = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(500u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(smallUnit.data(), smallUnit.size()) == 0 && c.ready && c.mc4.unit == 500u,
          "sub-1000 nonzero unit accepted cleanly");

    const auto zeroWidth = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 0u, 1u)},
    });
    check(c.init(zeroWidth.data(), zeroWidth.size()) == -3 && !c.ready, "zero width fails closed");

    const auto zeroAddr = buildCmdDb({
        {"MC4", 0u, makeBcmAux(4800000u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(zeroAddr.data(), zeroAddr.size()) == -3 && !c.ready, "zero addr fails closed");

    const auto wrongSlvAddr = buildCmdDb({
        {"MC4", 0x4005cu, makeBcmAux(4800000u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(wrongSlvAddr.data(), wrongSlvAddr.size()) == -3 && !c.ready, "wrong slave addr fails closed");

    // Duplicate MC4 and colliding addresses.
    const auto dupMc4 = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)},
        {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)},
        {"SH5", 0x50060u, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(dupMc4.data(), dupMc4.size()) == -3 && !c.ready, "duplicate MC4 fails closed");

    const auto sameAddr = buildCmdDb({
        {"MC4", 0x5005cu, makeBcmAux(4800000u, 16u, 0u)},
        {"SH5", 0x5005cu, makeBcmAux(4800000u, 64u, 1u)},
    });
    check(c.init(sameAddr.data(), sameAddr.size()) == -3 && !c.ready, "colliding MC4/SH5 addr fails closed");

    // Unready controller never writes to RPMh.
    MockRpmh mock;
    check(c.update(3532800u, true, 4320000u, true, MockRpmh::write, &mock) == 0, "unready update noop");
    check(c.withdraw(MockRpmh::write, &mock) == 0, "unready withdraw noop");
    check(mock.log.empty(), "unready emits 0 RPMh writes");
}

void testLookupTables() {
    // Gold DDR ceiling boundaries (sun-v2.dtsi, matching Qualcomm memlat.c cpufreq_to_memfreq).
    check(targetDdrKhz(0u, true, 0u, false) == 0u, "gold DDR 0");
    check(targetDdrKhz(384000u, true, 0u, false) == 547000u, "gold DDR <= 748.8M -> 547M");
    check(targetDdrKhz(748800u, true, 0u, false) == 547000u, "gold DDR 748.8M -> 547M");
    check(targetDdrKhz(748801u, true, 0u, false) == 1353000u, "gold DDR > 748.8M -> 1353M");
    check(targetDdrKhz(960000u, true, 0u, false) == 1353000u, "gold DDR 960M -> 1353M");
    check(targetDdrKhz(1363200u, true, 0u, false) == 1555000u, "gold DDR 1363.2M");
    check(targetDdrKhz(1555200u, true, 0u, false) == 2092000u, "gold DDR 1555.2M -> 2092M");
    check(targetDdrKhz(1785600u, true, 0u, false) == 2092000u, "gold DDR 1785.6M");
    check(targetDdrKhz(2572800u, true, 0u, false) == 3187000u, "gold DDR 2572.8M");
    check(targetDdrKhz(3072000u, true, 0u, false) == 3686000u, "gold DDR 3072M");
    check(targetDdrKhz(3532800u, true, 0u, false) == 3686000u, "gold DDR 3532.8M clamped");

    // Prime DDR ceiling boundaries (sun-v2.dtsi).
    check(targetDdrKhz(0u, false, 614400u, true) == 547000u, "prime DDR 614.4M");
    check(targetDdrKhz(0u, false, 1017600u, true) == 1353000u, "prime DDR 1017.6M");
    check(targetDdrKhz(0u, false, 1689600u, true) == 2092000u, "prime DDR 1689.6M");
    check(targetDdrKhz(0u, false, 2246400u, true) == 3187000u, "prime DDR 2246.4M");
    check(targetDdrKhz(0u, false, 2841600u, true) == 3686000u, "prime DDR 2841.6M");
    check(targetDdrKhz(0u, false, 3513600u, true) == 4224000u, "prime DDR 3513.6M");
    check(targetDdrKhz(0u, false, 3801600u, true) == 4761000u, "prime DDR 3801.6M -> 4761M");
    check(targetDdrKhz(0u, false, 4185600u, true) == 4761000u, "prime DDR 4185.6M");
    check(targetDdrKhz(0u, false, 4320000u, true) == 4761000u, "prime DDR 4320M");

    // Gold LLCC ceiling boundaries (sun-v2.dtsi).
    check(targetLlccKhz(556800u, true, 0u, false) == 350000u, "gold LLCC <= 960M -> 350M");
    check(targetLlccKhz(960000u, true, 0u, false) == 350000u, "gold LLCC 960M");
    check(targetLlccKhz(1363200u, true, 0u, false) == 533000u, "gold LLCC 1363.2M -> 533M");
    check(targetLlccKhz(1785600u, true, 0u, false) == 533000u, "gold LLCC 1785.6M");
    check(targetLlccKhz(2572800u, true, 0u, false) == 806000u, "gold LLCC 2572.8M");
    check(targetLlccKhz(3072000u, true, 0u, false) == 933000u, "gold LLCC 3072M");
    check(targetLlccKhz(3532800u, true, 0u, false) == 933000u, "gold LLCC 3532.8M");

    // Prime LLCC ceiling boundaries (sun-v2.dtsi).
    check(targetLlccKhz(0u, false, 1017600u, true) == 350000u, "prime LLCC 1017.6M");
    check(targetLlccKhz(0u, false, 1689600u, true) == 533000u, "prime LLCC 1689.6M");
    check(targetLlccKhz(0u, false, 2246400u, true) == 806000u, "prime LLCC 2246.4M");
    check(targetLlccKhz(0u, false, 2841600u, true) == 933000u, "prime LLCC 2841.6M");
    check(targetLlccKhz(0u, false, 3513600u, true) == 1066000u, "prime LLCC 3513.6M");
    check(targetLlccKhz(0u, false, 4185600u, true) == 1211000u, "prime LLCC 4185.6M");
    check(targetLlccKhz(0u, false, 4320000u, true) == 1211000u, "prime LLCC 4320M");

    // Cluster activity predicate (mode 2 demand vs mode 0 fixed boot OPP).
    check(!clusterActive(384000u, 384000u, 384000u, true), "idle cluster inactive in demand mode");
    check(clusterActive(960000u, 384000u, 384000u, true), "elevated curKhz active in demand mode");
    check(clusterActive(384000u, 960000u, 384000u, true), "elevated demand active in demand mode");
    check(!clusterActive(1996800u, 0u, 384000u, false), "mode 0 fixed boot OPP without demand is inactive");
    check(clusterActive(1996800u, 960000u, 384000u, false), "mode 0 with demand is active");

    // Cluster max aggregation & idle withdrawal.
    check(targetDdrKhz(3072000u, true, 1689600u, true) == 3686000u, "gold dominates DDR max");
    check(targetLlccKhz(3072000u, true, 1689600u, true) == 933000u, "gold dominates LLCC max");
    check(targetDdrKhz(960000u, true, 3513600u, true) == 4224000u, "prime dominates DDR max");
    check(targetLlccKhz(960000u, true, 3513600u, true) == 1066000u, "prime dominates LLCC max");
    check(targetDdrKhz(384000u, false, 1017600u, false) == 0u, "OPD2413 idle withdraws DDR");
    check(targetLlccKhz(384000u, false, 1017600u, false) == 0u, "OPD2413 idle withdraws LLCC");
    check(targetDdrKhz(3532800u, false, 4320000u, false) == 0u, "inactive clusters contribute 0 DDR");
    check(targetLlccKhz(3532800u, false, 4320000u, false) == 0u, "inactive clusters contribute 0 LLCC");
}

void testBcmEncoding() {
    const BcmInfo mc4{0x5005cu, 4800000u, 16u, 0u};
    const BcmInfo sh5{0x50060u, 4800000u, 64u, 1u};

    check(bcmVote(0u, mc4) == 0u && bcmCmd(0u) == 0x40000000u, "zero freq -> withdraw 0x40000000");

    // Exact SM8750 MC4 DDR votes.
    const struct { uint32_t khz, vote; } ddrCases[] = {
        {547000u, 1824u}, {1353000u, 4510u}, {1555000u, 5184u}, {2092000u, 6974u},
        {3187000u, 10624u}, {3686000u, 12287u}, {4224000u, 14080u}, {4761000u, 15870u},
    };
    for (const auto &tc : ddrCases) {
        const uint32_t v = bcmVote(tc.khz, mc4);
        const uint32_t cmd = bcmCmd(v);
        check(v == tc.vote, "MC4 vote value");
        check(cmd == (0x60000000u | tc.vote), "MC4 cmd encoding");
        check((cmd & 0x90000000u) == 0u, "MC4 bits 31 and 28 are 0");
    }

    // Exact SM8750 SH5 LLCC votes.
    const struct { uint32_t khz, vote; } llccCases[] = {
        {350000u, 4667u}, {533000u, 7107u}, {806000u, 10747u},
        {933000u, 12440u}, {1066000u, 14214u}, {1211000u, 16147u},
    };
    for (const auto &tc : llccCases) {
        const uint32_t v = bcmVote(tc.khz, sh5);
        const uint32_t cmd = bcmCmd(v);
        check(v == tc.vote, "SH5 vote value");
        check(cmd == (0x60000000u | tc.vote), "SH5 cmd encoding");
        check((cmd & 0x90000000u) == 0u, "SH5 bits 31 and 28 are 0");
    }

    // Minimum floor (tiny nonzero -> 1), non-1000-multiple unit precision, and overflow clamp (0x3fff).
    const BcmInfo fine{0x5005cu, 4800000u, 1u, 0u};
    check(bcmVote(1u, fine) == 1u, "tiny nonzero freq rounds up to 1");
    const BcmInfo oddUnit{0x5005cu, 1500u, 1u, 0u};
    check(bcmVote(3u, oddUnit) == 2u, "exact unit math without /1000 truncation");
    check(bcmVote(10000000u, sh5) == 0x3fffu, "overflow vote clamps to 0x3fff");
    check(bcmCmd(0x7fffu) == 0x60003fffu && (bcmCmd(0x7fffu) & 0x90000000u) == 0u, "bcmCmd clamps to 0x3fff");
}

void testStateMachineAndErrors() {
    const auto db = buildValidOpd2413Db();
    Controller c{};
    check(c.init(db.data(), db.size()) == 0, "state machine init");
    MockRpmh mock;

    // 1. First active update: Prime 4320 MHz -> MC4 4761 MHz (15870), SH5 1211 MHz (16147) in two 1-cmd batches.
    check(c.update(384000u, false, 4320000u, true, MockRpmh::write, &mock) == 0, "peak update");
    check(!mock.badBatchSeen && mock.log.size() == 2u, "two single-cmd active batches");
    check(mock.log[0].addr == 0x5005cu && mock.log[0].data == (0x60000000u | 15870u), "batch 0 is MC4");
    check(mock.log[1].addr == 0x50060u && mock.log[1].data == (0x60000000u | 16147u), "batch 1 is SH5");
    check(c.ddrKhz == 4761000u && c.llccKhz == 1211000u, "cached freqs after peak");
    check(c.ddrVote == 15870u && c.llccVote == 16147u && c.updates == 2u && c.errors == 0u, "cached votes/counters");

    // 2. Delta-only suppression: identical update emits 0 writes.
    mock.log.clear();
    check(c.update(384000u, false, 4320000u, true, MockRpmh::write, &mock) == 0, "identical update");
    check(mock.log.empty() && c.updates == 2u, "delta-only suppresses unchanged writes");

    // 3. Single-VCD delta: Gold 748.8M (DDR 547 / LLCC 350) -> Gold 960M (DDR 1353 / LLCC 350) writes only MC4.
    check(c.update(748800u, true, 1017600u, false, MockRpmh::write, &mock) == 0, "gold 748.8M update");
    check(mock.log.size() == 2u, "both BCMs changed on drop to gold 748.8M");
    mock.log.clear();
    check(c.update(960000u, true, 1017600u, false, MockRpmh::write, &mock) == 0, "gold 960M DDR-only change");
    check(mock.log.size() == 1u && mock.log[0].addr == 0x5005cu && mock.log[0].data == (0x60000000u | 4510u),
          "only MC4 sent when LLCC unchanged");

    // 4. Idle withdrawal: both clusters inactive -> withdraws MC4 & SH5 to 0x40000000, repeated idle emits 0.
    mock.log.clear();
    check(c.update(384000u, false, 1017600u, false, MockRpmh::write, &mock) == 0, "idle update");
    check(mock.log.size() == 2u && mock.log[0].data == 0x40000000u && mock.log[1].data == 0x40000000u,
          "idle withdraws both BCMs");
    check(c.ddrKhz == 0u && c.llccKhz == 0u && c.ddrVote == 0u && c.llccVote == 0u, "idle telemetry zeroed");
    mock.log.clear();
    check(c.update(384000u, false, 1017600u, false, MockRpmh::write, &mock) == 0, "repeat idle");
    check(mock.log.empty(), "repeat idle emits 0 writes");

    // 5. Suspend / withdraw / resume recovery.
    check(c.update(3072000u, true, 4320000u, true, MockRpmh::write, &mock) == 0, "raise before suspend");
    mock.log.clear();
    c.suspended = true;
    check(c.withdraw(MockRpmh::write, &mock) == 0, "suspend withdraw");
    check(mock.log.size() == 2u && mock.log[0].addr == 0x5005cu && mock.log[0].data == 0x40000000u &&
          mock.log[1].addr == 0x50060u && mock.log[1].data == 0x40000000u, "withdraw emits 0x40000000 for MC4 & SH5");
    mock.log.clear();
    check(c.withdraw(MockRpmh::write, &mock) == 0 && mock.log.empty(), "second withdraw is idempotent noop");
    check(c.update(3072000u, true, 4320000u, true, MockRpmh::write, &mock) == 0 && mock.log.empty(),
          "update while suspended emits 0 writes");
    c.suspended = false;
    check(c.update(3072000u, true, 4320000u, true, MockRpmh::write, &mock) == 0, "resume update");
    check(mock.log.size() == 2u && mock.log[0].data == (0x60000000u | 15870u) &&
          mock.log[1].data == (0x60000000u | 16147u), "resume restores MC4 & SH5");

    // 6. Partial RPMh write error: failed MC4 must NOT be cached; SH5 succeeds and is cached.
    mock.log.clear();
    mock.failAddr = 0x5005cu;
    mock.failCode = 49;
    const uint64_t prevUpdates = c.updates;
    check(c.update(960000u, true, 1017600u, false, MockRpmh::write, &mock) == 49, "MC4 error propagated");
    check(c.errors == 1u && c.lastError == 49, "error counter and lastError updated");
    check(c.ddrKhz == 4761000u && c.ddrVote == 15870u && c.lastDdrCmd == (0x60000000u | 15870u),
          "failed MC4 vote not cached");
    check(c.llccKhz == 350000u && c.llccVote == 4667u && c.updates == prevUpdates + 1u,
          "succeeding SH5 vote cached");

    // Retrying after error clears sends ONLY MC4.
    mock.log.clear();
    mock.failAddr = 0;
    mock.failCode = 0;
    check(c.update(960000u, true, 1017600u, false, MockRpmh::write, &mock) == 0, "MC4 retry succeeds");
    check(mock.log.size() == 1u && mock.log[0].addr == 0x5005cu && mock.log[0].data == (0x60000000u | 4510u),
          "retry sends only failed MC4");
    check(c.ddrKhz == 1353000u && c.ddrVote == 4510u, "MC4 cached after retry");

    // Failed withdraw on MC4 keeps lastDdrCmd dirty so a retry withdraws only MC4.
    mock.log.clear();
    mock.failAddr = 0x5005cu;
    mock.failCode = 6;
    check(c.withdraw(MockRpmh::write, &mock) == 6, "withdraw MC4 error propagated");
    check(c.lastDdrCmd != kBcmCommit && c.lastSh5Cmd == kBcmCommit, "only failed MC4 remains dirty");
    mock.log.clear();
    mock.failAddr = 0;
    mock.failCode = 0;
    check(c.withdraw(MockRpmh::write, &mock) == 0, "withdraw retry succeeds");
    check(mock.log.size() == 1u && mock.log[0].addr == 0x5005cu && mock.log[0].data == 0x40000000u,
          "withdraw retry sends only MC4");

    // 7. Freshly initialized controller starting in idle commits 0x40000000 once, then stays silent.
    Controller fresh{};
    check(fresh.init(db.data(), db.size()) == 0, "fresh init");
    mock.log.clear();
    check(fresh.update(384000u, false, 1017600u, false, MockRpmh::write, &mock) == 0, "fresh idle first commit");
    check(mock.log.size() == 2u && mock.log[0].data == 0x40000000u && mock.log[1].data == 0x40000000u,
          "fresh idle commits withdraw once");
    mock.log.clear();
    check(fresh.update(384000u, false, 1017600u, false, MockRpmh::write, &mock) == 0 && mock.log.empty(),
          "fresh idle second tick silent");

    // 8. Early withdraw before first update clears any boot-chain vote, then stays idempotent.
    Controller early{};
    check(early.init(db.data(), db.size()) == 0, "early init");
    mock.log.clear();
    check(early.withdraw(MockRpmh::write, &mock) == 0 && mock.log.size() == 2u &&
          mock.log[0].data == 0x40000000u && mock.log[1].data == 0x40000000u,
          "early withdraw before first update emits 0x40000000 for MC4 & SH5");
    mock.log.clear();
    check(early.withdraw(MockRpmh::write, &mock) == 0 && mock.log.empty(), "second early withdraw is noop");
    check(!mock.badBatchSeen, "no malformed RPMh batches emitted");
}

}  // namespace

int main() {
    testBoardHeader();
    testCmdDbParser();
    testLookupTables();
    testBcmEncoding();
    testStateMachineAndErrors();
    if (!failures) std::printf("membw: ok\n");
    return failures != 0;
}
