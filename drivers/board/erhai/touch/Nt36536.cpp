// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from PianoTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (native touch screen and injection).
// Register sequence references drivers/input/touchscreen/nt36536 (linux-sm8750
// 658c139dd9f3f51acd019545febb65f7a7956be2) and the XN242 cascade SRAM layout in
// linux0922/UniXNU-erhai@5d1f305549cb2c5376f583e08a628546efca064b.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
// Shared IRQ dispatcher: lenzhang/UniXNU-xiaomipad8pro@3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// IRQ and recovery facts: linux-sm8750@91cf63eb6f80c6dec942f7bdc95cb6b031677387,
// arch/arm64/boot/dts/qcom/sm8750-erhai.dts and drivers/input/touchscreen/nt36536.
#include "../../../common/tlmm/Sm8750TlmmIrq.h"
#include "../../../common/privilege/CallerPrivilege.h"
#include <PianoDisplayFollow.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <libkern/crypto/sha2.h>
#include "ErhaiBoard.h"
#include "ErhaiTouchWake.h"
#include "TouchRotation.h"
#include "TouchScreenHid.h"
#include "TouchNative.h"
#include "TouchInject.h"
#include "StylusHid.h"

using namespace erhai;
using namespace pianotouch;

static_assert(erhai::height == erhaitouchboard::panel_width && erhai::width == erhaitouchboard::panel_height,
              "NT36536 sensor axes must match board.toml panel active size");

namespace {
struct Pin {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t control, output, intr;
    bool open(unsigned n, bool readOnly = false) {
        auto *mem = IODeviceMemory::withRange(tlmm + n * stride, stride);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0)) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        control = regs[0]; output = regs[1] & 2; intr = regs[2];
        return true;
    }
    void configure(unsigned drive, bool out) {
        regs[0] = (control & ~0x3ffu) | (drive << 6) | (unsigned(out) << 9) |
                  ((control & (1u << 11)) ? (1u << 12) : 0u);
    }
    void set(bool high) {
        regs[1] = high ? 2 : 0;
        __builtin_arm_dsb(0xf);
    }
    bool hasDirection(bool out) const {
        const uint32_t ctl = regs[0];
        return !(ctl & (0xfu << 2)) && bool(ctl & (1u << 9)) == out &&
               (!(ctl & (1u << 11)) || (ctl & (1u << 12)));
    }
    void log(unsigned n, const char *name) const {
        if (!map) {
            IOLog("ErhaiTouch: %s GPIO%u unmapped\n", name, n);
            return;
        }
        const uint32_t ctl = regs[0], io = regs[1];
        IOLog("ErhaiTouch: %s GPIO%u ctl=%08x (was %08x) mux=%u oe=%u io=%08x in=%u out=%u\n",
              name, n, ctl, control, (ctl >> 2) & 0xf, (ctl >> 9) & 1, io, io & 1, (io >> 1) & 1);
    }
};

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

uint32_t bootArgU32(const char *name, uint32_t fallback) {
    uint32_t value = fallback;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : fallback;
}

bool panelDisplayUuid(char *out, size_t size) {
    bool found = false;
    OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
    if (!match) return false;
    if (OSIterator *it = IOService::getMatchingServices(match)) {
        while (OSObject *o = it->getNextObject()) {
            IOService *svc = OSDynamicCast(IOService, o);
            if (!svc) continue;
            const OSString *u = OSDynamicCast(OSString, svc->getProperty("IOMFBUUID"));
            if (u && screenUuidValid(u->getCStringNoCopy())) {
                strlcpy(out, u->getCStringNoCopy(), size);
                found = true;
                break;
            }
        }
        it->release();
    }
    match->release();
    return found;
}

IOBufferMemoryDescriptor *loadImage() {
    auto ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    if (vnode_lookup(firmwarePath, 0, &file, ctx)) return nullptr;
    auto *buf = IOBufferMemoryDescriptor::withCapacity(imageSize, kIODirectionNone);
    bool ok = false;
    if (buf && vnode_isreg(file)) {
        int residual = imageSize;
        auto *data = static_cast<char *>(buf->getBytesNoCopy());
        int err = vn_rdwr(UIO_READ, file, data, imageSize, 0, UIO_SYSSPACE, 0,
                          vfs_context_ucred(ctx), &residual, kernproc);
        if (!err && !residual) {
            SHA256_CTX sha;
            uint8_t hash[32];
            SHA256_Init(&sha);
            SHA256_Update(&sha, data, imageSize);
            SHA256_Final(hash, &sha);
            ok = memcmp(hash, digest, sizeof(hash)) == 0;
        }
    }
    vnode_put(file);
    if (!ok) OSSafeReleaseNULL(buf);
    return buf;
}
}

constexpr uint32_t kStylusVendorId = 0x1af4, kStylusProductId = 0x5055;

class ErhaiStylusHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiStylusHID)
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        const auto &desc=pianotouch::stylus::kPenDescriptor;
        *d=IOBufferMemoryDescriptor::withBytes(desc.bytes,desc.length,kIODirectionNone);
        return *d?kIOReturnSuccess:kIOReturnNoMemory;
    }
    OSString *newTransportString() const override{return OSString::withCString("SPI");}
    OSString *newProductString() const override{return OSString::withCString("NT36536 Active Pen");}
    OSNumber *newVendorIDNumber() const override{return OSNumber::withNumber(kStylusVendorId,32);}
    OSNumber *newProductIDNumber() const override{return OSNumber::withNumber(kStylusProductId,32);}
    OSNumber *newPrimaryUsagePageNumber() const override{return OSNumber::withNumber(0x0d,32);}
    OSNumber *newPrimaryUsageNumber() const override{return OSNumber::withNumber(2,32);}
};
OSDefineMetaClassAndStructors(ErhaiStylusHID,IOHIDDevice)

// Standard HID Digitizer / Touch Screen (TouchScreenHid.h) for macOS 27.3's direct-touch stack.
class ErhaiTouchScreenHID : public IOHIDDevice {
    OSDeclareDefaultStructors(ErhaiTouchScreenHID)
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override {
        *d = IOBufferMemoryDescriptor::withBytes(kScreenDescriptor.bytes,
                     kScreenDescriptor.length, kIODirectionNone);
        return *d ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("OnePlus"); }
    OSString *newProductString() const override { return OSString::withCString("NT36536 Touch Screen"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("ErhaiTouchScreen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kScreenVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kScreenProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(kScreenLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(kPageDigitizer, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(kUsageTouchScreen, 32); }
};
OSDefineMetaClassAndStructors(ErhaiTouchScreenHID, IOHIDDevice)

class ErhaiTouchHID : public IOService {
    OSDeclareDefaultStructors(ErhaiTouchHID)
    Pin bus[4]{}, interrupt{};
    sm8750tlmm::Pin irqPin{};
    IOBufferMemoryDescriptor *firmware = nullptr;
    IONotifier *sleepNotifier = nullptr;
    void *pendingSleepRef = nullptr;
    volatile uint32_t stopping = 0, running = 0;
    volatile uint32_t displayDark = 0, systemAsleep = 0;
    bool configured = false, wide = false, recoveryPending = false;
    uint8_t bootFwVer = 0;
    erhaitouch::TouchWakeMachine wakeState{};
    uint32_t publishedWakes = ~0u, publishedReloads = ~0u, publishedSkips = ~0u;
    bool publishedAsleep = false;
    static void irqThread(void *context, wait_result_t);
    static void displayPowerChanged(void *, int state);
    static IOReturn sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    IOWorkLoop *pollLoop = nullptr;
    IOTimerEventSource *pollTimer = nullptr;
    bool pollAdded = false;
    bool shouldSleep() const {
        return __atomic_load_n(&displayDark, __ATOMIC_ACQUIRE) != 0 ||
               __atomic_load_n(&systemAsleep, __ATOMIC_ACQUIRE) != 0;
    }
    bool irqHwArmed() const { return interrupt.regs && (interrupt.regs[2] & pianoirq::tlmm::kCfgEnable) != 0; }
    void ackPendingSleep();
    bool checkFirmwareAlive();
    bool reloadCascadeFirmware();
    uint32_t serviceStep();
    void waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs);
    static void pollTick(OSObject *owner, IOTimerEventSource *timer);
    uint64_t edges = 0;
    uint32_t badChecksums = 0;
    PatRotation rotation{};
    bool contactsDown = false;
    ErhaiStylusHID *pen=nullptr;
    pianotouch::stylus::NtPen penCodec{};
    uint32_t penWanted=0;
    uint8_t penApplied=0;
    bool penKnown=false;
    uint8_t penReport[10]={1};
    uint32_t penAngle=0;
    uint64_t penFrames = 0;
    uint32_t penReleases = 0, penIdFrames = 0, penBadChecksums = 0;

    // Native multi-touch screen (TouchScreenHid.h, TouchNative.h) and dev-only injection
    // (lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311, 8 ms frame step).
    bool injectEnabled = false;
    static constexpr uint32_t injectPeriodMs = 8;
    ErhaiTouchScreenHID *screen = nullptr;
    IONotifier *eventPublished = nullptr;
    IOLock *screenLock = nullptr;
    NativeRouter nativeRouter{};
    volatile uint32_t nativeSent = 0, nativeErrors = 0, nativeDropped = 0;
    const char *volatile nativeDriver = "none";
    volatile int32_t nativeDispInt = -1, nativeBuiltIn = -1, nativeCollection = -1, nativeUuidOnService = -1;
    volatile uint32_t nativePage = 0, nativeUsage = 0;
    char nativeUuid[40]{};
    uint64_t nativeDeferredStartMs = 0, nativeDeferredTryMs = 0;

    // Dev-only touch frame injection (allocated dynamically when erhai-touch-inject=1).
    IOLock *injectLock = nullptr;
    InjectScript *injectNext = nullptr, *injectPlay = nullptr;
    volatile uint32_t injectPending = 0;
    uint32_t injectPlayed = 0, injectRefused = 0;
    char injectStatus[160] = "none";

    bool applyPenScan(){return applyPenScan(uint8_t(__atomic_load_n(&penWanted,__ATOMIC_ACQUIRE)));}
    bool applyPenScan(uint8_t wanted){
        if(!penKnown)__atomic_store_n(&penApplied,pianotouch::stylus::kPenTypeOff,__ATOMIC_RELAXED);
        const uint8_t current=__atomic_load_n(&penApplied,__ATOMIC_RELAXED);
        if(current && current!=wanted)releasePen();
        // Stock nvt_enable_pen_mode sends the target 0x7f sub-command directly in one transaction.
        const bool ok=pianotouch::stylus::scanModeCommand(wanted,
            [&](uint16_t command){word(0x130950,command,2);},
            [&](){uint8_t value;read(0x130950,&value,1);return value;},
            [](unsigned ms){IOSleep(ms);});
        penKnown=true;
        const uint8_t applied=ok?wanted:current;
        if(ok)__atomic_store_n(&penApplied,applied,__ATOMIC_RELAXED);
        setProperty("ErhaiPenType",uint64_t(applied),32);
        setProperty("ErhaiPenScanError",!ok);
        if(!applied)releasePen();
        return ok;
    }
    bool releasePen(){
        if(!penReport[1] && !penReport[6] && !penReport[7] && !penReport[8] && !penReport[9])return false;
        penReport[1]=0;penReport[6]=penReport[7]=penReport[8]=penReport[9]=0;
        sendPen();
        return true;
    }
    void sendPen(){
        if(!pen)return;
        auto *data=IOBufferMemoryDescriptor::withBytes(penReport,sizeof(penReport),kIODirectionNone);
        if(data){pen->handleReport(data);data->release();}
    }
    static bool eventServicePublished(void *target, void *, IOService *service, IONotifier *);
    bool publishNative();
    void nativeDeferred(uint64_t now);
    void deliverNative(const NativeOut &o);
    void publishNativeProps();
    void processContacts(const InjectPoint *pts, unsigned count);
    void cancelAllTouches();
    void playInject();
    void kickWorker() {
        if (irqPin.ok) pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
        else if (pollAdded && pollTimer && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            pollTimer->setTimeoutMS(1);
    }
    IOReturn requestRotation(uint64_t degrees);
    // Mode 0: bound both clock phases independently, including on fast CPUs.
    static constexpr unsigned halfCycleNs = (500000000u + spiMaxHz - 1) / spiMaxHz;
    void begin() { bus[cs-miso].set(false); IODelay(2); }
    void end() { IOPause(halfCycleNs); bus[cs-miso].set(true); IODelay(2); }

    // Physical input samples during the trim address byte, including idle CS.
    // Each bit corresponds to MISO, MOSI, CLK or CS in ascending pin order.
    unsigned seenHigh = 0, seenLow = 0, mismatched = 0;
    void sampleBus(unsigned expectedOutputs) {
        unsigned levels = 0;
        for (unsigned n = 0; n < 4; ++n) levels |= (bus[n].regs[1] & 1u) << n;
        seenHigh |= levels;
        seenLow |= ~levels & 0xf;
        mismatched |= (levels ^ expectedOutputs) & 0xe;
    }
    template<bool trace = false> uint8_t byte(uint8_t tx) {
        uint8_t rx = 0;
        for (unsigned i = 0; i < 8; ++i) {
            bus[mosi-miso].set(tx & 0x80);
            IOPause(halfCycleNs);
            if (trace) sampleBus((tx & 0x80) ? 2 : 0);
            bus[clk-miso].set(true);
            IOPause(halfCycleNs);
            if (trace) sampleBus((tx & 0x80) ? 6 : 4);
            rx = (rx << 1) | (bus[0].regs[1] & 1);
            bus[clk-miso].set(false);
            tx <<= 1;
        }
        return rx;
    }
    void selectPage(uint32_t address) {
        begin(); byte(0xff); byte(address >> 15); byte(address >> 7); end();
    }
    void write(uint32_t addr, const uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(0x80 | (addr & 0x7f));
        for (unsigned n = 0; n < size; ++n) byte(data[n]);
        end();
    }
    void word(uint32_t addr, uint32_t value, unsigned size = 1) {
        uint8_t data[4];
        for (unsigned i = 0; i < size; ++i) data[i] = value >> (8*i);
        write(addr, data, size);
    }
    void read(uint32_t addr, uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(addr & 0x7f); byte(0);
        for (unsigned n = 0; n < size; ++n) data[n] = byte(0);
        end();
    }
    static bool readFailed(const char *stage, const uint8_t *data, size_t length) {
        char hex[3*38 + 1]{};
        size_t used = 0;
        for (size_t n = 0; n < length && used + 3 < sizeof(hex); ++n)
            used += snprintf(hex + used, sizeof(hex) - used, "%02x ", data[n]);
        IOLog("ErhaiTouch: %s failed, raw RX %s\n", stage, hex);
        return false;
    }
    void dumpPins() const {
        constexpr const char *names[] = {"MISO","MOSI","CLK","CS"};
        for (unsigned n = 0; n < 4; ++n) bus[n].log(miso + n, names[n]);
        interrupt.log(irq, "IRQ");
        Pin reset{};
        reset.open(panelReset, true);
        reset.log(panelReset, "panel RESET_N");
        OSSafeReleaseNULL(reset.map);
    }
    bool download(const uint8_t *image);
    bool report();
    void releaseBus();

public:
    void nativeStatus(char *out, size_t size);
    void injectStatusLine(char *out, size_t size);
    int injectWrite(const char *text, unsigned len);
    IOReturn setProperties(OSObject *properties) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                  void *p3, void *p4) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(ErhaiTouchHID, IOService)

namespace {
ErhaiTouchHID *volatile gTouch = nullptr;
pianodisplay::Follow gDisplay;
struct sysctl_oid gOidTouchNative{}, gOidTouchInject{};
bool gRegisteredNative = false, gRegisteredInject = false;

int sysctlTouchNative(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    ErhaiTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[768];
    t->nativeStatus(line, sizeof(line));
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

int sysctlTouchInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    ErhaiTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[320];
    t->injectStatusLine(line, sizeof(line));
    int e = SYSCTL_OUT(req, line, strlen(line) + 1);
    if (e || !req->newptr) return e;
    const size_t len = req->newlen;
    if (!len || len >= kInjectMaxText) return EINVAL;
    char *text = static_cast<char *>(IOMallocZeroData(kInjectMaxText));
    if (!text) return ENOMEM;
    e = SYSCTL_IN(req, text, len);
    if (!e) e = t->injectWrite(text, unsigned(len));
    IOFreeData(text, kInjectMaxText);
    return e;
}

void registerOid(struct sysctl_oid &oid, const char *name, int kind,
                 int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *), const char *descr) {
    oid = {};
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = kind;
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = "A";
    oid.oid_descr = descr;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

void registerTouchSysctls(ErhaiTouchHID *t, bool inject) {
    __atomic_store_n(&gTouch, t, __ATOMIC_RELEASE);
    if (!gRegisteredNative) {
        registerOid(gOidTouchNative, "erhai_touch_native",
                    int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchNative,
                    "ErhaiTouch native touch screen status");
        gRegisteredNative = true;
    }
    if (inject && !gRegisteredInject) {
        registerOid(gOidTouchInject, "erhai_touch_inject",
                    int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchInject,
                    "DEV ONLY (erhai-touch-inject=1): root writes a keyframe touch script");
        gRegisteredInject = true;
    }
}

void unregisterTouchSysctls() {
    __atomic_store_n(&gTouch, nullptr, __ATOMIC_RELEASE);
    if (gRegisteredInject) { sysctl_unregister_oid(&gOidTouchInject); gRegisteredInject = false; }
    if (gRegisteredNative) { sysctl_unregister_oid(&gOidTouchNative); gRegisteredNative = false; }
}
}  // namespace

void ErhaiTouchHID::publishNativeProps() {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    setProperty("ErhaiTouchNativePublished", published);
    setProperty("ErhaiTouchNativeDriver", nativeDriver);
    setProperty("ErhaiTouchNativeDisplayUUID", uuid[0] ? uuid : "none");
    setProperty("ErhaiTouchNativeUUIDOnService", uint64_t(nativeUuidOnService >= 0 ? nativeUuidOnService : 0), 32);
    setProperty("ErhaiTouchNativeDisplayIntegrated", nativeDispInt == 1);
    setProperty("ErhaiTouchNativeBuiltIn", nativeBuiltIn == 1);
    setProperty("ErhaiTouchNativeCollectionDispatch", nativeCollection == 1);
    setProperty("ErhaiTouchNativeReports", uint64_t(nativeRouter.reports), 64);
    setProperty("ErhaiTouchNativeSent", uint64_t(__atomic_load_n(&nativeSent, __ATOMIC_RELAXED)), 64);
    setProperty("ErhaiTouchNativeErrors", uint64_t(__atomic_load_n(&nativeErrors, __ATOMIC_RELAXED)), 64);
    setProperty("ErhaiTouchNativeDowns", uint64_t(nativeRouter.downs), 64);
    setProperty("ErhaiTouchNativeUps", uint64_t(nativeRouter.ups), 64);
    setProperty("ErhaiTouchNativeCancels", uint64_t(nativeRouter.cancels), 64);
    setProperty("ErhaiTouchNativePalms", uint64_t(nativeRouter.palms), 64);
    setProperty("ErhaiTouchNativeMaxFingers", uint64_t(nativeRouter.maxFingers), 64);
    setProperty("ErhaiTouchInjectEnabled", injectEnabled);
    if (injectEnabled) {
        setProperty("ErhaiTouchInjectPlayed", uint64_t(injectPlayed), 64);
        setProperty("ErhaiTouchInjectRefused", uint64_t(injectRefused), 64);
        setProperty("ErhaiTouchInjectStatus", injectStatus);
    }
}

bool ErhaiTouchHID::eventServicePublished(void *target, void *, IOService *service, IONotifier *) {
    auto *self = static_cast<ErhaiTouchHID *>(target);
    for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider()) {
        if (OSDynamicCast(ErhaiTouchScreenHID, provider)) {
            auto flag = [service](const char *key) {
                const OSObject *o = service->getProperty(key);
                return o == kOSBooleanTrue ? 1 : o == kOSBooleanFalse ? 0 : -1;
            };
            self->nativeDriver = service->getMetaClass()->getClassName();
            self->nativeDispInt = flag("DisplayIntegrated");
            self->nativeBuiltIn = flag("Built-In");
            const OSDictionary *dig = OSDynamicCast(OSDictionary, service->getProperty("Digitizer"));
            const OSObject *cd = dig ? dig->getObject("collectionDispatch") : nullptr;
            self->nativeCollection = cd == kOSBooleanTrue ? 1 : cd == kOSBooleanFalse ? 0 : -1;
            const OSNumber *pg = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsagePage"));
            const OSNumber *us = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsage"));
            self->nativePage = pg ? pg->unsigned32BitValue() : 0;
            self->nativeUsage = us ? us->unsigned32BitValue() : 0;
            // Attach displayUUID to the event service in first-publish, before WindowServer/BackBoard reads it.
            const char *loggedUuid = "none";
            if (OSString *uuid = OSDynamicCast(OSString, provider->getProperty("displayUUID"))) {
                service->setProperty("displayUUID", uuid);
                if (OSDynamicCast(OSString, service->getProperty("displayUUID"))) {
                    self->nativeUuidOnService = 1;
                    loggedUuid = uuid->getCStringNoCopy();
                } else {
                    self->nativeUuidOnService = 0;
                }
            } else {
                self->nativeUuidOnService = 0;
            }
            self->publishNativeProps();
            IOLog("ErhaiTouch: native event service %s: DisplayIntegrated=%d Built-In=%d collectionDispatch=%d "
                  "usage=%#x/%#x displayUUID=%s\n",
                  self->nativeDriver, self->nativeDispInt, self->nativeBuiltIn, self->nativeCollection,
                  self->nativePage, self->nativeUsage, loggedUuid);
            break;
        }
    }
    return true;
}

bool ErhaiTouchHID::publishNative() {
    char uuid[40]{};
    IOLockLock(screenLock);
    strlcpy(uuid, nativeUuid, sizeof(uuid));
    IOLockUnlock(screenLock);

    auto *s = new ErhaiTouchScreenHID;
    if (!s || !s->init()) {
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen init failed\n");
        return false;
    }
    s->setProperty("Built-In", true);
    s->setProperty("DisplayIntegrated", true);
    s->setProperty("DigitizerCollectionDispatch", true);
    if (uuid[0]) s->setProperty("displayUUID", uuid);
    if (!s->attach(this)) {
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen attach failed\n");
        return false;
    }
    if (!s->start(this)) {
        s->detach(this);
        OSSafeReleaseNULL(s);
        IOLog("ErhaiTouch: native screen start failed\n");
        return false;
    }
    s->registerService();
    nativeReset(nativeRouter);
    IOLockLock(screenLock);
    screen = s;
    IOLockUnlock(screenLock);
    publishNativeProps();
    IOLog("ErhaiTouch: native touch screen published (%u-byte descriptor, displayUUID=%s)\n",
          kScreenDescriptor.length, uuid[0] ? uuid : "none");
    return true;
}

void ErhaiTouchHID::nativeDeferred(uint64_t now) {
    if (now - nativeDeferredTryMs < 500) return;
    nativeDeferredTryMs = now;
    char uuid[40]{};
    if (panelDisplayUuid(uuid, sizeof(uuid))) {
        IOLockLock(screenLock);
        strlcpy(nativeUuid, uuid, sizeof(uuid));
        IOLockUnlock(screenLock);
        IOLog("ErhaiTouch: native displayUUID found after %llu ms\n",
              (unsigned long long)(now - nativeDeferredStartMs));
    } else if (now - nativeDeferredStartMs < 60000) {
        return;
    } else {
        IOLog("ErhaiTouch: no NativeGopDisplay IOMFBUUID after 60 s; publishing native touch screen without displayUUID\n");
    }
    nativeDeferredStartMs = 0;
    publishNative();
}

void ErhaiTouchHID::nativeStatus(char *out, size_t size) {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    snprintf(out, size,
             "published=%u driver=%s dispint=%d builtin=%d collection=%d usage=%#x/%#x "
             "uuid=%s uuidservice=%d deferred=%u reports=%u sent=%u errors=%u dropped=%u "
             "downs=%u ups=%u cancels=%u palms=%u full=%u maxfingers=%u "
             "phase=%u wakes=%u reloads=%u skips=%u drained=%u "
             "irqlive=%u irqarmed=%u irqlatched=%u gpiolvl=%u intrcfg=%#x edges=%llu badcsum=%u "
             "pentype=%u penframes=%llu penrel=%u penf0=%u penbad=%u",
             published ? 1u : 0u, nativeDriver, nativeDispInt, nativeBuiltIn, nativeCollection,
             nativePage, nativeUsage, uuid[0] ? uuid : "none", nativeUuidOnService,
             nativeDeferredStartMs ? 1u : 0u, nativeRouter.reports,
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED), __atomic_load_n(&nativeErrors, __ATOMIC_RELAXED),
             __atomic_load_n(&nativeDropped, __ATOMIC_RELAXED), nativeRouter.downs, nativeRouter.ups,
             nativeRouter.cancels, nativeRouter.palms, nativeRouter.full, nativeRouter.maxFingers,
             unsigned(wakeState.phase), wakeState.wakes, wakeState.reloads,
             wakeState.aliveSkips, wakeState.drainedFrames,
             irqPin.live() ? 1u : 0u, irqHwArmed() ? 1u : 0u,
             (irqPin.ok && irqPin.latched()) ? 1u : 0u,
             interrupt.regs ? (interrupt.regs[1] & 1u) : 0u,
             interrupt.regs ? interrupt.regs[2] : 0u,
             (unsigned long long)edges, badChecksums,
             unsigned(__atomic_load_n(&penApplied, __ATOMIC_RELAXED)),
             (unsigned long long)__atomic_load_n(&penFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penReleases, __ATOMIC_RELAXED),
             __atomic_load_n(&penIdFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penBadChecksums, __ATOMIC_RELAXED));
}

void ErhaiTouchHID::injectStatusLine(char *out, size_t size) {
    snprintf(out, size, "inject=%u period_ms=%u played=%u refused=%u last=\"%s\"",
             injectEnabled ? 1u : 0u, injectPeriodMs, injectPlayed, injectRefused, injectStatus);
}

int ErhaiTouchHID::injectWrite(const char *text, unsigned len) {
    if (!injectEnabled || !injectLock || !injectNext || !irqPin.ok) return ENOTSUP;
    IOLockLock(injectLock);
    const unsigned err = injectParse(text, len, erhaitouchboard::panel_width, erhaitouchboard::panel_height, *injectNext);
    if (!err) __atomic_store_n(&injectPending, 1u, __ATOMIC_RELEASE);
    const unsigned segments = injectNext->count, ms = injectNext->totalMs;
    IOLockUnlock(injectLock);
    if (err) {
        snprintf(injectStatus, sizeof(injectStatus), "parse error at char %u", err);
        return EINVAL;
    }
    IOLog("ErhaiTouch: inject queued %u segments (%u ms)\n", segments, ms);
    kickWorker();
    return 0;
}

void ErhaiTouchHID::deliverNative(const NativeOut &o) {
    for (unsigned i = 0; i < o.count; ++i) {
        auto *report = IOBufferMemoryDescriptor::withBytes(o.report[i], kScreenReportBytes, kIODirectionNone);
        ErhaiTouchScreenHID *target = nullptr;
        if (screenLock) {
            IOLockLock(screenLock);
            target = screen;
            if (target) target->retain();
            IOLockUnlock(screenLock);
        }
        const IOReturn rc = !report ? kIOReturnNoMemory : target ? target->handleReport(report) : kIOReturnOffline;
        if (target) target->release();
        OSSafeReleaseNULL(report);
        if (rc == kIOReturnOffline) {
            __atomic_add_fetch(&nativeDropped, 1u, __ATOMIC_RELAXED);
            continue;
        }
        __atomic_add_fetch(&nativeSent, 1u, __ATOMIC_RELAXED);
        if (rc != kIOReturnSuccess && __atomic_add_fetch(&nativeErrors, 1u, __ATOMIC_RELAXED) <= 5)
            IOLog("ErhaiTouch: native handleReport %#x\n", rc);
    }
    if (o.noteCount) publishNativeProps();
}

void ErhaiTouchHID::cancelAllTouches() {
    contactsDown = false;
    if (!screen) return;
    NativeOut no;
    nativeCancel(nativeRouter, no);
    deliverNative(no);
}

void ErhaiTouchHID::processContacts(const InjectPoint *pts, unsigned count) {
    unsigned mask = 0;
    NativeContact nc[10];
    unsigned outCount = 0;
    for (unsigned i = 0; i < count && outCount < 10; ++i) {
        const unsigned id = pts[i].id;
        if (!id || id > 10 || (mask & (1u << (id - 1)))) continue;
        mask |= 1u << (id - 1);
        nc[outCount++] = NativeContact{uint8_t(id), pts[i].palm, pts[i].px, pts[i].py};
    }
    contactsDown = outCount != 0;
    if (!screen) return;
    NativeOut no;
    nativeUpdate(nativeRouter, nc, outCount, height, width, no);
    deliverNative(no);
}

void ErhaiTouchHID::playInject() {
    IOLockLock(injectLock);
    *injectPlay = *injectNext;
    __atomic_store_n(&injectPending, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(injectLock);

    const char *why = (shouldSleep() || wakeState.asleep()) ? "display asleep"
                    : (recoveryPending || wakeState.reloading()) ? "firmware recovery pending"
                    : wakeState.phase != erhaitouch::WakePhase::Active ? "touch wake state not active"
                    : (irqPin.live() && !irqHwArmed()) ? "touch GPIO162 interrupt not armed"
                    : !screen ? "native touch screen not published"
                    : contactsDown ? "a finger is on the panel"
                    : !nativeIdle(nativeRouter) ? "a touch is active" : nullptr;
    if (why) {
        ++injectRefused;
        snprintf(injectStatus, sizeof(injectStatus), "refused %u: %s", injectRefused, why);
        publishNativeProps();
        IOLog("ErhaiTouch: inject %s\n", injectStatus);
        return;
    }

    const InjectScript &sc = *injectPlay;
    const uint32_t downsBefore = nativeRouter.downs, upsBefore = nativeRouter.ups;
    const uint32_t cancelsBefore = nativeRouter.cancels;
    const uint32_t sentBefore = __atomic_load_n(&nativeSent, __ATOMIC_RELAXED);
    const uint64_t t0 = nowMs();
    uint32_t frames = 0;
    InjectPoint pts[kInjectMaxContacts], first[kInjectMaxContacts];
    unsigned firstCount = 0;
    uint64_t moveAbs = 0;
    for (uint32_t t = 0;; t += injectPeriodMs) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        if (t > sc.totalMs) t = sc.totalMs;
        const unsigned n = injectAt(sc, t, pts);
        if (!frames) {
            firstCount = n;
            memcpy(first, pts, sizeof(InjectPoint) * n);
        } else if (!moveAbs && n && n == firstCount) {
            for (unsigned j = 0; j < n; ++j)
                if (pts[j].px != first[j].px || pts[j].py != first[j].py) { moveAbs = mach_absolute_time(); break; }
        }
        processContacts(pts, n);
        ++frames;
        if (t >= sc.totalMs) break;
        // Pace synthetic keyframes to script timestamps (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
        const uint64_t due = t0 + t + injectPeriodMs, cur = nowMs();
        if (due > cur) IOSleep(uint32_t(due - cur));
    }
    // Ensure every injected finger lifts cleanly after the final segment (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
    for (unsigned k = 0; k < 4 && (contactsDown || !nativeIdle(nativeRouter)); ++k) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        IOSleep(injectPeriodMs);
        processContacts(nullptr, 0);
        ++frames;
    }
    ++injectPlayed;
    // move_abs: mach_absolute_time() just before the first frame whose contacts moved from the script's first frame went to HID
    // (0: nothing moved), the start of a touch-to-display latency sample (userland/bench touchlat).
    snprintf(injectStatus, sizeof(injectStatus),
             "played %u: %u frames in %llu ms; reports=%u downs=%u ups=%u cancels=%u move_abs=%llu",
             injectPlayed, frames, (unsigned long long)(nowMs() - t0),
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED) - sentBefore,
             nativeRouter.downs - downsBefore, nativeRouter.ups - upsBefore, nativeRouter.cancels - cancelsBefore,
             (unsigned long long)moveAbs);
    publishNativeProps();
    IOLog("ErhaiTouch: inject %s\n", injectStatus);
}

IOReturn ErhaiTouchHID::requestRotation(uint64_t degrees) {
    if (degrees > 270 || !pat_valid(degrees)) return kIOReturnBadArgument;
    lockForArbitration();
    bool published = setProperty(PAT_PROPERTY, degrees, 32);
    if (published) pat_request(&rotation, degrees);
    unlockForArbitration();
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn ErhaiTouchHID::setProperties(OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    if(dict && dict->getObject("ErhaiPenType")){
        auto *type=OSDynamicCast(OSNumber,dict->getObject("ErhaiPenType"));
        if(!type || dict->getCount()!=1)return kIOReturnBadArgument;
        const uint64_t v=type->unsigned64BitValue();
        if(v>pianotouch::stylus::kPenTypeMax)return kIOReturnBadArgument;
        if(callerPrivilege(current_task())==CallerPrivilege::None)return kIOReturnNotPrivileged;
        __atomic_store_n(&penWanted,uint32_t(v),__ATOMIC_RELEASE);
        kickWorker();
        return kIOReturnSuccess;
    }
    auto *value = dict ? dict->getObject(PAT_PROPERTY) : nullptr;
    if (!value) return IOService::setProperties(properties);
    auto *number = OSDynamicCast(OSNumber, value);
    if (!number || dict->getCount() != 1) return kIOReturnBadArgument;
    if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
    return requestRotation(number->unsigned64BitValue());
}

IOReturn ErhaiTouchHID::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                             void *p3, void *p4) {
    if (name && name->isEqualTo(PAT_FUNCTION)) return requestRotation(reinterpret_cast<uintptr_t>(p1));
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool ErhaiTouchHID::download(const uint8_t *image) {
    // The active GOP panel owns the rails and the shared reset GPIO (nt36536.c msleep(500)).
    IOSleep(500);
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || shouldSleep()) return false;
    word(0x1fb43e, 0x69); IOSleep(5);
    const uint8_t zeros[6]{}, expected[] = {0x15,0x0e,0x00,0x23,0x65,0x03};
    uint8_t id[6];
    write(0x1fb104, zeros, sizeof(zeros));
    // Linux leaves the trim page selected between the dummy write and read.
    sampleBus(8);
    begin();
    uint8_t addressRx = byte<true>(0x04);
    uint8_t dummyRx = byte(0);
    for (auto &v : id) v = byte(0);
    end();
    IOLog("ErhaiTouch: trim %02x %02x %02x %02x %02x %02x\n", id[0],id[1],id[2],id[3],id[4],id[5]);
    // Byte two is unmasked in the silicon trim table.
    if (id[0]!=expected[0] || id[1]!=expected[1] || memcmp(id+3,expected+3,3)) {
        IOLog("ErhaiTouch: trim prefix RX %02x %02x; GPIO48..51 high mask=%x low mask=%x output mismatch=%x\n",
              addressRx, dummyRx, seenHigh, seenLow, mismatched);
        return false;
    }
    uint8_t cascadeMode;
    read(0x1fb12c,&cascadeMode,1);
    if (cascadeMode&1) return readFailed("cascade", &cascadeMode, 1);
    word(0x1fb43e, 0x69); IOSleep(5);
    struct Part { uint32_t addr, offset, size, crc; };
    constexpr Part parts[] = {
        {0,0x250,0x1fe44,0xa6b863ae}, {0x100000,0x22000,0x159f8,0xdf14ad7e},
        {0x1159f8,0,0x100,0}, {0x115af8,0x100,0x100,0}
    };
    for (unsigned i=0; i<2; ++i) {
        uint32_t reg = 0x1fcc30 + 16*i;
        word(reg, parts[i].addr, 3); word(reg+4, parts[i].size-1, 3); word(reg+8, parts[i].crc, 4);
    }
    word(0x1fc825, 0x56);
    for (const auto &part : parts)
        for (unsigned n=0; n<part.size; n+=1024)
            write(part.addr+n, image+part.offset+n, MIN(1024u,part.size-n));
    uint8_t state = 0xff;
    for (unsigned n=0; n<200 && state; ++n) { read(0x1fc825,&state,1); if (state) IOSleep(1); }
    if (state) return readFailed("SRAM copy", &state, 1);
    word(0x130960,0); word(0x130950,0xae); word(0x1fb50d,1);
    for (unsigned n=0; n<11; ++n) {
        IOSleep(10); read(0x130960,&state,1);
        if (state>=0xa0 && state<=0xaf) break;
    }
    if (state<0xa0 || state>0xaf) return readFailed("boot state", &state, 1);
    uint8_t info[38];
    read(0x130978,info,sizeof(info));
    if (unsigned(info[0])+info[1]!=255) return readFailed("firmware info", info, sizeof(info));
    bootFwVer = info[0];
    wakeState.expectedFwVer = info[0];
    wide = info[12] == 0xf1;
    IOLog("ErhaiTouch: firmware %02x, %u-bit coordinates\n",info[0],wide?16:12);
    IOSleep(35);
    word(0x130950,0x017b,2);
    for (unsigned n=0; n<10; ++n) { IOSleep(10); read(0x130950,&state,1); if (!state) {penKnown=false;applyPenScan();return true;} }
    return readFailed("pen mailbox", &state, 1);
}

bool ErhaiTouchHID::report() {
    uint8_t frame[120];
    read(0x130900,frame,sizeof(frame));
    // Linux nt36536.c nvt_fw_recovery: six 0x77 bytes request firmware recovery.
    if (erhaitouch::isRecoveryFrame(frame, sizeof(frame))) {
        recoveryPending = true;
        releasePen();
        cancelAllTouches();
        return false;
    }
    // Validate the 65-byte touch half before parsing fingers or pen (yzddmr6/linux-sm8750@e87020348141
    // drivers/input/touchscreen/nt36536/nt36536.c:892-898, 1006).
    uint8_t sum=0;
    for (unsigned i=0; i<65; ++i) sum+=frame[i];
    if (sum) {
        ++badChecksums;
        return true;
    }
    if(__atomic_load_n(&penApplied, __ATOMIC_RELAXED)){
        const uint8_t penId = frame[65];
        pianotouch::stylus::PenSample sample;
        const auto kind = penCodec.decodeFrame(frame, sizeof(frame), sample);
        if (kind == pianotouch::stylus::PenDecode::Sample) {
            if(!penReport[1]) penAngle=__atomic_load_n(&rotation.requested,__ATOMIC_RELAXED);
            __atomic_add_fetch(&penFrames, 1u, __ATOMIC_RELAXED);
            sample = pianotouch::stylus::mapSensorPen(sample, penAngle);
            pianotouch::stylus::packPenReport(sample, 0, penReport, sizeof(penReport));
            sendPen();
        } else if (kind == pianotouch::stylus::PenDecode::Release) {
            if (releasePen()) __atomic_add_fetch(&penReleases, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0xf0) {
            __atomic_add_fetch(&penIdFrames, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0x01) {
            __atomic_add_fetch(&penBadChecksums, 1u, __ATOMIC_RELAXED);
        }
    }
    InjectPoint pts[10];
    unsigned count = 0, mask = 0;
    for (unsigned slot = 0; slot < 10; ++slot) {
        const auto *p = frame + 6 * slot;
        unsigned id = p[0] >> 3, status = p[0] & 7;
        if (!id || id > 10 || (status != 1 && status != 2) || (mask & (1u << (id - 1)))) continue;
        int x = wide ? ((p[1] << 8) | p[2]) / 10 : (p[1] << 4) | (p[3] >> 4);
        int y = wide ? ((p[3] << 8) | p[4]) / 10 : (p[2] << 4) | (p[3] & 15);
        if (x >= width || y >= height) continue;
        mask |= 1u << (id - 1);
        pts[count++] = InjectPoint{uint8_t(id), false, y, width - 1 - x};
    }
    processContacts(pts, count);
    return true;
}

void ErhaiTouchHID::displayPowerChanged(void *, int state) {
    const uint32_t dark = state == pianodisplay::kOff ? 1u : 0u;
    ErhaiTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t || __atomic_load_n(&t->stopping, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&t->displayDark, dark, __ATOMIC_ACQ_REL) != dark)
        t->kickWorker();
}

IOReturn ErhaiTouchHID::sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t) {
    auto *self = static_cast<ErhaiTouchHID *>(target);
    auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    switch (type) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&self->systemAsleep, 1u, __ATOMIC_RELEASE);
        if ((self->irqPin.ok || self->pollAdded) && self->screenLock && note && note->powerRef) {
            IOLockLock(self->screenLock);
            void *stale = self->pendingSleepRef;
            self->pendingSleepRef = note->powerRef;
            IOLockUnlock(self->screenLock);
            if (stale) acknowledgeSleepWakeNotification(stale);
            // ErhaiPump.cpp kSleepAckUs: allow up to 5 s for the worker to park SPI before s2idle.
            note->returnValue = 5000000;
        }
        self->kickWorker();
        break;
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn:
        __atomic_store_n(&self->systemAsleep, 0u, __ATOMIC_RELEASE);
        self->kickWorker();
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}

void ErhaiTouchHID::ackPendingSleep() {
    if (!screenLock) return;
    IOLockLock(screenLock);
    void *ref = pendingSleepRef;
    pendingSleepRef = nullptr;
    IOLockUnlock(screenLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

bool ErhaiTouchHID::checkFirmwareAlive() {
    uint8_t resetState = 0;
    read(0x130960, &resetState, 1);
    uint8_t fwPair[2]{};
    read(0x130978, fwPair, sizeof(fwPair));
    return erhaitouch::bootSignatureOk(resetState, fwPair[0], fwPair[1], nullptr, bootFwVer);
}

bool ErhaiTouchHID::reloadCascadeFirmware() {
    IOBufferMemoryDescriptor *owned = nullptr;
    IOBufferMemoryDescriptor *img = firmware;
    if (!img) img = owned = loadImage();
    const bool ok = img && download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
    OSSafeReleaseNULL(owned);
    if (ok && irqPin.ok) irqPin.clear();
    recoveryPending = !ok;
    setProperty("TouchRecoveryFailed", !ok);
    IOLog("ErhaiTouch: cascade firmware reload %s\n", ok ? "succeeded" : "failed");
    return ok;
}

// Both execution paths serialize SPI transfers on their sole worker through TouchWakeMachine.
uint32_t ErhaiTouchHID::serviceStep() {
    struct Ops {
        ErhaiTouchHID *self;
        void onSleep() {
            if (self->irqPin.ok) self->irqPin.mask();
            self->releasePen();
            self->cancelAllTouches();
            self->ackPendingSleep();
        }
        void syncPenAndUuid() {
            if (self->nativeDeferredStartMs) self->nativeDeferred(nowMs());
            uint32_t want = __atomic_load_n(&self->penWanted, __ATOMIC_ACQUIRE);
            const uint8_t applied = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
            if (!self->penKnown || want != applied) {
                if (!self->applyPenScan(uint8_t(want))) {
                    const uint32_t current = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
                    __atomic_compare_exchange_n(&self->penWanted, &want, current, false,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
                }
            }
        }
        bool checkFirmwareAlive() { return self->checkFirmwareAlive(); }
        bool reloadFirmware() { return self->reloadCascadeFirmware(); }
        bool irqLatched() { return self->irqPin.latched(); }
        void maskAndClearIrq() {
            self->irqPin.mask();
            self->irqPin.clear();
        }
        void armIrq() {
            if (self->irqPin.live()) self->irqPin.arm();
        }
        bool readFrame() {
            ++self->edges;
            return self->report();
        }
    } ops{this};

    if (recoveryPending) wakeState.requestRecovery();
    const uint32_t waitMs = wakeState.step(ops, shouldSleep(), irqPin.live(), nativeDeferredStartMs != 0);
    recoveryPending = wakeState.forceReload;
    const bool asleepNow = wakeState.asleep();
    if (asleepNow != publishedAsleep || wakeState.wakes != publishedWakes ||
        wakeState.reloads != publishedReloads || wakeState.aliveSkips != publishedSkips) {
        publishedAsleep = asleepNow;
        publishedWakes = wakeState.wakes;
        publishedReloads = wakeState.reloads;
        publishedSkips = wakeState.aliveSkips;
        setProperty("TouchDisplayAsleep", asleepNow);
        setProperty("TouchWakeCount", uint64_t(wakeState.wakes), 32);
        setProperty("TouchWakeReloads", uint64_t(wakeState.reloads), 32);
        setProperty("TouchWakeAliveSkips", uint64_t(wakeState.aliveSkips), 32);
        setProperty("TouchIrqLive", irqPin.live());
        setProperty("TouchIrqArmed", irqHwArmed());
    }
    return waitMs;
}

void ErhaiTouchHID::pollTick(OSObject *owner, IOTimerEventSource *timer) {
    auto *dev = static_cast<ErhaiTouchHID *>(owner);
    if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) return;
    const uint32_t waitMs = dev->serviceStep();
    if (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) && !dev->shouldSleep()) {
        const uint32_t nextMs = dev->wakeState.forceReload ? waitMs : erhaitouch::kDrainYieldMs;
        timer->setTimeoutMS(nextMs ? nextMs : erhaitouch::kDrainYieldMs);
    }
}

void ErhaiTouchHID::waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs) {
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        pianoirq::generation(event) != seen ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE)))
        return;
    const uint32_t clampedMs = waitMs ? waitMs : 1u;
    // PianoIrq.h waitFor: 1/8 leeway on intervals >= 20 ms for kernel timer coalescing.
    const uint32_t leewayMs = clampedMs >= erhaitouch::kFallbackPollMs ? clampedMs / 8u : 0u;
    uint64_t waitAbs = 0, leewayAbs = 0;
    nanoseconds_to_absolutetime(uint64_t(clampedMs) * 1000000ULL, &waitAbs);
    nanoseconds_to_absolutetime(uint64_t(leewayMs) * 1000000ULL, &leewayAbs);
    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(const_cast<uint32_t *>(event)), THREAD_UNINT,
                                     leewayMs ? TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY
                                              : TIMEOUT_URGENCY_SYS_NORMAL,
                                     mach_absolute_time() + waitAbs, leewayAbs);
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        pianoirq::generation(event) != seen ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE))) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

// The shared primary handler masks GPIO162; this thread owns all SPI transfers.
void ErhaiTouchHID::irqThread(void *context, wait_result_t) {
    auto *dev = static_cast<ErhaiTouchHID *>(context);
    auto *event = &dev->irqPin.s->gen[dev->irqPin.slot];
    while (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) {
        const uint32_t seen = pianoirq::generation(event);
        const uint32_t waitMs = dev->serviceStep();
        if (dev->injectEnabled && __atomic_load_n(&dev->injectPending, __ATOMIC_ACQUIRE)) {
            dev->playInject();
            continue;
        }
        dev->waitWorker(event, seen, waitMs);
    }
    dev->irqPin.mask();
    dev->ackPendingSleep();
    __atomic_store_n(&dev->running, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void ErhaiTouchHID::releaseBus() {
    unregisterTouchSysctls();
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    if (pollAdded) {
        pollTimer->cancelTimeout();
        pollLoop->removeEventSource(pollTimer);
        pollAdded = false;
    }
    OSSafeReleaseNULL(pollTimer);
    OSSafeReleaseNULL(pollLoop);
    if (irqPin.ok) {
        pianoirq::kick(&irqPin.s->gen[irqPin.slot]);
        while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) IOSleep(1);
        irqPin.mask();
        // The shared dispatcher retains its slot storage for the life of the kernel.
        __atomic_store_n(&irqPin.s->gpio1[irqPin.slot], 0u, __ATOMIC_RELEASE);
        irqPin.ok = false;
    }
    ackPendingSleep();
    OSSafeReleaseNULL(firmware);
    if (eventPublished) { eventPublished->remove(); eventPublished = nullptr; }
    if (screen) {
        cancelAllTouches();
        IOLockLock(screenLock);
        ErhaiTouchScreenHID *old = screen;
        screen = nullptr;
        IOLockUnlock(screenLock);
        if (old) { old->terminate(kIOServiceSynchronous); old->release(); }
    }
    if (screenLock) { IOLockFree(screenLock); screenLock = nullptr; }
    if (injectLock) { IOLockFree(injectLock); injectLock = nullptr; }
    if (injectNext) { IOFreeData(injectNext, sizeof(InjectScript)); injectNext = nullptr; }
    if (injectPlay) { IOFreeData(injectPlay, sizeof(InjectScript)); injectPlay = nullptr; }
    if(pen){releasePen();pen->terminate(kIOServiceSynchronous);pen->release();pen=nullptr;}
    if (configured) {
        interrupt.regs[2]=interrupt.intr;
        interrupt.regs[0]=interrupt.control;
        for (auto &pin : bus) { pin.regs[2]=pin.intr; pin.regs[1]=pin.output; pin.regs[0]=pin.control; }
        configured=false;
    }
    OSSafeReleaseNULL(interrupt.map);
    for (auto &pin : bus) OSSafeReleaseNULL(pin.map);
}

bool ErhaiTouchHID::start(IOService *provider) {
    injectEnabled = bootArgU32("erhai-touch-inject", 0) != 0;

    firmware = loadImage();
    if (!firmware) { IOLog("ErhaiTouch: missing or invalid %s\n",firmwarePath); return false; }
    bool ready=interrupt.open(irq);
    for (unsigned i=0; ready && i<4; ++i) ready=bus[i].open(miso+i);
    if (ready) {
        configured=true;
        // Claim the GPIO mux as inputs, preload CS inactive first, then enable outputs.
        for (unsigned i=0; i<4; ++i) {
            bus[i].configure(i%2?1:2,false);
            // GPIO48..51 carry SPI, never an interrupt in this driver.
            bus[i].regs[2] = bus[i].intr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
        bus[cs-miso].set(true); bus[clk-miso].set(false); bus[mosi-miso].set(false);
        bus[cs-miso].configure(1,true);
        bus[clk-miso].configure(2,true);
        bus[mosi-miso].configure(1,true);
        interrupt.configure(3,false);
        __builtin_arm_dsb(0xf);
        ready = interrupt.hasDirection(false);
        for (unsigned i=0; i<4; ++i) ready &= bus[i].hasDirection(i!=0);
        if (ready) ready=download(static_cast<const uint8_t *>(firmware->getBytesNoCopy()));
        else IOLog("ErhaiTouch: GPIO mux/direction readback failed\n");
    }
    if (!ready) { dumpPins(); releaseBus(); IOLog("ErhaiTouch: controller startup failed\n"); return false; }
    interrupt.regs[2]=(interrupt.intr & ~0x1fu) | 0x1a;
    interrupt.regs[3]=0;
    nativeReset(nativeRouter);
    setProperty(PAT_PROPERTY, 0ULL, 32);
    setProperty("Built-In",true);
    if (!IOService::start(provider)) { releaseBus(); return false; }
    pen=new ErhaiStylusHID;
    if(!pen || !pen->init()){OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    if(!pen->attach(this)){OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    if(!pen->start(this)){pen->detach(this);OSSafeReleaseNULL(pen);releaseBus();IOService::stop(provider);return false;}
    pen->registerService();

    screenLock = IOLockAlloc();
    if (!screenLock) { releaseBus(); IOService::stop(provider); return false; }
    if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
        eventPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching,
                                                            eventServicePublished, this, nullptr);
        matching->release();
    }
    if (panelDisplayUuid(nativeUuid, sizeof(nativeUuid))) {
        publishNative();
    } else {
        nativeDeferredStartMs = nowMs();
        nativeDeferredTryMs = nativeDeferredStartMs;
        publishNativeProps();
        IOLog("ErhaiTouch: waiting for NativeGopDisplay IOMFBUUID before publishing native touch screen\n");
    }

    if (injectEnabled) {
        injectLock = IOLockAlloc();
        injectNext = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        injectPlay = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        if (!injectLock || !injectNext || !injectPlay) {
            injectEnabled = false;
            IOLog("ErhaiTouch: dev injection allocation failed\n");
        }
    }

    char why[160]{};
    const bool irqOk = irqPin.open("ErhaiTouch", irq, reinterpret_cast<uintptr_t>(interrupt.regs),
                                   pianoirq::tlmm::Trigger::falling, why, sizeof why, false);
    registerTouchSysctls(this, irqOk && injectEnabled);
    gDisplay.start(&ErhaiTouchHID::displayPowerChanged, nullptr);
    __atomic_store_n(&displayDark, gDisplay.dark() ? 1u : 0u, __ATOMIC_RELEASE);
    sleepNotifier = registerSleepWakeInterest(&ErhaiTouchHID::sleepWakeEntry, this);
    if (!irqOk) {
        IOLog("ErhaiTouch: IRQ setup failed: %s; falling back to 2 ms polling\n", why);
        // open() leaves the pin masked with raw-status latching enabled.
        pollLoop = IOWorkLoop::workLoop();
        pollTimer = IOTimerEventSource::timerEventSource(this, pollTick);
        pollAdded = pollLoop && pollTimer && pollLoop->addEventSource(pollTimer) == kIOReturnSuccess;
        if (!pollAdded) {
            IOLog("ErhaiTouch: polling worker setup failed\n");
            releaseBus(); IOService::stop(provider); return false;
        }
        pollTimer->setTimeoutMS(erhaitouch::kDrainYieldMs);
        registerService();
        return true;
    }
    thread_t worker = nullptr;
    running = 1;
    if (kernel_thread_start(irqThread, this, &worker) != KERN_SUCCESS) {
        running = 0;
        releaseBus(); IOService::stop(provider); return false;
    }
    thread_deallocate(worker);
    registerService();
    return true;
}
void ErhaiTouchHID::stop(IOService *provider) {
    releaseBus();
    IOService::stop(provider);
}
