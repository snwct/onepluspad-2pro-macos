// SPDX-License-Identifier: MIT
// Host test for post-ADSP preprogrammed GPU LLCC verification, GBIF_SCACHE_CNTL0/1 programming,
// and SMMU TCR outer-cacheable HTW attributes (SCID 9 LLCC_GPU + SCID 11 LLCC_GPUHTW).

#include "A830Cp.h"
#include "A830Regs.h"
#include "ArmSmmu4KContext.h"
#include "NativeAdrenoRing.h"
#include "Sm8750Llcc.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr unsigned kBanks = 4;
constexpr unsigned kSlices = 64;

struct LlccModel {
    uint32_t attr[kBanks][kSlices][4]{};
    uint32_t wrs[kBanks][2]{};
    uint32_t wrsCache[kBanks][2]{};
    uint32_t state[kBanks][kSlices]{};
    uint32_t version = 0x06010000u;
    uint32_t banks = kBanks;
    bool overrideStatus0 = false;
    uint32_t status0Val = 0u;
    bool failActComplete = false;
    bool forbidAttrWrites = false;
    unsigned attrWrites = 0;
    unsigned wrsWrites = 0;
    unsigned actWrites = 0;
    bool armed[kSlices]{};
    uint32_t ctrl[kSlices]{};

    void reset()
    {
        *this = LlccModel{};
        for (unsigned b = 0; b < kBanks; ++b)
            for (unsigned s = 0; s < kSlices; ++s)
                state[b][s] = Sm8750LlccStatusDeactive;
    }

    void preprogramSlice(uint32_t scid, uint32_t a1, uint32_t a2, uint32_t a3, bool setWrs, bool activate)
    {
        for (unsigned b = 0; b < banks; ++b) {
            attr[b][scid][1] = a1;
            attr[b][scid][2] = a2;
            attr[b][scid][3] = a3;
            if (setWrs) {
                wrs[b][scid / 32] |= 1u << (scid % 32);
                wrsCache[b][scid / 32] |= 1u << (scid % 32);
            }
            if (activate)
                state[b][scid] = Sm8750LlccStatusActive;
        }
    }
};

LlccModel gLlcc;

int decodeOffset(uint32_t off, uint32_t *slice)
{
    *slice = 0;
    if (off == Sm8750LlccCommonHwInfo)
        return 9;
    if (off >= Sm8750LlccAttr0Base && off < Sm8750LlccAttr0Base + kSlices * Sm8750LlccAttrStride) {
        const uint32_t rel = off - Sm8750LlccAttr0Base;
        *slice = rel / Sm8750LlccAttrStride;
        switch (rel % Sm8750LlccAttrStride) {
        case 0x0: return 0;
        case 0x8: return 1;
        case 0x10: return 2;
        case 0x14: return 3;
        default: return -1;
        }
    }
    if (off == Sm8750LlccWrsEn || off == Sm8750LlccWrsEn + 4) {
        *slice = (off - Sm8750LlccWrsEn) / 4;
        return 4;
    }
    if (off == Sm8750LlccWrsCacheableEn || off == Sm8750LlccWrsCacheableEn + 4) {
        *slice = (off - Sm8750LlccWrsCacheableEn) / 4;
        return 5;
    }
    if (off < kSlices * Sm8750LlccActCtrlStride) {
        *slice = off / Sm8750LlccActCtrlStride;
        switch (off % Sm8750LlccActCtrlStride) {
        case 0: return 6;
        case 4: return 7;
        case 8: return 8;
        default: return -1;
        }
    }
    return -1;
}

int llccRead(void *, unsigned block, uint32_t off, uint32_t *value)
{
    if (block == Sm8750LlccChannel0) {
        CHECK(off == Sm8750LlccCommonStatus0);
        *value = gLlcc.overrideStatus0 ? gLlcc.status0Val : (gLlcc.banks << 28);
        return 0;
    }
    uint32_t slice = 0;
    const int kind = decodeOffset(off, &slice);
    CHECK(kind >= 0);
    if (kind == 9) {
        *value = gLlcc.version;
        return 0;
    }
    if (block == Sm8750LlccBroadcastAnd) {
        CHECK(kind == 7);
        uint32_t v = 0xffffffffu;
        for (unsigned b = 0; b < gLlcc.banks; ++b)
            v &= gLlcc.state[b][slice];
        *value = v;
        return 0;
    }
    uint32_t v = 0;
    for (unsigned b = 0; b < gLlcc.banks; ++b) {
        switch (kind) {
        case 0: case 1: case 2: case 3: v |= gLlcc.attr[b][slice][kind]; break;
        case 4: v |= gLlcc.wrs[b][slice]; break;
        case 5: v |= gLlcc.wrsCache[b][slice]; break;
        case 7: v |= gLlcc.state[b][slice]; break;
        default: CHECK(false);
        }
    }
    *value = v;
    return 0;
}

int llccWrite(void *, unsigned block, uint32_t off, uint32_t value)
{
    CHECK(block == Sm8750LlccBroadcastOr);
    uint32_t slice = 0;
    const int kind = decodeOffset(off, &slice);
    CHECK(kind >= 0);
    if (kind <= 3) {
        ++gLlcc.attrWrites;
        CHECK(!gLlcc.forbidAttrWrites);
        for (unsigned b = 0; b < gLlcc.banks; ++b)
            gLlcc.attr[b][slice][kind] = value;
        return 0;
    }
    if (kind == 4 || kind == 5) {
        ++gLlcc.wrsWrites;
        CHECK(!gLlcc.forbidAttrWrites);
        for (unsigned b = 0; b < gLlcc.banks; ++b) {
            if (kind == 4)
                gLlcc.wrs[b][slice] = value;
            else
                gLlcc.wrsCache[b][slice] = value;
        }
        return 0;
    }
    if (kind == 6) {
        ++gLlcc.actWrites;
        if (value & Sm8750LlccActTrig) {
            gLlcc.armed[slice] = true;
        } else {
            CHECK(gLlcc.armed[slice]);
            gLlcc.armed[slice] = false;
            const bool act = value == Sm8750LlccOpcodeActivate;
            if (!gLlcc.failActComplete) {
                for (unsigned b = 0; b < gLlcc.banks; ++b)
                    gLlcc.state[b][slice] = Sm8750LlccStatusActComplete |
                                            (act ? Sm8750LlccStatusActive : Sm8750LlccStatusDeactive);
            }
        }
        gLlcc.ctrl[slice] = value;
        return 0;
    }
    if (kind == 8) {
        ++gLlcc.actWrites;
        for (unsigned b = 0; b < gLlcc.banks; ++b)
            gLlcc.state[b][slice] &= ~uint32_t(Sm8750LlccStatusActComplete);
        return 0;
    }
    CHECK(false);
    return -1;
}

int llccDelay(void *, unsigned) { return 0; }

const Sm8750LlccIo kLlccIo = {nullptr, llccRead, llccWrite, llccDelay};

struct CpModel {
    std::unordered_map<uint32_t, uint32_t> regs;
    alignas(4096) uint8_t ringMem[32768]{};
    alignas(4096) uint8_t memptrs[4096]{};
    uint64_t nowUs = 0;
};

CpModel gCp;

IOReturn cpWrite(void *, uint32_t reg, uint32_t val)
{
    gCp.regs[reg] = val;
    if (reg == A8XX_GBIF_HALT)
        gCp.regs[A8XX_GBIF_HALT_ACK] = val;
    return kIOReturnSuccess;
}

IOReturn cpRead(void *, uint32_t reg, uint32_t *val)
{
    auto it = gCp.regs.find(reg);
    *val = it != gCp.regs.end() ? it->second : 0u;
    return kIOReturnSuccess;
}

IOReturn cpBarrier(void *) { return kIOReturnSuccess; }
void cpSleep(void *, uint32_t us) { gCp.nowUs += us; }
void cpDelay(void *, uint32_t us) { gCp.nowUs += us; }
uint64_t cpNow(void *) { return gCp.nowUs; }
IOReturn cpLpac(void *, uint32_t *) { return kIOReturnSuccess; }
void cpSticky(void *) {}
int ringPublish(void *, const volatile uint32_t *, size_t) { return 0; }
int ringAcquire(void *, volatile uint32_t *, size_t) { return 0; }

void testPreprogrammedActiveZeroWrites()
{
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;
    gLlcc.preprogramSlice(9, 0xffffffffu, 0x1100u, 0x5800u, true, true);
    gLlcc.preprogramSlice(11, 0xffffffffu, 0x1100u, 0x800u, false, true);

    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccGpuScid(&llcc) == 9);
    CHECK(llcc.active == ((1ull << 9) | (1ull << 11)));
    CHECK(llcc.kept == ((1ull << 9) | (1ull << 11)));
    CHECK(llcc.writes == 0u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u && gLlcc.actWrites == 0u);

    // Confirm GBIF_SCACHE_CNTL0/1 programming uses SCID 9 cleanly.
    gCp = CpModel{};
    NativeAdrenoRing ring;
    A830Cp cp;
    const NativeAdrenoRingIo rio{nullptr, cpWrite, cpRead, cpBarrier, nullptr, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{nullptr, ringPublish, ringAcquire};
    const A830CpIo cpio{nullptr, cpWrite, cpRead, cpBarrier, cpSleep, cpDelay, cpNow, nullptr, nullptr};
    const A830CpSmmu smmu{nullptr, cpLpac, cpSticky};
    CHECK(ring.attach(&rio, &rcache, gCp.ringMem, sizeof(gCp.ringMem), 0x100000ull,
                      gCp.memptrs, sizeof(gCp.memptrs), 0x110000ull) == kIOReturnSuccess);
    CHECK(cp.attach(&cpio, &ring, &smmu) == kIOReturnSuccess);
    A830HwInitConfig cfg = A830HwInitDefaults();
    cfg.llcc_scid = uint32_t(Sm8750LlccGpuScid(&llcc));
    CHECK(cp.hwInit(cfg) == kIOReturnSuccess);
    CHECK(cp.record().scache_valid == 3u);
    CHECK(cp.record().scache_cntl1 == A830_GBIF_SCACHE_CNTL1_SCID9);
    CHECK(cp.record().scache_cntl0 == A830_GBIF_SCACHE_CNTL0_SCID9);
    CHECK(ring.detach() == kIOReturnSuccess);
}

void testUnprogrammedRefusesPostAdspWrites()
{
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;  // Any TRP_ATTR*/WRS* write aborts the test (models post-ADSP SError).

    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccNotConfigured);
    CHECK(Sm8750LlccGpuScid(&llcc) == -1);
    CHECK(llcc.active == 0u);
    CHECK(llcc.abandoned == ((1ull << 9) | (1ull << 11)));
    CHECK(llcc.writes == 0u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u && gLlcc.actWrites == 0u);
}

void testMissingWrsFailsClosedForGpuOnly()
{
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;
    // SCID 9 has attributes but missing WRS bits; SCID 11 is fully configured and active.
    gLlcc.preprogramSlice(9, 0xffffffffu, 0x1100u, 0x5800u, false, true);
    gLlcc.preprogramSlice(11, 0xffffffffu, 0x1100u, 0x800u, false, true);

    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccNotConfigured);
    CHECK(Sm8750LlccGpuScid(&llcc) == -1);
    CHECK(llcc.abandoned == (1ull << 9));
    CHECK(llcc.active == (1ull << 11));
    CHECK(llcc.writes == 0u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u && gLlcc.actWrites == 0u);
}

void testPreprogrammedAttrsActivateOnly()
{
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;
    // Early boot configured attributes + WRS bits, left activation to GPU start.
    gLlcc.preprogramSlice(9, 0xffffffffu, 0x1100u, 0x5800u, true, false);
    gLlcc.preprogramSlice(11, 0xffffffffu, 0x1100u, 0x800u, false, false);

    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccGpuScid(&llcc) == 9);
    CHECK(llcc.active == ((1ull << 9) | (1ull << 11)));
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u);
    CHECK(gLlcc.actWrites == 6u);  // 3 writes per slice: TRIG+OP, OP, ACT_CLEAR
}

void testSmmuTcrOuterCacheableHtw()
{
    ArmSmmu4KConfig lower{};
    lower.input_bits = 38;
    lower.output_bits = 40;
    lower.table_physical = 0x80000000ull;
    lower.leaf_budget = 64;
    ArmSmmu4KResult tables{};
    tables.root_physical = lower.table_physical;
    tables.mair = 0xff44;
    tables.table_pages = 1;
    tables.start_level = 1;

    ArmSmmu4KContextConfig cfg{};
    cfg.lower = &lower;
    cfg.lower_tables = &tables;
    cfg.id0 = 1u << 30;
    cfg.id2 = (1u << 12) | (5u << 8) | (2u << 4);
    cfg.asid = 1;
    cfg.coherent_walk = 1;
    cfg.continue_after_fault = 1;

    ArmSmmu4KContextImage img{};
    CHECK(ArmSmmu4KEncodeContext(&cfg, &img) == ArmSmmu4KSuccess);
    // TCR[9:8] IRGN0 = 0b01 (Inner WBWA), TCR[11:10] ORGN0 = 0b01 (Outer WBWA -> LLCC_GPUHTW), TCR[13:12] SH0 = 0b11 (IS).
    CHECK(((img.tcr >> 8) & 0x3u) == 0x1u);
    CHECK(((img.tcr >> 10) & 0x3u) == 0x1u);
    CHECK(((img.tcr >> 12) & 0x3u) == 0x3u);
}

void testProbeRejectsBusFaultAllOnes()
{
    gLlcc.reset();
    gLlcc.version = 0xffffffffu;
    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccUnsupported);
    CHECK(!llcc.probed && llcc.trace.step == Sm8750LlccStepVersion);

    gLlcc.reset();
    gLlcc.overrideStatus0 = true;
    gLlcc.status0Val = 0xffffffffu;
    llcc = Sm8750Llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccUnsupported);
    CHECK(!llcc.probed && llcc.trace.step == Sm8750LlccStepBanks);
}

void testSlumberS2idleDeactivateAndPostResumeReverify()
{
    /* 1. Normal s2idle / slumber round-trip: deactivate on CX off, then re-verify + reactivate on wake. */
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;
    gLlcc.preprogramSlice(9, 0xffffffffu, 0x1100u, 0x5800u, true, true);
    gLlcc.preprogramSlice(11, 0xffffffffu, 0x1100u, 0x800u, false, true);

    Sm8750Llcc llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccGpuScid(&llcc) == 9 && gLlcc.actWrites == 0u);

    // Full slumber / s2idle suspend: deactivate both slices cleanly.
    CHECK(Sm8750LlccDisableGpu(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(llcc.active == 0u && Sm8750LlccGpuScid(&llcc) == -1);
    for (unsigned b = 0; b < kBanks; ++b) {
        CHECK((gLlcc.state[b][9] & 3u) == Sm8750LlccStatusDeactive);
        CHECK((gLlcc.state[b][11] & 3u) == Sm8750LlccStatusDeactive);
    }
    const unsigned writesAfterOff = gLlcc.actWrites;
    // Deactivating again when already deactivated is a zero-write no-op.
    CHECK(Sm8750LlccDisableGpu(&kLlccIo, &llcc) == Sm8750LlccOk && gLlcc.actWrites == writesAfterOff);

    // Post-s2idle wake with retained TRP_ATTR*/WRS*: zero attribute writes, ACT_CTRL reactivates both slices.
    CHECK(Sm8750LlccResumeGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccGpuScid(&llcc) == 9);
    CHECK(llcc.active == ((1ull << 9) | (1ull << 11)));
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u);
    CHECK(gLlcc.actWrites == writesAfterOff + 6u);

    /* 2. Hardware silently deactivated during s2idle while llcc.active was still set -> resume re-checks TRP_STATUS & reactivates. */
    for (unsigned b = 0; b < kBanks; ++b) {
        gLlcc.state[b][9] = Sm8750LlccStatusDeactive;
        gLlcc.state[b][11] = Sm8750LlccStatusDeactive;
    }
    const unsigned writesBeforeSilent = gLlcc.actWrites;
    CHECK(Sm8750LlccResumeGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccGpuScid(&llcc) == 9 && gLlcc.actWrites == writesBeforeSilent + 6u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u);

    /* 3. Post-s2idle wake where s2idle wiped TRP_ATTR3 of SCID 9 -> MUST fail closed with zero TRP_ATTR/WRS writes. */
    CHECK(Sm8750LlccDisableGpu(&kLlccIo, &llcc) == Sm8750LlccOk);
    for (unsigned b = 0; b < kBanks; ++b)
        gLlcc.attr[b][9][3] = 0u;
    const unsigned actBeforeWipe = gLlcc.actWrites;
    CHECK(Sm8750LlccResumeGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccNotConfigured);
    CHECK(Sm8750LlccGpuScid(&llcc) == -1);
    CHECK((llcc.active & (1ull << 9)) == 0u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u);
    CHECK(gLlcc.actWrites == actBeforeWipe + 3u);  // only SCID 11 reactivated; SCID 9 never triggered

    /* 4. Post-s2idle wake where ACT_CTRL reactivation times out -> fails closed cleanly. */
    gLlcc.reset();
    gLlcc.forbidAttrWrites = true;
    gLlcc.preprogramSlice(9, 0xffffffffu, 0x1100u, 0x5800u, true, true);
    gLlcc.preprogramSlice(11, 0xffffffffu, 0x1100u, 0x800u, false, true);
    llcc = Sm8750Llcc{};
    CHECK(Sm8750LlccProbe(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccEnableGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccOk);
    CHECK(Sm8750LlccDisableGpu(&kLlccIo, &llcc) == Sm8750LlccOk);
    gLlcc.failActComplete = true;
    CHECK(Sm8750LlccResumeGpuPreprogrammed(&kLlccIo, &llcc) == Sm8750LlccTimeout);
    CHECK(Sm8750LlccGpuScid(&llcc) == -1 && llcc.active == 0u);
    CHECK(gLlcc.attrWrites == 0u && gLlcc.wrsWrites == 0u);
}

}  // namespace

int main()
{
    testPreprogrammedActiveZeroWrites();
    testUnprogrammedRefusesPostAdspWrites();
    testMissingWrsFailsClosedForGpuOnly();
    testPreprogrammedAttrsActivateOnly();
    testSmmuTcrOuterCacheableHtw();
    testProbeRejectsBusFaultAllOnes();
    testSlumberS2idleDeactivateAndPostResumeReverify();
    std::printf("PASS: gpu llcc-early-boot (zero post-ADSP TRP_ATTR writes, 0xffffffff reject, s2idle/slumber lifecycle, fail-closed, GBIF SCID 9, SMMU ORGN0 WBWA)\n");
    return 0;
}
