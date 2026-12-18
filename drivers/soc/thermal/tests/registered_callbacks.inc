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
    SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5,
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
        auto &domain = schedState.domains[0];
        domain = makeDomain(kPerfOpps);
        schedState.fcLock[0] = &lock;
        schedState.fcSet[0].chan = &mmio;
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

    // Idle domains immediately jump to per-domain input boost floors on touch/keyboard event.
    clockNow = 500000;
    boostInputNow();
    CHECK(hw.mmio == perf.levels[wantPerf].key && hw.mmio1 == prime.levels[wantPrime].key);
    CHECK(schedState.levelChanges[0] == 1 && schedState.levelChanges[1] == 1 && schedState.inputBoosts == 1);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow) == governor::kInputBoostFloorPrimeKhz);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[0], kPerfOpps[15], 0, 0) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.domainDemandKhz(1ULL << 6, clockNow, kPrimeOpps[0], kPrimeOpps[15], 0, 1) ==
          governor::kInputBoostFloorPrimeKhz);

    // Continuous drag extends the 200 ms deadline without issuing redundant MMIO writes.
    clockNow += 50000;
    boostInputNow();
    CHECK(schedState.levelChanges[0] == 1 && schedState.levelChanges[1] == 1 && schedState.inputBoosts == 2);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + 199999) == governor::kInputBoostFloorPerfKhz);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + 200000) == 0u);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow + 200000) == 0u);

    // Thermal ceiling strictly caps input boost.
    schedState.sched[0].maxLevel = 3;
    schedState.sched[0].nextLevel = 0;
    hw.mmio = 0;
    clockNow += 250000;
    boostInputNow();
    CHECK(hw.mmio == perf.levels[3].key);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[0], kPerfOpps[15], perf.levels[3].khz, 0) ==
          perf.levels[3].khz);
}

void testDropWithoutIdleAndBackgroundFloorExclusion()
{
    TestDomain hw;
    const auto &perf = schedState.domains[0];

    // 1. Dropping demand lowers OPP on a thread->thread switch without an intervening idle.
    const unsigned boostLevel = scmi::slowestAtLeast(perf, governor::kInputBoostFloorPerfKhz);
    schedState.inputBoostDurationAbs = 500;
    schedState.sched[0].downRateLimitAbs = 1000;
    governor::ThreadLoad bg1{100000, governor::kUtilOne / 16, governor::kUtilOne / 16, 0, 0};
    governor::ThreadLoad bg2{100000, governor::kUtilOne / 16, governor::kUtilOne / 16, 0, 0};
    perfcontrol_thread_data bgT{PERFCONTROL_CLASS_BACKGROUND, &bg1};
    perfcontrol_thread_data bg2T{PERFCONTROL_CLASS_BACKGROUND, &bg2};
    clockNow = 900000;
    boostInputNow();
    CHECK(schedState.sched[0].nextLevel == boostLevel);
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, nullptr, &bgT, nullptr, nullptr);
    clockNow += 1000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &bgT, &bg2T, nullptr, nullptr);
    CHECK(schedState.sched[0].nextLevel < boostLevel);
    CHECK(hw.mmio == perf.levels[schedState.sched[0].nextLevel].key);

    // 2. BACKGROUND and UTILITY handoffs/rapid wakes never build burst or request the 1.69 GHz interactive floor.
    governor::ThreadLoad bgA{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    governor::ThreadLoad bgB{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data bgAT{PERFCONTROL_CLASS_BACKGROUND, &bgA};
    perfcontrol_thread_data utilBT{PERFCONTROL_CLASS_UTILITY, &bgB};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
    clockNow += 500000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &bg2T, &idleT, nullptr, nullptr);
    clockNow += 200;  // rapid wake (< 1 ms)
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idleT, &bgAT, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &bgAT, &utilBT, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &utilBT, &bgAT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == 0u);
    CHECK((tracker.cores[0].burstSlot & 2047u) == 0u);

    // 3. NONUI, KERNEL, and REALTIME remain floor-eligible; switching to BACKGROUND/UTILITY drops the floor immediately.
    governor::ThreadLoad uiA{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    governor::ThreadLoad uiB{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    governor::ThreadLoad kernA{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    governor::ThreadLoad rtA{100000, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data uiAT{PERFCONTROL_CLASS_NONUI, &uiA};
    perfcontrol_thread_data uiBT{PERFCONTROL_CLASS_NONUI, &uiB};
    perfcontrol_thread_data kernT{PERFCONTROL_CLASS_KERNEL, &kernA};
    perfcontrol_thread_data rtT{PERFCONTROL_CLASS_REALTIME, &rtA};
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &bgAT, &uiAT, nullptr, nullptr);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &uiAT, &uiBT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == governor::kInteractiveFloorKhz);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &uiBT, &kernT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == governor::kInteractiveFloorKhz);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &kernT, &rtT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == governor::kInteractiveFloorKhz);
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &rtT, &utilBT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(0, clockNow) == 0u);

    // 4. Preempting a migrated high-util thread on a cold core must not dip below going idle,
    //    and demand must fall cleanly once the low-util preemptor switches out.
    clockNow += 500000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &utilBT, &idleT, nullptr, nullptr);
    clockNow += 500000;
    governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    governor::ThreadLoad lightA{clockNow, governor::kUtilOne / 16, governor::kUtilOne / 16, 0, 0};
    governor::ThreadLoad lightB{clockNow, governor::kUtilOne / 16, governor::kUtilOne / 16, 0, 0};
    perfcontrol_thread_data heavyT{PERFCONTROL_CLASS_NONUI, &heavy};
    perfcontrol_thread_data lightAT{PERFCONTROL_CLASS_BACKGROUND, &lightA};
    perfcontrol_thread_data lightBT{PERFCONTROL_CLASS_BACKGROUND, &lightB};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
    const uint32_t busyKhz =
        tracker.domainDemandKhz(1, clockNow, kPerfOpps[15], kPerfOpps[15], 0, 0);
    CHECK(busyKhz == kPerfOpps[15]);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &heavyT, &lightAT, nullptr, nullptr);
    CHECK((tracker.cores[0].slot & 2047u) >= governor::kSlotOne * 9 / 10);
    CHECK((tracker.cores[0].fiSlot & 2047u) >= governor::kSlotOne * 9 / 10);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[15], kPerfOpps[15], 0, 0) == kPerfOpps[15]);
    clockNow += 2000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &lightAT, &lightBT, nullptr, nullptr);
    CHECK((tracker.cores[0].slot & 2047u) < governor::kSlotOne / 2);
    CHECK(tracker.domainDemandKhz(1, clockNow, kPerfOpps[15], kPerfOpps[15], 0, 0) < kPerfOpps[15] / 2);
}

}  // namespace registered_callbacks
