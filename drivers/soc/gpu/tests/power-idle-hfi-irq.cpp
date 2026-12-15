// SPDX-License-Identifier: MIT
// Host test for IFPC keepalive/OOB concurrency, 66 ms slumber + SPI 336/337 teardown,
// DCVS idle vsync & lost-wakeup safety, and HFI IRQ 336 waiting.

#include "A830Dcvs.h"
#include "A830Fence.h"
#include "A830Gmu.h"
#include "A830Hfi.h"
#include "A830HostSched.h"
#include "A830Idle.h"
#include "A830Irq.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "NativeAdrenoGmuMemory.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

IOReturn A830GmuFirmware::load(const A830GmuBlocks &, A830GmuIo &, NativeAdrenoGmuMemory &, unsigned)
{
    return kIOReturnSuccess;
}
IOReturn A830GmuFirmware::checkItcm(const A830GmuBlocks &, A830GmuIo &, uint32_t *)
{
    return kIOReturnSuccess;
}

namespace {

constexpr uint64_t kNsPerMs = 1000000ull;

/* ---- Part 1 & 2: DCVS idle vsync suppression (and idleWindowMs == 0), lost-wakeup latch, 66 ms slumber + IFPC ---- */

struct PowerRig {
    uint64_t nowNs = 1000ull * kNsPerMs;
    uint32_t wakes = 0;
    uint32_t powerWoken = 0;
    uint32_t waitSleeps = 0;
    uint32_t submitted = 0;
    uint32_t retired = 0;
    uint32_t cxOffs = 0;
    uint32_t cxOns = 0;
    uint32_t gmuStarts = 0;
    uint32_t irqDisableLines = 0;
    uint32_t irqEnableLines = 0;
    bool irqDisabledBeforeCxOff = false;
    A830GmuStartArgs lastGmuArgs{};
    uint64_t busyTicks = 0;
    uint32_t rpmhState = A830_GMU_RPMH_POWER_STATE_ACTIVE;
    uint32_t gxClk = 0;
    uint32_t perfVotes = 0;
};

PowerRig gRig;

uint32_t rigRead(void *, uint8_t win, uint32_t off)
{
    if (win == A830PowerWinGmu) {
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0))
            return uint32_t(gRig.busyTicks);
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0))
            return uint32_t(gRig.busyTicks >> 32);
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_RPMH_POWER_STATE))
            return gRig.rpmhState;
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_GFX_PWR_CLK_STATUS))
            return gRig.gxClk;
        if (off == A830_GMU_REG_BYTE(A8XX_GMUAO_GPU_CX_BUSY_STATUS))
            return 0;
    }
    if (win == A830PowerWinRscc)
        return A8XX_RSCC_TCS_IDLE;
    if (win == A830PowerWinGpu) {
        if (off == A830_GPU_REG_BYTE(A8XX_GBIF_HALT_ACK))
            return A8XX_GBIF_HALT_CLIENT | A8XX_GBIF_HALT_ARB;
    }
    return 0;
}

void rigWrite(void *, uint8_t, uint32_t, uint32_t) {}
void rigBarrier(void *) {}
uint64_t rigNowNs(void *) { return gRig.nowNs; }
void rigSleepUs(void *, uint32_t us) { gRig.nowNs += uint64_t(us) * 1000ull; }
void rigDelayUs(void *, uint32_t us) { gRig.nowNs += uint64_t(us) * 1000ull; }
void rigLock(void *) {}
void rigUnlock(void *) {}
void rigWait(void *, uint64_t deadlineNs)
{
    // Models Adreno830Start.cpp envWait/envWake woken latch.
    if (__atomic_exchange_n(&gRig.powerWoken, 0u, __ATOMIC_ACQ_REL))
        return;
    if (deadlineNs <= gRig.nowNs)
        return;
    ++gRig.waitSleeps;
    gRig.nowNs = deadlineNs;
    __atomic_store_n(&gRig.powerWoken, 0u, __ATOMIC_RELEASE);
}
void rigWake(void *)
{
    ++gRig.wakes;
    __atomic_store_n(&gRig.powerWoken, 1u, __ATOMIC_RELEASE);
}
IOReturn rigStartThread(void *, void (*)(void *), void *) { return kIOReturnSuccess; }
void rigWaitEvent(void *, const void *, bool (*)(void *), void *, uint64_t) {}
void rigWakeEvent(void *, const void *) {}

IOReturn rigCxOn(void *) { ++gRig.cxOns; return kIOReturnSuccess; }
IOReturn rigCxOff(void *, uint32_t *w)
{
    // Verify HFI and GMU SPI lines were disabled in S9 strictly before CX power-off in S10.
    const uint32_t want = A830PowerIrqHfi | A830PowerIrqGmu;
    if ((gRig.irqDisableLines & want) == want)
        gRig.irqDisabledBeforeCxOff = true;
    ++gRig.cxOffs;
    if (w) *w = 0;
    return kIOReturnSuccess;
}
IOReturn rigSmmuRestore(void *) { return kIOReturnSuccess; }
void rigTimerSeed(void *) {}
IOReturn rigGmuStart(void *, const A830GmuStartArgs *a, uint16_t *)
{
    ++gRig.gmuStarts;
    gRig.lastGmuArgs = *a;
    gRig.rpmhState = a->ifpc ? A830_GMU_RPMH_POWER_STATE_IFPC : A830_GMU_RPMH_POWER_STATE_ACTIVE;
    gRig.gxClk = a->ifpc ? A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF : 0u;
    return kIOReturnSuccess;
}
IOReturn rigGmuForceOff(void *) { return kIOReturnSuccess; }
IOReturn rigRsccSleep(void *) { return kIOReturnSuccess; }
IOReturn rigOobSet(void *) { return kIOReturnSuccess; }
void rigOobClear(void *) {}
IOReturn rigHfiSend(void *, uint8_t, const uint32_t *, uint8_t) { return kIOReturnSuccess; }
IOReturn rigCpStart(void *, uint32_t, uint16_t *) { return kIOReturnSuccess; }
IOReturn rigSecureResume(void *, uint16_t *) { return kIOReturnSuccess; }
void rigIrqEnable(void *, uint32_t lines, bool enable)
{
    if (enable)
        gRig.irqEnableLines |= lines;
    else
        gRig.irqDisableLines |= lines;
}
uint32_t rigLastSubmitted(void *) { return gRig.submitted; }
uint32_t rigRetired(void *) { return gRig.retired; }
IOReturn rigPerfVote(void *, uint8_t, uint32_t) { ++gRig.perfVotes; return kIOReturnSuccess; }

A830PowerOps makeRigPowerOps()
{
    A830PowerOps pops{};
    pops.cxPowerOn = rigCxOn;
    pops.cxPowerOff = rigCxOff;
    pops.smmuRestore = rigSmmuRestore;
    pops.cxTimerSeed = rigTimerSeed;
    pops.gmuStart = rigGmuStart;
    pops.gmuForceOff = rigGmuForceOff;
    pops.rsccSleep = rigRsccSleep;
    pops.oobSet = rigOobSet;
    pops.oobClear = rigOobClear;
    pops.hfiSend = rigHfiSend;
    pops.cpStart = rigCpStart;
    pops.secureResume = rigSecureResume;
    pops.irqEnable = rigIrqEnable;
    pops.lastSubmitted = rigLastSubmitted;
    pops.retired = rigRetired;
    return pops;
}

void testIdleVsyncSuppressionAndZeroWindow()
{
    gRig = PowerRig{};
    static const Adreno830Level kLevels[] = {
        {160000, 0x30, 2, 2, 8, 0, 0},
        {222000, 0x40, 2, 2, 8, 0, 0},
        {443000, 0x80, 2, 5, 8, 0, 0},
        {734000, 0x100, 2, 8, 8, 0, 0},
    };
    static const uint32_t kDdr[] = {0, 1000000, 2140000, 4000000, 5000000, 6670000, 8000000, 10000000, 12449218};
    const A830PowerIo io = {nullptr, rigRead, rigWrite, rigBarrier};
    const A830PowerEnv env = {nullptr, rigNowNs, rigSleepUs, rigDelayUs, rigLock, rigUnlock,
                              rigWait, rigWake, rigStartThread, rigWaitEvent, rigWakeEvent};
    const A830PowerOps pops = makeRigPowerOps();

    A830PowerConfig pcfg{};
    pcfg.slumber = A830SlumberOff;
    pcfg.screenSlumber = A830SlumberFull;
    pcfg.screenIdleMs = 100;
    pcfg.idleMs = 66;
    A830PowerState power;
    CHECK(power.init(pcfg, io, env, pops) == kIOReturnSuccess);
    power.start(1, 2);

    A830DcvsConfig dcfg{};
    dcfg.initialLevel = 1;
    dcfg.initialBus = 2;
    dcfg.idleWindowMs = 250;
    dcfg.wakeBoostKhz = 0;
    const A830DcvsTable table = {kLevels, 4, kDdr, 9};
    A830DcvsOps dops{};
    dops.perfVote = rigPerfVote;

    A830Dcvs dcvs;
    CHECK(dcvs.init(dcfg, table, io, env, dops, &power, nullptr, nullptr) == kIOReturnSuccess);

    // Prime initial sample and settle to idle_ == true (past idleMs = 64 ms with 0 submits).
    dcvs.serviceTick(gRig.nowNs);
    gRig.nowNs += 100ull * kNsPerMs;
    dcvs.serviceTick(gRig.nowNs);
    CHECK(dcvs.isIdle());

    // Deliver 120 Hz TE vsyncs while active and idle with idleWindowMs > 0: MUST NOT wake DCVS!
    const uint32_t wakesBefore = gRig.wakes;
    for (unsigned i = 0; i < 120; ++i) {
        gRig.nowNs += 8333333ull;
        dcvs.noteVsync();
    }
    CHECK(gRig.wakes == wakesBefore);

    // Next deadline in serviceTick must honor idleWindowMs (250 ms), NOT teTimeoutMs (50 ms).
    const uint64_t nextAt = dcvs.serviceTick(gRig.nowNs);
    CHECK(nextAt >= gRig.nowNs + 200ull * kNsPerMs);

    // Lost-wakeup latch: noteSubmit() fires between serviceTick() returning and wait() blocking ->
    // wait() returns immediately without sleeping past the 250 ms deadline.
    __atomic_store_n(&gRig.powerWoken, 0u, __ATOMIC_RELEASE);
    const uint64_t tBeforeSubmit = gRig.nowNs;
    const uint32_t sleepsBefore = gRig.waitSleeps;
    ++gRig.submitted;
    dcvs.noteSubmit();
    CHECK(gRig.wakes == wakesBefore + 1u);
    rigWait(nullptr, nextAt);
    CHECK(gRig.waitSleeps == sleepsBefore);
    CHECK(gRig.nowNs == tBeforeSubmit);

    // Next tick clears idle_ and re-enables TE-driven wakes.
    gRig.nowNs += 20ull * kNsPerMs;
    gRig.busyTicks += 192000ull;  // 10 ms busy
    dcvs.serviceTick(gRig.nowNs);
    CHECK(!dcvs.isIdle());
    const uint32_t wakesActive = gRig.wakes;
    dcvs.noteVsync();
    dcvs.noteVsync();
    CHECK(gRig.wakes == wakesActive + 1u);

    // Screen-rule slumber wake on TE must still work when screenSlept() && phase() == Slumber.
    gRig.retired = gRig.submitted;
    power.setScreenOff(true, gRig.nowNs);
    power.tick(gRig.nowNs);
    gRig.nowNs += 200ull * kNsPerMs;
    power.tick(gRig.nowNs);
    CHECK(power.phase() == A830PowerSlumber && power.screenSlept());
    const uint32_t wakesSlumber = gRig.wakes;
    dcvs.noteVsync();
    CHECK(gRig.wakes == wakesSlumber + 1u);

    // idleWindowMs == 0 (sm8750-gpu-idle=0): Vsync wakes MUST stay active even when idle_ == true!
    CHECK(power.wake(A830WakeScreen) == kIOReturnSuccess);
    power.setScreenOff(false, gRig.nowNs);
    A830DcvsConfig dcfgZero = dcfg;
    dcfgZero.idleWindowMs = 0;
    A830Dcvs dcvsZero;
    CHECK(dcvsZero.init(dcfgZero, table, io, env, dops, &power, nullptr, nullptr) == kIOReturnSuccess);
    dcvsZero.serviceTick(gRig.nowNs);
    gRig.nowNs += 100ull * kNsPerMs;
    dcvsZero.serviceTick(gRig.nowNs);
    CHECK(dcvsZero.isIdle());
    const uint32_t wakesZeroBefore = gRig.wakes;
    dcvsZero.noteVsync();
    dcvsZero.noteVsync();
    CHECK(gRig.wakes == wakesZeroBefore + 1u);
}

void testIfpcAnd66msSlumber()
{
    gRig = PowerRig{};
    const A830PowerIo io = {nullptr, rigRead, rigWrite, rigBarrier};
    const A830PowerEnv env = {nullptr, rigNowNs, rigSleepUs, rigDelayUs, rigLock, rigUnlock,
                              rigWait, rigWake, rigStartThread, rigWaitEvent, rigWakeEvent};
    const A830PowerOps pops = makeRigPowerOps();

    A830PowerConfig pcfg{};
    pcfg.slumber = A830SlumberFull;
    pcfg.ifpc = true;
    pcfg.idleMs = 66;  // Linux msm DRM_MSM_INACTIVE_PERIOD (4 frames @ 60 Hz)
    A830PowerState power;
    CHECK(power.init(pcfg, io, env, pops) == kIOReturnSuccess);

    // S5 starts with IFPC off; first quiet tick transitions to IFPC via CX-keeping cycle.
    power.start(2, 2);
    CHECK(!power.ifpcActive() && power.ifpcRequested());
    power.tick(gRig.nowNs);
    CHECK(power.ifpcActive());
    CHECK(power.stats().ifpcCycles == 1u);
    CHECK(gRig.cxOffs == 0u && gRig.gmuStarts == 1u && gRig.lastGmuArgs.ifpc);
    gRig.irqDisableLines = 0;
    gRig.irqEnableLines = 0;
    power.tick(gRig.nowNs);  // observe quiet after IFPC wake and stamp idleSince_

    // Quiet for 50 ms (< 66 ms): still active (60 Hz frames at 16.7 ms cadence never slumber).
    gRig.nowNs += 50ull * kNsPerMs;
    power.tick(gRig.nowNs);
    CHECK(power.phase() == A830PowerActive);

    // Quiet past 66 ms: enters full slumber with IFPC idle state verified and SPI 336/337 disabled before CX off.
    gRig.nowNs += 20ull * kNsPerMs;
    power.tick(gRig.nowNs);
    CHECK(power.phase() == A830PowerSlumber);
    CHECK(gRig.cxOffs == 1u);
    CHECK(gRig.irqDisabledBeforeCxOff);

    // Wake from slumber keeps IFPC enabled and re-enables CX domain IRQs.
    CHECK(power.wake(A830WakeSubmit) == kIOReturnSuccess);
    CHECK(power.phase() == A830PowerActive && power.ifpcActive());
    CHECK(gRig.lastGmuArgs.ifpc);
    CHECK((gRig.irqEnableLines & (A830PowerIrqHfi | A830PowerIrqGmu)) == (A830PowerIrqHfi | A830PowerIrqGmu));

    // Verify A830IdleClampMs default (150 ms) and lower/upper clamps (66..60000 ms), plus 10 Hz animation stay-awake.
    CHECK(A830IdleMinMs == 66u && A830IdleDefaultMs == 150u && A830IdleMaxMs == 60000u);
    CHECK(A830IdleClampMs(0u) == 66u && A830IdleClampMs(65u) == 66u && A830IdleClampMs(66u) == 66u);
    CHECK(A830IdleClampMs(150u) == 150u && A830IdleClampMs(60000u) == 60000u && A830IdleClampMs(99999u) == 60000u);

    gRig = PowerRig{};
    A830PowerConfig pcfgDef{};
    pcfgDef.slumber = A830SlumberFull;
    pcfgDef.ifpc = true;
    pcfgDef.idleMs = A830IdleDefaultMs;  // 150 ms default
    A830PowerState powerDef;
    CHECK(powerDef.init(pcfgDef, io, env, pops) == kIOReturnSuccess);
    powerDef.start(2, 2);
    powerDef.tick(gRig.nowNs);  // enable IFPC
    CHECK(powerDef.ifpcActive());
    // 10 Hz animation (100 ms gaps < 150 ms default): zero full CX slumber wakes while IFPC stays active.
    for (unsigned frame = 0; frame < 3; ++frame) {
        ++gRig.submitted;
        gRig.retired = gRig.submitted;
        powerDef.tick(gRig.nowNs);
        gRig.nowNs += 100ull * kNsPerMs;
        powerDef.tick(gRig.nowNs);
        CHECK(powerDef.phase() == A830PowerActive && gRig.cxOffs == 0u);
    }
    // Quiet past 150 ms enters full CX slumber cleanly.
    gRig.nowNs += 60ull * kNsPerMs;
    powerDef.tick(gRig.nowNs);
    CHECK(powerDef.phase() == A830PowerSlumber && gRig.cxOffs == 1u);
}

/* ---- Part 3: A830Irq IFPC keepAlive refcount concurrency, setUserEnabled, fatal IRQ & maskGpu ---- */

struct IrqIfpcRig {
    uint32_t rbbmStatus = 0;
    uint32_t rbbmMask = A8XX_INT_MASK;
    uint32_t gmuKeepalive = 0;
    uint32_t ahbFenceCtrl = A830_AHB_FENCE_CTRL_ALLOW;
    uint32_t keepaliveOnWrites = 0;
    uint32_t keepaliveOffWrites = 0;
    uint32_t gpuReads = 0;
    uint32_t gpuWrites = 0;
    uint32_t spiDisables = 0;
    uint32_t spiEnables = 0;
    bool spiEnabled = false;
    bool injectPrimaryOnRbbmStatusRead = false;
    bool primarySawKeepaliveHeld = false;
    bool snapshotSawKeepaliveStillHeldAfterPrimary = false;
    A830Irq *irq = nullptr;

    static uint32_t gpuRd(void *c, uint32_t off)
    {
        auto *r = static_cast<IrqIfpcRig *>(c);
        ++r->gpuReads;
        const uint32_t dword = off / 4u;
        if (dword == A8XX_RBBM_STATUS && r->injectPrimaryOnRbbmStatusRead) {
            r->injectPrimaryOnRbbmStatusRead = false;
            CHECK(r->gmuKeepalive == 1u);
            CHECK(r->irq->keepAliveRefs() == 1u);
            // Simulate SPI 332 preempting snapshot() mid-GX-read!
            r->rbbmStatus = A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS;
            r->irq->primary();
            r->primarySawKeepaliveHeld = (r->gmuKeepalive == 1u);
            r->snapshotSawKeepaliveStillHeldAfterPrimary = (r->gmuKeepalive == 1u && r->irq->keepAliveRefs() == 1u);
            return 0x80000001u;
        }
        if (dword == A8XX_RBBM_INT_0_STATUS)
            return r->rbbmStatus;
        if (dword == A8XX_RBBM_INT_0_MASK)
            return r->rbbmMask;
        return 0u;
    }

    static void gpuWr(void *c, uint32_t off, uint32_t val)
    {
        auto *r = static_cast<IrqIfpcRig *>(c);
        ++r->gpuWrites;
        const uint32_t dword = off / 4u;
        if (dword == A8XX_RBBM_INT_CLEAR_CMD)
            r->rbbmStatus &= ~val;
        else if (dword == A8XX_RBBM_INT_0_MASK)
            r->rbbmMask = val;
    }

    static uint32_t gmuRd(void *c, uint32_t off)
    {
        auto *r = static_cast<IrqIfpcRig *>(c);
        if (off == A830_GMU_REG_BYTE(A8XX_GMUAO_AHB_FENCE_CTRL))
            return r->ahbFenceCtrl;
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_PWR_COL_KEEPALIVE))
            return r->gmuKeepalive;
        return 0u;
    }

    static void gmuWr(void *c, uint32_t off, uint32_t val)
    {
        auto *r = static_cast<IrqIfpcRig *>(c);
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_PWR_COL_KEEPALIVE)) {
            r->gmuKeepalive = val;
            if (val)
                ++r->keepaliveOnWrites;
            else
                ++r->keepaliveOffWrites;
        }
    }
};

IrqIfpcRig *gIrqRig = nullptr;

IOReturn irqPlatAttach(uint32_t, bool, void (*)(void *), void *, uint32_t *rb, uint64_t *router)
{
    if (rb) *rb = A830IrqReadbackLevel;
    if (router) *router = 0;
    gIrqRig->spiEnabled = true;
    return kIOReturnSuccess;
}
IOReturn irqPlatDisable(uint32_t)
{
    ++gIrqRig->spiDisables;
    gIrqRig->spiEnabled = false;
    return kIOReturnSuccess;
}
IOReturn irqPlatEnable(uint32_t)
{
    ++gIrqRig->spiEnables;
    gIrqRig->spiEnabled = true;
    return kIOReturnSuccess;
}
uint64_t irqPlatCount(uint32_t) { return 0; }

void testIfpcKeepAliveRefcountAndGuards()
{
    a830HostManualCalls(true);
    a830HostRunCalls(true);
    adreno830_status_reset();

    IrqIfpcRig rig;
    gIrqRig = &rig;
    static const A830IrqPlatform kPlat = {irqPlatAttach, irqPlatDisable, irqPlatEnable, irqPlatCount};

    uint32_t memptrs[64]{};
    A830Fence fence;
    A830Irq irq;
    rig.irq = &irq;

    A830FenceConfig fc{};
    fc.memptrs = memptrs;
    fc.irq = &irq;
    CHECK(fence.start(fc) == kIOReturnSuccess);
    fence.stopWatchdog();

    A830IrqConfig icfg{};
    icfg.gpu = {&rig, IrqIfpcRig::gpuRd, IrqIfpcRig::gpuWr};
    icfg.gmu = {&rig, IrqIfpcRig::gmuRd, IrqIfpcRig::gmuWr};
    icfg.platform = &kPlat;
    icfg.fence = &fence;
    CHECK(irq.start(icfg) == kIOReturnSuccess);
    CHECK(irq.attach(A830_IRQ_GPU) == kIOReturnSuccess);
    irq.setIfpc(true);

    // 1. Nested IRQ inside thread GxGuard (snapshot): primary() must NEVER drop KEEPALIVE while snapshot() holds it!
    rig.injectPrimaryOnRbbmStatusRead = true;
    A830FaultReport snap{};
    irq.snapshot(&snap);
    CHECK(snap.gx_read);
    CHECK(rig.primarySawKeepaliveHeld);
    CHECK(rig.snapshotSawKeepaliveStillHeldAfterPrimary);
    CHECK(irq.keepAliveRefs() == 0u);
    CHECK(rig.gmuKeepalive == 0u);
    CHECK(rig.keepaliveOnWrites == 1u && rig.keepaliveOffWrites == 1u);

    // 2. Fatal IRQ under IFPC must still drop its keepAlive ref (no refcount leak!).
    rig.rbbmStatus = A8XX_RBBM_INT_0_HANG_DETECT;
    irq.primary();
    CHECK(irq.keepAliveRefs() == 0u);
    CHECK(rig.gmuKeepalive == 0u);
    CHECK(rig.keepaliveOnWrites == 2u && rig.keepaliveOffWrites == 2u);
    CHECK(irq.restore() == kIOReturnSuccess);
    CHECK(irq.keepAliveRefs() == 0u && rig.gmuKeepalive == 0u);

    // 3. setUserEnabled(false/true) under IFPC must hold KEEPALIVE around RBBM_INT_0_* accesses
    //    and fail closed without touching GX when AHB_FENCE_CTRL stays closed.
    const uint32_t onBeforeUser = rig.keepaliveOnWrites;
    const uint32_t offBeforeUser = rig.keepaliveOffWrites;
    CHECK(irq.setUserEnabled(false, A830_IRQ_GPU) == kIOReturnSuccess);
    CHECK(irq.polled() && rig.rbbmMask == 0u && !rig.spiEnabled);
    CHECK(rig.keepaliveOnWrites == onBeforeUser + 1u && rig.keepaliveOffWrites == offBeforeUser + 1u);
    CHECK(irq.keepAliveRefs() == 0u && rig.gmuKeepalive == 0u);

    // Closed AHB fence: setUserEnabled(true) refuses cleanly with 0 GX accesses and drops KEEPALIVE.
    rig.ahbFenceCtrl = 1u;
    const uint32_t gpuReadsClosed = rig.gpuReads;
    const uint32_t gpuWritesClosed = rig.gpuWrites;
    CHECK(irq.setUserEnabled(true, A830_IRQ_GPU) == kIOReturnNotReady);
    CHECK(irq.polled());
    CHECK(rig.gpuReads == gpuReadsClosed && rig.gpuWrites == gpuWritesClosed);
    CHECK(irq.keepAliveRefs() == 0u && rig.gmuKeepalive == 0u);

    // Open fence again -> setUserEnabled(true) succeeds and restores RBBM_INT_0_MASK under KEEPALIVE.
    rig.ahbFenceCtrl = A830_AHB_FENCE_CTRL_ALLOW;
    CHECK(irq.setUserEnabled(true, A830_IRQ_GPU) == kIOReturnSuccess);
    CHECK(!irq.polled() && rig.rbbmMask == A8XX_INT_MASK && rig.spiEnabled);
    CHECK(irq.keepAliveRefs() == 0u && rig.gmuKeepalive == 0u);

    // 4. keepAlive(true) timeout storm in primary(): even when the 1000th timeout trips the storm guard,
    //    maskGpu() MUST NOT touch RBBM_INT_0_MASK on closed GX!
    rig.ahbFenceCtrl = 1u;
    const uint32_t readsBeforeStorm = rig.gpuReads;
    const uint32_t writesBeforeStorm = rig.gpuWrites;
    for (unsigned i = 0; i < A830_IRQ_STORM_GPU; ++i)
        irq.primary();
    CHECK(irq.off());
    CHECK(!rig.spiEnabled);
    CHECK(rig.gpuReads == readsBeforeStorm && rig.gpuWrites == writesBeforeStorm);
    CHECK(irq.keepAliveRefs() == 0u && rig.gmuKeepalive == 0u);
    a830HostRunCalls(true);
}

/* ---- Part 4: Concurrent A830PowerState::accessBegin(true) + A830Gmu::oobSet/oobClear stress ---- */

struct OobStressRig {
    std::mutex regMutex;
    std::mutex oobMutex;
    uint32_t infoReg = 0;
    std::atomic<uint32_t> oobSetWrites{0};
    std::atomic<uint32_t> oobClearWrites{0};
    std::atomic<int32_t> hwOobLevel{0};
    A830Gmu *gmu = nullptr;
};

OobStressRig *gOobStress = nullptr;

int stressGmuRd(void *, unsigned win, uint32_t off, uint32_t *val)
{
    std::lock_guard<std::mutex> lock(gOobStress->regMutex);
    if (win == A830GmuWindowGmu && off == A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO))
        *val = gOobStress->infoReg;
    else
        *val = 0u;
    return 0;
}

int stressGmuWr(void *, unsigned win, uint32_t off, uint32_t val)
{
    std::lock_guard<std::mutex> lock(gOobStress->regMutex);
    if (win == A830GmuWindowGmu) {
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_HOST2GMU_INTR_SET)) {
            if (val & A830_OOB_SET(A830_OOB_REQ_GPU)) {
                gOobStress->oobSetWrites.fetch_add(1u, std::memory_order_relaxed);
                const int32_t lvl = gOobStress->hwOobLevel.fetch_add(1, std::memory_order_acq_rel) + 1;
                CHECK(lvl == 1);  // Only 0 -> 1 edge may hit hardware OOB_SET!
                gOobStress->infoReg |= A830_OOB_ACK(A830_OOB_REQ_GPU);
            }
            if (val & A830_OOB_CLEAR(A830_OOB_REQ_GPU)) {
                gOobStress->oobClearWrites.fetch_add(1u, std::memory_order_relaxed);
                const int32_t lvl = gOobStress->hwOobLevel.fetch_sub(1, std::memory_order_acq_rel) - 1;
                CHECK(lvl == 0);  // Only 1 -> 0 edge may hit hardware OOB_CLEAR!
            }
        } else if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_CLR)) {
            gOobStress->infoReg &= ~val;
        }
    }
    return 0;
}

void stressGmuBar(void *) {}
uint64_t stressNowUs(void *) { return 1000; }
void stressSleepUs(void *, uint32_t) {}
void stressDelayUs(void *, uint32_t) {}
void stressOobLock(void *) { gOobStress->oobMutex.lock(); }
void stressOobUnlock(void *) { gOobStress->oobMutex.unlock(); }
IOReturn stressOobSet(void *) { return gOobStress->gmu->oobSet(nullptr); }
void stressOobClear(void *) { gOobStress->gmu->oobClear(); }

void testConcurrentOobAndPowerAccess()
{
    OobStressRig stress;
    gOobStress = &stress;
    A830Gmu gmu;
    stress.gmu = &gmu;

    const A830GmuIo gio = {nullptr, stressGmuRd, stressGmuWr, stressGmuBar};
    const A830GmuOs gos = {nullptr, stressNowUs, stressSleepUs, stressDelayUs, nullptr, nullptr, nullptr};
    A830GmuConfig gcfg{};
    A830GmuDefaultConfig(&gcfg);
    A830GmuHooks ghooks{};
    ghooks.oob_lock = stressOobLock;
    ghooks.oob_unlock = stressOobUnlock;
    A830GmuBlocks fw{};
    NativeAdrenoGmuMemory gmem;
    CHECK(gmu.bind(gio, gos, gcfg, &fw, &gmem, &ghooks) == kIOReturnSuccess);

    gRig = PowerRig{};
    const A830PowerIo pio = {nullptr, rigRead, rigWrite, rigBarrier};
    const A830PowerEnv penv = {nullptr, rigNowNs, rigSleepUs, rigDelayUs, rigLock, rigUnlock,
                               rigWait, rigWake, rigStartThread, rigWaitEvent, rigWakeEvent};
    A830PowerOps pops = makeRigPowerOps();
    pops.oobSet = stressOobSet;
    pops.oobClear = stressOobClear;

    A830PowerConfig pcfg{};
    pcfg.slumber = A830SlumberOff;
    pcfg.ifpc = true;
    pcfg.idleMs = 66;
    A830PowerState power;
    CHECK(power.init(pcfg, pio, penv, pops) == kIOReturnSuccess);
    power.start(2, 2);
    power.tick(gRig.nowNs);  // transition to ifpcActive() == true
    CHECK(power.ifpcActive());

    // 4 concurrent threads hammering accessBegin(true)/accessEnd(true) under IFPC.
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            for (unsigned i = 0; i < 250; ++i) {
                CHECK(power.accessBegin(true));
                CHECK(gmu.oobReferences() >= 1u);
                power.accessEnd(true);
            }
        });
    }
    for (auto &th : threads)
        th.join();

    CHECK(gmu.oobReferences() == 0u);
    CHECK(!power.registerAccessInProgress());
    CHECK(stress.hwOobLevel.load(std::memory_order_acquire) == 0);
    CHECK(stress.oobSetWrites.load(std::memory_order_acquire) >= 1u);
    CHECK(stress.oobSetWrites.load(std::memory_order_acquire) ==
          stress.oobClearWrites.load(std::memory_order_acquire));
}

/* ---- Part 5: HFI IRQ 336 driven wait + SPI 336/337 teardown/drain before CX off + storm fallback ---- */

struct HfiIrqRig {
    std::mutex regMutex;
    std::unordered_map<uint32_t, uint32_t> gmuRegs;
    alignas(4096) uint32_t shared[4096]{};
    uint64_t nowUs = 1000;
    A830Gmu *gmu = nullptr;
    uint32_t hfiWakeCalls = 0;
    uint32_t gmuWorkKicks = 0;
    uint32_t hfiClearsOfMsgq = 0;
    uint32_t gmuIrqClearsOfMsgq = 0;
    std::atomic<uint32_t> gmuMmioOps{0};
    bool deliverInWait = true;
    bool deliverBeforeWait = false;
    bool deliverWatchdogInWait = false;
    bool stuckHfiIrq = false;
    bool spi336Disabled = false;
    bool spi337Disabled = false;
    std::atomic<bool> holdInHfiRead{false};
    std::atomic<bool> inHfiRead{false};
    uint32_t pendingReqHdr = 0;
    uint32_t pendingError = 0;

    void reset()
    {
        std::lock_guard<std::mutex> lock(regMutex);
        gmuRegs.clear();
        std::memset(shared, 0, sizeof(shared));
        nowUs = 1000;
        hfiWakeCalls = 0;
        gmuWorkKicks = 0;
        hfiClearsOfMsgq = 0;
        gmuIrqClearsOfMsgq = 0;
        gmuMmioOps.store(0u, std::memory_order_relaxed);
        deliverInWait = true;
        deliverBeforeWait = false;
        deliverWatchdogInWait = false;
        stuckHfiIrq = false;
        spi336Disabled = false;
        spi337Disabled = false;
        holdInHfiRead.store(false, std::memory_order_relaxed);
        inHfiRead.store(false, std::memory_order_relaxed);
        pendingReqHdr = 0;
        pendingError = 0;
    }

    void pushAckToMsgq(uint32_t reqHdr, uint32_t err)
    {
        volatile uint32_t *hdr = shared + 6 + A830_HFI_QUEUE_ID_MSG * 12;
        volatile uint32_t *ring = shared + 2048;
        uint32_t wr = hdr[A830_HFI_QHDR_WRITE_INDEX];
        const uint32_t ackHdr = A830_HFI_HDR(A830_HFI_HDR_ID(reqHdr), A830_HFI_MSG_ACK, 3u, A830_HFI_HDR_SEQ(reqHdr));
        ring[wr] = ackHdr; wr = (wr + 1) % 1024;
        ring[wr] = reqHdr; wr = (wr + 1) % 1024;
        ring[wr] = err;    wr = (wr + 1) % 1024;
        wr = ((wr + 3) & ~3u) % 1024;
        hdr[A830_HFI_QHDR_WRITE_INDEX] = wr;
        std::lock_guard<std::mutex> lock(regMutex);
        gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO)] |= A830_GMU2HOST_MSGQ;
    }

    uint32_t popCmdFromCmdq()
    {
        volatile uint32_t *hdr = shared + 6 + A830_HFI_QUEUE_ID_CMD * 12;
        volatile uint32_t *ring = shared + 1024;
        uint32_t rd = hdr[A830_HFI_QHDR_READ_INDEX];
        const uint32_t wr = hdr[A830_HFI_QHDR_WRITE_INDEX];
        if (rd == wr) return 0;
        const uint32_t first = ring[rd];
        const uint32_t dwords = A830_HFI_HDR_DWORDS(first);
        rd = (rd + dwords) % 1024;
        rd = ((rd + 3) & ~3u) % 1024;
        hdr[A830_HFI_QHDR_READ_INDEX] = rd;
        return first;
    }
};

HfiIrqRig gHfi;

int gmuIoRd(void *, unsigned win, uint32_t off, uint32_t *val)
{
    gHfi.gmuMmioOps.fetch_add(1u, std::memory_order_relaxed);
    if (win == A830GmuWindowGmu && off == A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO) &&
        gHfi.holdInHfiRead.load(std::memory_order_acquire)) {
        gHfi.inHfiRead.store(true, std::memory_order_release);
        while (gHfi.holdInHfiRead.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    std::lock_guard<std::mutex> lock(gHfi.regMutex);
    if (win == A830GmuWindowGmu) {
        auto it = gHfi.gmuRegs.find(off);
        *val = it != gHfi.gmuRegs.end() ? it->second : 0u;
        return 0;
    }
    *val = 0;
    return 0;
}

int gmuIoWr(void *, unsigned win, uint32_t off, uint32_t val)
{
    gHfi.gmuMmioOps.fetch_add(1u, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(gHfi.regMutex);
    if (win == A830GmuWindowGmu) {
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_CLR)) {
            if (val & A830_GMU2HOST_MSGQ)
                ++gHfi.gmuIrqClearsOfMsgq;
            if (!gHfi.stuckHfiIrq)
                gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO)] &= ~val;
            return 0;
        }
        if (off == A830_GMU_REG_BYTE(A8XX_GMUAO_AO_HOST_INTERRUPT_CLR)) {
            gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS)] &= ~val;
            return 0;
        }
        gHfi.gmuRegs[off] = val;
    }
    return 0;
}

void gmuIoBar(void *) {}
uint64_t gmuOsNow(void *) { return gHfi.nowUs; }
void gmuOsSleep(void *, uint32_t us) { gHfi.nowUs += us; }
void gmuOsDelay(void *, uint32_t us)
{
    gHfi.nowUs += us;
    std::this_thread::sleep_for(std::chrono::microseconds(10));
}
uint64_t gmuOsCounter(void *) { return gHfi.nowUs * 19; }
uintptr_t gmuOsIrqOff(void *) { return 0; }
void gmuOsIrqRestore(void *, uintptr_t) {}

IOReturn fakeSpiAttach(uint32_t, bool, void (*)(void *), void *, uint32_t *rb, uint64_t *router)
{
    *rb = 0xA003u;
    *router = 0;
    return kIOReturnSuccess;
}
IOReturn fakeSpiDisable(uint32_t id)
{
    if (id == 336) gHfi.spi336Disabled = true;
    if (id == 337) gHfi.spi337Disabled = true;
    return kIOReturnSuccess;
}
IOReturn fakeSpiEnable(uint32_t id)
{
    if (id == 336) gHfi.spi336Disabled = false;
    if (id == 337) gHfi.spi337Disabled = false;
    return kIOReturnSuccess;
}
void *fakeWorkAlloc(A830Gmu *g) { return g; }
void fakeWorkKick(void *) { ++gHfi.gmuWorkKicks; }
void fakeHfiWake(void *) { ++gHfi.hfiWakeCalls; }

uint32_t hfiIoRd(void *, uint32_t dword)
{
    std::lock_guard<std::mutex> lock(gHfi.regMutex);
    const uint32_t off = A830_GMU_REG_BYTE(dword);
    auto it = gHfi.gmuRegs.find(off);
    return it != gHfi.gmuRegs.end() ? it->second : 0u;
}

void hfiIoWr(void *, uint32_t dword, uint32_t val)
{
    const uint32_t off = A830_GMU_REG_BYTE(dword);
    if (dword == A8XX_GMUCX_HOST2GMU_INTR_SET && (val & A830_HOST2GMU_HFI_DOORBELL)) {
        gHfi.pendingReqHdr = gHfi.popCmdFromCmdq();
        if (gHfi.deliverBeforeWait && gHfi.pendingReqHdr) {
            gHfi.pushAckToMsgq(gHfi.pendingReqHdr, gHfi.pendingError);
            gHfi.pendingReqHdr = 0;
            if (gHfi.gmu->hfiMsgqIrqActive())
                A830Gmu::hfiIrq(gHfi.gmu);
        }
        return;
    }
    if (dword == A8XX_GMUCX_GMU2HOST_INTR_CLR) {
        if (val & A830_GMU2HOST_MSGQ)
            ++gHfi.hfiClearsOfMsgq;
        std::lock_guard<std::mutex> lock(gHfi.regMutex);
        gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO)] &= ~val;
        return;
    }
    std::lock_guard<std::mutex> lock(gHfi.regMutex);
    gHfi.gmuRegs[off] = val;
}

void hfiIoSleep(void *, uint32_t us)
{
    gHfi.nowUs += us;
    if (gHfi.pendingReqHdr) {
        gHfi.pushAckToMsgq(gHfi.pendingReqHdr, gHfi.pendingError);
        gHfi.pendingReqHdr = 0;
    }
}

bool hfiIoFaulted(void *) { return gHfi.gmu && gHfi.gmu->fatalSeen(); }
bool hfiIoWaitSeq(void *, uint32_t *seq)
{
    if (!gHfi.gmu || !gHfi.gmu->hfiMsgqIrqActive())
        return false;
    *seq = gHfi.gmu->hfiMsgqSeq();
    return true;
}

bool hfiIoWaitIrq(void *, uint32_t seq, uint32_t timeoutUs)
{
    if (!gHfi.gmu || !gHfi.gmu->hfiMsgqIrqActive())
        return false;
    if (gHfi.gmu->hfiMsgqSeq() != seq || gHfi.gmu->fatalSeen())
        return true;
    if (gHfi.deliverWatchdogInWait) {
        {
            std::lock_guard<std::mutex> lock(gHfi.regMutex);
            gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUAO_AO_HOST_INTERRUPT_STATUS)] = A830_GMU_AO_WDOG_BITE;
        }
        A830Gmu::aoIrq(gHfi.gmu);
        CHECK(gHfi.gmu->hfiMsgqSeq() != seq && gHfi.gmu->fatalSeen());
        return true;
    }
    if (gHfi.deliverInWait && gHfi.pendingReqHdr) {
        gHfi.pushAckToMsgq(gHfi.pendingReqHdr, gHfi.pendingError);
        gHfi.pendingReqHdr = 0;
        A830Gmu::hfiIrq(gHfi.gmu);
        CHECK(gHfi.gmu->hfiMsgqSeq() != seq);
        return true;
    }
    gHfi.nowUs += timeoutUs;
    return true;
}

void testHfiIrqDrivenWaitAndTeardown()
{
    gHfi.reset();
    A830Gmu gmu;
    gHfi.gmu = &gmu;

    const A830GmuIo gio = {nullptr, gmuIoRd, gmuIoWr, gmuIoBar};
    const A830GmuOs gos = {nullptr, gmuOsNow, gmuOsSleep, gmuOsDelay, gmuOsCounter, gmuOsIrqOff, gmuOsIrqRestore};
    A830GmuConfig gcfg{};
    A830GmuDefaultConfig(&gcfg);
    A830GmuHooks ghooks{};
    ghooks.hfi_wake = fakeHfiWake;
    A830GmuBlocks fw{};
    NativeAdrenoGmuMemory gmem;
    CHECK(gmu.bind(gio, gos, gcfg, &fw, &gmem, &ghooks) == kIOReturnSuccess);

    static const A830GmuIrqOps irqOps = {fakeSpiAttach, fakeSpiDisable, fakeSpiEnable, fakeWorkAlloc, fakeWorkKick};
    CHECK(gmu.attachInterrupts(irqOps) == kIOReturnSuccess);
    CHECK(gmu.hfiMsgqIrqActive());
    CHECK(gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_MASK)] ==
          (A830_GMU2HOST_MASK_RUN & ~A830_GMU2HOST_MSGQ));

    A830Hfi hfi;
    const A830HfiIo hio = {nullptr, hfiIoRd, hfiIoWr, hfiIoSleep, gmuOsNow, nullptr, nullptr,
                           hfiIoFaulted, hfiIoWaitSeq, hfiIoWaitIrq};
    hfi.setIo(hio);
    CHECK(hfi.init(gHfi.shared, NativeAdrenoGmuHfiIova, A830HfiLayoutLinux) == kIOReturnSuccess);

    // 1. 100 consecutive IRQ-driven commands: 0 polls, 0 spurious gmuWork kicks, no storm trip.
    const uint32_t payload[2] = {1u, 2u};
    for (unsigned i = 0; i < 100; ++i) {
        A830HfiAck ack{};
        CHECK(hfi.send(A830_HFI_H2F_GX_BW_PERF_VOTE, payload, 2, &ack) == kIOReturnSuccess);
    }
    CHECK(hfi.stats().irq_waits == 100u && hfi.stats().polls == 0u);
    CHECK(gHfi.hfiWakeCalls == 100u && gHfi.gmuWorkKicks == 0u);
    CHECK(gHfi.hfiClearsOfMsgq == 0u && gHfi.gmuIrqClearsOfMsgq == 100u);
    CHECK(gmu.hfiMsgqIrqActive());

    // 2. Lost-wakeup safety: ACK + hfiIrq arrives immediately after doorbell before wait_irq blocks.
    gHfi.deliverBeforeWait = true;
    CHECK(hfi.send(A830_HFI_H2F_GX_BW_PERF_VOTE, payload, 2, nullptr) == kIOReturnSuccess);
    CHECK(hfi.stats().polls == 0u);
    gHfi.deliverBeforeWait = false;

    // 3. SPI 336/337 GIC teardown & in-flight handler drain before CX power-off!
    gHfi.holdInHfiRead.store(true, std::memory_order_release);
    std::atomic<bool> irqDone{false};
    std::thread inflightThread([&]() {
        A830Gmu::hfiIrq(&gmu);
        irqDone.store(true, std::memory_order_release);
    });
    while (!gHfi.inHfiRead.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    std::thread releaseThread([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gHfi.holdInHfiRead.store(false, std::memory_order_release);
    });
    CHECK(gmu.suspendInterrupts(A830GmuIrqHfi | A830GmuIrqAo) == kIOReturnSuccess);
    // suspendInterrupts MUST NOT return until the in-flight hfiIrq() has exited!
    CHECK(irqDone.load(std::memory_order_acquire));
    inflightThread.join();
    releaseThread.join();
    CHECK(gHfi.spi336Disabled && gHfi.spi337Disabled);
    CHECK(!gmu.hfiMsgqIrqActive());
    CHECK(gmu.interruptsSuspended() == (A830GmuIrqHfi | A830GmuIrqAo));

    // Late hfiIrq/aoIrq after suspendInterrupts (while CX is off) MUST touch ZERO GMU MMIO registers!
    const uint32_t mmioBeforeLate = gHfi.gmuMmioOps.load(std::memory_order_acquire);
    A830Gmu::hfiIrq(&gmu);
    A830Gmu::aoIrq(&gmu);
    CHECK(gHfi.gmuMmioOps.load(std::memory_order_acquire) == mmioBeforeLate);

    // While suspended (e.g. during wake bring-up before opIrqEnable(true)), HFI falls back to polled safely.
    const uint32_t pollsPreSuspended = hfi.stats().polls;
    CHECK(hfi.send(A830_HFI_H2F_GX_BW_PERF_VOTE, payload, 2, nullptr) == kIOReturnSuccess);
    CHECK(hfi.stats().polls > pollsPreSuspended);

    // Wake opIrqEnable(true) -> reenableInterrupts() re-enables SPI 336/337 and re-unmasks MSGQ!
    gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_MASK)] = A830_GMU2HOST_MASK_RUN;
    CHECK(gmu.reenableInterrupts() == kIOReturnSuccess);
    CHECK(!gHfi.spi336Disabled && !gHfi.spi337Disabled);
    CHECK(gmu.interruptsSuspended() == 0u);
    CHECK(gmu.hfiMsgqIrqActive());
    CHECK(gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_MASK)] ==
          (A830_GMU2HOST_MASK_RUN & ~A830_GMU2HOST_MSGQ));

    // 4. Watchdog bite on AO IRQ 337 wakes HFI waiter immediately with fatal fault.
    gHfi.deliverInWait = false;
    gHfi.deliverWatchdogInWait = true;
    const uint32_t wakesPreWdog = gHfi.hfiWakeCalls;
    CHECK(hfi.send(A830_HFI_H2F_GX_BW_PERF_VOTE, payload, 2, nullptr) == kIOReturnIOError);
    CHECK(hfi.failure().reason == A830ReasonGmuFault);
    CHECK(gHfi.hfiWakeCalls == wakesPreWdog + 1u);

    // 5. Storm-guard fallback: 64 stuck HFI interrupts disable SPI 336 and fall back cleanly to polled HFI.
    gHfi.reset();
    A830Gmu gmu2;
    gHfi.gmu = &gmu2;
    CHECK(gmu2.bind(gio, gos, gcfg, &fw, &gmem, &ghooks) == kIOReturnSuccess);
    CHECK(gmu2.attachInterrupts(irqOps) == kIOReturnSuccess);
    A830Hfi hfi2;
    hfi2.setIo(hio);
    CHECK(hfi2.init(gHfi.shared, NativeAdrenoGmuHfiIova, A830HfiLayoutLinux) == kIOReturnSuccess);

    gHfi.stuckHfiIrq = true;
    gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO)] = A830_GMU2HOST_MSGQ;
    for (unsigned i = 0; i < A830GmuStormLimit; ++i)
        A830Gmu::hfiIrq(&gmu2);
    CHECK(!gmu2.hfiMsgqIrqActive());
    CHECK(gHfi.spi336Disabled);
    gHfi.stuckHfiIrq = false;
    gHfi.gmuRegs[A830_GMU_REG_BYTE(A8XX_GMUCX_GMU2HOST_INTR_INFO)] = 0;
    CHECK(hfi2.send(A830_HFI_H2F_GX_BW_PERF_VOTE, payload, 2, nullptr) == kIOReturnSuccess);
    CHECK(hfi2.stats().polls >= 1u && hfi2.stats().irq_waits == 0u);
    CHECK(gHfi.hfiClearsOfMsgq >= 1u);
}

}  // namespace

int main()
{
    testIdleVsyncSuppressionAndZeroWindow();
    testIfpcAnd66msSlumber();
    testIfpcKeepAliveRefcountAndGuards();
    testConcurrentOobAndPowerAccess();
    testHfiIrqDrivenWaitAndTeardown();
    a830HostShutdown();
    std::printf("PASS: gpu power-idle-hfi-irq (idle vsync + idleWindowMs=0 + woken latch, 66ms slumber + IFPC, "
                "refcounted keepAlive + setUserEnabled/maskGpu, concurrent OOB/accessBegin, HFI IRQ 336 wait & teardown)\n");
    return 0;
}
