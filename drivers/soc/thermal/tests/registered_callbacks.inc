// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stand-ins for the XNU entry points used by the scheduler callbacks.
namespace registered_callbacks {

enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY, THREAD_GROUP_UPDATE, PERFCONTROL_ATTR_UPDATE };
enum {
    PERFCONTROL_CLASS_IDLE = 1,
    PERFCONTROL_CLASS_KERNEL = 2,
    PERFCONTROL_CLASS_REALTIME = 3,
    PERFCONTROL_CLASS_BACKGROUND = 4,
    PERFCONTROL_CLASS_UTILITY = 5,
    PERFCONTROL_CLASS_NONUI = 6,
    PERFCONTROL_CLASS_UI = 7,
    PERFCONTROL_CLASS_ABOVEUI = 8,
    PERFCONTROL_CLASS_USER_INITIATED = 9,
    SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5
};
struct perfcontrol_thread_data { int perfctl_class; void *perfctl_state; };
struct perfcontrol_cpu_counters {};
struct sched_perfcontrol_callbacks {
    unsigned version;
    void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *,
                perfcontrol_thread_data *, perfcontrol_cpu_counters *, uint64_t *);
    void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};
sched_perfcontrol_callbacks installed{};
[[maybe_unused]] void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *table, unsigned bytes)
{
    CHECK(bytes == (table ? sizeof(governor::ThreadLoad) : 0));
    installed = table ? *table : sched_perfcontrol_callbacks{};
}
struct IOSimpleLock { bool held = false; unsigned misses = 0; };
using IOInterruptState = bool;
bool IOSimpleLockTryLock(IOSimpleLock *lock)
{
    if (lock->held) {
        ++lock->misses;
        return false;
    }
    lock->held = true;
    return true;
}
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    CHECK(!lock->held);
    lock->held = true;
    return false;
}
void IOSimpleLockUnlock(IOSimpleLock *lock)
{
    CHECK(lock->held);
    lock->held = false;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState) { IOSimpleLockUnlock(lock); }
// A CPU cannot service an interrupt cross-call from the time XNU loads its
// callback pointer at splsched until it returns and restores interrupts.
struct Dispatch {
    std::mutex irq, callback;
    bool skipIpi = false, slept = false;
    std::promise<bool> first;
    std::once_flag reported;
    std::future<void> stop;
    void report(bool waiting) {
        std::call_once(reported, [&] { first.set_value(waiting); });
    }
    void startStop();
};
Dispatch *remoteCpu;
bool stopOnClock;
uint64_t clockNow;
uint64_t mach_absolute_time()
{
    if (stopOnClock) {
        stopOnClock = false;
        remoteCpu->startStop();
    }
    return clockNow;
}
constexpr bool FALSE = false;
void cpu_broadcast_xcall_simple(bool self, void (*call)(void *), void *arg)
{
    CHECK(!self);
    if (remoteCpu && !remoteCpu->skipIpi) {
        remoteCpu->report(true);
        std::lock_guard<std::mutex> irq(remoteCpu->irq);
        call(arg);
    }
}
void IOSleep(unsigned)
{
    // The secondary does not accept IPIs yet. Resume stop once its admitted
    // callback has returned, even while this CPU still masks interrupts.
    CHECK(remoteCpu && remoteCpu->skipIpi && !remoteCpu->slept);
    remoteCpu->slept = true;
    remoteCpu->report(true);
    std::lock_guard<std::mutex> callback(remoteCpu->callback);
}
int cpuMode = 2;

#include "../SchedulerCallbacks.inc"

void Dispatch::startStop()
{
    stop = std::async(std::launch::async, [&] {
        unregisterPerfcontrol();
        report(false);  // Detect removal of the rendezvous without hanging.
    });
    CHECK(first.get_future().get());
}

struct IOService { bool start(IOService *) { return true; } };
struct Sm8750Thermal : IOService {
    bool taskDemand = false, fastSwitchReady = true;
    bool start(IOService *);
    void startPolling() {}
    IOSimpleLock lock, lock1;
    uint32_t mmio = 0, mmio1 = 0;
    bool prepareHardware() {
        schedState = {};
        tracker = {};
        for (auto &cd : schedState.coreDomain) cd = -1;
        auto &domain = schedState.domains[0];
        domain = makeDomain(kPerfOpps);
        schedState.fcLock[0] = &lock;
        schedState.fcSet[0].chan = &mmio;
        schedState.coreDomain[0] = 0;
        schedState.domainMask[0] = 1;
        schedState.curKhz[0] = kPerfOpps[0];
        schedState.maxKhz[0] = kPerfOpps[15];
        schedState.sched[0].upRateLimitAbs = governor::upRateLimitUs(domain);
        schedState.sched[0].downRateLimitAbs = governor::downRateLimitUs(domain);
        schedState.sched[0].maxLevel = 15;
        auto &prime = schedState.domains[1];
        prime = makeDomain(kPrimeOpps);
        schedState.fcLock[1] = &lock1;
        schedState.fcSet[1].chan = &mmio1;
        schedState.coreDomain[6] = 1;
        schedState.domainMask[1] = 1ULL << 6;
        schedState.curKhz[1] = kPrimeOpps[0];
        schedState.maxKhz[1] = kPrimeOpps[15];
        schedState.sched[1].upRateLimitAbs = governor::upRateLimitUs(prime);
        schedState.sched[1].downRateLimitAbs = governor::downRateLimitUs(prime);
        schedState.sched[1].maxLevel = 15;
        schedState.fastSwitchReady = 1;
        schedState.inputBoostDurationAbs = uint64_t(governor::kInputBoostDurationMs) * 1000ULL;
        tracker.halfLife = 32000;
        tracker.base = mach_absolute_time();
        return true;
    }
};

#include "../ThermalServiceStart.inc"

struct TestDomain : Sm8750Thermal {
    TestDomain() {
        clockNow = 0;
        CHECK(start(nullptr));
        CHECK(installed.version == SCHED_PERFCONTROL_CALLBACKS_VERSION_5 && installed.csw && installed.state_update);
    }
    ~TestDomain() { unregisterPerfcontrol(); }
};

void testRegisteredQuantum()
{
    TestDomain hw;
    auto &domain = schedState.domains[0];
    constexpr uint64_t dispatch = 1000000;
    governor::ThreadLoad load{dispatch, governor::kUtilOne * 25 / 32, governor::kUtilOne / 16, 0, 0};
    perfcontrol_thread_data worker{PERFCONTROL_CLASS_NONUI, &load}, idle{PERFCONTROL_CLASS_IDLE, &load};
    clockNow = dispatch;
    installed.csw(CONTEXT_SWITCH, 0, dispatch, 0, &idle, &worker, nullptr, nullptr);
    CHECK(hw.mmio == domain.levels[0].key && schedState.levelChanges[0] == 0);
    const auto core = tracker.cores[0];
    const uint64_t quantum = dispatch + 10000;   // Normal AMP quantum, before the first 100 ms poll.
    clockNow = quantum + 1;
    installed.state_update(THREAD_GROUP_UPDATE, 0, quantum, 0, &worker, nullptr);
    installed.state_update(PERFCONTROL_ATTR_UPDATE, 0, quantum, 0, &worker, nullptr);
    installed.state_update(QUANTUM_EXPIRY, 0, quantum, 0, &idle, nullptr);
    installed.state_update(QUANTUM_EXPIRY, 0, quantum, 0, nullptr, nullptr);
    CHECK(hw.mmio == domain.levels[0].key && schedState.levelChanges[0] == 0);

    hw.lock.held = true;
    installed.state_update(QUANTUM_EXPIRY, 0, quantum, 0, &worker, nullptr);
    CHECK(hw.lock.held && hw.lock.misses == 1 && hw.mmio == domain.levels[0].key);
    hw.lock.held = false;
    installed.state_update(QUANTUM_EXPIRY, 0, quantum, 0, &worker, nullptr);
    CHECK(hw.mmio == domain.levels[1].key && schedState.sched[0].lastUpdate == clockNow);
    CHECK(schedState.levelChanges[0] == 1 && schedState.cswUpdates[0] == 0);
    CHECK(tracker.cores[0].slot == core.slot && tracker.cores[0].burstSlot == core.burstSlot &&
          load.stamp == dispatch);
}
// Stop between XNU loading the pointer and calling it, or after the callback
// has passed admission and is sampling the clock. Both dispatches still own IRQ.
void testUnregister(bool alreadyInside, bool skipIpi = false)
{
    TestDomain hw;
    Dispatch dispatch;
    remoteCpu = &dispatch;
    dispatch.skipIpi = skipIpi;
    governor::ThreadLoad load{};
    perfcontrol_thread_data worker{PERFCONTROL_CLASS_NONUI, &load};
    clockNow = 2000000;
    {
        std::lock_guard<std::mutex> irq(dispatch.irq);
        std::unique_lock<std::mutex> callback(dispatch.callback);
        const auto oldCsw = installed.csw;
        if (alreadyInside) stopOnClock = true;
        else dispatch.startStop();
        oldCsw(CONTEXT_SWITCH, 0, clockNow, 0, nullptr, &worker, nullptr, nullptr);
        CHECK(!installed.csw && !installed.state_update);
        CHECK(tracker.cores[0].rqRunning == alreadyInside);
        CHECK(dispatch.stop.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
        callback.unlock();
        if (skipIpi) dispatch.stop.wait();
    }
    dispatch.stop.get();
    CHECK(dispatch.slept == skipIpi);
    remoteCpu = nullptr;
    CHECK(hw.start(nullptr));
    CHECK(installed.csw && installed.state_update);
    installed.csw(CONTEXT_SWITCH, 0, ++clockNow, 0, nullptr, &worker, nullptr, nullptr);
    CHECK(tracker.cores[0].rqStamp == clockNow);
}

// A pre-IPI secondary can hold a callback pointer across stop and restart.
void testOldDispatchAfterRestart()
{
    TestDomain hw;
    Dispatch dispatch;
    dispatch.skipIpi = true;
    remoteCpu = &dispatch;
    std::lock_guard<std::mutex> irq(dispatch.irq);
    const auto old = installed;
    clockNow = 3000000;
    unregisterPerfcontrol();
    CHECK(hw.start(nullptr));

    // The new worker is already saturated at the minimum OPP. Releasing
    // that ceiling makes a wrongly admitted stale quantum observable in MMIO.
    ++clockNow;
    governor::ThreadLoad load{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data worker{PERFCONTROL_CLASS_NONUI, &load};
    auto &policy = schedState.sched[0];
    policy.maxLevel = 0;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, nullptr, &worker, nullptr, nullptr);
    CHECK(tracker.cores[0].rqRunning && schedState.levelChanges[0] == 0);
    policy.maxLevel = 15;
    for (uint64_t stale : {tracker.base - 1, tracker.base}) {
        old.state_update(QUANTUM_EXPIRY, 0, stale, 0, &worker, nullptr);
        CHECK(hw.mmio == schedState.domains[0].levels[0].key && schedState.levelChanges[0] == 0);
        old.csw(CONTEXT_SWITCH, 0, stale, 0, &worker, nullptr, nullptr, nullptr);
        CHECK(tracker.cores[0].rqRunning && tracker.cores[0].rqStamp == clockNow && load.stamp == clockNow);
    }
    installed.state_update(QUANTUM_EXPIRY, 0, ++clockNow, 0, &worker, nullptr);
    CHECK(hw.mmio == schedState.domains[0].levels[15].key && schedState.levelChanges[0] == 1);
    remoteCpu = nullptr;
}

void testInputBoost()
{
    TestDomain hw;
    const auto &perf = schedState.domains[0];
    const auto &prime = schedState.domains[1];
    const unsigned wantPerf = scmi::slowestAtLeast(perf, governor::kInputBoostFloorPerfKhz);
    const unsigned wantPrime = scmi::slowestAtLeast(prime, governor::kInputBoostFloorPrimeKhz);
    CHECK(wantPerf > 0 && perf.levels[wantPerf].khz == governor::kInputBoostFloorPerfKhz);
    CHECK(wantPrime > 0 && prime.levels[wantPrime].khz == governor::kInputBoostFloorPrimeKhz);

    // Completely idle domains do not receive an immediate FastChannel jump; the boost window is
    // recorded so the next thread scheduled onto either domain picks it up immediately.
    clockNow = 500000;
    boostInputNow();
    CHECK(hw.mmio == 0 && hw.mmio1 == 0);
    CHECK(schedState.levelChanges[0] == 0 && schedState.levelChanges[1] == 0 && schedState.inputBoosts == 1);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow) == governor::kInputBoostFloorPrimeKhz);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[0], kPerfOpps[15], 0, 0) == 0u);
    CHECK(tracker.domainDemandKhz(1ULL << 6, clockNow, kPrimeOpps[0], kPrimeOpps[15], 0, 1) == 0u);

    // Cluster 0 active (CPU 0 running), Cluster 1 completely idle: boostInputNow jumps Cluster 0
    // immediately to 3072 MHz while leaving idle Cluster 1 untouched (preserving cl5 residency).
    clockNow += 250000;
    governor::ThreadLoad uiPerf{clockNow - 50000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data perfThread{PERFCONTROL_CLASS_NONUI, &uiPerf}, idle{PERFCONTROL_CLASS_IDLE, &uiPerf};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &perfThread, nullptr, nullptr);
    CHECK(tracker.domainActive(schedState.domainMask[0]) && !tracker.domainActive(schedState.domainMask[1]));
    boostInputNow();
    CHECK(hw.mmio == perf.levels[wantPerf].key && hw.mmio1 == 0);
    CHECK(schedState.levelChanges[0] == 1 && schedState.levelChanges[1] == 0 && schedState.inputBoosts == 2);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[0], kPerfOpps[15], 0, 0) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.domainDemandKhz(1ULL << 6, clockNow, kPrimeOpps[0], kPrimeOpps[15], 0, 1) == 0u);

    // Active input boost is NOT wiped out by a 60 us micro-idle gap (downRateLimitAbs = 5000 us holds).
    clockNow += 60;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &perfThread, &idle, nullptr, nullptr);
    CHECK(!tracker.domainActive(schedState.domainMask[0]));
    CHECK(hw.mmio == perf.levels[wantPerf].key && schedState.sched[0].nextLevel == wantPerf);
    CHECK(schedState.levelChanges[0] == 1);
    clockNow += 60;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &perfThread, nullptr, nullptr);
    CHECK(tracker.domainActive(schedState.domainMask[0]));
    CHECK(hw.mmio == perf.levels[wantPerf].key && schedState.sched[0].nextLevel == wantPerf);
    CHECK(schedState.levelChanges[0] == 1);

    // Continuous drag extends the 200 ms deadline without issuing redundant MMIO writes or waking Cluster 1.
    clockNow += 50000;
    boostInputNow();
    CHECK(schedState.levelChanges[0] == 1 && schedState.levelChanges[1] == 0 && schedState.inputBoosts == 3);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + 199999) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + 200000) == 0u);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow + 200000) == 0u);

    // Once a real thread context-switches onto Cluster 1 within the boost window, Cluster 1 jumps to 3801.6 MHz.
    clockNow += 1000;
    governor::ThreadLoad uiPrime{clockNow - 50000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data primeThread{PERFCONTROL_CLASS_NONUI, &uiPrime};
    installed.csw(CONTEXT_SWITCH, 6, clockNow, 0, &idle, &primeThread, nullptr, nullptr);
    CHECK(hw.mmio1 == prime.levels[wantPrime].key && schedState.levelChanges[1] == 1);
    CHECK(tracker.domainDemandKhz(1ULL << 6, clockNow, kPrimeOpps[0], kPrimeOpps[15], 0, 1) ==
          governor::kInputBoostFloorPrimeKhz);

    // Thermal ceiling strictly caps input boost on an active domain.
    schedState.sched[0].maxLevel = 3;
    schedState.sched[0].nextLevel = 0;
    hw.mmio = 0;
    clockNow += 250000;
    boostInputNow();
    CHECK(hw.mmio == perf.levels[3].key);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[0], kPerfOpps[15], perf.levels[3].khz, 0) ==
          perf.levels[3].khz);
}

void testIdleRampDownAndMicroIdleProtection()
{
    TestDomain hw;
    const auto &perf = schedState.domains[0];
    const unsigned interactiveOpp = scmi::slowestAtLeast(perf, governor::kInteractiveFloorKhz);
    CHECK(interactiveOpp > 0);

    // 1. Short interactive handoff burst followed by idle after 100 us:
    //    downRateLimitAbs (5000 us) holds OPP across the micro-idle gap without corrupting savedIdle,
    //    so an interactive wake 100 us later is NOT blocked at OPP 0, and once 5 ms elapses after
    //    the burst, the domain drops cleanly to OPP 0.
    clockNow = 1000000;
    governor::ThreadLoad uiA{clockNow - 50000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    governor::ThreadLoad uiB{clockNow - 50000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data tA{PERFCONTROL_CLASS_NONUI, &uiA}, tB{PERFCONTROL_CLASS_NONUI, &uiB};
    perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, &uiA};

    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tA, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tA, &tB, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tB, &tA, nullptr, nullptr);
    CHECK(hw.mmio == perf.levels[interactiveOpp].key && schedState.sched[0].nextLevel == interactiveOpp);
    const uint32_t savedAtRise = schedState.sched[0].savedIdle[0];

    // Enter all-idle 100 us after the rise (< 5 ms downRateLimitAbs): must stay at interactiveOpp
    // and must NOT prematurely overwrite savedIdle[0].
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tA, &idle, nullptr, nullptr);
    CHECK(!tracker.domainActive(schedState.domainMask[0]));
    CHECK(hw.mmio == perf.levels[interactiveOpp].key && schedState.sched[0].nextLevel == interactiveOpp);
    CHECK(schedState.sched[0].savedIdle[0] == savedAtRise);
    CHECK(tracker.idleCount(0) == savedAtRise + 1u);

    // Interactive wake 100 us after going idle: still at interactiveOpp (NOT starved at OPP 0).
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tA, nullptr, nullptr);
    CHECK(tracker.domainActive(schedState.domainMask[0]));
    CHECK(hw.mmio == perf.levels[interactiveOpp].key && schedState.sched[0].nextLevel == interactiveOpp);

    // Enter idle again and let downRateLimitAbs (5000 us) elapse -> next switch drops cleanly to OPP 0.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tA, &idle, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == interactiveOpp);
    CHECK(schedState.sched[0].savedIdle[0] == savedAtRise);

    clockNow += 5000;
    governor::ThreadLoad bg0{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    perfcontrol_thread_data tBg0{PERFCONTROL_CLASS_NONUI, &bg0};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tBg0, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 0u && hw.mmio == perf.levels[0].key);
    CHECK(schedState.sched[0].savedIdle[0] == tracker.idleCount(0));
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBg0, &idle, nullptr, nullptr);

    // 2. Non-idle rate-limited ramp-down with another core active must not prematurely mutate savedIdle[cpu].
    schedState.coreDomain[1] = 0;
    schedState.domainMask[0] = 0x3ULL;
    clockNow += 100000;
    governor::ThreadLoad bg1{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    perfcontrol_thread_data tBg1{PERFCONTROL_CLASS_NONUI, &bg1};
    installed.csw(CONTEXT_SWITCH, 1, clockNow, 0, &idle, &tBg1, nullptr, nullptr);
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tA, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tA, &tB, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tB, &tA, nullptr, nullptr);
    CHECK(hw.mmio == perf.levels[interactiveOpp].key && schedState.sched[0].nextLevel == interactiveOpp);
    const uint32_t savedBefore = schedState.sched[0].savedIdle[0];

    clockNow += 1000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tA, &idle, nullptr, nullptr);
    CHECK(tracker.domainActive(schedState.domainMask[0]));
    CHECK(schedState.sched[0].nextLevel == interactiveOpp);
    CHECK(schedState.sched[0].savedIdle[0] == savedBefore);
    CHECK(tracker.idleCount(0) == savedBefore + 1u);

    clockNow += 5000;
    bg0 = {clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tBg0, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 0u && hw.mmio == perf.levels[0].key);
    CHECK(schedState.sched[0].savedIdle[0] == tracker.idleCount(0));

    // 3. When target clamps down to curTarget (thermal cap == curTarget), recordIdle still runs.
    installed.csw(CONTEXT_SWITCH, 1, clockNow, 0, &tBg1, &idle, nullptr, nullptr);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBg0, &idle, nullptr, nullptr);
    clockNow += 100000;
    schedState.sched[0].maxLevel = 3;
    schedState.sched[0].nextLevel = 3;
    schedState.sched[0].lastUpdate = clockNow;
    hw.mmio = perf.levels[3].key;
    clockNow += 1000;   // < 5 ms downRateLimitAbs: idle drop is deferred, savedIdle[0] stays stale.
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &idle, nullptr, nullptr);
    const uint32_t idleAfterClampGap = tracker.idleCount(0);
    CHECK(schedState.sched[0].nextLevel == 3u && schedState.sched[0].savedIdle[0] != idleAfterClampGap);
    clockNow += 1000;   // >= 500 us upRateLimitAbs: heavy thread clamps to maxLevel == curTarget (3).
    governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data tHeavy{PERFCONTROL_CLASS_NONUI, &heavy};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idle, &tHeavy, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 3u && hw.mmio == perf.levels[3].key);
    CHECK(schedState.sched[0].savedIdle[0] == idleAfterClampGap);
}

void testPerfcontrolClassesAndLowOppEscape()
{
    TestDomain hw;
    const auto &perf = schedState.domains[0];
    const uint32_t minKhz = perf.levels[0].khz;
    const uint32_t maxKhz = perf.levels[perf.count - 1].khz;
    const unsigned maxOpp = perf.count - 1;
    const unsigned interactiveOpp = scmi::slowestAtLeast(perf, governor::kInteractiveFloorKhz);

    clockNow = 1000000;
    schedState.curKhz[0] = minKhz;
    schedState.sched[0].nextLevel = 0;
    schedState.sched[0].maxLevel = maxOpp;
    schedState.sched[0].upRateLimitAbs = 500;
    schedState.sched[0].downRateLimitAbs = 5000;
    schedState.sched[0].lastUpdate = clockNow;

    governor::ThreadLoad rtLoad{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    governor::ThreadLoad uiLoad{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    governor::ThreadLoad bgLoadA{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    governor::ThreadLoad bgLoadB{clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    governor::ThreadLoad idleLoad{};
    perfcontrol_thread_data tRt{PERFCONTROL_CLASS_REALTIME, &rtLoad};
    perfcontrol_thread_data tUi{PERFCONTROL_CLASS_UI, &uiLoad};
    perfcontrol_thread_data tAboveUi{PERFCONTROL_CLASS_ABOVEUI, &uiLoad};
    perfcontrol_thread_data tBgA{PERFCONTROL_CLASS_BACKGROUND, &bgLoadA};
    perfcontrol_thread_data tUtB{PERFCONTROL_CLASS_UTILITY, &bgLoadB};
    perfcontrol_thread_data tIdle{PERFCONTROL_CLASS_IDLE, &idleLoad};

    // 1. REALTIME thread (e.g. WindowServer ws_main_thread / native-metal-encode) wakes at 384 MHz ->
    //    immediately jumps to maxOpp, stays clamped by thermal cap, and drops to OPP 0 when idle.
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tRt, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == maxOpp && hw.mmio == perf.levels[maxOpp].key);

    // Switching REALTIME off to idle drops cleanly to OPP 0 once downRateLimitAbs and PELT decay elapse.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tRt, &tIdle, nullptr, nullptr);
    clockNow += 20000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tBgA, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 0u && hw.mmio == perf.levels[0].key);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBgA, &tIdle, nullptr, nullptr);

    // Thermal cap still governs REALTIME threads strictly when rising from OPP 0.
    schedState.sched[0].maxLevel = 4;
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tRt, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 4u && hw.mmio == perf.levels[4].key);
    schedState.sched[0].maxLevel = maxOpp;
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tRt, &tIdle, nullptr, nullptr);

    // 2. UI / ABOVEUI thread wakes at 384 MHz -> immediately gets interactiveOpp without needing 3 handoffs.
    clockNow += 20000;
    uiLoad = {clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tUi, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == interactiveOpp && hw.mmio == perf.levels[interactiveOpp].key);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tUi, &tIdle, nullptr, nullptr);
    clockNow += 20000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tBgA, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 0u && hw.mmio == perf.levels[0].key);
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBgA, &tAboveUi, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == interactiveOpp && hw.mmio == perf.levels[interactiveOpp].key);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tAboveUi, &tIdle, nullptr, nullptr);

    // 3. BACKGROUND / UTILITY thread handoffs must NEVER trigger interactive burst floor.
    clockNow += 30000;
    bgLoadA = {clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    bgLoadB = {clockNow - 50000, governor::kUtilOne / 64, governor::kUtilOne / 64, 0, 0};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tIdle, &tBgA, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel == 0u);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBgA, &tUtB, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tUtB, &tBgA, nullptr, nullptr);
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tBgA, &tUtB, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == 0u);
    CHECK(schedState.sched[0].nextLevel == 0u && hw.mmio == perf.levels[0].key);

    // 4. Mid-quantum promotion to REALTIME via QUANTUM_EXPIRY immediately ramps to maxOpp.
    perfcontrol_thread_data tPromoted{PERFCONTROL_CLASS_REALTIME, &bgLoadB};
    clockNow += 10000;
    installed.state_update(QUANTUM_EXPIRY, 0, clockNow, 0, &tPromoted, nullptr);
    CHECK(schedState.sched[0].nextLevel == maxOpp && hw.mmio == perf.levels[maxOpp].key);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &tPromoted, &tIdle, nullptr, nullptr);

    // 5. Low-OPP PELT trap escape (fiEst == 0 so ONLY wallKhz ramp can lift out of 384 MHz)
    //    and fiEst preservation under frequency saturation at 384 MHz.
    governor::Tracker tr{};
    tr.halfLife = 32000;
    tr.base = 1000;
    uint64_t t = 100000;

    // 5a. Default thread with fiEst == 0, wall = 86% (squarely in [85%, 90%) -> below kBoostPermille):
    //     without the low-OPP ramp, 384 * 0.86 / 0.80 = 412 MHz; with it, jumps to >= maxKhz/2.
    governor::ThreadLoad defSat{t, governor::kUtilOne * 86 / 100, governor::kUtilOne / 16, 0, 0};
    tr.contextSwitch(0, t, nullptr, &defSat, minKhz, maxKhz, governor::SchedClass::Default);
    const uint32_t defSlotWall = governor::slotUtil(tr.cores[0].slot);
    CHECK(defSlotWall * 1000u >= 850u * governor::kSlotOne && defSlotWall * 1000u < 900u * governor::kSlotOne);
    const uint32_t defEscaped = tr.liveKhz(0, t + 500, minKhz, maxKhz);
    CHECK(defEscaped >= maxKhz / 2 && defEscaped < maxKhz);

    // 5b. Interactive thread with fiEst == 0, wall = 82% (squarely in [80%, 85%)):
    //     escapes 384 MHz immediately at kTargetPermille (80%) to >= maxKhz/2.
    governor::ThreadLoad uiSat{t, governor::kUtilOne * 82 / 100, governor::kUtilOne / 16, 0, 0};
    tr.contextSwitch(2, t, nullptr, &uiSat, minKhz, maxKhz, governor::SchedClass::Interactive);
    const uint32_t uiSlotWall = governor::slotUtil(tr.cores[2].slot);
    CHECK(uiSlotWall * 1000u >= 800u * governor::kSlotOne && uiSlotWall * 1000u < 850u * governor::kSlotOne);
    const uint32_t uiEscaped = tr.liveKhz(2, t + 500, minKhz, maxKhz);
    CHECK(uiEscaped >= maxKhz / 2 && uiEscaped < maxKhz);

    // 5c. BACKGROUND thread with fiEst == 0, wall = 86% (squarely in [85%, 90%)):
    //     must NOT trigger the low-OPP ramp jump (stays around 384 * 0.86 / 0.80 < maxKhz/2).
    governor::ThreadLoad bgSat{t, governor::kUtilOne * 86 / 100, governor::kUtilOne / 16, 0, 0};
    tr.contextSwitch(1, t, nullptr, &bgSat, minKhz, maxKhz, governor::SchedClass::Background);
    const uint32_t bgSlotWall = governor::slotUtil(tr.cores[1].slot);
    CHECK(bgSlotWall * 1000u >= 850u * governor::kSlotOne && bgSlotWall * 1000u < 900u * governor::kSlotOne);
    CHECK(tr.liveKhz(1, t + 500, minKhz, maxKhz) < maxKhz / 2);

    // 5d. Frequency-saturated thread with saved fiEst = 70% switching off after running at 384 MHz
    //     must preserve fiEst instead of eroding it toward scale = 384/3532 (10.9%).
    governor::ThreadLoad savedEst{t, governor::kUtilOne * 82 / 100, governor::kUtilOne / 10,
                                  governor::kUtilOne * 7 / 10, 0};
    tr.contextSwitch(3, t, nullptr, &savedEst, minKhz, maxKhz, governor::SchedClass::Default);
    const uint32_t fiEstBefore = savedEst.fiEst;
    tr.contextSwitch(3, t + 4000, &savedEst, nullptr, minKhz, maxKhz, governor::SchedClass::Idle);
    CHECK(savedEst.fiEst >= fiEstBefore);
}

}  // namespace registered_callbacks
