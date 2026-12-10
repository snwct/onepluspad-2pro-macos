// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC GLINK client for the Qualcomm OPLUS battery manager, UCSI PPM, and USBC_PAN port notifications.
// The ADSP service owns the DSP, transport, and charger-domain discovery.
#include "PowerSource.h"
#include "ErhaiPowerBoard.h"
#include "Sm8750AdspContract.h"
#include "UsbcObservation.h"
#include "PortEvents.h"
#include "UsbcPan.h"
#include "ChargeModel.h"
#include "ChargeControls.h"
#include "PumpLink.h"
#include "PenLink.h"
#include "UsbcWake.h"
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>

namespace erhaipower {
constexpr uint32_t pdUp = 0x1fffffff;
constexpr unsigned slots = 32;
struct Frame {
    uint32_t epoch, pd, size;
    uint8_t bytes[SM8750_CONTRACT_REQUEST_MAX];
};
struct Runtime {
    IOService *service;
    Sm8750AdspChannel *channel;
    IOLock *lock;
    bool registered, up, wake;
    uint32_t epoch, head, count, dropped;
    Frame inbox[slots];
};
static Runtime runtime;
static bool portEvents;
static unsigned chargeLimit;
static bool inputSuspend;
static bool pdStop;
static bool refreshNow;
static uint64_t asleep;            // s2idle time; the charge model runs on awake time
static IOPMDriverAssertionID awake; // held while the AP supervises a charge
static uint64_t relinkAt, relinkMs; // UCSI quarantine recovery
static uint32_t relinks;
static IOLock *snapshotLock;
static Sm8750UsbcObservation observation;
static uint32_t observationGeneration;
static uint32_t observationPD;
// The charge pump driver's side (PumpLink.h). The wake-up is set without a lock, so the pump can attach before this
// driver starts; the rest is under runtime.lock.
struct PumpLinkState {
    void (*wake)(void *);
    void *ctx;
    uint32_t calls;                // wake calls in progress
    PumpStatus status;             // the session's last report: Facts::pump
    bool recheck;                  // a report changed or asked for a model run
    PumpFeed feed;                 // what the pump gets back
    uint64_t gaugeAt;              // when the oldest of the feed's gauge values was read
    PumpPower power;
};
static PumpLinkState pumpLink;
// The pen charger driver's side (PenLink.h). Wake callback uses lock-free atomics like pumpLink;
// bridge state lives under runtime.lock and is driven solely by worker().
struct PenLinkState {
    void (*wake)(void *);
    void *ctx;
    uint32_t calls;
    PenHboostBridge bridge;
};
static PenLinkState penLink;
static erhaipower::UsbcWakeSlot usbcWake;
static erhaipower::UsbcWakeTracker usbcWakeTracker;
// While a pump session is wanted or closing the battery manager is read this often: the session takes the gauge
// on its 250 ms tick (sc8547a's attach work) and counts a reading older than 1 s as failed.
constexpr uint64_t pumpPeriodMs = 250;

extern "C" void sm8750_usbc_observation(Sm8750UsbcObservation *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    if (!lock) return;
    uint32_t pd;
    if (sm8750_qrtr_charger_pd(&pd) != pdUp) return;
    IOLockLock(lock);
    if (runtime.up && pd == observationPD) *out = observation;
    IOLockUnlock(lock);
}

// Every field, so a change of any reaches the other side: a field added to ChargePump.h is added here too.
static void wakePump() {
    __atomic_add_fetch(&pumpLink.calls, 1, __ATOMIC_SEQ_CST);
    void (*wake)(void *) = __atomic_load_n(&pumpLink.wake, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&pumpLink.ctx, __ATOMIC_SEQ_CST);
    if (wake) wake(ctx);
    __atomic_sub_fetch(&pumpLink.calls, 1, __ATOMIC_SEQ_CST);
}
extern "C" bool erhai_power_pump_attach(void (*wake)(void *), void *ctx) {
    if (!wake || __atomic_load_n(&pumpLink.wake, __ATOMIC_SEQ_CST)) return false;
    __atomic_store_n(&pumpLink.ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&pumpLink.wake, wake, __ATOMIC_SEQ_CST);
    return true;
}
extern "C" void erhai_power_pump_detach(void) {
    __atomic_store_n(&pumpLink.wake, nullptr, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&pumpLink.calls, __ATOMIC_SEQ_CST)) IODelay(10);
}
static void wakePen() {
    __atomic_add_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
    void (*wake)(void *) = __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&penLink.ctx, __ATOMIC_SEQ_CST);
    if (wake) wake(ctx);
    __atomic_sub_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
}
extern "C" bool erhai_power_pen_attach(void (*wake)(void *), void *ctx) {
    if (!wake || __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST)) return false;
    __atomic_store_n(&penLink.ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&penLink.wake, wake, __ATOMIC_SEQ_CST);
    return true;
}
extern "C" void erhai_power_pen_detach(void) {
    __atomic_store_n(&penLink.wake, nullptr, __ATOMIC_SEQ_CST);
    // Drain any in-progress wake callback using the same 10 us spin as erhai_power_pump_detach (ErhaiPower.cpp).
    while (__atomic_load_n(&penLink.calls, __ATOMIC_SEQ_CST)) IODelay(10);
}
extern "C" bool sm8750_usbc_wake_attach(void (*wake)(void *), void *ctx) {
    return usbcWake.attach(wake, ctx);
}

static uint64_t uptimeMs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}
static void signal() {
    runtime.wake = true;
    IOLockWakeup(runtime.lock, &runtime.wake, true);
}
static void wakeWorker() {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    refreshNow = true;
    signal();
    IOLockUnlock(lock);
}
extern "C" void erhai_power_pump_sync(const PumpStatus *status, bool recheck, PumpFeed *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    out->gaugeAgeMs = UINT32_MAX;
    if (!lock) return;
    const uint64_t now = uptimeMs();
    IOLockLock(lock);
    // A changed report or the session's request runs the model at once (a refresh cycle, then a decision).
    if (recheck || *status != pumpLink.status) {
        pumpLink.recheck = true;
        signal();
    }
    pumpLink.status = *status;
    *out = pumpLink.feed;
    if (out->gaugeKnown)
        out->gaugeAgeMs = now - pumpLink.gaugeAt < UINT32_MAX ? uint32_t(now - pumpLink.gaugeAt) : UINT32_MAX;
    IOLockUnlock(lock);
}
extern "C" void erhai_power_pump_power(const PumpPower *power) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    pumpLink.power = *power;
    IOLockUnlock(lock);
}
extern "C" uint32_t erhai_power_pen_hboost_request(uint8_t code) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0;
    IOLockLock(lock);
    const uint32_t seq = penLink.bridge.submit(code);
    signal();
    IOLockUnlock(lock);
    return seq;
}
extern "C" void erhai_power_pen_hboost_state(PenHboostState *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    if (!lock) return;
    IOLockLock(lock);
    *out = penLink.bridge.snapshot();
    IOLockUnlock(lock);
}
static void link(void *, int up) {
    IOLockLock(runtime.lock);
    if (runtime.up != bool(up)) { runtime.up = up; ++runtime.epoch; }
    signal();
    IOLockUnlock(runtime.lock);
}
static void receive(void *, const uint8_t *bytes, uint32_t size) {
    if (!bytes || size < 12 || size > sizeof(Frame::bytes)) return;
    uint32_t owner = pbat_le32(bytes), generation;
    if ((owner != PBM_OWNER && owner != SM8750_CONTRACT_OWNER &&
         !(portEvents && owner == USBC_PAN_OWNER) && owner != kPenHboostOwner) ||
        sm8750_qrtr_charger_pd(&generation) != pdUp) return;
    IOLockLock(runtime.lock);
    if (runtime.up && runtime.count < slots) {
        Frame &f = runtime.inbox[(runtime.head + runtime.count++) % slots];
        f.epoch = runtime.epoch; f.pd = generation; f.size = size;
        memcpy(f.bytes, bytes, size);
    } else ++runtime.dropped;
    signal();
    IOLockUnlock(runtime.lock);
}

struct Session {
    uint32_t epoch, pd, completed, decided, decideAfter, setDone;
    // The slow fields are read once a minute; the last good value stands.
    bool cyclesKnown, authKnown;
    int32_t cycles, auth, hmac;
    bool ready, subscribe, awaitingSubscription, readingPdos, attemptedPdos, firstQuery;
    uint64_t deadline, refresh, slowRefresh, contractRefresh;
    uint64_t readAt[PbmFields];    // when each battery manager field was last answered
    PbmState battery;
    Sm8750ChargeContract contract;
    UsbcPanState port;
    ChargeModel model;
};
static Session session;
static bool usbDecided;            // the model has decided on the USB fields: its online stands for the source

static void flag(const char *key, bool value) {
    runtime.service->setProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse);
}
static void number(const char *key, uint64_t value, unsigned bits = 32) {
    runtime.service->setProperty(key, value, bits);
}
static void clearMeasurements();
static void connector(uint64_t now);
static Facts facts(uint64_t now);
static void reset(uint32_t epoch, uint32_t pd, bool ready) {
    ChargeModel model = session.model;
    // A new charger service generation cleared the firmware's own state; a
    // rebuilt channel only lost the replies in flight.
    if (pd != session.pd) model.firmwareReset();
    else model.transportReset();
    bzero(&session, sizeof(session));
    session.model = model;
    relinkAt = 0;
    session.epoch = epoch; session.pd = pd; session.ready = ready;
    erhai_battery_init(&session.battery);
    sm8750_contract_init(&session.contract);
    sm8750_contract_allow_firmware_pdos(&session.contract, 1);
    sm8750_contract_link(&session.contract, ready);
    session.contract.connector = ERHAI_UCSI_CONNECTOR;
    session.port.enable = ready && portEvents;
    ++observationGeneration;
    session.subscribe = ready; session.firstQuery = true;
    flag("ChargerServiceReady", ready);
    flag("TelemetryValid", false);
    flag("ConnectorStatusKnown", false); flag("AdapterContractKnown", false);
    number("ChannelGeneration", epoch); number("ChargerGeneration", pd);
    number("BatteryFieldsValid", 0, 64);
    clearMeasurements(); connector(uptimeMs());
    flag("FirstQueryQueued", false); flag("FirstScalarReply", false);
    runtime.service->removeProperty("LastValidSampleUptimeMS");
    invalidate();
    IOLockLock(runtime.lock);
    const bool penChanged = penLink.bridge.onReset(pd, ready);
    IOLockUnlock(runtime.lock);
    if (penChanged) wakePen();
}
static void field(const char *name, int f, bool isSigned = false) {
    const PbmState &b = session.battery;
    if (!pagani_bm_has(&b, f)) { runtime.service->removeProperty(name); return; }
    if (isSigned) number(name, (uint64_t)(int64_t)b.value[f], 64);
    else number(name, (uint32_t)b.value[f]);
}
static const struct { const char *name; int id; bool signedValue; } measurements[] = {
    {"PackCapacityHundredthPercent", PbmCapacity, false},
    {"PackVoltageUV", PbmVoltage, false},
    {"PackDischargeCurrentUA", PbmCurrent, true},
    {"PackChargeCounterUAH", PbmChargeCounter, false},
    {"PackTemperatureCentiC", PbmTemperature, true},
    {"BatteryStatus", PbmStatus, false},
    {"BatteryHealth", PbmHealth, false},
    {"ChargeType", PbmChargeType, false},
    {"ChargingEnabled", PbmChargeEnable, false},
    {"ExternalOnline", PbmUsbOnline, false},
    {"VBUSMicrovolts", PbmUsbVoltage, false},
    {"IBUSMicroamps", PbmUsbCurrent, true},
    {"USBCurrentMaxUA", PbmUsbCurrentMax, false},
    {"USBInputLimitRaw", PbmUsbInputLimit, false},
    {"USBType", PbmUsbType, false},
    {"USBAdapterType", PbmUsbAdapter, false},
    {"USBRealType", PbmUsbRealType, false},
    {"FirmwareChargeLimitUA", PbmChargeLimit, false},
    {"PPSStatusRaw", PbmUsbPpsStatus, false},
    {"PPSGrantMA", PbmUsbPpsMax, false},
};
static void clearMeasurements() {
    for (const auto &f : measurements) runtime.service->removeProperty(f.name);
    runtime.service->removeProperty("NetChargeCurrentUA");
    runtime.service->removeProperty("PPSSourceMV"); runtime.service->removeProperty("PPSSourceMA");
}
// USB property 33, the PPS source's status as PD reports it: output voltage in 20 mV (bits 15:0) and current in
// 50 mA (bits 23:16), all ones when the source does not report it.
static void ppsStatus(const PbmState &b) {
    const uint32_t raw = uint32_t(b.value[PbmUsbPpsStatus]);
    const bool known = pagani_bm_has(&b, PbmUsbPpsStatus) && raw;
    if (known && (raw & 0xffff) != 0xffff) number("PPSSourceMV", (raw & 0xffff) * 20);
    else runtime.service->removeProperty("PPSSourceMV");
    if (known && ((raw >> 16) & 0xff) != 0xff) number("PPSSourceMA", ((raw >> 16) & 0xff) * 50);
    else runtime.service->removeProperty("PPSSourceMA");
}
static void connector(uint64_t now) {
    Sm8750ChargeContract &c = session.contract;
    bool status = sm8750_contract_status_fresh(&c, now);
    bool known = sm8750_contract_fresh(&c, now);
    flag("ConnectorStatusKnown", status); flag("AdapterContractKnown", known);
    number("SourcePDOOrigin", c.pdo_origin); number("UCSIStage", c.stage); number("UCSIError", (uint32_t)c.last_error);
    number("UCSITimeouts", c.timeouts); number("UCSIReadReplies", c.read_replies);
    number("UCSIStatusUptimeMS", c.updated_ms, 64);
    if (status) {
        flag("USBConnected", c.connected); flag("USBSink", c.connected && c.sink);
        number("USBPowerOperationMode", (c.status_flags >> 16) & 7);
        number("ActiveRDO", c.rdo);
    } else {
        const char *keys[] = {"USBConnected", "USBSink", "USBPowerOperationMode", "ActiveRDO"};
        for (const char *key : keys)
            runtime.service->removeProperty(key);
    }
    if (known) {
        number("ContractMillivolts", c.mv); number("ContractMilliamps", c.ma);
        number("ContractPDOPosition", c.object);
    } else {
        runtime.service->removeProperty("ContractMillivolts"); runtime.service->removeProperty("ContractMilliamps");
        runtime.service->removeProperty("ContractPDOPosition");
    }
    if (status && c.pdos)
        runtime.service->setProperty("SourcePDOs", c.source_pdo, c.pdos*sizeof(c.source_pdo[0]));
    else runtime.service->removeProperty("SourcePDOs");
}
static void sample(uint64_t now) {
    PbmState &b = session.battery;
    number("BatteryFieldsValid", b.valid, 64); number("RefreshCycles", b.cycles_done);
    number("BatteryReplies", b.responses); number("BatteryErrors", b.errors);
    number("BatteryTimeouts", b.timeouts); number("IgnoredBatteryMessages", b.ignored);
    flag("NotificationAcknowledged", b.enabled); number("Notifications", b.notifications);
    for (const auto &f : measurements) field(f.name, f.id, f.signedValue);
    if (pagani_bm_has(&b, PbmCurrent)) number("NetChargeCurrentUA", -(int64_t)b.value[PbmCurrent], 64);
    else runtime.service->removeProperty("NetChargeCurrentUA");
    ppsStatus(b);
    connector(now);
    const ChargeModel &m = session.model;
    const Levers::Applied &enable = m.levers.applied[ChgEn];
    const uint64_t clock = now - asleep;
    ChargeView view;
    // A source the model holds through its reset stays online until it has been without power for 3 s.
    view.modelKnown = usbDecided;
    view.online = m.online && !m.unpowered(clock);
    view.holding = m.holdSince && !m.unpowered(clock);
    static_assert(uint8_t(Supply::Base) == PathBase && uint8_t(Supply::Fixed9) == PathFixed9 &&
                  uint8_t(Supply::Pump) == PathPump && uint8_t(Supply::Pps) == PathPps &&
                  uint8_t(Supply::Qc9) == PathQc9, "ChargePath matches Supply::Path");
    view.path = m.online ? ChargePath(m.supply.path) : PathBase;
    view.svooc = m.online && m.supply.pump.evidence;
    view.pump = m.online && (m.supply.path == Supply::Pump || m.supply.path == Supply::Pps);
    if (view.pump) {
        IOLockLock(runtime.lock);
        view.pumpMv = pumpLink.power.vbusMv; view.pumpMa = pumpLink.power.ibusMa; view.pumpW = pumpLink.power.ratedW;
        IOLockUnlock(runtime.lock);
    }
    view.supervised = m.online && m.cell.phase != Cell::Off;
    view.full = m.full();
    view.enabled = enable.known ? enable.value == 1 : !pagani_bm_has(&b, PbmChargeEnable) || b.value[PbmChargeEnable];
    view.raised = m.raised(facts(now));
    view.mv = m.supply.raisedMv(m.fixedMv); view.ma = m.supply.lockedUA / 1000;
    bool valid = publish(runtime.service, b, session.contract, view, now);
    flag("TelemetryValid", valid);
    number("LastRefreshUptimeMS", now, 64);
    if (valid) {
        number("LastValidSampleUptimeMS", now, 64);
    }
}

static void dispatchPen(const Frame &f) {
    uint32_t retCode = 0;
    if (!decodePenHboostResp(f.bytes, f.size, &retCode)) return;
    IOLockLock(runtime.lock);
    const bool notify = penLink.bridge.onReply(retCode);
    IOLockUnlock(runtime.lock);
    if (notify) wakePen();
}

static void dispatch(const Frame &f, uint64_t now) {
    if (f.epoch != session.epoch || f.pd != session.pd || !session.ready) return;
    if (pbat_le32(f.bytes) == kPenHboostOwner) {
        dispatchPen(f);
        return;
    }
    Sm8750ChargeContract &c = session.contract;
    if (pbat_le32(f.bytes) == USBC_PAN_OWNER) {
        if (usbc_pan_receive(&session.port, f.bytes, f.size) == UsbcPanNotified) {
            sm8750_contract_refresh(&c);
            sm8750_port_publish(f.bytes, f.size);
        }
        return;
    }
    if (pbat_le32(f.bytes) == SM8750_CONTRACT_OWNER) {
        int change = sm8750_contract_receive(&c, now, f.bytes, f.size);
        if (change == 2 && c.valid && !(c.features & 16u) && c.pdos)
            c.pdo_origin = SM8750_CONTRACT_PDO_FIRMWARE;
        if (change == 2 || change < 0) connector(now);
    } else if (pbat_le32(f.bytes+8) == ERHAI_READ_PDOS) {
        if (session.readingPdos) {
            session.readingPdos = false;
            if (c.stage == Sm8750ContractVerify && !c.wire)
                c.stage_pdos = erhai_source_pdos(f.bytes, f.size, c.stage_pdo);
        }
    } else {
        PbmState &b = session.battery;
        uint32_t responses = b.responses;
        const unsigned asked = b.in_flight ? b.cursor : PbmFields;
        int result = erhai_battery_receive(&b, f.bytes, f.size);
        if (asked < PbmFields && (result == PbmAnswer || result == PbmCycleDone) && pagani_bm_has(&b, asked))
            session.readAt[asked] = now;
        if (result == PbmEnabled) session.awaitingSubscription = false;
        // A sink on the port wants VBUS, or it is gone (qcom_battmgr notification 0x50/0x51).
        if (result == PbmNotified && (b.last_notification == PBM_NOTIFY_OTG_ENABLE || b.last_notification == PBM_NOTIFY_OTG_DISABLE))
            session.model.otgRequest = b.last_notification == PBM_NOTIFY_OTG_ENABLE;
        if (!responses && b.responses) {
            flag("FirstScalarReply", true); number("FirstReplyUptimeMS", now, 64);
            number("FirstReplyProperty", pbat_le32(f.bytes+12)); number("FirstReplyResult", pbat_le32(f.bytes+20));
        }
    }
}

static Facts facts(uint64_t now) {
    const PbmState &b = session.battery;
    const Sm8750ChargeContract &c = session.contract;
    const int32_t *v = b.value;
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    Facts f;
    Session &s = session;
    if (has(PbmCycles) && v[PbmCycles] >= 0) { s.cycles = v[PbmCycles]; s.cyclesKnown = true; }
    if (has(PbmAuth) && has(PbmHmac)) { s.auth = v[PbmAuth]; s.hmac = v[PbmHmac]; s.authKnown = true; }
    // qcom_battmgr_buck_read: no voltage, an impossible capacity or the
    // firmware's invalid current is no sample.
    f.battery.known = has(PbmVoltage) && has(PbmCurrent) && has(PbmTemperature) && has(PbmCapacity) &&
        s.cyclesKnown && s.authKnown &&
        v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 && v[PbmCurrent] != INT32_MIN;
    f.battery.mv = v[PbmVoltage] / 1000;
    f.battery.ma = -v[PbmCurrent] / 1000;            // the firmware reports discharge positive
    f.battery.temp = v[PbmTemperature] / 10;         // 0.01 C
    f.battery.capacity = uint32_t(v[PbmCapacity]);
    f.battery.cycles = s.cycles;
    f.battery.qualified = s.auth == 1 && s.hmac == 1;
    f.battery.enableKnown = has(PbmChargeEnable); f.battery.enable = uint32_t(v[PbmChargeEnable]);
    f.battery.fccKnown = has(PbmChargeLimit); f.battery.fccUA = uint32_t(v[PbmChargeLimit]);
    f.battery.fccMaxKnown = has(PbmChargeLimitMax) && v[PbmChargeLimitMax] > 0;
    f.battery.fccMaxUA = uint32_t(v[PbmChargeLimitMax]);
    f.usb.known = has(PbmUsbOnline) && has(PbmUsbVoltage) && has(PbmUsbAdapter) && has(PbmUsbInputLimit);
    f.usb.online = v[PbmUsbOnline] != 0;
    f.usb.vbusUV = uint32_t(v[PbmUsbVoltage]);
    f.usb.adapterType = uint32_t(v[PbmUsbAdapter]);
    f.usb.iclUA = uint32_t(v[PbmUsbInputLimit]);
    f.usb.ibusKnown = has(PbmUsbCurrent); f.usb.ibusUA = v[PbmUsbCurrent];
    f.usb.realKnown = has(PbmUsbRealType); f.usb.realType = uint32_t(v[PbmUsbRealType]);
    f.usb.cidKnown = has(PbmUsbCid); f.usb.cid = uint32_t(v[PbmUsbCid]);
    f.usb.maxKnown = has(PbmUsbCurrentMax) && v[PbmUsbCurrentMax] > 0; f.usb.maxUA = uint32_t(v[PbmUsbCurrentMax]);
    f.usb.ppsMaxKnown = has(PbmUsbPpsMax);
    f.usb.ppsMaxMa = v[PbmUsbPpsMax] > 0 ? uint32_t(v[PbmUsbPpsMax]) : 0;
    IOLockLock(runtime.lock);
    f.pump = pumpLink.status;
    IOLockUnlock(runtime.lock);
    f.port.known = sm8750_contract_status_fresh(&c, now);
    if (f.port.known) {
        f.port.connected = c.connected; f.port.sink = c.sink; f.port.pd = c.pd;
        f.port.pdos = c.pdos < 7 ? c.pdos : 7;
        for (unsigned i = 0; i < f.port.pdos; ++i) f.port.pdo[i] = c.source_pdo[i];
    }
    f.limit = __atomic_load_n(&chargeLimit, __ATOMIC_RELAXED);
    f.stop = __atomic_load_n(&pdStop, __ATOMIC_RELAXED);
    f.inputSuspend = __atomic_load_n(&inputSuspend, __ATOMIC_RELAXED);
    return f;
}

static void applied(OSDictionary *d, const char *key, Lever lever) {
    const Levers::Applied &a = session.model.levers.applied[lever];
    if (!a.known) return;
    if (OSNumber *n = OSNumber::withNumber(a.value, 32)) { d->setObject(key, n); n->release(); }
}
static void telemetry(uint64_t clock) {
    const ChargeModel &m = session.model;
    OSDictionary *d = OSDictionary::withCapacity(32);
    if (!d) return;
    auto put = [&](const char *key, uint64_t value) {
        if (OSNumber *n = OSNumber::withNumber(value, 64)) { d->setObject(key, n); n->release(); }
    };
    put("Path", m.supply.path);
    put("PathReason", m.supply.reason);
    put("CellPhase", m.cell.phase);
    d->setObject("Held", m.held ? kOSBooleanTrue : kOSBooleanFalse);
    applied(d, "ChargeEnable", ChgEn); applied(d, "FloatMV", Fv); applied(d, "ChargeUA", Fcc);
    applied(d, "FullPara", FullPara); applied(d, "SetFull", SetFull);
    applied(d, "InputLimitUA", Icl); applied(d, "PDOMV", Pdo); applied(d, "QCMV", Qc);
    applied(d, "PPSEnable", PpsEn); applied(d, "PPSMV", PpsMv); applied(d, "PPSMA", PpsMa);
    applied(d, "FastchgAllow", FastAllow); applied(d, "PPSModeInit", CpInit); applied(d, "PPSBypass", Mos);
    const PumpWant &want = m.pumpWant;
    put("PumpKind", want.kind);
    if (want.ppsLimitMa) {
        put("PPSMinMV", want.ppsMinMv); put("PPSMaxMV", want.ppsMaxMv); put("PPSLimitMA", want.ppsLimitMa);
    }
    put("BackoffMS", m.supply.backoffUntil > clock ? m.supply.backoffUntil - clock : 0);
    put("Rearms", m.cell.rearms);
    put("PumpOpenTimeouts", m.pumpOpenTimeouts);
    put("PumpCloseTimeouts", m.pumpCloseTimeouts);
    put("PPSRevertRefusals", m.ppsRevertRefusals);
    put("LastWriteOpcode", leverAddress[m.last.lever].opcode);
    put("LastWriteProperty", leverAddress[m.last.lever].property);
    put("LastWriteValue", m.last.value);
    put("LastWriteResult", uint32_t(m.lastResult));
    put("UCSITimeouts", session.contract.timeouts);
    put("UCSIRelinks", relinks);
    d->setObject("UCSIQuarantined", session.contract.quarantined ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGRequest", m.otgRequest ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGVbus", m.otgVbus ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGSourceDetection", m.otgReady ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("InputSuspendRequested", __atomic_load_n(&inputSuspend, __ATOMIC_RELAXED) ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("InputSuspended", m.supply.suspended ? kOSBooleanTrue : kOSBooleanFalse);
    runtime.service->setProperty("ChargeModel", d);
    d->release();
}

/* Hold the system awake while the AP supervises a charge: asleep, nothing
 * ends it at full or follows the temperature regions. A CPU assertion makes
 * IOPMrootDomain cancel any sleep transition (checkSystemCanSleep:
 * kPMCPUAssertion), lid sleep included, and stay in dark wake instead. A
 * computer port, a full or held battery do not need it. */
static void keepAwake(bool want) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root || want == (awake != 0)) return;
    if (want) awake = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn,
                                              runtime.service, "org.erhai.driver.ErhaiPower.charging");
    else { root->releasePMAssertion(awake); awake = 0; }
}

/* One decision per finished battery manager cycle, never with a write in
 * flight, and only on a cycle that started after the last write ended. */
static void charge(uint64_t now) {
    Session &s = session;
    PbmState &b = s.battery;
    ChargeModel &m = s.model;
    const uint64_t clock = now - asleep;
    if (b.last_set_done != s.setDone) {
        s.setDone = b.last_set_done;
        const PbmSet &w = b.last_set;
        const LeverAddress &a = leverAddress[m.levers.pending.lever];
        const bool ours = m.levers.inFlight && w.tag == m.levers.pending.lever + 1 &&
            w.opcode == a.opcode && w.property == a.property && w.value == m.levers.pending.value;
        if (ours) m.ack(b.last_set_result, clock);
        s.decideAfter = b.cycles_done + (b.refresh_wanted ? 2 : 1);
    }
    if (m.levers.inFlight || b.queued || b.set_in_flight || s.readingPdos ||
        b.cycles_done == s.decided || b.cycles_done < s.decideAfter) return;
    s.decided = b.cycles_done;
    const Facts f = facts(now);
    const Write w = m.decide(f, clock);
    if (f.usb.known) usbDecided = true;
    if (w.valid) {
        const LeverAddress &a = leverAddress[w.lever];
        if (pagani_bm_set(&b, a.opcode, a.property, w.value, w.lever + 1u)) m.ack(-1, clock);
    }
    keepAwake(!f.stop && !f.inputSuspend && m.online && !m.unpowered(clock) && !m.computerPort(f) && !m.full() && !m.held);
    telemetry(clock);
}

static void pump(uint64_t now) {
    Session &s = session;
    PbmState &b = s.battery;
    Sm8750ChargeContract &c = s.contract;
    uint8_t bytes[SM8750_CONTRACT_REQUEST_MAX];
    IOLockLock(runtime.lock);
    const bool recheck = pumpLink.recheck || refreshNow;
    const bool pumping = s.model.pumpWant.session || pumpLink.status.end == PumpStatus::Running;
    pumpLink.recheck = false;
    refreshNow = false;
    IOLockUnlock(runtime.lock);
    if (recheck) s.refresh = 0;
    if (portEvents) {
        uint8_t pending = s.port.pending;
        uint8_t enable = s.port.enable;
        unsigned n = usbc_pan_next(&s.port, bytes);
        if (n && sm8750_adsp_send(runtime.channel, bytes, n)) {
            s.port.in_flight = 0;
            s.port.pending = pending;
            s.port.enable = enable;
        }
    }
    if (s.subscribe) {
        unsigned size = pagani_bm_enable_request(bytes);
        if (sm8750_adsp_send(runtime.channel, bytes, size)) return;
        s.subscribe = false; s.awaitingSubscription = true; s.deadline = now + 1000;
    }
    if (s.awaitingSubscription) {
        if (now < s.deadline) return;
        s.awaitingSubscription = false;
    }
    if (now >= s.refresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull)) {
        bool slow = now >= s.slowRefresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull) || !s.cyclesKnown;
        pagani_bm_refresh(&b, slow);
        // Online, the cell supervisor counts in the vendor's COUNT_TIMELIMIT.
        const bool online = pagani_bm_has(&b, PbmUsbOnline) && b.value[PbmUsbOnline];
        // Waiting for VBUS after the 9 V request, look every second.
        s.refresh = now + (pumping ? pumpPeriodMs : s.model.rising(facts(now)) ? 1000 : online ? cellPeriodMs : 5000);
        if (slow) s.slowRefresh = now + 60000;
    }
    if (now >= s.contractRefresh) {
        sm8750_contract_refresh(&c); s.contractRefresh = now + 5000;
    }
    /* One UCSI transport timeout quarantines the contract until the link is
     * rebuilt. Rebuild it 30 s later, then at doubling intervals up to 8 min
     * while it keeps failing. */
    if (c.quarantined) {
        if (!relinkAt) {
            relinkMs = relinkMs ? (relinkMs * 2 < 480000 ? relinkMs * 2 : 480000) : 30000;
            relinkAt = now + relinkMs;
        }
        if (now >= relinkAt) {
            sm8750_contract_link(&c, true);
            c.connector = ERHAI_UCSI_CONNECTOR;
            ++relinks; relinkAt = 0;
        }
    } else if (sm8750_contract_status_fresh(&c, now)) relinkMs = 0;
    if (now >= s.deadline) {
        if (s.readingPdos) s.readingPdos = false;
        else if (pagani_bm_busy(&b)) pagani_bm_timeout(&b);
    }
    // Decide first, so what is published is what was decided on this cycle.
    const bool completed = b.cycles_done != s.completed;
    s.completed = b.cycles_done;
    charge(now);
    if (completed) sample(now);
    /* If UCSI lacks GET_PDOS, read the board's source objects between two
     * agreeing connector-status replies. Keep the battery owner serialized. */
    bool verify = c.stage == Sm8750ContractVerify && !c.wire && !c.in_flight && !(c.features & 16u);
    if (!verify) s.attemptedPdos = false;
    if (verify && !s.attemptedPdos && !pagani_bm_busy(&b)) {
        pbat_put32(bytes, PBM_OWNER); pbat_put32(bytes+4, PBM_TYPE_REQUEST);
        pbat_put32(bytes+8, ERHAI_READ_PDOS); pbat_put32(bytes+12, 512);
        s.attemptedPdos = true;
        if (!sm8750_adsp_send(runtime.channel, bytes, 16)) {
            s.readingPdos = true; s.deadline = now + 1000;
        }
    }
    if (!s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = sm8750_contract_next(&c, now, bytes);
        if (n && sm8750_adsp_send(runtime.channel, bytes, n)) sm8750_contract_timeout(&c, now);
    }
    if (!s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = pagani_bm_next(&b, bytes);
        if (n) {
            if (sm8750_adsp_send(runtime.channel, bytes, n)) pagani_bm_timeout(&b);
            else {
                // The vendor kernel waits 2.5 s for the answer to a write.
                s.deadline = now + (b.set_in_flight ? 2500 : 1000);
                if (s.firstQuery) { s.firstQuery = false; flag("FirstQueryQueued", true); }
            }
        }
    }
}

/* The pump's side of each pass: the model's want and the gauge as the
 * Linux pump driver reads it through qcom_battmgr (capacity truncated to a
 * percent, the temperature rounded to 0.1 C; no voltage, an impossible
 * capacity or the firmware's invalid current is no reading). A changed want
 * wakes the pump thread, outside the lock. */
static void feedPump(uint64_t now) {
    const PbmState &b = session.battery;
    const int32_t *v = b.value;
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    PumpFeed feed = {};
    feed.want = session.model.pumpWant;
    feed.gaugeKnown = session.ready && has(PbmCapacity) && has(PbmVoltage) && has(PbmCurrent) &&
        has(PbmTemperature) && v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 &&
        v[PbmCurrent] != INT32_MIN;
    uint64_t at = now;
    if (feed.gaugeKnown) {
        const int32_t t = v[PbmTemperature];   // 0.01 C
        feed.soc = v[PbmCapacity] / 100;
        feed.temp = t >= 0 ? (t + 5) / 10 : (t - 5) / 10;
        feed.mv = v[PbmVoltage] / 1000;
        feed.ma = int32_t(-int64_t(v[PbmCurrent]) / 1000);   // the firmware reports discharge positive
        const int gauge[] = {PbmCapacity, PbmVoltage, PbmCurrent, PbmTemperature};
        for (int g : gauge) if (session.readAt[g] < at) at = session.readAt[g];
    }
    IOLockLock(runtime.lock);
    const bool changed = feed.want != pumpLink.feed.want;
    pumpLink.feed = feed;
    pumpLink.gaugeAt = at;
    IOLockUnlock(runtime.lock);
    if (changed) wakePump();
}

// The port for Sm8750Dwc3 (UsbcPresence), after each pass: a committed status stands until a failure, a link change or a change
// indication invalidates it, so a refresh or a repeated reply leaves the word as it is.
static void publishPresence() {
    static uint32_t *word;
    if (!word) {
        const uint32_t unknown = 0;
        OSData *d = OSData::withBytes(&unknown, sizeof unknown);
        if (!d) return;
        word = static_cast<uint32_t *>(const_cast<void *>(d->getBytesNoCopy()));
        IOService::publishResource(UsbcPresence::kResource, d);
        d->release();
    }
    const Sm8750ChargeContract &c = session.contract;
    __atomic_store_n(word, UsbcPresence::next(*word, c.status_valid, c.connected), __ATOMIC_RELEASE);
}

static void pumpPen(bool ready, uint64_t now) {
    IOLockLock(runtime.lock);
    const PenHboostBridge::Action act = penLink.bridge.nextAction(ready, now);
    IOLockUnlock(runtime.lock);
    bool notify = act.notify;
    if (act.send) {
        uint8_t bytes[kPenHboostMsgBytes];
        encodePenHboostReq(bytes, act.code);
        const int rc = sm8750_adsp_send(runtime.channel, bytes, sizeof bytes);
        if (rc) {
            IOLockLock(runtime.lock);
            if (penLink.bridge.onSendResult(act.seq, act.code, rc)) notify = true;
            IOLockUnlock(runtime.lock);
        }
    }
    if (notify) wakePen();
}

static void worker(void *, wait_result_t) {
    IOLockLock(runtime.lock);
    while (!runtime.registered) IOLockSleep(runtime.lock, &runtime.registered, THREAD_UNINT);
    bool registered = runtime.channel != nullptr;
    IOLockUnlock(runtime.lock);
    if (!registered) {
        // No callbacks are registered. The preparatory worker is the last lock user.
        IOLockFree(runtime.lock);
        bzero(&runtime, sizeof(runtime));
        return;
    }
    for (;;) {
        Frame packet;
        IOLockLock(runtime.lock);
        bool up = runtime.up;
        uint32_t epoch = runtime.epoch, dropped = runtime.dropped;
        IOLockUnlock(runtime.lock);
        uint32_t pd;
        bool ready = sm8750_qrtr_charger_pd(&pd) == pdUp && up;
        if (session.epoch != epoch || session.pd != pd || session.ready != ready) {
            reset(epoch, pd, ready); flag("PMICChannelUp", up);
        }
        // Drain every queued reply before running deadline/refresh logic so an answer
        // received during or right after s2idle is never spuriously timed out.
        for (;;) {
            IOLockLock(runtime.lock);
            if (!runtime.count || runtime.epoch != epoch || runtime.up != up) {
                IOLockUnlock(runtime.lock);
                break;
            }
            packet = runtime.inbox[runtime.head];
            runtime.head = (runtime.head + 1) % slots;
            --runtime.count;
            IOLockUnlock(runtime.lock);
            if (ready) dispatch(packet, uptimeMs());
        }
        uint64_t now = uptimeMs();
        if (ready) pump(now);
        pumpPen(ready, now);
        feedPump(now);
        publishPresence();
        IOLockLock(runtime.lock);
        bool notifyUsbc = false;
        if (portEvents && runtime.epoch == session.epoch) {
            observation = sm8750_usbc_observe(&session.contract, true, ready, now);
            observation.generation = observationGeneration;
            observationPD = session.pd;
            erhaipower::UsbcWakeKey key = {
                observation.ready != 0,
                observation.valid != 0,
                session.pd,
                observation.generation,
                observation.ucsi_version,
                observation.connector,
                observation.status_bytes,
                {},
            };
            for (unsigned i = 0; i < 16; ++i) key.status[i] = observation.status[i];
            notifyUsbc = usbcWakeTracker.observe(key);
        }
        if (notifyUsbc) {
            IOLockUnlock(runtime.lock);
            usbcWake.notify();
            IOLockLock(runtime.lock);
        }
        if (!runtime.count && !runtime.wake) {
            uint64_t deadline;
            unsigned delay = !ready ? 1000 : session.contract.stage != Sm8750ContractIdle ? 100 : 1000;
            const uint32_t penWait = penLink.bridge.remainingTimeoutMs(now);
            if (penWait && penWait < delay) delay = penWait;
            const bool pumping = ready && (session.model.pumpWant.session || pumpLink.status.end == PumpStatus::Running);
            // A pump session's refresh comes on time, without DarkWake timer coalescing (timer_call.c).
            if (pumping && session.refresh > now && session.refresh - now < delay)
                delay = unsigned(session.refresh - now);
            uint64_t sleepStart = uptimeMs();
            clock_interval_to_deadline(delay, kMillisecondScale, &deadline);
            if (pumping || penWait) {
                assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(&runtime.wake), THREAD_UNINT,
                                                 TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
                IOLockUnlock(runtime.lock);
                thread_block(THREAD_CONTINUE_NULL);
                IOLockLock(runtime.lock);
            } else {
                IOLockSleepDeadline(runtime.lock, &runtime.wake, deadline, THREAD_UNINT);
            }
            uint64_t wokeAt = uptimeMs();
            if (wokeAt > sleepStart + delay + 1500) {
                // mach_absolute_time advances across s2idle retention; shift active
                // command timestamps by the suspended interval so neither UCSI nor
                // battery queries falsely time out or quarantine across sleep.
                uint64_t slept = wokeAt - sleepStart;
                if (session.deadline) session.deadline += slept;
                asleep += slept;
                session.model.wake();
                Sm8750ChargeContract &c = session.contract;
                if (c.sent_ms) c.sent_ms += slept;
                if (c.command_ms) c.command_ms += slept;
                if (c.poll_ms) c.poll_ms += slept;
                if (c.notify_ms) c.notify_ms += slept;
                if (c.reset_ms) c.reset_ms += slept;
                if (ready && c.quarantined) {
                    sm8750_contract_link(&c, true);
                    c.connector = ERHAI_UCSI_CONNECTOR;
                }
                session.refresh = 0;
                session.slowRefresh = 0;
                session.contractRefresh = 0;
            }
        }
        runtime.wake = false;
        IOLockUnlock(runtime.lock);
        if (dropped) number("DroppedMessages", dropped);
    }
}
static bool start(IOService *service) {
    if (runtime.service) return false;
    runtime.lock = IOLockAlloc();
    if (!runtime.lock) return false;
    uint32_t events = 1;
    PE_parse_boot_argn("erhai-port-events", &events, sizeof(events));
    portEvents = events != 0;
    PE_parse_boot_argn("erhai-charge-limit", &chargeLimit, sizeof(chargeLimit));
    if (!ChargeModel::validLimit(chargeLimit)) chargeLimit = 0;
    runtime.service = service;
    session.model.fixedMv = ERHAI_FIXED_PD_MV;
    session.model.maxInputUA = ERHAI_PD_INPUT_MAX_UA;
    session.model.pumpSourceUA = ERHAI_PUMP_SOURCE_5V_UA;
    session.model.otgBoostMa = ERHAI_OTG_BOOST_MA;
    flag("ChargerServiceReady", false); flag("TelemetryValid", false); flag("PMICChannelUp", false);
    thread_t th;
    if (kernel_thread_start(worker, nullptr, &th) != KERN_SUCCESS) {
        IOLockFree(runtime.lock); bzero(&runtime, sizeof(runtime)); return false;
    }
    thread_deallocate(th);
    static const Sm8750AdspClient client = {link, receive};
    Sm8750AdspChannel *ch = sm8750_adsp_channel(ERHAI_PMIC_CHANNEL, 1024, 8, 0, &client, nullptr);
    if (ch) service->retain();
    IOLockLock(runtime.lock);
    runtime.channel = ch; runtime.registered = true;
    IOLockWakeup(runtime.lock, &runtime.registered, true);
    IOLockUnlock(runtime.lock);
    if (!ch) return false;
    __atomic_store_n(&snapshotLock, runtime.lock, __ATOMIC_RELEASE);
    wakePump();   // a pump that attached before this start hands its report over now
    wakePen();    // a pen charger that attached before this start reads readiness now
    usbcWake.notify();
    service->registerService();
    return true;
}
}

class ErhaiPower : public IOService {
    OSDeclareDefaultStructors(ErhaiPower)
public:
    void stop(IOService *provider) override {
        // The worker returns to 5 V and drops its sleep assertion on its next decision.
        __atomic_store_n(&erhaipower::pdStop, true, __ATOMIC_RELAXED);
        IOService::stop(provider);
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        OSObject *limitObj = dict->getObject("erhai-charge-limit");
        OSObject *suspendObj = dict->getObject("erhai-input-suspend");
        OSNumber *limit = OSDynamicCast(OSNumber, limitObj), *suspend = OSDynamicCast(OSNumber, suspendObj);
        erhaipower::ControlRequest r;
        r.limit = limitObj; r.limitNumber = limit; r.limitValue = limit ? limit->unsigned64BitValue() : 0;
        r.suspend = suspendObj; r.suspendNumber = suspend; r.suspendValue = suspend ? suspend->unsigned64BitValue() : 0;
        switch (erhaipower::judgeControls(r, callerPrivilege(current_task()))) {
        case erhaipower::ControlAnswer::NotPrivileged: return kIOReturnNotPrivileged;
        case erhaipower::ControlAnswer::BadArgument: return kIOReturnBadArgument;
        case erhaipower::ControlAnswer::Apply: break;
        }
        if (r.limit) __atomic_store_n(&erhaipower::chargeLimit, unsigned(r.limitValue), __ATOMIC_RELAXED);
        if (r.suspend) __atomic_store_n(&erhaipower::inputSuspend, r.suspendValue != 0, __ATOMIC_RELAXED);
        erhaipower::wakeWorker();
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        return IOService::start(provider) && erhaipower::start(this);
    }
};
OSDefineMetaClassAndStructors(ErhaiPower, IOService)
