// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-level driver for the ConvenientPower CPS8601 inductive pen charger on OPD2413 (erhai).
// One kernel thread owns the CPS8601 state machine (PenChargerSession.h), the 100 kHz software
// I2C bus (TimedI2c.h on GPIO 70/71), the four TLMM control outputs (sleep/scan/sw_en/off_state),
// and the falling-edge TLMM summary interrupt (Sm8750TlmmIrq.h on GPIO 172, never PDC wake).
// The PMIC hboost rail (0x8011 / 0x10007) is requested through ErhaiPower (PenLink.h).
// Hardware reference: linux-sm8750 drivers/power/supply/cps8601.c, arch/arm64/boot/dts/qcom/sm8750-erhai.dts,
// drivers/pinctrl/qcom/pinctrl-sm8750.c, and stock OPD2413 oplus_wireless_pen.ko.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <Sm8750TlmmIrq.h>
#include "PenLink.h"
#include "TimedI2c.h"
#include "PenChargerSession.h"
#include "ErhaiPenChargerBoard.h"

namespace erhaipencharger {
namespace {

// TLMM CTL (pinctrl-sm8750.c PINGROUP): pull 1:0, function 5:2, drive strength 8:6,
// output enable 9, eGPIO present 11, eGPIO apps enable 12. IO: input bit 0, output bit 1.
constexpr uint32_t kCtlPullUp = 3u, kCtlFunction = 0xfu << 2, kCtlConfig = 0x3ffu, kCtlOutputEnable = 1u << 9,
                   kCtlEgpioPresent = 1u << 11, kCtlEgpioEnable = 1u << 12;
constexpr uint32_t kIoOutHigh = 1u << 1;

// Software I2C and thread wait bounds matched to ErhaiPump.cpp and Sm8750Irq.h.
constexpr uint32_t kStretchNs = 1000000u;     // ErhaiPump.cpp kStretchNs: 1 ms SCL clock-stretch cap
constexpr uint32_t kSleepAckUs = 5000000u;    // ErhaiPump.cpp kSleepAckUs: 5 s sleep-notification budget
constexpr uint32_t kTelemetryMs = 1000u;      // ErhaiPump.cpp kTelemetryMs: 1 Hz IORegistry publish cap
constexpr uint32_t kIdleWaitMs = 60000u;      // Sm8750Irq.h wakeLogMs / ErhaiPump.cpp kIdleWaitMs: 60 s bounded idle
constexpr uint32_t kBusSettleUs = 10u;        // ErhaiPump.cpp Bus::take IODelay(10): pull-up rise settle

uint64_t uptimeMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t ticks(uint64_t ns)
{
    uint64_t t = 0;
    nanoseconds_to_absolutetime(ns, &t);
    return t;
}

// Each UM10204 minimum gets two ticks extra for truncation and counter-read lag (ErhaiPump.cpp timing()).
erhaipump::I2cTiming timing(const uint32_t (&ns)[8])
{
    uint64_t t[8];
    for (unsigned i = 0; i < 8; ++i) t[i] = ticks(ns[i]) + 2;
    return {t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], ticks(kStretchNs)};
}

struct Gpio {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    unsigned number = 0;
    uint32_t ctl = 0, io = 0;
    bool taken = false;

    bool open(unsigned n)
    {
        if (map) return true;
        IODeviceMemory *memory =
            IODeviceMemory::withRange(kTlmm + uint64_t(n) * sm8750irq::tlmm::kStride, sm8750irq::tlmm::kStride);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        number = n;
        return true;
    }

    void snapshot()
    {
        ctl = regs[0];
        io = regs[1];
    }

    // eGPIO bits as found: bit 0 present (TLMM bit 11), bit 1 apps enable (TLMM bit 12).
    // eGPIO-capable board pins boot at POR 0x801 (present=1, apps enable=0); APSS claims them by
    // setting kCtlEgpioEnable, matching Linux pinctrl-msm.c (msm_pinmux_set_mux), ErhaiPump and Nt36536.
    unsigned egpio() const { return (ctl >> 11) & 3u; }
    bool high() const { return (regs[1] & 1u) != 0; }

    void write(unsigned word, uint32_t value)
    {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }

    void takeOutput()
    {
        // Pre-drive low before enabling output so no glitch reaches sw_en or sleep (pinctrl-sm8750.c).
        write(1, 0);
        const uint32_t outCtl =
            (ctl & ~kCtlConfig) | kCtlOutputEnable | ((ctl & kCtlEgpioPresent) ? kCtlEgpioEnable : 0u);
        write(0, outCtl);
        taken = true;
    }

    void set(bool highLevel)
    {
        if (taken) write(1, highLevel ? kIoOutHigh : 0u);
    }

    void restore()
    {
        if (!taken) return;
        write(1, io & kIoOutHigh);
        write(0, ctl);
        taken = false;
    }

    void close()
    {
        OSSafeReleaseNULL(map);
        regs = nullptr;
        taken = false;
    }
};

uint32_t released(uint32_t ctl)
{
    ctl = (ctl & ~(kCtlFunction | kCtlOutputEnable | 3u)) | kCtlPullUp;
    return (ctl & kCtlEgpioPresent) ? (ctl | kCtlEgpioEnable) : ctl;
}

// Open-drain software I2C master on GPIO 70/71 (i2c_hub_3, 100 kHz Standard Mode per sm8750-erhai.dts).
// CPS8601 uses 16-bit big-endian register addresses with one data byte per transfer (cps8601.c:430-457).
struct Bus {
    Gpio sda, scl;
    erhaipump::TimedI2c io;
    uint32_t sdaFree = 0, sclFree = 0;
    bool taken = false;
    unsigned idle = 0;
    uint32_t errors = 0;
    int last = 0;

    bool map(const unsigned pins[2]) { return sda.open(pins[0]) && scl.open(pins[1]); }

    void snapshot()
    {
        sda.snapshot();
        scl.snapshot();
    }

    void take(const erhaipump::I2cTiming &t)
    {
        sdaFree = released(sda.ctl);
        sclFree = released(scl.ctl);
        sda.write(0, sdaFree);
        sda.write(1, 0);
        scl.write(0, sclFree);
        scl.write(1, 0);
        taken = true;
        io.configure({this,
            [](void *ctx, bool release) {
                auto *b = static_cast<Bus *>(ctx);
                b->sda.write(0, release ? b->sdaFree : b->sdaFree | kCtlOutputEnable);
            },
            [](void *ctx, bool release) {
                auto *b = static_cast<Bus *>(ctx);
                b->scl.write(0, release ? b->sclFree : b->sclFree | kCtlOutputEnable);
            },
            [](void *ctx) { return static_cast<Bus *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<Bus *>(ctx)->scl.high(); },
            [](void *) { return mach_absolute_time(); }}, t);
        // ErhaiPump.cpp Bus::take: wait for the pull-ups to raise the released lines.
        IODelay(kBusSettleUs);
        idle = (sda.high() ? 1u : 0u) | (scl.high() ? 2u : 0u);
    }

    void give()
    {
        if (!taken) return;
        Gpio *const pins[2] = {&sda, &scl};
        const uint32_t free[2] = {sdaFree, sclFree};
        for (unsigned i = 0; i < 2; ++i) {
            pins[i]->write(0, free[i]);
            pins[i]->write(1, pins[i]->io & kIoOutHigh);
            pins[i]->write(0, pins[i]->ctl);
        }
        taken = false;
    }

    void close()
    {
        give();
        sda.close();
        scl.close();
    }

    int count(int result)
    {
        last = result;
        if (result) ++errors;
        return result;
    }

    int read8(uint8_t address, uint16_t reg, uint8_t *val)
    {
        const uint8_t addr[2] = {uint8_t(reg >> 8), uint8_t(reg)};
        return count(io.writeRead(address, addr, sizeof addr, val, 1));
    }

    int write8(uint8_t address, uint16_t reg, uint8_t val)
    {
        const uint8_t tx[3] = {uint8_t(reg >> 8), uint8_t(reg), val};
        return count(io.write(address, tx, sizeof tx));
    }
};

struct Props {
    OSDictionary *dict = OSDictionary::withCapacity(32);
    ~Props() { OSSafeReleaseNULL(dict); }
    void num(const char *key, uint64_t value, unsigned bits = 32)
    {
        OSNumber *n = OSNumber::withNumber(value, bits);
        if (dict && n) dict->setObject(key, n);
        OSSafeReleaseNULL(n);
    }
    void text(const char *key, const char *value)
    {
        OSString *s = OSString::withCString(value);
        if (dict && s) dict->setObject(key, s);
        OSSafeReleaseNULL(s);
    }
    void flag(const char *key, bool value)
    {
        if (dict) dict->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);
    }
    void put(const char *key, Props &child)
    {
        if (dict && child.dict) dict->setObject(key, child.dict);
    }
    void publish(IOService *service, const char *key)
    {
        if (dict) service->setProperty(key, dict);
    }
};

struct Telemetry {
    Status status{};
    bool irqLive = false;
    uint32_t i2cErrors = 0;
    int32_t i2cLast = 0;

    bool operator==(const Telemetry &o) const
    {
        return status == o.status && irqLive == o.irqLive && i2cErrors == o.i2cErrors && i2cLast == o.i2cLast;
    }
    bool operator!=(const Telemetry &o) const { return !(*this == o); }
};

}  // namespace
}  // namespace erhaipencharger

using namespace erhaipencharger;

class ErhaiPenCharger : public IOService {
    OSDeclareDefaultStructors(ErhaiPenCharger)
    // Worker-thread state.
    Bus bus;
    Gpio sleepGpio, scanGpio, swEnGpio, offStateGpio, irqGpio;
    sm8750tlmm::Pin irqPin{};
    sm8750irq::Waiter own{};
    volatile uint32_t *word = nullptr;
    Session *session = nullptr;
    bool hardwareOk = false;
    bool irqAttached = false;
    Telemetry published{};
    uint64_t publishedAt = 0;
    bool hasPublished = false;
    bool publishPending = false;

    // Shared handoff state under lock.
    IOLock *lock = nullptr;
    bool quit = false, finished = false, threadStarted = false;
    bool wantSleep = false, wantResume = false;
    void *sleepRef = nullptr;
    IONotifier *sleepNotifier = nullptr;

    static void entry(void *self, wait_result_t) { static_cast<ErhaiPenCharger *>(self)->run(); }
    static void wakeEntry(void *self);
    static IOReturn sleepEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    void kick() { sm8750irq::kick(__atomic_load_n(&word, __ATOMIC_ACQUIRE)); }
    void run();
    void setUp();
    void tearDown();
    void publishTelemetry(const Telemetry &t);
    void telemetry(uint64_t now);
    void ackSleepIfReady();
    void sleepUntil(uint32_t seen, uint64_t deadline);
    Hardware hardware();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
};
OSDefineMetaClassAndStructors(ErhaiPenCharger, IOService)

Hardware ErhaiPenCharger::hardware()
{
    return {this,
        [](void *ctx, uint16_t reg, uint8_t *val) {
            return static_cast<ErhaiPenCharger *>(ctx)->bus.read8(kI2cAddress, reg, val);
        },
        [](void *ctx, uint16_t reg, uint8_t val) {
            return static_cast<ErhaiPenCharger *>(ctx)->bus.write8(kI2cAddress, reg, val);
        },
        [](void *ctx, bool high) { static_cast<ErhaiPenCharger *>(ctx)->sleepGpio.set(high); },
        [](void *ctx, bool high) { static_cast<ErhaiPenCharger *>(ctx)->scanGpio.set(high); },
        [](void *ctx, bool high) { static_cast<ErhaiPenCharger *>(ctx)->swEnGpio.set(high); },
        [](void *ctx, bool high) { static_cast<ErhaiPenCharger *>(ctx)->offStateGpio.set(high); },
        [](void *ctx, bool clearLatch) {
            auto *self = static_cast<ErhaiPenCharger *>(ctx);
            if (!self->irqAttached) return;
            if (clearLatch) self->irqPin.clear();
            self->irqPin.arm();
        },
        [](void *ctx) {
            auto *self = static_cast<ErhaiPenCharger *>(ctx);
            if (self->irqAttached) self->irqPin.mask();
        },
        [](void *, uint8_t code) { return erhai_power_pen_hboost_request(code); }};
}

void ErhaiPenCharger::wakeEntry(void *target)
{
    static_cast<ErhaiPenCharger *>(target)->kick();
}

IOReturn ErhaiPenCharger::sleepEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t)
{
    auto *self = static_cast<ErhaiPenCharger *>(target);
    auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
    switch (type) {
    case kIOMessageSystemWillSleep: {
        void *stale = nullptr;
        IOLockLock(self->lock);
        self->wantSleep = true;
        self->wantResume = false;
        if (note && note->powerRef) {
            stale = self->sleepRef;
            self->sleepRef = note->powerRef;
            note->returnValue = kSleepAckUs;
        }
        IOLockUnlock(self->lock);
        if (stale) acknowledgeSleepWakeNotification(stale);
        self->kick();
        break;
    }
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemWillPowerOn:
    case kIOMessageSystemHasPoweredOn: {
        void *stale = nullptr;
        IOLockLock(self->lock);
        self->wantSleep = false;
        self->wantResume = true;
        stale = self->sleepRef;
        self->sleepRef = nullptr;
        IOLockUnlock(self->lock);
        if (stale) acknowledgeSleepWakeNotification(stale);
        self->kick();
        break;
    }
    default:
        // Never veto kIOMessageCanSystemSleep; return immediately so idle sleep proceeds.
        break;
    }
    return kIOReturnSuccess;
}

void ErhaiPenCharger::setUp()
{
    Props probe, i2cProp, irqProp, gpioProp;
    bool busOk = false;
    if (bus.map(kI2cPins)) {
        bus.snapshot();
        i2cProp.num("sda-gpio", bus.sda.number);
        i2cProp.num("scl-gpio", bus.scl.number);
        i2cProp.num("sda-ctl", bus.sda.ctl);
        i2cProp.num("scl-ctl", bus.scl.ctl);
        i2cProp.num("sda-egpio", bus.sda.egpio());
        i2cProp.num("scl-egpio", bus.scl.egpio());
        // i2c_hub_3 has no clock-frequency override in sm8750-erhai.dts -> 100 kHz standard mode.
        bus.take(timing(erhaipump::kStandardModeNs));
        i2cProp.num("idle-lines", bus.idle);
        busOk = true;
    } else {
        i2cProp.text("refused", "TLMM page does not map");
    }

    struct OutSpec {
        const char *name;
        unsigned pin;
        Gpio *gpio;
    };
    const OutSpec outs[4] = {
        {"sleep", kSleepGpio, &sleepGpio},
        {"scan", kScanGpio, &scanGpio},
        {"sw-en", kSwEnGpio, &swEnGpio},
        {"off-state", kOffStateGpio, &offStateGpio},
    };
    bool gpiosOk = true;
    for (unsigned i = 0; i < 4; ++i) {
        Props one;
        one.num("gpio", outs[i].pin);
        if (!outs[i].gpio->open(outs[i].pin)) {
            one.text("refused", "TLMM page does not map");
            gpiosOk = false;
        } else {
            outs[i].gpio->snapshot();
            one.num("ctl-found", outs[i].gpio->ctl);
            one.num("egpio", outs[i].gpio->egpio());
        }
        gpioProp.put(outs[i].name, one);
    }
    if (gpiosOk) {
        for (unsigned i = 0; i < 4; ++i) outs[i].gpio->takeOutput();
    }

    if (irqGpio.open(kIrqGpio)) {
        irqGpio.snapshot();
        irqProp.num("gpio", kIrqGpio);
        irqProp.num("ctl-found", irqGpio.ctl);
        irqProp.num("egpio", irqGpio.egpio());
        // Claim APSS TLMM ownership when eGPIO-capable so summary interrupts route to APSS.
        const uint32_t irqCtl =
            (irqGpio.ctl & ~kCtlConfig) | kCtlPullUp | ((irqGpio.ctl & kCtlEgpioPresent) ? kCtlEgpioEnable : 0u);
        irqGpio.write(0, irqCtl);
        irqGpio.taken = true;
        char why[160] = {};
        // Falling-edge summary IRQ only, wakeupEnable = false so stylus attach never wakes s2idle.
        irqAttached = irqPin.open("ErhaiPenCharger", kIrqGpio, reinterpret_cast<uintptr_t>(irqGpio.regs),
                                  sm8750irq::tlmm::Trigger::falling, why, sizeof why, false);
        if (irqAttached) __atomic_store_n(&word, &irqPin.s->gen[irqPin.slot], __ATOMIC_RELEASE);
        else irqProp.text("why", why);
    } else {
        irqProp.text("refused", "TLMM page does not map");
    }
    irqProp.flag("attached", irqAttached);

    if (busOk && gpiosOk && irqAttached) {
        session = new Session(hardware(), kBoardConfig);
        hardwareOk = session != nullptr;
    }

    probe.put("i2c", i2cProp);
    probe.put("gpios", gpioProp);
    probe.put("irq", irqProp);
    probe.flag("ready", hardwareOk);
    probe.publish(this, "PenChargerProbe");
    IOLog("ErhaiPenCharger: %s (i2c %s, gpios %s, irq %s)\n", hardwareOk ? "hardware ready" : "unavailable",
          busOk ? "ok" : "failed", gpiosOk ? "ok" : "failed", irqAttached ? "attached" : "failed");
}

void ErhaiPenCharger::publishTelemetry(const Telemetry &t)
{
    Props p;
    const Status &s = t.status;
    p.text("Phase", phaseName(s.phase));
    p.flag("Ready", s.ready);
    p.flag("Attached", s.attached);
    p.flag("Charging", s.charging);
    p.flag("Full", s.full);
    p.flag("Mislocated", s.mislocated);
    p.text("StopReason", stopReasonName(s.stopReason));
    p.num("FirmwareVersion", s.fwVersion);
    p.num("CalibrationTimes", s.caliTimes);
    if (s.penSoc >= 0) p.num("PenSOC", uint64_t(s.penSoc));
    if (s.bleMac != 0) {
        char mac[18];
        formatBleMac(s.bleMac, mac);
        p.text("BleMacAddress", mac);
    }
    p.num("HboostCode", s.hboostCode);
    p.num("HboostMV", erhaipower::hboostMvFromCode(s.hboostCode));
    p.num("TxVoltageMV", s.txVoltageMv);
    p.num("TxCurrentMA", s.txCurrentMa);
    p.num("PingCount", s.pingCount);
    p.num("PingWidth", s.pingWidth);
    p.num("EptCode", s.eptCode);
    p.num("HboostErrors", s.hboostErrors);
    p.num("MislocatedCount", s.mislocatedCount);
    p.num("IrqCount", s.irqCount, 64);
    p.flag("IrqLive", t.irqLive);
    p.num("InitRetries", s.initRetries);
    p.num("LastError", s.lastError);
    p.num("I2CErrors", t.i2cErrors);
    p.num("I2CLast", uint64_t(int64_t(t.i2cLast)), 64);
    p.publish(this, "PenCharger");
}

void ErhaiPenCharger::telemetry(uint64_t now)
{
    if (!session) return;
    Telemetry t{};
    t.status = session->status();
    t.irqLive = irqPin.live();
    t.i2cErrors = bus.errors;
    t.i2cLast = bus.last;
    const bool attachChanged = !hasPublished || t.status.attached != published.status.attached;
    publishPending = !hasPublished || t != published;
    if (!publishPending || (!attachChanged && hasPublished && now < publishedAt + kTelemetryMs)) return;
    publishTelemetry(t);
    published = t;
    publishedAt = now;
    hasPublished = true;
    publishPending = false;
    if (attachChanged) messageClients(kIOMessageServicePropertyChange, const_cast<char *>("PenCharger"));
}

void ErhaiPenCharger::ackSleepIfReady()
{
    if (!session || !session->sleepAckReady()) return;
    void *ref = nullptr;
    IOLockLock(lock);
    ref = sleepRef;
    sleepRef = nullptr;
    IOLockUnlock(lock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

// Bounded sleep until wakeup word moves past `seen` or `deadline` (0: 60 s idle window, ErhaiPump.cpp).
void ErhaiPenCharger::sleepUntil(uint32_t seen, uint64_t deadline)
{
    volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
    event_t event = reinterpret_cast<event_t>(const_cast<uint32_t *>(w));
    if (sm8750irq::generation(w) != seen) return;
    if (deadline) {
        // Bounded state-machine deadline (cps8601.c wake/reset/hboost timeouts); no coalescing drift.
        assert_wait_deadline_with_leeway(event, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
    } else {
        const uint64_t now = mach_absolute_time();
        const uint64_t waitTicks = ticks(uint64_t(kIdleWaitMs) * 1000000ULL);
        // Idle wait capped by Sm8750Irq.h wakeLogMs (60 s) with 1/8 leeway for timer coalescing.
        assert_wait_deadline_with_leeway(event, THREAD_UNINT,
                                         TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY,
                                         now + waitTicks, waitTicks / 8);
    }
    if (sm8750irq::generation(w) != seen) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

void ErhaiPenCharger::run()
{
    setUp();
    if (!hardwareOk) {
        tearDown();
        IOLockLock(lock);
        finished = true;
        IOLockWakeup(lock, &finished, false);
        IOLockUnlock(lock);
        return;
    }

    erhai_power_pen_attach(wakeEntry, this);
    sleepNotifier = registerSleepWakeInterest(sleepEntry, this);

    for (;;) {
        volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        const uint32_t seen = sm8750irq::generation(w);

        IOLockLock(lock);
        const bool leaving = quit;
        const bool doSleep = wantSleep;
        const bool doResume = wantResume;
        wantSleep = false;
        wantResume = false;
        IOLockUnlock(lock);
        if (leaving) break;

        erhaipower::PenHboostState hb = {};
        erhai_power_pen_hboost_state(&hb);

        if (doSleep) session->beginSuspend(uptimeMs(), hb);
        else if (doResume) session->resume();

        bool irqPending = false;
        if (session->status().phase == Phase::Running && irqPin.latched()) {
            irqPin.clear();
            irqPin.arm();
            irqPending = true;
        }

        const uint32_t nextMs = session->step(uptimeMs(), hb, irqPending);

        ackSleepIfReady();
        telemetry(uptimeMs());

        if (nextMs == 0) continue;

        uint64_t deadline = 0;
        const uint64_t nowAbs = mach_absolute_time();
        const uint64_t nowMs = uptimeMs();
        auto sooner = [&](uint64_t targetAbs) {
            if (!deadline || targetAbs < deadline) deadline = targetAbs;
        };
        if (nextMs != Session::kIdle) sooner(nowAbs + ticks(uint64_t(nextMs) * 1000000ULL));
        if (publishPending) {
            const uint64_t dueMs = publishedAt + kTelemetryMs;
            sooner(nowAbs + ticks((dueMs > nowMs ? dueMs - nowMs : 0ULL) * 1000000ULL));
        }
        sleepUntil(seen, deadline);
    }

    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    tearDown();
    void *ref = nullptr;
    IOLockLock(lock);
    ref = sleepRef;
    sleepRef = nullptr;
    finished = true;
    IOLockWakeup(lock, &finished, false);
    IOLockUnlock(lock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

void ErhaiPenCharger::tearDown()
{
    if (session) {
        erhaipower::PenHboostState hb = {};
        erhai_power_pen_hboost_state(&hb);
        const uint64_t startMs = uptimeMs();
        session->beginSuspend(startMs, hb);
        // Two cps8601.c:276 kHboostTimeoutMs (512 ms) windows: drain any serialized in-flight request + code=0.
        const uint64_t unloadBudgetMs = 2ULL * kHboostTimeoutMs;
        const uint64_t limitAbs = mach_absolute_time() + ticks(unloadBudgetMs * 1000000ULL);
        while (!session->sleepAckReady()) {
            volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
            const uint32_t seen = sm8750irq::generation(w);
            erhai_power_pen_hboost_state(&hb);
            const uint32_t nextMs = session->step(uptimeMs(), hb, false);
            if (session->sleepAckReady()) break;
            const uint64_t nowAbs = mach_absolute_time();
            if (nowAbs >= limitAbs) {
                (void)session->step(startMs + unloadBudgetMs, hb, false);
                break;
            }
            const uint64_t targetAbs =
                nextMs != Session::kIdle ? nowAbs + ticks(uint64_t(nextMs) * 1000000ULL) : limitAbs;
            sleepUntil(seen, targetAbs < limitAbs ? targetAbs : limitAbs);
        }
    }
    erhai_power_pen_detach();
    if (irqAttached) irqPin.mask();
    irqPin.ok = false;

    // Release control lines in safe order: sw_en low first (cps8601.c:340-343), then restore originals.
    swEnGpio.set(false);
    sleepGpio.set(false);
    scanGpio.set(false);
    offStateGpio.set(false);
    swEnGpio.restore();
    sleepGpio.restore();
    scanGpio.restore();
    offStateGpio.restore();
    swEnGpio.close();
    sleepGpio.close();
    scanGpio.close();
    offStateGpio.close();

    bus.close();
    if (irqGpio.taken) irqGpio.write(0, irqGpio.ctl);
    irqGpio.close();
}

bool ErhaiPenCharger::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    lock = IOLockAlloc();
    if (!lock) return false;
    word = &own.gen;
    thread_t thread = nullptr;
    if (kernel_thread_start(entry, this, &thread) != KERN_SUCCESS) return false;
    threadStarted = true;
    thread_set_thread_name(thread, "ErhaiPenCharger");
    thread_deallocate(thread);
    registerService();
    return true;
}

void ErhaiPenCharger::stop(IOService *provider)
{
    if (threadStarted) {
        IOLockLock(lock);
        quit = true;
        IOLockUnlock(lock);
        kick();
        IOLockLock(lock);
        while (!finished) IOLockSleep(lock, &finished, THREAD_UNINT);
        void *ref = sleepRef;
        sleepRef = nullptr;
        IOLockUnlock(lock);
        if (ref) acknowledgeSleepWakeNotification(ref);
        threadStarted = false;
    }
    IOService::stop(provider);
}

void ErhaiPenCharger::free()
{
    if (session) {
        delete session;
        session = nullptr;
    }
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    IOService::free();
}
