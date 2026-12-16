// SPDX-License-Identifier: BSD-2-Clause-Patent
// The thread-load snapshots advance only on real context switches.
governor::Tracker tracker;
// Shared by scheduler callbacks and the thermal work loop.
struct SchedState {
    scmi::Domain domains[2]{};
    scmi::FastChannel fcSet[2]{};
    int8_t coreDomain[governor::Tracker::kCores]{};
    uint64_t domainMask[2]{};
    uint32_t maxKhz[2]{};
    uint32_t curKhz[2]{};
    governor::SchedutilDomain sched[2]{};
    IOSimpleLock *fcLock[2]{};
    uint64_t levelChanges[2]{};
    uint64_t cswUpdates[2]{};
    uint64_t inputBoostDurationAbs = 0;
    uint64_t inputBoosts = 0;
    uint32_t callbackState = 0;  // bit 0 admits callbacks, the upper bits count users
    uint32_t fastSwitchReady = 0;
} schedState;
// Admission and counting share one atomic operation so stop cannot see zero
// between an entrant observing the open gate and acquiring its reference.
constexpr uint32_t kOpen = 1, kUser = 2;
struct CallbackScope {
    const bool admitted = (__atomic_fetch_add(&schedState.callbackState, kUser, __ATOMIC_ACQUIRE) & kOpen) != 0;
    ~CallbackScope() { __atomic_fetch_sub(&schedState.callbackState, kUser, __ATOMIC_RELEASE); }
    bool accepts(uint64_t timestamp) const {
        // XNU samples the event before it loads the function pointer. A saved
        // pointer invoked after restart still carries the previous run's time.
        return admitted && timestamp > tracker.base;
    }
};
// Serialises a domain's fast-channel writers (Linux sugov_update_shared's update_lock): the scheduler
// callbacks on its cores and the thermal poll. Allocated once and never freed.
struct FcGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
    explicit FcGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~FcGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    FcGuard(const FcGuard &) = delete;
    FcGuard &operator=(const FcGuard &) = delete;
};
// The scheduler keeps 64 bytes per thread for the controller (osfmk/arm/thread.h perfcontrol_state).
static_assert(sizeof(governor::ThreadLoad) <= 64, "perfcontrol state");
governor::ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread) {
    return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE ?
        static_cast<governor::ThreadLoad *>(thread->perfctl_state) : nullptr;
}
governor::SchedClass schedClassOf(struct perfcontrol_thread_data *thread) {
    if (!thread) return governor::SchedClass::Idle;
    switch (thread->perfctl_class) {
    case PERFCONTROL_CLASS_IDLE: return governor::SchedClass::Idle;
    case PERFCONTROL_CLASS_REALTIME: return governor::SchedClass::Realtime;
    case PERFCONTROL_CLASS_BACKGROUND:
    case PERFCONTROL_CLASS_UTILITY: return governor::SchedClass::Background;
    case PERFCONTROL_CLASS_UI:
    case PERFCONTROL_CLASS_ABOVEUI:
    case PERFCONTROL_CLASS_USER_INITIATED: return governor::SchedClass::Interactive;
    default: return governor::SchedClass::Default;
    }
}
void updateFrequency(perfcontrol_event event, uint32_t cpu, uint64_t timestamp,
                     governor::ThreadLoad *off, governor::ThreadLoad *on,
                     governor::SchedClass onClass) {
    const int8_t d = cpu < governor::Tracker::kCores ? schedState.coreDomain[cpu] : -1;
    const uint32_t curKhz = d >= 0 ? __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED) : 0;
    const uint32_t maxKhz = d >= 0 ? schedState.maxKhz[d] : 0;
    const bool quantum = event == QUANTUM_EXPIRY;
    // A quantum continues the same run. liveKhz() projects it from the last real switch.
    if (!quantum) tracker.contextSwitch(cpu, timestamp, off, on, curKhz, maxKhz, onClass);
    else tracker.updateClass(cpu, onClass);
    if (d < 0 || !schedState.domains[d].count ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2) return;
    auto &ds = schedState.sched[d];
    const uint64_t now = mach_absolute_time();
    if (!ds.shouldUpdate(now, true)) return;
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t thermalCapKhz =
        capIdx < schedState.domains[d].count ? schedState.domains[d].levels[capIdx].khz : maxKhz;
    const uint32_t reqKhz =
        tracker.domainDemandKhz(schedState.domainMask[d], timestamp, curKhz, maxKhz, thermalCapKhz, unsigned(d));
    unsigned target = scmi::slowestAtLeast(schedState.domains[d], reqKhz);
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    const uint32_t idleNow = !quantum ? tracker.idleCount(cpu) : 0u;
    if (!quantum && target < curTarget && ds.shouldHoldFreq(cpu, idleNow)) {
        target = curTarget;
    }
    target = ds.clampLevel(target);
    if (!quantum && target == curTarget) {
        ds.recordIdle(cpu, idleNow);
    }
    const bool rising = target > curTarget;
    if (target == curTarget || (quantum && !rising) || !ds.shouldUpdate(now, rising)) return;
    auto commit = [&] {
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2 ||
            !schedState.fcSet[d].ready()) return;
        const auto request = quantum ? governor::FastRequest::RiseOnly : governor::FastRequest::Demand;
        const int appliedTarget = ds.commitFast(schedState.fcSet[d], schedState.domains[d], target,
                                                mach_absolute_time, request);
        if (appliedTarget >= 0) {
            if (!quantum) ds.recordIdle(cpu, idleNow);
            __atomic_store_n(&schedState.curKhz[d], schedState.domains[d].levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            if (!quantum) __atomic_fetch_add(&schedState.cswUpdates[d], 1u, __ATOMIC_RELAXED);
        }
    };
    if (quantum) {
        // XNU thread_quantum_expire runs at splsched. Never wait on another domain writer here.
        if (!IOSimpleLockTryLock(schedState.fcLock[d])) return;
        commit();
        IOSimpleLockUnlock(schedState.fcLock[d]);
    } else {
        FcGuard guard(schedState.fcLock[d]);
        commit();
    }
}
void contextSwitch(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                   struct perfcontrol_thread_data *offcore, struct perfcontrol_thread_data *oncore,
                   struct perfcontrol_cpu_counters *, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    updateFrequency(event, cpu, timestamp, threadLoad(offcore), threadLoad(oncore), schedClassOf(oncore));
}
void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    if (event == QUANTUM_EXPIRY && threadLoad(thread))
        updateFrequency(event, cpu, timestamp, nullptr, nullptr, schedClassOf(thread));
}
void boostInputNow() {
    CallbackScope scope;
    if (!scope.admitted ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2) return;
    const uint64_t duration = __atomic_load_n(&schedState.inputBoostDurationAbs, __ATOMIC_RELAXED);
    if (!duration) return;
    const uint64_t now = mach_absolute_time();
    tracker.boostInput(now, duration);
    __atomic_fetch_add(&schedState.inputBoosts, 1u, __ATOMIC_RELAXED);
    for (unsigned d = 0; d < 2; ++d) {
        const auto &dom = schedState.domains[d];
        if (!dom.count || !schedState.fcSet[d].ready() || !schedState.fcLock[d]) continue;
        // Do not wake a completely idle domain (e.g., Prime in cl5) with an immediate FastChannel
        // jump; the next context switch onto that domain picks up the recorded input boost window.
        if (!tracker.domainActive(schedState.domainMask[d])) continue;
        auto &ds = schedState.sched[d];
        const unsigned target = ds.clampLevel(scmi::slowestAtLeast(dom, governor::inputBoostTargetKhz(d)));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(now, true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2 ||
            !schedState.fcSet[d].ready()) return;
        const int appliedTarget = ds.commitFast(schedState.fcSet[d], dom, target,
                                                mach_absolute_time, governor::FastRequest::RiseOnly);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], dom.levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        }
    }
}
struct sched_perfcontrol_callbacks callbacks;

void registerPerfcontrol() {
    callbacks = {};
    callbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
    callbacks.csw = contextSwitch;
    callbacks.state_update = stateUpdate;
    __atomic_fetch_or(&schedState.callbackState, kOpen, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(&callbacks, sizeof(governor::ThreadLoad));
}

void unregisterPerfcontrol() {
    __atomic_fetch_and(&schedState.callbackState, ~kOpen, __ATOMIC_ACQ_REL);
    sched_perfcontrol_register_callbacks(nullptr, 0);
    // XNU dispatches at splsched. Cross the IRQ-masked pointer load and return
    // on CPUs accepting IPIs. A secondary can schedule before its first IPI
    // (kern/startup.c, processor_start_thread), so also drain admitted users.
    cpu_broadcast_xcall_simple(FALSE, [](void *) {}, nullptr);
    while (__atomic_load_n(&schedState.callbackState, __ATOMIC_ACQUIRE) != 0)
        IOSleep(1);
}
