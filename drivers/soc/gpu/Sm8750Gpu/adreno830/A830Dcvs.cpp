/* SPDX-License-Identifier: MIT */
#include "A830Dcvs.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
#include "FrameTrace.h"   /* erhai: the frame timeline ring (Sm8750Gpu.cpp), off by default */
extern "C" ErhaiTraceRing erhai_trace_gpu;
#endif

extern "C" {
/* PaganiInput's touch frame counter. A weak zero definition here keeps the archive linkable without the input driver
 * (the statically linked kernel refuses undefined weak references); PaganiInput's own weak definition coalesces with it
 * into one word. */
__attribute__((weak)) volatile uint32_t pagani_input_touch_events;
/* The display's power as PaganiPanel publishes it from the display's power callback (bit 0: off; the count of changes above
 * it), read by the screen rule of A830PowerState (pagani-screenoff bit 1) only. Weak and zero (on) without the panel driver. */
__attribute__((weak)) volatile uint32_t pagani_screen_state;
}

namespace {
constexpr uint64_t NsPerMs=1000000,NsPerS=1000000000;
A830Dcvs *gDcvs;
uint32_t gDeadlineBoostEnabled=1;
#ifdef ADRENO830_MACOS
uint32_t gExternalCeilingKhz;   /* UniXNU-piano: adreno830_dcvs_set_ceiling's kHz (any thread), read by init and the service tick */
#endif

constexpr uint32_t gmuReg(uint32_t dword) {return A830_GMU_REG_BYTE(dword);}
/* 19.2 MHz XO ticks to ns: 1e9 / 19.2e6 = 625 / 12. */
constexpr uint64_t ticksToNs(uint64_t ticks) {return ticks*625/12;}
static_assert(ticksToNs(A830_XO_HZ)==NsPerS,"XO tick length");

uint64_t ms(uint32_t value) {return uint64_t(value)*NsPerMs;}
uint8_t max8(uint8_t a,uint8_t b) {return a>b?a:b;}
uint8_t min8(uint8_t a,uint8_t b) {return a<b?a:b;}
bool fencePassed(uint32_t retired,uint32_t fence) {return uint32_t(retired-fence)<0x80000000u;}

void threadBody(void *argument) {static_cast<A830Dcvs *>(argument)->run();}
}

/* ---- set-up ------------------------------------------------------------------------------------------------------ */

IOReturn A830Dcvs::init(const A830DcvsConfig &config,const A830DcvsTable &table,const A830PowerIo &io,const A830PowerEnv &env,
                        const A830DcvsOps &ops,A830PowerState *power,A830Recovery *recovery,const Sm8750TsensIo *tsens)
{
    if(!power || !io.read32 || !env.nowNs || !env.wake || !env.lock || !env.unlock || !ops.perfVote)return kIOReturnBadArgument;
    if(!table.levels || !table.count || table.count>Adreno830LevelMax || !table.ddrKbps || !table.ddrLevels)
        return kIOReturnBadArgument;
    for(unsigned i=0;i<table.count;++i) {
        const Adreno830Level &level=table.levels[i];
        if(!level.khz || (i && level.khz<table.levels[i-1].khz) || level.bus>=table.ddrLevels ||
           level.bus_max>=table.ddrLevels || level.bus>level.bus_max)
            return kIOReturnBadArgument;
    }
    if(!config.windowMs || !config.targetBusyPermille || config.initialLevel<1 || config.initialLevel>table.count ||
       config.initialBus>=table.ddrLevels || config.underrunFloorLevel>=table.ddrLevels)
        return kIOReturnBadArgument;
    config_=config;table_=table;io_=io;env_=env;ops_=ops;power_=power;recovery_=recovery;tsens_=tsens;
    stats_={};
    refusedLevel_=refusedBus_=0;refusedBw_=0;refusedWindow_=0;
    Sm8750ThermalInit(&thermal_);
    level_=config.initialLevel;bus_=config.initialBus;
    resetVotedBw();
    __atomic_store_n(&touchUntilAtomic_,0ull,__ATOMIC_RELEASE);
    floor_=levelAtLeast(config.minMhz*1000u);
    sustainLevel_=config.sustainKhz?levelAtMost(config.sustainKhz):table.count;
    setAcd(config.acd);
    __atomic_store_n(&published_,0u,__ATOMIC_RELEASE);
    policy_=level_;
    haveSample_=false;down_=saturated_=0;raisedLast_=false;idle_=false;
    wakeUntil_=touchUntil_=lateUntil_=0;lateLevel_=0;lastBusyPermille_=0;windowBusyNs_=0;
    submits_=seenSubmits_=vsyncs_=windowVsyncs_=late_=seenLate_=underrunTotal_=seenUnderruns_=0;
    lastSubmitNs_=lastVsyncNs_=lastWindow_=0;touchPrimed_=false;inputEvents_=inputSeen_=0;
    boostKhz_=0;boostUntilNs_=0;
    seenSeqno_=power->submittedSeqno();hookedSubmits_=0;
    {
        const A830PowerStats &pstats=power->stats();
        seenWakes_=pstats.wakes;seenIfpcCycles_=pstats.ifpcCycles;
    }
    nextStatus_=nextWatchdog_=0;residencyStart_=statusStart_=lastAccount_=0;statusBusyNs_=statusNs_=0;
    for(auto &ns:residencyNs_)ns=0;
    underrunStreak_=0;underrunAt_=0;busMax_=floorRaised_=false;
    for(auto &slot:deadlineInbox_)slot={};
    for(auto &entry:deadlines_)entry={};
    deadlineBoostEnabled_=1;deadlineBoostUntil_=0;deadlineBoostLevel_=0;deadlineBoostActive_=false;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: a ceiling set before S10 holds from the first vote (pagani-gpu-dcvs=0's at start included). */
    {
        const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        externalCeiling_=khz?levelAtMost(khz):0;
    }
#endif
    power_->setTarget(level_,bus_);
    updateWakeTargets();
    initialized_=true;started_=false;
    return kIOReturnSuccess;
}

void A830Dcvs::setAcd(bool running)
{
    config_.acd=running;
    /* The selected table's top, lowered only by a hardware precondition (ACD). */
    uint32_t maxKhz=table_.levels[table_.count-1].khz;
    uint8_t why=0;
    if(!running) {
        /* A level with a qcom,acd-level runs only with ACD (the AOSS QMP message and the GMU's ACD table, S1/S5): without it the
         * fastest level that has none. */
        uint32_t withoutAcd=table_.levels[0].khz;
        for(unsigned i=0;i<table_.count;++i)
            if(!table_.levels[i].acd)withoutAcd=table_.levels[i].khz;
        if(maxKhz>withoutAcd) {maxKhz=withoutAcd;why|=A830DcvsCeilingAcdOff;}
    }
    knobCeiling_=levelAtMost(maxKhz);
    stats_.ceilingWhy=why;
    if(floor_>knobCeiling_)floor_=knobCeiling_;
}

IOReturn A830Dcvs::start()
{
    if(!initialized_)return kIOReturnNotReady;
    if(started_)return kIOReturnBusy;
    const uint64_t now=env_.nowNs(env_.context);
    lastWindow_=lastAccount_=residencyStart_=statusStart_=now;
    nextStatus_=now+ms(config_.statusMs);
    nextWatchdog_=now+(recovery_?ms(recovery_->config().watchdogPeriodMs):0);
    /* pagani-gpu-dcvs=0: one vote of pagani-gpu-perf now (S10, M7); the thread keeps it under the ceilings. */
    if(!config_.governor)vote(now,fixedLevel(),busOf(fixedLevel()),0);
    if(!__atomic_load_n(&gDeadlineBoostEnabled,__ATOMIC_ACQUIRE))
        __atomic_store_n(&deadlineBoostEnabled_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDcvs,this,__ATOMIC_RELEASE);
    started_=true;
    if(!env_.startThread)return kIOReturnSuccess;   /* host tests drive serviceTick() themselves */
    const IOReturn result=env_.startThread(env_.context,threadBody,this);
    if(result!=kIOReturnSuccess)started_=false;
    return result;
}

void A830Dcvs::run()
{
    for(;;) {
        const uint64_t now=env_.nowNs(env_.context);
        env_.wait(env_.context,serviceTick(now));
    }
}

/* ---- level arithmetic ---------------------------------------------------------------------------------------------- */

uint8_t A830Dcvs::levelAtLeast(uint32_t khz) const
{
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz>=khz)return level;
    return table_.count;
}

uint8_t A830Dcvs::levelAtMost(uint32_t khz) const
{
    uint8_t found=1;
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz<=khz)found=level;
    return found;
}

uint8_t A830Dcvs::busOf(uint8_t level) const
{
    if(level<1 || level>table_.count)return 0;
    const Adreno830Level &entry=table_.levels[level-1];
    return busMax_?entry.bus_max:entry.bus;
}

uint8_t A830Dcvs::ceiling() const
{
#ifdef ADRENO830_MACOS
    uint8_t ceiling=knobCeiling_;
    if(externalCeiling_)ceiling=min8(ceiling,externalCeiling_);
#else
    uint8_t ceiling=knobCeiling_;
#endif
    if(const uint32_t cap=boostCap(env_.nowNs(env_.context)))ceiling=min8(ceiling,levelAtMost(cap));
    return ceiling?ceiling:1;
}

uint8_t A830Dcvs::fixedLevel() const
{
    uint8_t level=config_.fixedLevel;
    if(level<1)level=1;
    if(level>table_.count)level=table_.count;
    return min8(level,ceiling());
}

uint32_t A830Dcvs::abQuantize(uint32_t abKbps,uint32_t topKbps)
{
    /* KGSL adreno_gmu_bus_ab_quantize: AB in 1/65536 of the DDR maximum (top level x 4 channels), at least 1 when
     * non-zero, at most 0xFFFE; [15:8] = 1 marks it valid. The caller ORs the IB bus level into [7:0]. */
    if(!topKbps)return A830_HFI_BW_NO_AB;
    const uint64_t maximum=uint64_t(topKbps)*A830_DDR_CHANNELS;
    uint64_t vote=uint64_t(abKbps)*65536u/maximum;
    if(vote>0xfffe)vote=0xfffe;
    if(abKbps && !vote)vote=1;
    return uint32_t(vote)<<16|1u<<8;
}

void A830Dcvs::updateWakeTargets()
{
    const uint8_t top=ceiling();
    const uint8_t submit=min8(max8(levelAtLeast(config_.wakeBoostKhz),floor_),top);
    const uint8_t touch=min8(max8(levelAtLeast(config_.touchBoostKhz),floor_),top);
    power_->setWakeTargets(submit,busOf(submit),touch,busOf(touch));
}

/* ---- hooks -------------------------------------------------------------------------------------------------------- */

void A830Dcvs::noteSubmit()
{
    const uint64_t now=env_.nowNs(env_.context);
    __atomic_fetch_add(&submits_,1u,__ATOMIC_RELAXED);
    const uint64_t previous=__atomic_exchange_n(&lastSubmitNs_,now,__ATOMIC_ACQ_REL);
    /* One inside a burst at the lowest level is a frame demand did not cover (machdep.sm8750_gpu_busy). */
    const bool burst=now-previous>=ms(config_.burstGapMs);
    if(burst)__atomic_fetch_add(&stats_.burstStarts,1u,__ATOMIC_RELAXED);
    else if(__atomic_load_n(&level_,__ATOMIC_ACQUIRE)<=1)__atomic_fetch_add(&stats_.lowSubmits,1u,__ATOMIC_RELAXED);
    /* First work after idle: let the thread apply the wake boost now instead of at the next window. */
    if(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))env_.wake(env_.context);
}

void A830Dcvs::advanceTouchUntilAtomic(uint64_t until)
{
    uint64_t prev=__atomic_load_n(&touchUntilAtomic_,__ATOMIC_RELAXED);
    while(until>prev &&
          !__atomic_compare_exchange_n(&touchUntilAtomic_,&prev,until,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
}

void A830Dcvs::noteInput()
{
    if(initialized_ && env_.nowNs && (!power_ || power_->config().screenSlumber==A830SlumberOff || !power_->screenOff()))
        advanceTouchUntilAtomic(env_.nowNs(env_.context)+ms(config_.touchHoldMs));
    __atomic_fetch_add(&inputEvents_,1u,__ATOMIC_RELEASE);
    env_.wake(env_.context);
}

void A830Dcvs::noteVsync()
{
    __atomic_store_n(&lastVsyncNs_,env_.nowNs(env_.context),__ATOMIC_RELEASE);
    const uint32_t count=__atomic_add_fetch(&vsyncs_,1u,__ATOMIC_ACQ_REL);
    /* A window every two TEs, while the GPU is up (asleep, the thread keeps its own touch cadence). */
    if(!(count&1u) && power_->phase()==A830PowerActive)env_.wake(env_.context);
    /* Refresh ticks again while the GPU sleeps through a dark display (the display ticks only while it is on): the thread looks
     * at the screen at once and wakes the GPU before the first frame (A830PowerState screen rule). */
    else if(power_->screenSlept() && power_->phase()==A830PowerSlumber)env_.wake(env_.context);
}

void A830Dcvs::noteLateFrame(uint32_t) {__atomic_fetch_add(&late_,1u,__ATOMIC_RELAXED);}

void A830Dcvs::noteFenceDeadline(uint32_t fence,uint64_t deadlineNs)
{
    if(!initialized_ || !fence || !deadlineNs)return;
    if(!__atomic_load_n(&deadlineBoostEnabled_,__ATOMIC_ACQUIRE))return;
    if(fencePassed(power_->retiredSeqno(),fence))return;
    const uint64_t lead=ms(config_.deadlineLeadMs);
    const uint64_t triggerNs=deadlineNs>lead?deadlineNs-lead:0;
    for(unsigned i=0;i<kDeadlineInboxSize;++i) {
        uint32_t expected=0;
        if(__atomic_compare_exchange_n(&deadlineInbox_[i].state,&expected,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            deadlineInbox_[i].fence=fence;
            deadlineInbox_[i].triggerNs=triggerNs;
            __atomic_store_n(&deadlineInbox_[i].state,2u,__ATOMIC_RELEASE);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            if(erhaiTraceOn(&erhai_trace_gpu)) {
                const uint64_t now=env_.nowNs(env_.context);
                const uint64_t remDeadlineUs=deadlineNs>now?(deadlineNs-now)/1000u:0u;
                const uint64_t remTriggerUs=triggerNs>now?(triggerNs-now)/1000u:0u;
                const uint32_t b=remDeadlineUs>0xFFFFFFFFu?0xFFFFFFFFu:uint32_t(remDeadlineUs);
                const uint32_t trigClamped=remTriggerUs>0xFFFFFFu?0xFFFFFFu:uint32_t(remTriggerUs);
                erhaiTraceSlow(&erhai_trace_gpu,kErhaiTraceGpuDeadline,fence,b,trigClamped<<8);
            }
#endif
            env_.wake(env_.context);
            return;
        }
    }
    env_.wake(env_.context);
}

void A830Dcvs::setDeadlineBoostEnabled(bool enabled)
{
    __atomic_store_n(&deadlineBoostEnabled_,enabled?1u:0u,__ATOMIC_RELEASE);
    if(initialized_)env_.wake(env_.context);
}

uint32_t A830Dcvs::boostCap(uint64_t now) const
{
    const uint32_t cap=__atomic_load_n(&boostCapKhz_,__ATOMIC_ACQUIRE);
    return cap && now<__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE)?cap:0;
}

void A830Dcvs::requestBoost(uint32_t khz,uint32_t holdMs,uint32_t capKhz)
{
    if(!khz)khz=config_.touchBoostKhz;
    if(!holdMs)holdMs=config_.touchHoldMs;
    if(holdMs>5000)holdMs=5000;
    const uint64_t now=env_.nowNs(env_.context),until=now+ms(holdMs);
    if(capKhz) {
        /* the lowest cap of the caps in force, until the latest of their ends */
        const uint32_t held=boostCap(now);
        __atomic_store_n(&boostCapKhz_,held && held<capKhz?held:capKhz,__ATOMIC_RELEASE);
        if(until>__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE))__atomic_store_n(&boostCapUntilNs_,until,__ATOMIC_RELEASE);
    }
    /* Racing callers are benign: at worst a request's floor is the other's for its hold. */
    const uint64_t end=__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE);
    const uint32_t floor=__atomic_load_n(&boostKhz_,__ATOMIC_ACQUIRE);
    __atomic_store_n(&boostKhz_,now>=end?khz:(khz>floor?khz:floor),__ATOMIC_RELEASE);
    if(until>end)__atomic_store_n(&boostUntilNs_,until,__ATOMIC_RELEASE);
    __atomic_fetch_add(&stats_.boostRequests,1u,__ATOMIC_RELAXED);
    env_.wake(env_.context);
}

void A830Dcvs::noteUnderruns(uint32_t total) {__atomic_store_n(&underrunTotal_,total,__ATOMIC_RELAXED);}

void A830Dcvs::park()
{
    if(!__atomic_exchange_n(&parked_,1u,__ATOMIC_ACQ_REL))env_.wake(env_.context);
}

#ifdef ADRENO830_MACOS
void A830Dcvs::noteCeiling() {
    env_.wake(env_.context);
}
#endif

/* ---- service thread ------------------------------------------------------------------------------------------------ */

uint64_t A830Dcvs::serviceTick(uint64_t now)
{
    if(!initialized_)return now+ms(1000);
    /* 1. A pending recovery first: nothing else may touch the GPU meanwhile. */
    if(recovery_ && recovery_->pending()) {
        recovery_->runPending();
        haveSample_=false;   /* the GMU busy counter restarted with the GMU */
        lastBusyPermille_=0;
        resetVotedBw();
        refusedLevel_=refusedBus_=0;refusedBw_=0;
        now=env_.nowNs(env_.context);
    }
    if(recovery_ && recovery_->lost()) {
        publishThermal(false);
        if(now>=nextStatus_)nextStatus_=now+ms(config_.statusMs);
        return nextStatus_;
    }
    /* A reset is coming (park()): the knob ceiling and the floor go to the lowest level for the rest of the boot. */
    if(__atomic_load_n(&parked_,__ATOMIC_ACQUIRE) && (knobCeiling_!=1 || floor_!=1)) {
        knobCeiling_=1;floor_=1;
        updateWakeTargets();
    }
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the external ceiling as last set (adreno830_dcvs_set_ceiling); the steer below votes under it at once. */
    {
        const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        const uint8_t want=khz?levelAtMost(khz):0;
        if(want!=externalCeiling_) {externalCeiling_=want;updateWakeTargets();}
    }
#endif
    /* 2. The display's power (the screen rule, pagani-screenoff bit 1), then touches: boost, and the slumber pre-wake. */
    if(power_->config().screenSlumber!=A830SlumberOff) {
        const bool off=(__atomic_load_n(&pagani_screen_state,__ATOMIC_ACQUIRE)&1u)!=0;
        /* The display back: its first frames get the touch boost (a GPU woken for them starts at that level and keeps it). */
        if(!off && power_->screenOff()) {
            touchUntil_=now+ms(config_.touchHoldMs);
            advanceTouchUntilAtomic(touchUntil_);
        }
        power_->setScreenOff(off,now);
    }
    sampleTouch(now);
    /* 3. Slumber, pre-wake, IFPC switch. */
    uint64_t next=power_->tick(now);
    const bool active=power_->phase()==A830PowerActive;
    if(active) {
        /* A seqno written since the last look is a submission even without the adreno830_dcvs_submit() hook. */
        const uint32_t seqno=power_->submittedSeqno();
        if(seqno!=seenSeqno_) {
            seenSeqno_=seqno;
            if(__atomic_load_n(&submits_,__ATOMIC_RELAXED)==hookedSubmits_) {
                __atomic_fetch_add(&submits_,1u,__ATOMIC_RELAXED);
                __atomic_store_n(&lastSubmitNs_,now,__ATOMIC_RELEASE);
            }
            hookedSubmits_=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
        }
        /* After a wake, IFPC cycle, or recovery the GMU runs what it was started with (HFI M9 sends no AB). */
        const A830PowerStats &pstats=power_->stats();
        const bool powerReset=pstats.wakes!=seenWakes_ || pstats.ifpcCycles!=seenIfpcCycles_;
        if(powerReset) {seenWakes_=pstats.wakes;seenIfpcCycles_=pstats.ifpcCycles;}
        if(power_->votedLevel()!=level_ || power_->votedBus()!=bus_) {
            account(now);
            level_=power_->votedLevel();bus_=power_->votedBus();
            resetVotedBw();
            refusedLevel_=refusedBus_=0;refusedBw_=0;
        } else if(powerReset) {
            resetVotedBw();
            refusedLevel_=refusedBus_=0;refusedBw_=0;
        }
        /* 4. Window: two TEs when the display reports them, else the timer. */
        const bool teMode=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE) &&
                          now-__atomic_load_n(&lastVsyncNs_,__ATOMIC_ACQUIRE)<ms(config_.teTimeoutMs);
        const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
#if defined(ADRENO830_MACOS) || defined(ADRENO830_HOST_TEST)
        /* Idle at the floor stretches the window to idleWindowMs; when a submission arrives after a full active window has
         * elapsed, close the idle span before steer() clears idle_ so the first active window is not diluted by idle time
         * and does not trigger a 1 ms catch-up wakeup. */
        const bool wasIdle=__atomic_load_n(&idle_,__ATOMIC_ACQUIRE);
        const bool waking=wasIdle && config_.idleWindowMs &&
                          __atomic_load_n(&submits_,__ATOMIC_RELAXED)!=seenSubmits_ &&
                          now>=lastWindow_ && now-lastWindow_>=ms(config_.windowMs);
        const uint32_t windowMs=wasIdle && config_.idleWindowMs?config_.idleWindowMs:config_.windowMs;
        const bool due=teMode?vsyncs-windowVsyncs_>=2u || now-lastWindow_>=ms(config_.teTimeoutMs)
                             :now-lastWindow_>=ms(windowMs) || waking;
#else
        const bool due=teMode?vsyncs-windowVsyncs_>=2u || now-lastWindow_>=ms(config_.teTimeoutMs)
                             :now-lastWindow_>=ms(config_.windowMs);
#endif
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        const bool traceIdleExit=wasIdle && __atomic_load_n(&submits_,__ATOMIC_RELAXED)!=seenSubmits_ &&
                                 erhaiTraceOn(&erhai_trace_gpu);
        const uint64_t idleSpanMs=traceIdleExit && now>=lastWindow_?(now-lastWindow_)/NsPerMs:0;
        const uint8_t idleOldLevel=level_;
#endif
        if(due || !haveSample_)window(now);
        uint64_t nextDeadlineTrigger=0;
        checkDeadlineBoost(now,&nextDeadlineTrigger);
        /* Boosts can start between windows (first submission after idle, a touch, a fence deadline): apply them right away. */
        steer(now);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        if(traceIdleExit && !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
            const uint64_t submitNs=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
            const uint64_t doneNs=env_.nowNs(env_.context);
            const uint64_t exitUs=doneNs>submitNs?(doneNs-submitNs)/1000u:0u;
            const uint32_t a=exitUs>0xFFFFFFFFu?0xFFFFFFFFu:uint32_t(exitUs);
            const uint32_t b=idleSpanMs>0xFFFFFFFFu?0xFFFFFFFFu:uint32_t(idleSpanMs);
            const uint32_t c=uint32_t(idleOldLevel)|uint32_t(level_)<<8|uint32_t(bus_)<<16|(waking?1u<<24:0u);
            erhaiTraceSlow(&erhai_trace_gpu,kErhaiTraceGpuIdleExit,a,b,c);
        }
#endif
#if defined(ADRENO830_MACOS) || defined(ADRENO830_HOST_TEST)
        /* After the window and the steer: the window may have begun the idle, a submission the steer saw ended it. */
        const uint32_t nextMs=__atomic_load_n(&idle_,__ATOMIC_ACQUIRE) && config_.idleWindowMs?config_.idleWindowMs:config_.windowMs;
        const uint64_t windowNext=lastWindow_+ms(teMode?config_.teTimeoutMs:nextMs);
#else
        const uint64_t windowNext=lastWindow_+ms(teMode?config_.teTimeoutMs:config_.windowMs);
#endif
        if(windowNext<next)next=windowNext;
        if(nextDeadlineTrigger && nextDeadlineTrigger<next)next=nextDeadlineTrigger;
        if(deadlineBoostUntil_>now && deadlineBoostUntil_<next)next=deadlineBoostUntil_;
#ifdef ADRENO830_MACOS
        /* Boosts end on time, not at the stretched idle window (up to 250 ms later). */
        const uint64_t boostEnd=__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE);
        if(boostEnd>now && boostEnd<next)next=boostEnd;
        if(touchUntil_>now && touchUntil_<next)next=touchUntil_;
        if(wakeUntil_>now && wakeUntil_<next)next=wakeUntil_;
#endif
    } else {
        /* Asleep (or being recovered): no register, no vote. The GPU is idle, so the governor sits at the floor and
         * the next GMU start (HFI M9) gets the floor or a boost still running (A830PowerState adds its wake boosts). */
        haveSample_=false;
        lastBusyPermille_=0;
        account(now);
        resetVotedBw();
        policy_=floor_;down_=saturated_=0;raisedLast_=false;
        deadlineBoostUntil_=0;deadlineBoostLevel_=0;deadlineBoostActive_=false;
        for(unsigned i=0;i<kDeadlineInboxSize;++i)
            if(__atomic_load_n(&deadlineInbox_[i].state,__ATOMIC_ACQUIRE)==2u)
                __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
        for(auto &entry:deadlines_)entry={};
        publishThermal(false);   /* no sensor read while asleep: the CPU governor sees no GPU limit */
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
        const uint8_t level=wanted(now);
        power_->setTarget(level,busOf(level));
#ifndef ADRENO830_MACOS
        /* Asleep: look at the touch counter every window so the pre-wake hides the wake in the finger's movement (not while the
         * display is off under the screen rule: touches do not wake the GPU then, and the display's ticks wake this thread).
         * On macOS, input kexts wake the thread directly through sm8750_gpu_input_boost(), so slumber never polls. */
        if(power_->phase()==A830PowerSlumber && power_->config().touchPrewake && !power_->screenOff()) {
            const uint64_t touchNext=now+ms(config_.windowMs);
            if(touchNext<next)next=touchNext;
        }
#endif
    }
    /* 5. Hang watchdog every 500 ms while work is in flight. */
    if(recovery_) {
        const uint64_t period=ms(recovery_->config().watchdogPeriodMs);
        if(now>=nextWatchdog_) {recovery_->watchdogTick(now);nextWatchdog_=now+period;}
        if(power_->inFlight() && nextWatchdog_<next)next=nextWatchdog_;
    }
    /* 6. Once a second: status rows, memory row, unwired fault lines, underruns. */
    if(now>=nextStatus_) {periodic(now);nextStatus_=now+ms(config_.statusMs);}
    if(nextStatus_<next)next=nextStatus_;
#ifdef ADRENO830_MACOS
    /* 7. UniXNU-piano: the idle votes (A830Idle.h), on this thread, which owns the host votes after S10. */
    if(ops_.idleTick) {
        const A830PowerPhase phase=power_->phase();
        const bool quiet=(phase==A830PowerActive || phase==A830PowerSlumber) && !power_->inFlight() && !power_->holders();
        const uint64_t idleNext=ops_.idleTick(ops_.context,now,quiet,__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE));
        if(idleNext && idleNext<next)next=idleNext;
    }
#endif
    return next>now?next:now+ms(1);
}

void A830Dcvs::sampleTouch(uint64_t now)
{
    const uint32_t touches=pagani_input_touch_events;
    const uint32_t inputs=__atomic_load_n(&inputEvents_,__ATOMIC_ACQUIRE);
    bool fired=false;
    if(!touchPrimed_) {touchSeen_=touches;touchPrimed_=true;}
    else if(touches!=touchSeen_) {touchSeen_=touches;fired=true;}
    if(inputs!=inputSeen_) {inputSeen_=inputs;fired=true;}
    if(!fired)return;
    /* The screen rule: touches on the dark display neither boost nor pre-wake (A830PowerState::noteTouch ignores them too). */
    if(power_->config().screenSlumber!=A830SlumberOff && power_->screenOff())return;
    ++stats_.touches;
    if(now>=touchUntil_)++stats_.touchBoosts;
    touchUntil_=now+ms(config_.touchHoldMs);   /* held until 300 ms after the last touch */
    advanceTouchUntilAtomic(touchUntil_);
    power_->noteTouch();
}

bool A830Dcvs::inputActive() const
{
    if(!initialized_ || !env_.nowNs)return false;
    const uint64_t until=__atomic_load_n(&touchUntilAtomic_,__ATOMIC_ACQUIRE);
    return until && env_.nowNs(env_.context)<until;
}

bool A830Dcvs::readBusy(uint64_t *ticks)
{
    /* High, low, high: a carry between the two halves shows as a changed high word; then the low word is re-read. */
    const uint32_t high=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    uint32_t low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    const uint32_t high2=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    if(high2!=high)low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    *ticks=uint64_t(high2)<<32|low;
    return true;
}

void A830Dcvs::account(uint64_t now)
{
    if(now<=lastAccount_) {lastAccount_=now;return;}
    const uint8_t at=power_->phase()==A830PowerActive?level_:0;
    residencyNs_[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    stats_.residencyTotalNs[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    lastAccount_=now;
}

void A830Dcvs::window(uint64_t now)
{
    uint64_t ticks=0;
    if(!power_->accessBegin(false)) {haveSample_=false;return;}
    readBusy(&ticks);
    power_->accessEnd(false);
    const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
    if(!haveSample_ || now<=lastSample_) {
        lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;haveSample_=true;
        return;
    }
    const uint64_t span=now-lastSample_;
    uint64_t busyNs=ticksToNs(ticks-lastTicks_);
    if(busyNs>span)busyNs=span;
    const uint32_t busy=uint32_t(busyNs*1000/span);
    lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;
    windowBusyNs_=busyNs;
    __atomic_store_n(&stats_.busyNs,stats_.busyNs+busyNs,__ATOMIC_RELAXED);
    if(level_<=1)__atomic_store_n(&stats_.lowBusyNs,stats_.lowBusyNs+busyNs,__ATOMIC_RELAXED);
    statusBusyNs_+=busyNs;statusNs_+=span;
    lastBusyPermille_=busy;
    ++stats_.windows;
    account(now);
    sampleThermal();
    /* Late frame: the display missed a TE while this window was more than half busy. */
    const uint32_t late=__atomic_load_n(&late_,__ATOMIC_RELAXED);
    if(late!=seenLate_) {
        stats_.lateFrames+=late-seenLate_;
        seenLate_=late;
        if(busy>config_.lateBusyPermille) {
            /* From the governor's level, not the boosted one: late frames in a row must not walk up the table (most are the CPU's). */
            lateLevel_=min8(uint8_t(policy_+1),max8(policy_,sustainLevel_));
            lateUntil_=now+ms(config_.lateHoldMs);
            ++stats_.lateBoosts;
        }
    }
    const bool submitted=__atomic_load_n(&submits_,__ATOMIC_RELAXED)!=windowSubmits_;
    windowSubmits_=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
    policy_=decide(now,busy,submitted || power_->inFlight());
}

uint8_t A830Dcvs::decide(uint64_t now,uint32_t busyPermille,bool active)
{
    if(!config_.governor)return fixedLevel();
    /* Demand: the frequency that would have kept this window at the target busy (75 %). */
    const uint64_t current=khz(level_);
    const uint64_t demand=current*busyPermille/config_.targetBusyPermille;
    uint8_t policy=policy_;
    bool raised=false;
    if(busyPermille>=config_.upBusyPermille) {
        const uint8_t jump=min8(uint8_t(level_+config_.upJump),table_.count);
        const uint8_t needed=levelAtLeast(uint32_t(demand*config_.upBoostPermille/1000));
        policy=max8(max8(jump,needed),policy);
        raised=true;
    } else if(demand>current) {
        const uint8_t needed=levelAtLeast(uint32_t(demand*config_.upMarginPermille/1000));
        if(needed>policy) {policy=needed;raised=true;}
    } else if(policy<level_ && demand>khz(policy)) {
        /* Under a boost: the governor level follows demand, so that the boost ends at the level the load needs, not at the floor. */
        policy=levelAtLeast(uint32_t(demand));down_=0;
    } else if(policy>floor_ && demand*1000<=uint64_t(khz(uint8_t(policy-1)))*(policy>sustainLevel_?1000u:config_.downMarginPermille)) {
        /* Past the sustain level no margin: a level the load no longer needs goes as soon as the next one holds it at the target, or
         * 470 MHz of work, which 734 MHz holds at 64 %, would stay at 832 MHz after every burst (demand 627 > 0.85 x 734). */
        if(++down_>=(raisedLast_?config_.downWindowsAfterUp:config_.downWindows)) {
            --policy;down_=0;raisedLast_=false;
        }
    } else {
        down_=0;
    }
    if(raised) {raisedLast_=true;down_=0;}
    /* Sustain: a burst stops at sustainLevel_; beyond it, or beyond the level reached so far, one level per sustainWindows windows
     * saturated in a row. What is already reached stays for the down rule to take back. */
    if(busyPermille>=config_.upBusyPermille && level_>=sustainLevel_)++saturated_;
    else saturated_=0;
    uint8_t limit=max8(sustainLevel_,policy_);
    if(saturated_>=config_.sustainWindows) {limit=min8(uint8_t(limit+1),table_.count);saturated_=0;}
    if(policy>limit) {policy=limit;++stats_.sustainHolds;}
    /* Idle: 64 ms without a submission and nothing in flight -> the floor. */
    const uint64_t lastSubmit=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
    if(!active && now-lastSubmit>=ms(config_.idleMs)) {
        policy=floor_;down_=saturated_=0;raisedLast_=false;
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
    }
    if(policy<floor_)policy=floor_;
    if(policy>ceiling())policy=ceiling();
    return policy;
}

void A830Dcvs::checkDeadlineBoost(uint64_t now,uint64_t *nextTrigger)
{
    *nextTrigger=0;
    const bool enabled=__atomic_load_n(&deadlineBoostEnabled_,__ATOMIC_ACQUIRE)!=0;
    if(!enabled) {
        for(unsigned i=0;i<kDeadlineInboxSize;++i)
            if(__atomic_load_n(&deadlineInbox_[i].state,__ATOMIC_ACQUIRE)==2u)
                __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
        for(auto &entry:deadlines_)entry={};
        deadlineBoostUntil_=0;deadlineBoostLevel_=0;deadlineBoostActive_=false;
        return;
    }
    if(deadlineBoostActive_ && now>=deadlineBoostUntil_) {
        const uint8_t expiredFrom=deadlineBoostLevel_;
        deadlineBoostActive_=false;
        deadlineBoostLevel_=0;
        deadlineBoostUntil_=0;
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        if(erhaiTraceOn(&erhai_trace_gpu)) {
            const uint8_t nextLevel=wanted(now);
            erhaiTraceSlow(&erhai_trace_gpu,kErhaiTraceGpuDeadline,0,khz(nextLevel)/1000,
                           2u|uint32_t(expiredFrom)<<8|uint32_t(nextLevel)<<16);
        }
#else
        (void)expiredFrom;
#endif
    }
    const uint32_t retired=power_->retiredSeqno();
    for(unsigned i=0;i<kDeadlineInboxSize;++i) {
        if(__atomic_load_n(&deadlineInbox_[i].state,__ATOMIC_ACQUIRE)!=2u)continue;
        const uint32_t fence=deadlineInbox_[i].fence;
        const uint64_t triggerNs=deadlineInbox_[i].triggerNs;
        __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
        if(fencePassed(retired,fence))continue;
        int match=-1,freeSlot=-1,latestSlot=-1;
        for(unsigned j=0;j<kDeadlinePendingMax;++j) {
            if(deadlines_[j].active && fencePassed(retired,deadlines_[j].fence))deadlines_[j].active=false;
            if(deadlines_[j].active) {
                if(deadlines_[j].fence==fence) {match=int(j);break;}
                if(latestSlot<0 || deadlines_[j].triggerNs>deadlines_[latestSlot].triggerNs)latestSlot=int(j);
            } else if(freeSlot<0) {
                freeSlot=int(j);
            }
        }
        if(match>=0) {
            if(triggerNs<deadlines_[match].triggerNs)deadlines_[match].triggerNs=triggerNs;
        } else if(freeSlot>=0) {
            deadlines_[freeSlot]={fence,triggerNs,true};
        } else if(latestSlot>=0 && triggerNs<deadlines_[latestSlot].triggerNs) {
            deadlines_[latestSlot]={fence,triggerNs,true};
        }
    }
    bool triggered=false;
    uint32_t triggerFence=0;
    uint64_t earliest=0;
    for(unsigned j=0;j<kDeadlinePendingMax;++j) {
        if(!deadlines_[j].active)continue;
        if(fencePassed(retired,deadlines_[j].fence)) {deadlines_[j].active=false;continue;}
        if(now>=deadlines_[j].triggerNs) {
            triggerFence=deadlines_[j].fence;
            deadlines_[j].active=false;
            triggered=true;
        } else if(!earliest || deadlines_[j].triggerNs<earliest) {
            earliest=deadlines_[j].triggerNs;
        }
    }
    if(triggered && config_.governor) {
        /* Double from wantedLevel(now, includeWake=false) so transient non-input wakeBoost is not ratcheted
         * by an idle repaint landing inside deadlineLeadMs, while policy, floor, touchBoost, lateLevel,
         * requestBoost, and prior deadlineBoost all escalate on the first missed deadline. */
        const uint8_t baseLevel=wantedLevel(now,false);
        const uint64_t doubledKhz=uint64_t(khz(baseLevel))*2u;
        const uint32_t targetKhz=doubledKhz>0xFFFFFFFFull?0xFFFFFFFFu:uint32_t(doubledKhz);
        const uint8_t boost=min8(levelAtLeast(targetKhz),ceiling());
        deadlineBoostLevel_=max8(deadlineBoostActive_?deadlineBoostLevel_:uint8_t(0),boost);
        deadlineBoostUntil_=now+ms(config_.deadlineBoostHoldMs);
        deadlineBoostActive_=true;
        ++stats_.deadlineBoosts;
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        if(erhaiTraceOn(&erhai_trace_gpu)) {
            const uint8_t boostBus=deadlineBoostLevel_>=1 && deadlineBoostLevel_<=table_.count
                ?table_.levels[deadlineBoostLevel_-1].bus_max:0;
            erhaiTraceSlow(&erhai_trace_gpu,kErhaiTraceGpuDeadline,triggerFence,khz(deadlineBoostLevel_)/1000,
                           1u|uint32_t(level_)<<8|uint32_t(deadlineBoostLevel_)<<16|uint32_t(boostBus)<<24);
        }
#else
        (void)triggerFence;
#endif
    }
    *nextTrigger=earliest;
}

void A830Dcvs::steer(uint64_t now)
{
    /* Wake boost: the first submission after idle -> >= 525 MHz for 50 ms. */
    const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
    if(submits!=seenSubmits_) {
        seenSubmits_=submits;
        if(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
            wakeUntil_=now+ms(config_.wakeBoostMs);
            ++stats_.wakeBoosts;
        }
    }
    const uint8_t level=wanted(now);
    const uint8_t bus=deadlineBoostActive(now) && level>=1 && level<=table_.count?table_.levels[level-1].bus_max:busOf(level);
    vote(now,level,bus,lastBusyPermille_);
}

uint8_t A830Dcvs::wantedLevel(uint64_t now,bool includeWake) const
{
    if(!config_.governor)return fixedLevel();
    uint8_t level=policy_;
    if(includeWake && now<wakeUntil_)level=max8(level,levelAtLeast(config_.wakeBoostKhz));
    if(now<touchUntil_)level=max8(level,levelAtLeast(config_.touchBoostKhz));
    if(now<lateUntil_)level=max8(level,lateLevel_);
    if(deadlineBoostActive(now))level=max8(level,deadlineBoostLevel_);
    if(now<__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE))level=max8(level,levelAtLeast(__atomic_load_n(&boostKhz_,__ATOMIC_ACQUIRE)));
    level=max8(level,floor_);
    /* The ceilings win over every boost. */
    return level>ceiling()?ceiling():level;
}

uint8_t A830Dcvs::wanted(uint64_t now) const
{
    return wantedLevel(now,true);
}

void A830Dcvs::vote(uint64_t now,uint8_t level,uint8_t bus,uint32_t busyPermille)
{
    if(!level || level>table_.count)return;
    power_->setTarget(level,bus);    /* sent as HFI M9 if the GMU starts before this vote goes out */
    /* bw: the bus level under KGSL's no-AB mark 0xFFFF0000; the AB vote replaces the mark when the GMU takes one.
     * When waking, boosting, active, or in fixed mode with no measured busy window yet (busyPermille == 0), apply a
     * non-zero AB floor from the target bus level instead of voting AB = 0 MB/s with ab_valid = 1; only withdraw AB
     * to 0 when truly idle at the floor with no active boost. */
    uint32_t bw=uint32_t(bus)|A830_HFI_BW_NO_AB;
    uint32_t abBucket=0;
    if(config_.abVote) {
        const uint32_t ddr=bus<table_.ddrLevels?table_.ddrKbps[bus]:0;
        const bool boosting=(now<wakeUntil_) || (now<touchUntil_) || (now<lateUntil_) ||
            deadlineBoostActive(now) || (now<__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE));
        const bool trulyIdle=config_.governor && __atomic_load_n(&idle_,__ATOMIC_ACQUIRE) && !boosting && level<=floor_;
        const uint32_t effectiveBusy=busyPermille?busyPermille:(trulyIdle?0u:uint32_t(config_.targetBusyPermille));
        /* Quantize busy into 8 octiles (kAbStep = 1000 / (2 * A830_DDR_CHANNELS) = 125 permille, rounded up so
         * bandwidth is never under-voted) with half-step downward hysteresis (kAbHyst = kAbStep / 2) and
         * config_.downWindows (A830Dcvs.h) downward hold at unchanged (level, bus) so alternating 30 Hz busy/idle
         * windows do not ping-pong HFI AB votes while step-ups and idle AB=0 releases remain immediate. */
        if(effectiveBusy) {
            constexpr uint32_t kAbStep=1000u/(2u*A830_DDR_CHANNELS);
            constexpr uint32_t kAbHyst=kAbStep/2u;
            abBucket=((effectiveBusy+kAbStep-1u)/kAbStep)*kAbStep;
            if(abBucket>1000u)abBucket=1000u;
            if(level==level_ && bus==bus_ && abBucket_>=kAbStep && abBucket<abBucket_) {
                if(effectiveBusy+kAbHyst>=abBucket_-kAbStep) {
                    abBucket=abBucket_;
                    abDown_=0;
                    abDownWindow_=stats_.windows;
                } else {
                    if(stats_.windows!=abDownWindow_) {
                        abDownWindow_=stats_.windows;
                        if(abDown_<config_.downWindows)++abDown_;
                    }
                    if(abDown_<config_.downWindows)abBucket=abBucket_;
                }
            } else {
                abDown_=0;
                abDownWindow_=stats_.windows;
            }
        } else {
            abDown_=0;
            abDownWindow_=stats_.windows;
        }
        bw=abQuantize(uint32_t(uint64_t(ddr)*A830_DDR_CHANNELS*abBucket/1000),table_.ddrKbps[table_.ddrLevels-1])|bus;
    }
    if(level==level_ && bus==bus_ && bw==bw_)return;
    /* The GMU refused this very vote: it goes again with the next window's decision, not on every tick before it. */
    if(level==refusedLevel_ && bus==refusedBus_ && bw==refusedBw_ && stats_.windows==refusedWindow_)return;
    power_->lock();
    IOReturn result=A830ReturnNotResponding;
    /* Under the mutex no power transition runs; only an Active GMU takes a vote (asleep: target recorded above). */
    const bool active=power_->phase()==A830PowerActive;
    if(active)result=ops_.perfVote(ops_.context,level,bw);
    if(active && result==kIOReturnSuccess)power_->noteVoted(level,bus);
    power_->unlock();
    if(!active)return;
    if(result!=kIOReturnSuccess) {
        ++stats_.voteFailures;
        adreno830_status_add32(&adreno830_status.vote_failures,1);
        /* The GPU stays at the level the GMU acknowledged last (Linux a6xx_gmu_set_freq: dev_err, gmu->freq unchanged). No answer
         * at all (no ACK, a GMU fault: A830ReturnNotResponding from the perfVote op) is a GMU failure: the recovery's. An error
         * answer is logged by the op; the next window's decision votes again. */
        if(result==A830ReturnNotResponding && recovery_) {
            ++stats_.voteTimeouts;
            recovery_->report(A830FaultHfi,uint32_t(result));
            return;
        }
        refusedLevel_=level;refusedBus_=bus;refusedBw_=bw;refusedWindow_=stats_.windows;
        return;
    }
    refusedLevel_=refusedBus_=0;refusedBw_=0;
    account(now);
    level_=level;bus_=bus;bw_=bw;abBucket_=abBucket;abDown_=0;abDownWindow_=stats_.windows;
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
    erhaiTrace(&erhai_trace_gpu,kErhaiTraceGpuFreq,khz(level)/1000,0,uint32_t(level)|uint32_t(bus)<<8|1u<<16);
#endif
    ++stats_.votes;
    adreno830_status_add32(&adreno830_status.votes,1);
}

void A830Dcvs::sampleThermal()
{
    Sm8750TsensSample sample;
    const int read=Sm8750TsensReadGpu(tsens_,&sample);
    Sm8750ThermalUpdate(&thermal_,read,&sample);   /* the zone (Unknown, Critical) and the last usable reading: reported only */
    if(thermal_.ever_valid)stats_.tempDeci=thermal_.last_deci;
    stats_.zone=uint8_t(thermal_.zone);
#ifdef ADRENO830_MACOS
    stats_.limiting=externalCeiling_ && externalCeiling_<knobCeiling_;
#else
    stats_.limiting=false;
#endif
    publishThermal(true);
}

void A830Dcvs::publishThermal(bool active)
{
    uint32_t flags=0;
    if(active && thermal_.zone!=Sm8750ThermalUnknown) {
        flags|=A830ThermalValid;
        if(stats_.limiting)flags|=A830ThermalLimiting;
        if(thermal_.zone==Sm8750ThermalCritical)flags|=A830ThermalEmergency;
    }
    const int32_t deci=thermal_.ever_valid?thermal_.last_deci:0;
    __atomic_store_n(&published_,uint32_t(uint16_t(int16_t(deci)))|flags<<16,__ATOMIC_RELEASE);
}

int32_t A830Dcvs::thermalState(uint32_t *flags) const
{
    const uint32_t word=__atomic_load_n(&published_,__ATOMIC_ACQUIRE);
    if(flags)*flags=word>>16;
    return int16_t(uint16_t(word));
}

void A830Dcvs::periodic(uint64_t now)
{
    const bool active=power_->phase()==A830PowerActive;
    /* Residency of the last window (10 s) in permille, by GMU level. */
    account(now);
    if(now-residencyStart_>=ms(config_.residencyMs)) {
        uint64_t total=0;
        for(const uint64_t ns:residencyNs_)total+=ns;
        for(unsigned i=0;i<=Adreno830LevelMax;++i) {
            stats_.residency[i]=total?uint32_t(residencyNs_[i]*1000/total):0;
            residencyNs_[i]=0;
        }
        residencyStart_=now;
    }
    stats_.busyPermille=uint16_t(statusNs_?statusBusyNs_*1000/statusNs_:0);
    statusBusyNs_=statusNs_=0;
    stats_.level=level_;stats_.bus=bus_;stats_.floor=floor_;stats_.ceiling=ceiling();
    /* Underruns (5.3.6): growth -> host DDR floor up to level 6 (when it is lower) and, when it keeps growing, bus-max. */
    const uint32_t total=__atomic_load_n(&underrunTotal_,__ATOMIC_RELAXED);
    if(total!=seenUnderruns_) {
        stats_.underruns=total;
        __atomic_store_n(&adreno830_status.underruns,total,__ATOMIC_RELAXED);
        seenUnderruns_=total;
        underrunAt_=now;
        ++underrunStreak_;
        const uint32_t raised=table_.ddrKbps[config_.underrunFloorLevel];
        if(ops_.hostDdr && !floorRaised_ && config_.hostFloorKbps<raised &&
           ops_.hostDdr(ops_.context,raised)==kIOReturnSuccess) {
            floorRaised_=true;
            ++stats_.floorRaises;
        }
        if(underrunStreak_>=2 && !busMax_) {busMax_=true;++stats_.busMaxEntries;}
    } else {
        underrunStreak_=0;
        if(underrunAt_ && now-underrunAt_>=ms(config_.underrunHoldMs)) {
            underrunAt_=0;
            busMax_=false;
            if(floorRaised_ && ops_.hostDdr && ops_.hostDdr(ops_.context,config_.hostFloorKbps)==kIOReturnSuccess)
                floorRaised_=false;
        }
    }
    if(ops_.memoryRow) {
        uint32_t pool=0,used=0,imports=0,coherent=0;
        ops_.memoryRow(ops_.context,&pool,&used,&imports,&coherent);
        adreno830_status_memory(pool,used,imports,coherent);
    }
    /* The ring's queue over this period (4.13.5): stored only, the DCVS row below (asleep: the next publish) shows it. */
    if(ops_.queueRow)ops_.queueRow(ops_.context);
    if(!active)return;   /* asleep: the SLP row is A830PowerState's; no CX register may be read */
    if(ops_.pollFaults && power_->accessBegin(false)) {
        ops_.pollFaults(ops_.context);
        power_->accessEnd(false);
    }
    uint16_t residency[Adreno830LevelMax];
    for(unsigned i=0;i<table_.count;++i)residency[i]=uint16_t(stats_.residency[i+1]);
    if(thermal_.ever_valid)adreno830_status_temperature(stats_.tempDeci);   /* " <t>C" at the end of the RUN row */
    adreno830_status_dcvs(khz(level_)/1000,stats_.busyPermille,level_,bus_,khz(floor_)/1000,khz(ceiling())/1000,1,table_.count,
                          residency);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
    erhaiTrace(&erhai_trace_gpu,kErhaiTraceGpuFreq,khz(level_)/1000,stats_.busyPermille,uint32_t(level_)|uint32_t(bus_)<<8);
#endif
}

/* ---- C hooks ------------------------------------------------------------------------------------------------------ */

extern "C" void adreno830_dcvs_vsync(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteVsync();
}

extern "C" void adreno830_dcvs_late_frame(uint32_t late_us)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteLateFrame(late_us);
}

extern "C" void adreno830_dcvs_fence_deadline(uint32_t fence,uint64_t deadline_ns)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteFenceDeadline(fence,deadline_ns);
}

extern "C" void adreno830_dcvs_set_deadline_boost(uint32_t enabled)
{
    const uint32_t on=enabled?1u:0u;
    __atomic_store_n(&gDeadlineBoostEnabled,on,__ATOMIC_RELEASE);
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->setDeadlineBoostEnabled(on!=0);
}

extern "C" uint32_t adreno830_dcvs_deadline_boost_enabled(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->deadlineBoostEnabled()?1u:0u;
    return __atomic_load_n(&gDeadlineBoostEnabled,__ATOMIC_ACQUIRE);
}

extern "C" uint32_t adreno830_dcvs_idle(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs && dcvs->isIdle()?1u:0u;
}

extern "C" int adreno830_dcvs_boost(uint32_t mhz_or_level,uint32_t hold_ms)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    uint32_t khz=0;
    if(mhz_or_level && mhz_or_level<=Adreno830LevelMax)khz=dcvs->khz(uint8_t(mhz_or_level));
    else if(mhz_or_level)khz=mhz_or_level*1000u;
    dcvs->requestBoost(khz,hold_ms);
    return 0;
}

extern "C" int adreno830_dcvs_boost_capped(uint32_t mhz_or_level,uint32_t hold_ms,uint32_t cap_mhz)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    if(cap_mhz && (cap_mhz<160 || cap_mhz>1100))return -2;
    uint32_t khz=0;
    if(mhz_or_level && mhz_or_level<=Adreno830LevelMax)khz=dcvs->khz(uint8_t(mhz_or_level));
    else if(mhz_or_level)khz=mhz_or_level*1000u;
    dcvs->requestBoost(khz,hold_ms,cap_mhz*1000u);
    return 0;
}

extern "C" uint32_t adreno830_dcvs_boost_requests(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?__atomic_load_n(&dcvs->stats().boostRequests,__ATOMIC_RELAXED):0;
}

extern "C" int adreno830_dcvs_busy(uint64_t out[5])
{
    for(unsigned i=0;i<5;++i)out[i]=0;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    const A830DcvsStats &s=dcvs->stats();
    out[0]=__atomic_load_n(&s.busyNs,__ATOMIC_RELAXED);out[1]=__atomic_load_n(&s.lowBusyNs,__ATOMIC_RELAXED);
    out[2]=dcvs->submissions();out[3]=__atomic_load_n(&s.burstStarts,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&s.lowSubmits,__ATOMIC_RELAXED);
    return 0;
}

extern "C" void adreno830_dcvs_underruns(uint32_t total)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteUnderruns(total);
}

extern "C" void adreno830_dcvs_submit(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteSubmit();
}

extern "C" void sm8750_gpu_input_boost(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteInput();
}

extern "C" uint32_t adreno830_dcvs_input_active(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs && dcvs->inputActive()?1u:0u;
}

extern "C" void adreno830_dcvs_park(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->park();
}

#ifdef ADRENO830_MACOS
extern "C" void adreno830_dcvs_park_if_above(uint32_t requiredKhz)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE)) {
        // A cleared external ceiling permits the top OPP; all slots share DCVS rounding.
        const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        const uint8_t level=dcvs->levelAtMost(khz?khz:UINT32_MAX);
        if(dcvs->khz(level)>requiredKhz)dcvs->park();
    }
}

/* UniXNU-piano (A830Dcvs.h): stored for the service tick, which this wakes once the DCVS runs. */
extern "C" void adreno830_dcvs_set_ceiling(uint32_t khz)
{
    if(__atomic_exchange_n(&gExternalCeilingKhz,khz,__ATOMIC_ACQ_REL)==khz)return;
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteCeiling();
}
#endif

/* PaganiArmCpu's governor (pagani-cpufreq=2) reads these from its own thread every 20 ms; ArmCpu.cpp has weak defaults. */
extern "C" int32_t adreno830_thermal_state(uint32_t *flags)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->thermalState(flags);
    if(flags)*flags=0;
    return 0;
}

extern "C" uint32_t adreno830_cpu_hint(void)
{
    return uint32_t(__atomic_load_n(&adreno830_status.submits,__ATOMIC_RELAXED));
}

extern "C" void pagani_display_vsync(uint64_t,uint64_t)
{
    adreno830_dcvs_vsync();
}

extern "C" void pagani_display_late(uint64_t late_ns)
{
    const uint64_t late_us=late_ns/1000;
    adreno830_dcvs_late_frame(late_us>0xFFFFFFFFull?0xFFFFFFFFu:uint32_t(late_us));
}

extern "C" void pagani_display_underrun(uint32_t total)
{
    adreno830_dcvs_underruns(total);
}
