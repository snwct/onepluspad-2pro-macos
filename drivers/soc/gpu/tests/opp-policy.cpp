// SPDX-License-Identifier: BSD-2-Clause-Patent
// Uses the pinned upstream A830PowerFakes.h register/scheduler model.
#include "A830PowerFakes.h"
#include "erhai/ErhaiGpuInputs.h"
#include "A830Idle.h"
#include "A830Suspend.h"
#include "Adreno830OppMax.h"
#include "../../thermal/ThermalEnvelope.h"

static const Adreno830Level bins[][16] = {SM8750_GPU_BIN0_LEVELS, SM8750_GPU_BIN1_LEVELS,
    SM8750_GPU_BIN2_LEVELS, SM8750_GPU_BIN3_LEVELS, SM8750_GPU_BIN4_LEVELS, SM8750_GPU_BIN5_LEVELS};
static const unsigned counts[] = {SM8750_GPU_BIN0_COUNT, SM8750_GPU_BIN1_COUNT, SM8750_GPU_BIN2_COUNT,
    SM8750_GPU_BIN3_COUNT, SM8750_GPU_BIN4_COUNT, SM8750_GPU_BIN5_COUNT};
static uint32_t temperature = 450;
static uint32_t tsens(void *, uint32_t) { return temperature | (1u << 21); }

static void initBin2(A830PowerState &power, A830Recovery &recovery, A830Dcvs &dcvs, A830DcvsConfig c)
{
    resetAll();
    gQueuePower=&power;
    CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(c.initialLevel,c.initialBus);
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
}

static void testDeadlineBoost()
{
    constexpr uint64_t Ms=1000000ull;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=2;c.initialBus=2;c.wakeBoostKhz=0;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==2 && dcvs.bus()==2);

    // 1. Fence retires before deadline - 3 ms: no boost.
    gOps.lastSubmitted=10;gOps.retired=9;
    dcvs.noteSubmit();
    dcvs.noteFenceDeadline(10,gEnv.now+8*Ms);
    uint64_t next=dcvs.serviceTick(gEnv.now);
    CHECK(next==gEnv.now+5*Ms);
    CHECK(dcvs.level()==2 && dcvs.stats().deadlineBoosts==0);
    gOps.retired=10;
    gEnv.now+=5*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==2 && dcvs.bus()==2 && dcvs.stats().deadlineBoosts==0);

    // 2. Fence still unretired at deadline - 3 ms: clock doubles (222 -> 525 MHz, level 6) and bus rises to bus_max (6).
    gOps.lastSubmitted=11;gOps.retired=10;
    dcvs.noteSubmit();
    const uint64_t startNs=gEnv.now;
    dcvs.noteFenceDeadline(11,startNs+8*Ms);
    next=dcvs.serviceTick(gEnv.now);
    CHECK(next==startNs+5*Ms);
    CHECK(dcvs.level()==2);
    gEnv.now=startNs+5*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);
    CHECK(dcvs.level()==6 && dcvs.khz(dcvs.level())==525000);
    CHECK(dcvs.bus()==bins[2][5].bus_max && dcvs.bus()==6);
    CHECK(dcvs.bus()>bins[2][5].bus);

    // 3. Consecutive missed deadline while boosted doubles again (525 -> 1050 MHz, level 13, bus_max 11), then clamps at ceiling (1100 MHz).
    gOps.lastSubmitted=12;gOps.retired=11;
    dcvs.noteSubmit();
    dcvs.noteFenceDeadline(12,gEnv.now+2*Ms);   // already within 3 ms lead -> immediate trigger
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==2);
    CHECK(dcvs.level()==13 && dcvs.khz(dcvs.level())==1050000 && dcvs.bus()==11);
    gOps.lastSubmitted=13;gOps.retired=12;
    dcvs.noteFenceDeadline(13,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==14 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);

    // 4. After 50 ms hold, boost hands back to normal DCVS (both clock and bus return to policy/busOf).
    gOps.retired=13;
    gEnv.now+=50*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(!dcvs.deadlineBoostActive(gEnv.now));
    CHECK(dcvs.level()==dcvs.policyLevel() && dcvs.bus()==dcvs.busOf(dcvs.level()));

    // 5. Pipelined two fences: earlier retires before trigger, later still fires at its own trigger.
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    gOps.lastSubmitted=21;gOps.retired=19;
    dcvs.noteSubmit();
    const uint64_t t0=gEnv.now;
    dcvs.noteFenceDeadline(20,t0+7*Ms);   // trigger t0+4 ms
    dcvs.noteFenceDeadline(21,t0+15*Ms);  // trigger t0+12 ms
    next=dcvs.serviceTick(t0);
    CHECK(next==t0+4*Ms);
    gOps.retired=20;
    gEnv.now=t0+4*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==0 && dcvs.level()==2 && next==t0+12*Ms);
    gEnv.now=t0+12*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6 && dcvs.bus()==6);

    // 6. 32-bit wrap-around fence comparison.
    initBin2(power,recovery,dcvs,c);
    dcvs.serviceTick(gEnv.now);
    gOps.lastSubmitted=0xffffffffu;gOps.retired=0xfffffffeu;
    dcvs.noteFenceDeadline(0xffffffffu,gEnv.now+2*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.level()==6);
    gOps.retired=0u;
    gEnv.now+=50*Ms;
    dcvs.serviceTick(gEnv.now);
    dcvs.noteFenceDeadline(0xffffffffu,gEnv.now+1*Ms);  // already retired across wrap
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);

    // 7. Runtime toggle (machdep.sm8750_gpu_deadline_boost): 0 cancels active boost at once and blocks new deadlines.
    gOps.lastSubmitted=2;gOps.retired=1;
    dcvs.noteFenceDeadline(2,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==6 && dcvs.bus()==6);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==1);
    adreno830_dcvs_set_deadline_boost(0);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==0);
    dcvs.serviceTick(gEnv.now);
    CHECK(!dcvs.deadlineBoostActive(gEnv.now) && dcvs.level()==dcvs.policyLevel() && dcvs.bus()==dcvs.busOf(dcvs.level()));
    const uint32_t boostsBefore=dcvs.stats().deadlineBoosts;
    adreno830_dcvs_fence_deadline(2,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==boostsBefore && !dcvs.deadlineBoostActive(gEnv.now));
    adreno830_dcvs_set_deadline_boost(1);
    CHECK(adreno830_dcvs_deadline_boost_enabled()==1);

    // 8. The external ceiling (the thermal control's) still caps the deadline boost.
    adreno830_dcvs_set_ceiling(160000);
    gEnv.now+=16*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.ceiling()==1 && dcvs.level()==1);
    gOps.lastSubmitted=3;gOps.retired=2;
    dcvs.noteFenceDeadline(3,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1);
    adreno830_dcvs_set_ceiling(0);

    // 9. Transient non-input wakeBoost (342 MHz / 50 ms) must not ratchet on the first missed deadline
    //    even while wakeBoost is already active (level_ == 342 MHz): doubles policy floor 160 -> 342 MHz
    //    rather than doubling active wakeBoost 342 -> 734 MHz, while a second consecutive miss still escalates.
    A830DcvsConfig wc;
    wc.acd=true;wc.sustainKhz=0;wc.initialLevel=1;wc.initialBus=2;
    wc.wakeBoostKhz=342000;wc.wakeBoostMs=50;wc.touchBoostKhz=734000;wc.touchHoldMs=300;
    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.level()==1 && dcvs.policyLevel()==1);
    // Establish active wakeBoost FIRST (steer() sets wakeUntil_ and votes 342 MHz), then trigger a deadline
    // inside the 50 ms wakeBoost window so pre-fix max8(level_, wanted(now)) would ratchet 342 -> 734 MHz.
    gOps.lastSubmitted=40;gOps.retired=39;
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().wakeBoosts==1 && dcvs.khz(dcvs.level())==342000);
    gEnv.now+=5*Ms;
    dcvs.noteFenceDeadline(40,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1);
    CHECK(dcvs.khz(dcvs.level())==342000);   // 2x floor (160 -> 342 MHz), not ratcheted above wakeBoost
    gOps.lastSubmitted=41;gOps.retired=40;
    dcvs.noteFenceDeadline(41,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==2 && dcvs.khz(dcvs.level())==734000);   // consecutive miss still escalates

    // 10. Interactive touchBoost (734 MHz) and explicit requestBoost (734 MHz) MUST remain in baseLevel
    //     so the first missed frame escalates immediately to ceiling (1100 MHz).
    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.level()==1 && dcvs.policyLevel()==1);
    sm8750_gpu_input_boost();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000);
    gOps.lastSubmitted=50;gOps.retired=49;
    dcvs.noteFenceDeadline(50,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==1100000);

    initBin2(power,recovery,dcvs,wc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    dcvs.requestBoost(734000,300);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000);
    gOps.lastSubmitted=60;gOps.retired=59;
    dcvs.noteFenceDeadline(60,gEnv.now+1*Ms);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==1100000);

    // 11. Multi-submit interactive/compositing burst (>=2 submits since idle) with wakeBoost (660 MHz):
    //     escalates immediately on the first threatened frame (660 -> 1100 MHz, bus_max);
    //     disabling burst deadline boost reverts to floor-only doubling (160 -> 342 < 660 MHz).
    A830DcvsConfig bc=wc;
    bc.wakeBoostKhz=660000;bc.wakeBoostMs=80;
    initBin2(power,recovery,dcvs,bc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.isIdle() && dcvs.level()==1);
    gOps.lastSubmitted=71;gOps.retired=69;
    dcvs.noteSubmit();
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==660000);
    const uint64_t b0=gEnv.now;
    dcvs.noteFenceDeadline(71,b0+10*Ms);
    const uint64_t bNext=dcvs.serviceTick(b0);
    CHECK(dcvs.stats().deadlineBoosts==0 && bNext==b0+7*Ms);
    gEnv.now=b0+7*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==1100000 && dcvs.bus()==11);

    // Runtime toggle off (machdep.sm8750_gpu_burst_deadline_boost=0): falls back to floor doubling.
    adreno830_dcvs_set_burst_deadline_boost(0);
    CHECK(adreno830_dcvs_burst_deadline_boost_enabled()==0);
    initBin2(power,recovery,dcvs,bc);
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    gOps.lastSubmitted=81;gOps.retired=79;
    dcvs.noteSubmit();
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==660000);
    const uint64_t b1=gEnv.now;
    dcvs.noteFenceDeadline(81,b1+10*Ms);
    const uint64_t b1Next=dcvs.serviceTick(b1);
    CHECK(b1Next==b1+7*Ms);
    gEnv.now=b1+7*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.stats().deadlineBoosts==1 && dcvs.khz(dcvs.level())==660000);   // floor doubled 160->342 < wake 660
    adreno830_dcvs_set_burst_deadline_boost(1);
    CHECK(adreno830_dcvs_burst_deadline_boost_enabled()==1);
}

static void testIdleExitWindow()
{
    constexpr uint64_t Ms=1000000ull;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;c.wakeBoostKhz=0;
    c.idleWindowMs=250;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    initBin2(power,recovery,dcvs,c);
    // Enter idle at the floor.
    for(unsigned i=0;i<10;++i) {
        gEnv.now+=16*Ms;
        dcvs.serviceTick(gEnv.now);
    }
    CHECK(dcvs.isIdle() && dcvs.level()==1);
    const uint32_t winBefore=dcvs.stats().windows;
    // Stay idle for 100 ms (< 250 ms idleWindowMs), then submit a frame.
    gEnv.now+=100*Ms;
    gOps.lastSubmitted=1;gOps.retired=0;
    dcvs.noteSubmit();
    const uint64_t next=dcvs.serviceTick(gEnv.now);
    // Stretched idle window must close immediately at submit time, leaving a full 16 ms next window (no 1 ms catch-up).
    CHECK(!dcvs.isIdle());
    CHECK(dcvs.stats().windows==winBefore+1);
    CHECK(next==gEnv.now+16*Ms);
    // Next 16 ms of saturated GPU work must not be diluted by the prior 100 ms idle span and must ramp up immediately.
    gEnv.now+=16*Ms;
    gHw.busyTicks+=uint64_t(A830_XO_HZ)*15/1000;
    gOps.retired=1;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()>1);
}

static void testHangcheckAlignment()
{
    constexpr uint64_t Ms=1000000ull;
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=2;c.initialBus=2;c.wakeBoostKhz=0;
    initBin2(power,recovery,dcvs,c);
    CHECK(recovery.config().watchdogPeriodMs==250);
    CHECK(recovery.config().watchdogLimitMs==500);

    // 1. Stuck CP without progress fires at 500 ms after first arming (strictly < display 2000 ms).
    gOps.lastSubmitted=10;gOps.retired=9;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=100;
    gPipeRegs[A8XX_CP_IB1_BASE]=0x1000;
    gPipeRegs[A8XX_CP_IB1_REM_SIZE]=16;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    CHECK(recovery.watchdogTick(gEnv.now));
    CHECK(recovery.pending() && recovery.stats().reports==1);

    // 2. Advancing CP without fence retirement allows at most 3 progress retries, then declares hang.
    initBin2(power,recovery,dcvs,c);
    gOps.lastSubmitted=20;gOps.retired=19;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=200;
    CHECK(!recovery.watchdogTick(gEnv.now));
    for(unsigned retry=0;retry<3;++retry) {
        gEnv.now+=250*Ms;
        gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=201+retry;
        CHECK(!recovery.watchdogTick(gEnv.now));
    }
    gEnv.now+=250*Ms;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=204;
    CHECK(!recovery.watchdogTick(gEnv.now));
    gEnv.now+=250*Ms;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=205;
    CHECK(recovery.watchdogTick(gEnv.now));
    CHECK(recovery.pending() && recovery.stats().reports==1);
}

static void testThermalVoteRounding()
{
    A830PowerState power;
    A830Recovery recovery;
    A830Dcvs dcvs;
    A830DcvsConfig config;
    config.acd=true;
    initBin2(power,recovery,dcvs,config);
    sm8750thermal::envelope::GpuVote slot;
    unsigned attempts=0;
    bool online=true;
    auto vote=[&](unsigned khz) {
        ++attempts;
        if(online)adreno830_dcvs_set_ceiling(khz);
        return online;
    };
    auto update=[&](unsigned khz,unsigned required) {
        slot.update(khz,required,vote,adreno830_dcvs_park_if_above);
        dcvs.serviceTick(gEnv.now);
        return dcvs.khz(dcvs.ceiling());
    };

    CHECK(update(825000,0)==734000);
    online=false;
    CHECK(update(734000,734000)==734000);
    CHECK(update(734000,734000)==734000 && attempts==3);
    online=true;
    CHECK(update(734000,734000)==734000 && attempts==4);
    CHECK(update(0,0)==1100000);  // A permanent park would prevent this release.
    online=false;
    adreno830_dcvs_set_ceiling(525000);  // Another client holds a tighter slot.
    CHECK(update(734000,734000)==525000);
    adreno830_dcvs_set_ceiling(0);
    CHECK(update(734000,734000)==160000);  // An unprotected 1100 MHz bin still parks.
}

static void testOppMaxPublication()
{
    for (unsigned bin = 0; bin < 6; ++bin) {
        Adreno830OppMax published;
        A830VoteTables votes{};
        CHECK(published.mhz() == 0);
        for (unsigned i = 0; i < counts[bin]; ++i) {
            votes.level[i] = bins[bin][i];
            ++votes.levels;
            CHECK(published.mhz() == 0);
        }
        published.publish(votes);
        CHECK(published.mhz() == bins[bin][counts[bin] - 1].khz / 1000);
    }
}

/* The DCVS on erhai's fused bin 2 under a saturating load: the whole table (1100 MHz) with ACD, the fastest level without an ACD value
 * (342 MHz) without it, said so in ceilingWhy; the sensors decide nothing here (105 C reported, the ceiling unchanged): only the external
 * ceiling, the thermal control's, lowers it. */
static void testFullTableAndAcd()
{
    for (unsigned bin=0; bin<6; ++bin) {
        resetAll();
        A830PowerState power;
        A830Recovery recovery;
        A830Dcvs dcvs;
        gQueuePower=&power;
        CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
        power.start(1,2);
        A830DcvsConfig c;
        c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
        const A830DcvsTable table={bins[bin],uint8_t(counts[bin]),kDdr,12};
        const Sm8750TsensIo sensors={nullptr,tsens};
        temperature=450;
        CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
        CHECK(dcvs.start()==kIOReturnSuccess);
        const auto step=[&] {
            gEnv.now+=16000000;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
            dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
            dcvs.serviceTick(gEnv.now);
        };
        for(unsigned i=0;i<20;++i)step();
        CHECK(dcvs.khz(dcvs.ceiling())==bins[bin][counts[bin]-1].khz && dcvs.stats().ceilingWhy==0);
        CHECK(dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        if(bin==2)CHECK(dcvs.khz(dcvs.ceiling())==1100000);
        dcvs.setAcd(false);
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.stats().ceilingWhy==A830DcvsCeilingAcdOff);
        dcvs.setAcd(true);
        for(unsigned i=0;i<4;++i)step();
        temperature=1100;step();step();
        uint32_t flags=0;
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalEmergency) && !(flags&A830ThermalLimiting));
        CHECK(dcvs.ceiling()==counts[bin] && dcvs.khz(dcvs.level())==bins[bin][counts[bin]-1].khz);
        adreno830_dcvs_set_ceiling(342000);step();
        CHECK(dcvs.khz(dcvs.ceiling())==342000 && dcvs.khz(dcvs.level())==342000);
        CHECK(adreno830_thermal_state(&flags)==1100 && (flags&A830ThermalLimiting));
        adreno830_dcvs_set_ceiling(0);step();
        CHECK(dcvs.ceiling()==counts[bin]);
        temperature=450;
    }
}

/* A vote the GMU refuses keeps the level and goes again with the next window's decision (never ends the frequency changes); a vote
 * with no answer is a GMU failure for the recovery. */
static void testVoteFailures()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
    initBin2(power,recovery,dcvs,c);
    const auto step=[&] {
        gEnv.now+=16000000;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
        dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
        dcvs.serviceTick(gEnv.now);
    };
    step();
    const uint8_t before=dcvs.level();
    gOps.fail["perfVote"]=kIOReturnIOError;
    step();
    CHECK(dcvs.stats().voteFailures==1 && dcvs.level()==before && !recovery.pending());
    const unsigned votes=gOps.count("perfVote");
    dcvs.serviceTick(gEnv.now);   /* the same decision: not sent again */
    CHECK(gOps.count("perfVote")==votes);
    for(unsigned i=0;i<20;++i)step();
    CHECK(dcvs.level()==14 && dcvs.stats().voteFailures==1);
    dcvs.setAcd(false);step();
    gOps.fail["perfVote"]=A830ReturnNotResponding;
    dcvs.setAcd(true);step();
    CHECK(dcvs.stats().voteTimeouts==1 && recovery.pending());
}

/* The idle votes: a failed Down is tried again after the next activity's quiet time, never given up for the boot; the system
 * suspend: a failed entry leaves the next sleep free to take part. */
static void testIdleAndSuspendFailures()
{
    A830IdleVotes v;
    uint64_t next=0;
    const uint64_t s=1000000000ull;
    CHECK(v.step(2*s,true,s/2,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,false,2*s,s/2);
    CHECK(v.step(3*s,true,s/2,1000,&next)==A830IdleKeep && v.failures==1);
    CHECK(v.step(5*s,true,3*s,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,5*s,3*s);
    CHECK(v.down && v.downs==1);
    CHECK(v.step(6*s,true,(11*s)/2,1000,&next)==A830IdleUp);
    v.done(A830IdleUp,false,6*s,(11*s)/2);
    CHECK(v.down && v.step(6*s,true,(11*s)/2,1000,&next)==A830IdleUp);
    v.done(A830IdleUp,true,6*s,(11*s)/2);
    CHECK(!v.down && v.ups==1);
    A830SuspendMachine m;
    CHECK(m.sleepWanted());
    m.sleepDone(A830SuspendFailed);
    CHECK(A830SuspendMachine::cancelWanted(A830SuspendFailed) && m.sleepWanted() && m.refusals==1);
    m.sleepDone(A830SuspendOk);
    CHECK(!m.sleepWanted() && m.wakeWanted());
}

/* A failed P1 slumber entry goes to the recovery; once the GPU is back, the next quiet period slumbers again. */
static void testSlumberAfterFailure()
{
    resetAll();
    A830PowerState power;A830Recovery recovery;
    gQueuePower=&power;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=50;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().failures==1 && recovery.pending());
    CHECK(recovery.runPending()==kIOReturnSuccess && power.phase()==A830PowerActive);
    const uint32_t entries=power.stats().entries;
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    gEnv.now+=100000000ull;
    power.tick(gEnv.now);
    CHECK(power.stats().entries==entries+1 && power.phase()==A830PowerSlumber);
}

static void testInputPrewakeAndBoost()
{
    constexpr uint64_t Ms=1000000ull;
    resetAll();
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    gQueuePower=&power;
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=500;pc.touchPrewake=true;
    CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(1,2);
    A830DcvsConfig c;
    c.acd=true;c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;
    c.wakeBoostKhz=660000;c.wakeBoostMs=80;c.touchBoostKhz=734000;c.touchHoldMs=300;
    c.idleWindowMs=250;
    static const A830DcvsTable table={bins[2],uint8_t(counts[2]),kDdr,12};
    static const Sm8750TsensIo sensors={nullptr,tsens};
    temperature=450;
    CHECK(dcvs.init(c,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,&sensors)==kIOReturnSuccess);
    CHECK(dcvs.start()==kIOReturnSuccess);
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1 && power.phase()==A830PowerActive);

    // 1. Active GPU: sm8750_gpu_input_boost wakes thread and jumps to 734 MHz immediately, then drops on time at 300 ms.
    const uint32_t wakesBefore=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesBefore+1);
    const uint64_t boostStart=gEnv.now;
    uint64_t next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && dcvs.stats().touchBoosts==1);
    gEnv.now=boostStart+299*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==734000 && next==boostStart+300*Ms);
    gEnv.now=boostStart+300*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.level()==1);

    // 2. Quiet past idleMs: enters full slumber; on ADRENO830_MACOS slumber must not schedule 16 ms touch polling.
    gEnv.now+=600*Ms;
    dcvs.serviceTick(gEnv.now);
    gEnv.now+=600*Ms;
    next=dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerSlumber);
    CHECK(next>=gEnv.now+500*Ms);

    // 3. Input while asleep: sm8750_gpu_input_boost wakes DCVS and pre-wakes GPU at 734 MHz before any Metal submit.
    const uint32_t wakesSlumber=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes==wakesSlumber+1);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(power.phase()==A830PowerActive && dcvs.khz(dcvs.level())==734000);

    // 4. Thermal/external ceiling still dominates touch boost.
    adreno830_dcvs_set_ceiling(525000);
    gEnv.now+=1*Ms;
    dcvs.serviceTick(gEnv.now);
    CHECK(dcvs.khz(dcvs.level())==525000);
    adreno830_dcvs_set_ceiling(0);
}

int main()
{
    testOppMaxPublication();
    testFullTableAndAcd();
    testVoteFailures();
    testIdleAndSuspendFailures();
    testSlumberAfterFailure();
    testThermalVoteRounding();
    testDeadlineBoost();
    testIdleExitWindow();
    testHangcheckAlignment();
    testInputPrewakeAndBoost();
    std::printf("PASS: six fused tables to their tops (1100 MHz on bin 2), 342 MHz without ACD, no thermal decision of the DCVS's own, "
                "refused and unanswered votes, idle and suspend failures, slumber after a failure, deadline boost, idle-exit window, "
                "hangcheck, input pre-wake and boost\n");
}
