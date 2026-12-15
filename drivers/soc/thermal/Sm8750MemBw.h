// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 APPS DDR (MC4) and LLCC (SH5) RPMh BCM bandwidth governor.
// Hardware reference: sun.dtsi (qcom,dcvs-fp: MC4/SH5), sun-v2.dtsi (qcom_memlat gold/prime
// qcom,cpufreq-memfreq-tbl), Linux drivers/soc/qcom/cmd-db.c, drivers/interconnect/qcom/icc-rpmh.h
// (struct bcm_db), and include/soc/qcom/tcs.h (BCM_TCS_CMD, struct tcs_cmd).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <Sm8750MmVotes.h>

namespace sm8750thermal::membw {

// Linux include/soc/qcom/tcs.h: RPMH_ACTIVE_ONLY_STATE and BCM_TCS_CMD bit positions.
constexpr uint32_t kRpmhActive = 0u, kBcmCommit = 1u << 30, kBcmValid = 1u << 29, kBcmVoteMax = 0x3fffu;

struct BcmInfo { uint32_t addr = 0, unit = 0; uint16_t width = 0; uint8_t vcd = 0; };
struct RpmhCmd { uint32_t addr, data, wait; };
struct FreqRow { uint32_t cpuKhz, memKhz; };
using WriteBatchFn = int (*)(void *ctx, uint32_t state, const RpmhCmd *cmds, uint32_t count);

// sun-v2.dtsi qcom_memlat: ddr/gold and ddr/prime qcom,cpufreq-memfreq-tbl (kHz).
constexpr FreqRow kGoldDdr[] = {
    {748800u, 547000u},   {960000u, 1353000u},  {1363200u, 1555000u},
    {1785600u, 2092000u}, {2572800u, 3187000u}, {3072000u, 3686000u},
};
constexpr FreqRow kPrimeDdr[] = {
    {614400u, 547000u},   {1017600u, 1353000u}, {1689600u, 2092000u},
    {2246400u, 3187000u}, {2841600u, 3686000u}, {3513600u, 4224000u},
    {4185600u, 4761000u},
};
// sun-v2.dtsi qcom_memlat: llcc/gold and llcc/prime qcom,cpufreq-memfreq-tbl (kHz).
constexpr FreqRow kGoldLlcc[] = {
    {960000u, 350000u}, {1785600u, 533000u}, {2572800u, 806000u}, {3072000u, 933000u},
};
constexpr FreqRow kPrimeLlcc[] = {
    {1017600u, 350000u}, {1689600u, 533000u},  {2246400u, 806000u},
    {2841600u, 933000u}, {3513600u, 1066000u}, {4185600u, 1211000u},
};

// Parse one SLV_BCM entry and its 8-byte struct bcm_db aux record ({le32 unit, le16 width, u8 vcd, u8 rsv}).
inline int parseBcm(const uint8_t *db, size_t bytes, const char *name, BcmInfo &out) {
    out = {};
    if (!db || !name || bytes > UINT32_MAX) return -1;
    uint32_t addr = 0, auxOff = 0, auxLen = 0;
    const int rc = sm8750_mm_cmd_db(db, uint32_t(bytes), name, SM8750_MM_SLAVE_BCM, &addr, &auxOff, &auxLen);
    if (rc) return rc;
    if (auxLen < 8u) return -3;
    const uint8_t *aux = db + auxOff;
    const uint32_t unit = uint32_t(aux[0]) | (uint32_t(aux[1]) << 8) |
                          (uint32_t(aux[2]) << 16) | (uint32_t(aux[3]) << 24);
    const uint16_t width = uint16_t(uint32_t(aux[4]) | (uint32_t(aux[5]) << 8));
    if (!addr || !unit || !width) return -3;
    out = {addr, unit, width, aux[6]};
    return 0;
}

// Ceiling lookup matching Qualcomm memlat.c cpufreq_to_memfreq() (first row with cpuKhz <= row.cpuKhz, clamped at top).
// Unlike Linux qcom_memlat's 4 ms PMU miss-rate governor, Sm8750Thermal votes on its 100 ms poll gated on CPU demand
// activity (clusterActive) as a minimal APPS-only first step without PMU interrupts.
template <size_t N>
inline uint32_t lookupFreq(const FreqRow (&table)[N], uint32_t cpuKhz) {
    if (!cpuKhz) return 0u;
    for (size_t i = 0; i < N; ++i)
        if (cpuKhz <= table[i].cpuKhz) return table[i].memKhz;
    return table[N - 1].memKhz;
}
inline bool clusterActive(uint32_t curKhz, uint32_t demandKhz, uint32_t minKhz, bool demandMode) {
    return demandMode ? (curKhz > minKhz || demandKhz > minKhz) : (demandKhz > minKhz);
}
inline uint32_t targetDdrKhz(uint32_t goldKhz, bool goldActive, uint32_t primeKhz, bool primeActive) {
    const uint32_t g = goldActive ? lookupFreq(kGoldDdr, goldKhz) : 0u;
    const uint32_t p = primeActive ? lookupFreq(kPrimeDdr, primeKhz) : 0u;
    return g > p ? g : p;
}
inline uint32_t targetLlccKhz(uint32_t goldKhz, bool goldActive, uint32_t primeKhz, bool primeActive) {
    const uint32_t g = goldActive ? lookupFreq(kGoldLlcc, goldKhz) : 0u;
    const uint32_t p = primeActive ? lookupFreq(kPrimeLlcc, primeKhz) : 0u;
    return g > p ? g : p;
}

// Linux qcom dcvs_fp.c / bcm-voter.c: vote = ceil(freq_khz * width * 1000 / unit), clamped to [1, 0x3fff].
inline uint32_t bcmVote(uint32_t freqKhz, const BcmInfo &bcm) {
    if (!freqKhz || !bcm.unit || !bcm.width) return 0u;
    const uint64_t num = uint64_t(freqKhz) * uint64_t(bcm.width) * 1000ULL;
    const uint64_t vote = (num + uint64_t(bcm.unit) - 1ULL) / uint64_t(bcm.unit);
    return vote > kBcmVoteMax ? kBcmVoteMax : uint32_t(vote);
}
// BCM_TCS_CMD(commit=1, valid=vote!=0, x=0, y=vote); bits 31 and 28 remain 0.
inline uint32_t bcmCmd(uint32_t vote) {
    return vote ? (kBcmCommit | kBcmValid | (vote > kBcmVoteMax ? kBcmVoteMax : vote)) : kBcmCommit;
}

struct Controller {
    BcmInfo mc4{}, sh5{};
    uint32_t ddrKhz = 0, llccKhz = 0, ddrVote = 0, llccVote = 0;
    uint32_t lastDdrCmd = kBcmCommit, lastSh5Cmd = kBcmCommit;
    uint64_t updates = 0, errors = 0;
    int32_t lastError = 0;
    bool ready = false, suspended = false, mc4Committed = false, sh5Committed = false;

    int init(const uint8_t *db, size_t bytes) {
        *this = {};
        BcmInfo ddr{}, llcc{};
        int rc = parseBcm(db, bytes, "MC4", ddr);
        if (!rc) rc = parseBcm(db, bytes, "SH5", llcc);
        if (!rc && ddr.addr == llcc.addr) rc = -3;
        if (rc) return rc;
        mc4 = ddr; sh5 = llcc; ready = true;
        return 0;
    }

    int commitOne(uint32_t addr, uint32_t cmd, uint32_t khz, uint32_t vote,
                  uint32_t &lastCmd, uint32_t &curKhz, uint32_t &curVote, bool &committed,
                  WriteBatchFn writeFn, void *ctx) {
        // Linux include/soc/qcom/tcs.h struct tcs_cmd: one VCD per AMC batch, wait for completion.
        const RpmhCmd tx{addr, cmd, 1u};
        const int rc = writeFn(ctx, kRpmhActive, &tx, 1u);
        if (!rc) {
            lastCmd = cmd; curKhz = khz; curVote = vote; committed = true;
            ++updates;
            return 0;
        }
        ++errors; lastError = rc;
        return rc;
    }

    int update(uint32_t goldKhz, bool goldActive, uint32_t primeKhz, bool primeActive,
               WriteBatchFn writeFn, void *ctx) {
        if (!ready || suspended || !writeFn) return 0;
        const uint32_t wantDdr = targetDdrKhz(goldKhz, goldActive, primeKhz, primeActive);
        const uint32_t wantLlcc = targetLlccKhz(goldKhz, goldActive, primeKhz, primeActive);
        const uint32_t wantDdrVote = bcmVote(wantDdr, mc4), wantLlccVote = bcmVote(wantLlcc, sh5);
        const uint32_t wantDdrCmd = bcmCmd(wantDdrVote), wantLlccCmd = bcmCmd(wantLlccVote);
        int rc = 0;
        if (!mc4Committed || wantDdrCmd != lastDdrCmd)
            rc = commitOne(mc4.addr, wantDdrCmd, wantDdr, wantDdrVote, lastDdrCmd, ddrKhz, ddrVote, mc4Committed, writeFn, ctx);
        if (!sh5Committed || wantLlccCmd != lastSh5Cmd) {
            const int r2 = commitOne(sh5.addr, wantLlccCmd, wantLlcc, wantLlccVote, lastSh5Cmd, llccKhz, llccVote, sh5Committed, writeFn, ctx);
            if (!rc) rc = r2;
        }
        return rc;
    }

    int withdraw(WriteBatchFn writeFn, void *ctx) {
        if (!ready || !writeFn) return 0;
        int rc = 0;
        if (!mc4Committed || lastDdrCmd != kBcmCommit)
            rc = commitOne(mc4.addr, kBcmCommit, 0u, 0u, lastDdrCmd, ddrKhz, ddrVote, mc4Committed, writeFn, ctx);
        if (!sh5Committed || lastSh5Cmd != kBcmCommit) {
            const int r2 = commitOne(sh5.addr, kBcmCommit, 0u, 0u, lastSh5Cmd, llccKhz, llccVote, sh5Committed, writeFn, ctx);
            if (!rc) rc = r2;
        }
        return rc;
    }
};

}  // namespace sm8750thermal::membw
