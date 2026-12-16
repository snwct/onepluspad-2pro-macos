// SPDX-License-Identifier: BSD-2-Clause-Patent
// GENI serial clock/line setup follows Sm8750Bluetooth/GeniUart.h and BtBringup.h,
// UniXNU-xiaomipad8pro 3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// The SE0 clocks/pins follow gcc-sm8750.c and sm8750-erhai.dts in Linux
// 658c139dd9f3f51acd019545febb65f7a7956be2. The serial engine belongs to the cover.
#include "KeyboardUart.h"
#include "KeyboardBoard.h"
#include "../../../common/geni/GeniSerial.h"
#include "GeniDma.h"
#include "QupDma.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <Sm8750TlmmIrq.h>
extern "C" volatile uint32_t sm8750_gcc_vote_owner;
namespace erhaiuart {
using namespace geni;
namespace {
struct Region {
    IOMemoryMap *map; uintptr_t va;
    bool open(uint64_t addr,unsigned bytes) {
        if(va) return true;
        IODeviceMemory *mem=IODeviceMemory::withRange(addr,bytes);
        map=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(mem) mem->release();
        va=map?map->getVirtualAddress():0;
        return va!=0;
    }
    uint32_t get(unsigned offset) const {
        uint32_t v; asm volatile("ldr %w0, [%1]":"=r"(v):"r"(va+offset):"memory");return v;
    }
    void set(unsigned offset,uint32_t v) {
        asm volatile("str %w0, [%1]\n dsb sy"::"r"(v),"r"(va+offset):"memory");
    }
};
Region se,wrapper,gcc;
struct Pin {
    Region region; uint32_t before;
    bool open(unsigned number) {
        if(region.va) return true;
        if(!region.open(erhaiboard::tlmm+uint64_t(number)*4096,4096))return false;
        before=region.get(0);return true;
    }
    void config(unsigned mux,unsigned drive,unsigned bias,bool output) {
        uint32_t cfg=(before&~0x3ffu)|mux<<2|drive<<6|bias|(output?0x200:0);
        if(cfg&(1u<<11)) cfg|=1u<<12;
        region.set(0,cfg);
    }
    void level(bool on){region.set(4,on?2:0);}
    void requestOutput(bool high) {
        // gpiod_direction_output sets the latch before OE. A GPIO request
        // selects GPIO mux but keeps the inherited bias and drive strength.
        level(high);
        uint32_t cfg=(before&~(0xfu<<2))|0x200u;
        if(cfg&(1u<<11)) cfg|=1u<<12;
        region.set(0,cfg);
    }
};
Pin txPin,rxPin,direction,supply,detect,hall;
unsigned savedClkSel,savedMClk,savedSClk,rcg[4],rxDepth,votesAdded,serialInterrupts;
volatile uint32_t wakeGen;
sm8750tlmm::Pin detectIrq{}, hallIrq{};
erhaiwire::GpioIrqState gpioIrqs{};
bool gpioIrqsResolved;
volatile uint32_t detectRelayRunning, hallRelayRunning;
volatile uint32_t relayStop;
uint32_t detectRelayInitSeen, hallRelayInitSeen;
uint64_t detectIrqCounter, hallIrqCounter;
bool clocked,originalClockSaved,programmedRcg,irqAttached,receiver,transmitting;
IOSimpleLock *irqLock;
RxIrqObservation observedRxIrqs;
IOService *transportOwner;
uint8_t received[erhaikbdma::rxSize];
unsigned rxAvailable,rxAt,lastRxLength,rxCompletions,rxBadLength,rxParity,rxBreak,rxAhb,txAhb;
unsigned firstRxLength,rxDmaBits,txDmaBits,txMainBits;
bool rxSubmitted,txSubmitted,halted;
const char *ioFault;

// Linux geni-se.h: command overrun/illegal/failure, UART GP0..3, FIFO read/write errors.
constexpr unsigned rxFifoWriteError=1u<<25;
constexpr unsigned rxErrorMask=0x0eu|(0x0fu<<9)|(1u<<24)|rxFifoWriteError;
constexpr unsigned geniClkCtrlRo=0x60;
constexpr unsigned voteMask=0xfu|(1u<<erhaiboard::engine_vote_bit);
uint64_t micros() {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool votes(bool on) {
    const uint64_t end=micros()+50000;
    for(;;) {
        uint32_t old=0;
        if(__atomic_compare_exchange_n(&sm8750_gcc_vote_owner,&old,0x454b4244,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))break;
        if(micros()>=end)return false;
        IODelay(10);
    }
    uint32_t value=gcc.get(erhaiboard::vote_register), next=value;
    if(on) {
        votesAdded=voteMask&~value; next|=voteMask;
    } else {
        // The wrapper clock votes are shared; retain them if another QUP client still has a vote.
        next &= ~(votesAdded&(1u<<erhaiboard::engine_vote_bit));
        if(!(next&~0xfu))next &= ~(votesAdded&0xfu);
    }
    gcc.set(erhaiboard::vote_register,next);
    bool ok=(gcc.get(erhaiboard::vote_register)&voteMask)==(next&voteMask);
    __atomic_store_n(&sm8750_gcc_vote_owner,0,__ATOMIC_RELEASE);
    return ok;
}
bool updateClock() {
    const unsigned r=erhaiboard::engine_rcg;
    gcc.set(r,gcc.get(r)|1);
    uint64_t end=micros()+2000;
    while(gcc.get(r)&1)if(micros()>=end)return false;
    return true;
}
unsigned rate(unsigned cfg,unsigned m,unsigned negN) {
    const unsigned parent=(cfg>>8)&7, div=cfg&31;
    uint64_t hz=parent==0?19200000:parent==1?600000000:parent==6?300000000:0;
    if(div) hz=hz*2/(1+div);
    if((cfg>>12)&3) {
        const unsigned num=m&0xffff,den=(~negN&0xffff)+num;
        hz=den?hz*num/den:0;
    }
    return hz;
}
bool uartClock(unsigned version,unsigned (&rates)[8],unsigned &levels) {
    unsigned r=erhaiboard::engine_rcg;
    savedClkSel=se.get(kClkSel);savedMClk=se.get(kSerMClkCfg);savedSClk=se.get(kSerSClkCfg);
    for(unsigned i=0;i<4;++i)rcg[i]=gcc.get(r+4+4*i);
    originalClockSaved=true;
    if(gcc.get(r+0x14)&1) {
        levels=8;
        for(unsigned i=0;i<levels;++i)rates[i]=rate(gcc.get(r+0x1c+4*i),gcc.get(r+0x5c+4*i),gcc.get(r+0x9c+4*i));
        return true;
    }
    // gcc_qupv3_wrap2_s0_clk_src uses the wrap1_s0 frequency table. Both exact
    // source rates use GPLL0_EVEN (300 MHz), /1 and fractional mode.
    const unsigned m=sampling(version)==16?768:1536,n=15625;
    rates[0]=erhaiboard::baud*sampling(version);levels=1;
    if(rate(rcg[0],rcg[1],rcg[2])==rates[0])return true;
    programmedRcg=true;
    gcc.set(r+8,(rcg[1]&~0xffffu)|m);
    gcc.set(r+12,(rcg[2]&~0xffffu)|(~(n-m)&0xffff));
    gcc.set(r+16,(rcg[3]&~0xffffu)|(~n&0xffff));
    gcc.set(r+4,(rcg[0]&~0x371fu)|(2u<<12)|(6u<<8)|1);
    return updateClock() && rate(gcc.get(r+4),gcc.get(r+8),gcc.get(r+12))==rates[0];
}
void primary(void*) {
    // The SPI is level-high. Mask the peripheral output before ArmCpu EOIs it.
    IOSimpleLockLock(irqLock);
    if(receiver) se.set(kSeIrqEn,0);
    IOSimpleLockUnlock(irqLock);
    __atomic_add_fetch(&serialInterrupts,1,__ATOMIC_RELAXED);
    notify();
}
bool cancel(unsigned active,unsigned ctl,unsigned status,unsigned clear) {
    if(!(se.get(kGeniStatus)&active))return true;
    se.set(ctl,kCmdCancel);
    uint64_t end=micros()+1000;
    while(!(se.get(status)&kIrqCmdCancel) && micros()<end){}
    if(se.get(kGeniStatus)&active) {
        se.set(ctl,kCmdAbort);end=micros()+1000;
        while((se.get(kGeniStatus)&active) && micros()<end){}
    }
    se.set(clear,se.get(status));
    return !(se.get(kGeniStatus)&active);
}
struct TlmmOps {
    void maskDetect() { if (detectIrq.ok) detectIrq.mask(); }
    void clearDetect() { if (detectIrq.ok) detectIrq.clear(); }
    void armDetect() { if (detectIrq.ok) detectIrq.arm(); }
    uint32_t detectGen() const { return detectIrq.gen(); }
    void maskHall() { if (hallIrq.ok) hallIrq.mask(); }
    void clearHall() { if (hallIrq.ok) hallIrq.clear(); }
    void armHall() { if (hallIrq.ok) hallIrq.arm(); }
    uint32_t hallGen() const { return hallIrq.gen(); }
    bool detectLive() const {
        return detectIrq.live() && __atomic_load_n(&detectRelayRunning, __ATOMIC_ACQUIRE) != 0;
    }
    bool hallLive() const {
        return hallIrq.live() && __atomic_load_n(&hallRelayRunning, __ATOMIC_ACQUIRE) != 0;
    }
    bool isLive() const { return detectLive() && hallLive(); }
};
void detectIrqRelay(void *, wait_result_t) {
    uint32_t seen = __atomic_load_n(&detectRelayInitSeen, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!detectIrq.live() || __atomic_load_n(&relayStop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&detectRelayRunning, 0u, __ATOMIC_RELEASE);
            notify();
            return;
        }
        // Bounded 60 s wait matching Sm8750Irq.h wakeLogMs (no untimed assert_wait).
        detectIrq.wait(seen, erhaiwire::kIdleWatchdogMs);
        const uint32_t nowGen = detectIrq.gen();
        if (nowGen != seen) {
            seen = nowGen;
            notify();
        }
        if (!detectIrq.live() || __atomic_load_n(&relayStop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&detectRelayRunning, 0u, __ATOMIC_RELEASE);
            notify();
            return;
        }
    }
}
void hallIrqRelay(void *, wait_result_t) {
    uint32_t seen = __atomic_load_n(&hallRelayInitSeen, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!hallIrq.live() || __atomic_load_n(&relayStop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&hallRelayRunning, 0u, __ATOMIC_RELEASE);
            notify();
            return;
        }
        // Bounded 60 s wait matching Sm8750Irq.h wakeLogMs (no untimed assert_wait).
        hallIrq.wait(seen, erhaiwire::kIdleWatchdogMs);
        const uint32_t nowGen = hallIrq.gen();
        if (nowGen != seen) {
            seen = nowGen;
            notify();
        }
        if (!hallIrq.live() || __atomic_load_n(&relayStop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&hallRelayRunning, 0u, __ATOMIC_RELEASE);
            notify();
            return;
        }
    }
}
}
uint64_t milliseconds(){return micros()/1000;}
unsigned generation(){return sm8750irq::generation(&wakeGen);}
void notify(){sm8750irq::kick(&wakeGen);}
unsigned irqCount(){return __atomic_load_n(&serialInterrupts,__ATOMIC_RELAXED);}
RxIrqObservation rxIrqs(){return observedRxIrqs;}
void wait(unsigned observed,unsigned timeoutMs) {
    sm8750irq::waitFor(&wakeGen,observed,timeoutMs);
}
bool setupPins() {
    irqLock=IOSimpleLockAlloc();
    if(!irqLock)return false;
    if(!direction.open(erhaiboard::direction_pin)||!supply.open(erhaiboard::supply_pin)||
       !detect.open(erhaiboard::detect_pin)||!txPin.open(erhaiboard::tx_pin)||!rxPin.open(erhaiboard::rx_pin))return false;
    direction.requestOutput(false);
    supply.requestOutput(false);
    detect.config(0,0,3,false);
    txPin.config(0,3,0,false);rxPin.config(1,0,0,false);
    return true;
}
bool pollGpioIrqAttach(IOService *owner, bool currentlyPowered) {
    if (gpioIrqsResolved) return false;
    // Wait until ErhaiTouch has cleared UEFI's touch GPIO 162 and published Sm8750TlmmIrq in IOResources;
    // calling sm8750tlmm::shared() from early IOPlatformExpertDevice boot would scan GPIO 162 as foreign
    // and publish kStateRefused, poisoning SPI 208 for ErhaiTouch, ErhaiPenCharger, and ErhaiPump.
    IOService *resources = IOService::getResourceService();
    OSData *res = resources ? OSDynamicCast(OSData, resources->getProperty(sm8750irq::tlmm::kResource)) : nullptr;
    if (!res) return false;
    gpioIrqsResolved = true;

    TlmmOps ops{};
    const bool maskDetect = currentlyPowered || halted || gpioIrqs.powered;
    char why[160] = {};
    const auto *sharedTbl = res->getLength() == sizeof(sm8750irq::tlmm::Shared)
                                ? static_cast<const sm8750irq::tlmm::Shared *>(res->getBytesNoCopy())
                                : nullptr;
    if (!sharedTbl || sharedTbl->magic != sm8750irq::tlmm::kMagic ||
        sharedTbl->version != sm8750irq::tlmm::kVersion) {
        snprintf(why, sizeof why, "%s layout mismatch", sm8750irq::tlmm::kResource);
    } else if (sharedTbl->state != sm8750irq::tlmm::kStateUp) {
        snprintf(why, sizeof why, "%s state=%u", sm8750irq::tlmm::kResource, sharedTbl->state);
    } else if (!hall.open(erhaiboard::hall_gpio)) {
        snprintf(why, sizeof why, "hall gpio%u TLMM page unavailable", erhaiboard::hall_gpio);
    } else {
        const bool detectOk = detectIrq.open("ErhaiKeyboard", erhaiboard::detect_pin, detect.region.va,
                                             sm8750irq::tlmm::Trigger::both, why, sizeof why, false);
        const bool hallOk = detectOk && hallIrq.open("ErhaiKeyboard", erhaiboard::hall_gpio, hall.region.va,
                                                     sm8750irq::tlmm::Trigger::both, why, sizeof why, false);
        if (detectOk && hallOk) {
            __atomic_store_n(&relayStop, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&detectRelayInitSeen, detectIrq.gen(), __ATOMIC_RELEASE);
            __atomic_store_n(&hallRelayInitSeen, hallIrq.gen(), __ATOMIC_RELEASE);
            __atomic_store_n(&detectRelayRunning, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&hallRelayRunning, 1u, __ATOMIC_RELEASE);
            thread_t td = THREAD_NULL, th = THREAD_NULL;
            const bool detectStarted = kernel_thread_start(detectIrqRelay, nullptr, &td) == KERN_SUCCESS;
            if (detectStarted) thread_deallocate(td);
            const bool hallStarted = detectStarted && kernel_thread_start(hallIrqRelay, nullptr, &th) == KERN_SUCCESS;
            if (hallStarted) thread_deallocate(th);
            if (detectStarted && hallStarted) {
                gpioIrqs.attach(ops, true, maskDetect);
                if (owner) owner->setProperty("CoverGpioIrqAttached", kOSBooleanTrue);
                IOLog("ErhaiKeyboard: TLMM SPI 208 IRQs attached (detect gpio%u, hall gpio%u, powered=%u)\n",
                      erhaiboard::detect_pin, erhaiboard::hall_gpio, unsigned(maskDetect));
                return true;
            }
            __atomic_store_n(&relayStop, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&detectRelayRunning, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&hallRelayRunning, 0u, __ATOMIC_RELEASE);
            if (detectStarted && detectIrq.ok && detectIrq.s) {
                // Wake the partially-started detect relay immediately without mutating Shared::gen[slot].
                thread_wakeup_prim(reinterpret_cast<event_t>(uintptr_t(&detectIrq.s->gen[detectIrq.slot])),
                                   FALSE, THREAD_AWAKENED);
            }
            snprintf(why, sizeof why, "%s IRQ relay thread failed to start", detectStarted ? "hall" : "detect");
        }
    }
    gpioIrqs.attach(ops, false, maskDetect);
    if (owner) {
        owner->setProperty("CoverGpioIrqAttached", kOSBooleanFalse);
        if (why[0]) owner->setProperty("CoverGpioIrqReason", why);
    }
    IOLog("ErhaiKeyboard: TLMM SPI 208 IRQ fallback to polling (%s)\n", why[0] ? why : "unavailable");
    return false;
}
bool gpioIrqsLive() {
    TlmmOps ops{};
    return gpioIrqs.live(ops);
}
bool detectIrqLive() {
    TlmmOps ops{};
    return gpioIrqs.detectLive(ops);
}
bool hallIrqLive() {
    TlmmOps ops{};
    return gpioIrqs.hallLive(ops);
}
void setGpioPowered(bool powered) {
    TlmmOps ops{};
    gpioIrqs.setPowered(ops, powered);
}
void suspendGpioIrqs() {
    TlmmOps ops{};
    gpioIrqs.suspend(ops);
}
bool resumeGpioIrqs() {
    TlmmOps ops{};
    return gpioIrqs.resume(ops);
}
erhaiwire::GpioIrqState::Events serviceGpioIrqs() {
    TlmmOps ops{};
    const auto ev = gpioIrqs.service(ops);
    if (ev.detect) ++detectIrqCounter;
    if (ev.hall) ++hallIrqCounter;
    return ev;
}
uint64_t detectIrqCount() { return detectIrqCounter; }
uint64_t hallIrqCount() { return hallIrqCounter; }
int hallOpen(){
    // Read only: preserve the firmware's sensor mux, bias and supply.
    if(!hall.open(erhaiboard::hall_gpio))return -1;
    unsigned raw=hall.region.get(4)&1;
    return erhaiboard::hall_active_low ? int(raw) : int(!raw);
}
bool detected(){return !(detect.region.get(4)&1);}
void power(bool enabled){supply.level(enabled);}
namespace { bool quiesce(); }
bool start(IOService *owner) {
    if(!se.open(erhaiboard::uart,0x4000)||!wrapper.open(erhaiboard::wrapper,0x2000)||!gcc.open(erhaiboard::gcc,0x60000))return false;
    if(!clocked){
        if(!votes(true)){IOLog("ErhaiKeyboard: QUP2 clock vote unavailable\n");return false;}
        clocked=true;
    }
    // SE0, both AHB ports, core and core2x must be accessible before MMIO on the wrapper/engine.
    const unsigned branches[]={0x232a0,0x2329c,0x23298,0x232b4,erhaiboard::engine_cbcr};
    const uint64_t end=micros()+2000;
    for(unsigned i=0;i<5;++i) {
        unsigned cbcr;
        do {
            cbcr=gcc.get(branches[i]);
            if(!(cbcr>>31) || ((i==1 || i==2) && (cbcr&2)))break;
            if(micros()>=end) {
                IOLog("ErhaiKeyboard: QUP2 branch %#x off, CBCR %#x\n",branches[i],cbcr);
                return false;
            }
        } while(true);
    }
    unsigned version=wrapper.get(4), fw=se.get(kFwRevision), iface=se.get(kIfDisable);
    auto tx=decodeFifo(se.get(kHwParam0),version),rx=decodeFifo(se.get(kHwParam1),version);
    owner->setProperty("UARTFirmwareProtocol",decodeFwRevision(fw).protocol,32);
    owner->setProperty("UARTFifoEnabled",(iface&kFifoIfDisable)?kOSBooleanFalse:kOSBooleanTrue);
    owner->setProperty("UARTTxFifoWords",tx.depth,32);owner->setProperty("UARTRxFifoWords",rx.depth,32);
    if(decodeFwRevision(fw).protocol!=kProtoUart || (iface&kFifoIfDisable) || tx.widthBits!=32 ||
       rx.widthBits!=32 || rx.depth<4 || tx.depth<4)return false;
    rxDepth=rx.depth;
    transportOwner=owner;
    // A DMA still running (one we could not stop, or the firmware's) is cancelled and reset before the engine is set up again.
    if(se.get(kDmaDebug)&(kDmaTxActive|kDmaRxActive)){txSubmitted=rxSubmitted=true;halted=true;}
    if(halted && !quiesce()){owner->setProperty("QupDmaPhase","SE0 DMA did not quiesce");return false;}
    se.set(kSeIrqEn,0);
    if(!cancel(kMCmdActive,kMCmdCtrl,kMIrqStatus,kMIrqClear)||!cancel(kSCmdActive,kSCmdCtrl,kSIrqStatus,kSIrqClear))return false;
    unsigned rates[8]={},levels=0;
    if(!uartClock(version,rates,levels)){IOLog("ErhaiKeyboard: SE0 source clock unavailable\n");return false;}
    UartOptions options;options.baud=erhaiboard::baud;options.hwFlow=false;options.interrupts=false;
    auto plan=planUart(options,version,rxDepth,rates,levels);
    if(!plan.ok){IOLog("ErhaiKeyboard: SE0 UART setup: %s\n",plan.why);return false;}
    for(unsigned i=0;i<plan.count;++i){
        const auto &w=plan.writes[i];
        if(w.offset==kDmaModeEn)se.set(kDmaModeEn,se.get(kDmaModeEn)|kDmaModeOn);
        else se.set(w.offset,planOrs(w.offset)?(w.value|se.get(w.offset)):w.value);
    }
    const unsigned selected=se.get(kClkSel)&7;
    const auto master=decodeSerClk(se.get(kSerMClkCfg)), slave=decodeSerClk(se.get(kSerSClkCfg));
    const unsigned r=erhaiboard::engine_rcg;
    const unsigned actualSource=(gcc.get(r+0x14)&1) ? rates[selected] :
        rate(gcc.get(r+4),gcc.get(r+8),gcc.get(r+12));
    const unsigned actualBaud=master.divider ? actualSource/master.divider/sampling(version) : 0;
    owner->setProperty("UARTClockSourceHz",actualSource,32);
    owner->setProperty("UARTClockDivider",master.divider,32);owner->setProperty("UARTBaud",actualBaud,32);
    if(!master.enabled || !slave.enabled || master.divider!=slave.divider || selected!=plan.clock.level ||
       actualBaud!=plan.clock.baud) {
        IOLog("ErhaiKeyboard: SE0 clock readback level %u, source %u, baud %u (planned %u)\n",
              selected,actualSource,actualBaud,plan.clock.baud);
        return false;
    }
    if(!(se.get(kDmaModeEn)&kDmaModeOn)){owner->setProperty("QupDmaPhase","SE-DMA mode rejected");return false;}
    se.set(kMIrqEn,kMCommonIrqs|kMCmdDone);se.set(kSIrqEn,kSCommonIrqs);
    txPin.config(1,3,0,false);rxPin.config(1,0,0,false);
    if(!irqAttached){
        uint32_t rb=0;uint64_t router=0;
        IOReturn rc=armcpu_spi_attach(erhaiboard::uart_spi+32,false,primary,nullptr,&rb,&router);
        if(rc){IOLog("ErhaiKeyboard: UART IRQ attach %#x\n",rc);return false;}
        irqAttached=true;
    }
    if(!erhaikbdma::prepare(owner))return false;
    rxAvailable=rxAt=0;ioFault=nullptr;
    se.set(kSIrqClear,~0u);se.set(kDmaRxIrqClr,~0u);se.set(kDmaTxIrqClr,~0u);
    se.set(kSCmd0,(kUartStartRead<<kOpcodeShift)|kRfrOpen);
    erhaikbdma::armRx();
    submitDma(se,false,erhaikbdma::rxBus,erhaikbdma::rxSize);rxSubmitted=true;
    auto interruptState=IOSimpleLockLockDisableInterrupt(irqLock);
    receiver=true;se.set(kSeIrqEn,kIrqRx);
    IOSimpleLockUnlockEnableInterrupt(irqLock,interruptState);
    char line[164];
    snprintf(line,sizeof(line),"mode=%#x S_CMD=%#x ptr=%#x/%#x size=%u dma-irqs=%#x irq-out=%#x",
             se.get(kDmaModeEn),se.get(kSCmd0),se.get(kDmaRxPtr+4),se.get(kDmaRxPtr),
             se.get(kDmaRxPtr+12),se.get(kDmaRxIrqSet-4),se.get(kSeIrqEn));
    owner->setProperty("QupDmaRXSetup",line);owner->setProperty("QupDmaPhase","SE-DMA RX armed");
    return true;
}
namespace {
bool waitBit(unsigned reg,unsigned mask,unsigned us){
    uint64_t end=micros()+us;
    do {if(se.get(reg)&mask)return true;} while(micros()<end);
    return false;
}
bool resetDma(bool tx){
    unsigned status=tx?kDmaTxIrqStat:kDmaRxIrqStat, clear=tx?kDmaTxIrqClr:kDmaRxIrqClr;
    se.set(clear,kDmaResetDone);
    se.set(tx?kDmaTxReset:kDmaRxReset,1);
    if(!waitBit(status,kDmaResetDone,20000))return false;
    se.set(clear,se.get(status));
    return !(se.get(kDmaDebug)&(tx?kDmaTxActive:kDmaRxActive));
}
bool stopRxDma(){
    bool eot=false;
    if(se.get(kGeniStatus)&kSCmdActive){
        se.set(kDmaRxIrqClr,se.get(kDmaRxIrqStat));
        se.set(kSCmdCtrl,kCmdCancel);
        eot=waitBit(kDmaRxIrqStat,kDmaEot,20000);
        if(se.get(kGeniStatus)&kSCmdActive){
            se.set(kSCmdCtrl,kCmdAbort);
            uint64_t end=micros()+20000;
            while((se.get(kGeniStatus)&kSCmdActive) && micros()<end){}
            if(se.get(kGeniStatus)&kSCmdActive)return false;
        }
    }
    if(rxSubmitted && (!eot || (se.get(kDmaDebug)&kDmaRxActive)) && !resetDma(false))return false;
    se.set(kDmaRxIrqClr,se.get(kDmaRxIrqStat));rxSubmitted=false;
    return !(se.get(kDmaDebug)&kDmaRxActive);
}
// The DMA may still write the backing while it runs: until it is idle the backing and the clocks stay.
bool quiesce() {
    bool txIdle=!txSubmitted || (cancel(kMCmdActive,kMCmdCtrl,kMIrqStatus,kMIrqClear) && resetDma(true));
    bool rxIdle=stopRxDma();
    if(!txIdle || !rxIdle) {
        halted=true;ioFault="DMA did not quiesce; backing and clocks held";publishDma(transportOwner);return false;
    }
    txSubmitted=false;halted=false;
    return true;
}
}
bool stop() {
    if(receiver){
        auto interruptState=IOSimpleLockLockDisableInterrupt(irqLock);
        se.set(kSeIrqEn,0);receiver=false;
        IOSimpleLockUnlockEnableInterrupt(irqLock,interruptState);
        if(!quiesce())return false;
    } else if(halted && !quiesce())return false;
    direction.level(false);txPin.config(0,3,0,false);
    if(originalClockSaved){
        se.set(kSerMClkCfg,savedMClk);se.set(kSerSClkCfg,savedSClk);se.set(kClkSel,savedClkSel);
        if(programmedRcg) {
            unsigned r=erhaiboard::engine_rcg;
            for(unsigned i=1;i<4;++i)gcc.set(r+4+4*i,rcg[i]);
            gcc.set(r+4,rcg[0]);updateClock();programmedRcg=false;
        }
        originalClockSaved=false;
    }
    if(clocked){votes(false);clocked=false;}
    return true;
}
void publishDma(IOService *owner){
    owner->setProperty("DmaRXCompletions",rxCompletions,32);
    owner->setProperty("DmaRXFirstLength",firstRxLength,32);owner->setProperty("DmaRXLastLength",lastRxLength,32);
    owner->setProperty("DmaRXStatusBits",rxDmaBits,32);owner->setProperty("DmaRXBadLengths",rxBadLength,32);
    owner->setProperty("DmaRXParity",rxParity,32);owner->setProperty("DmaRXBreak",rxBreak,32);
    owner->setProperty("DmaRXBusErrors",rxAhb,32);owner->setProperty("DmaTXBusErrors",txAhb,32);
    if(ioFault)owner->setProperty("QupDmaPhase",ioFault);
    if(ioFault || rxAhb || txAhb || (receiver && !rxCompletions))erhaikbdma::publishFault(owner);
}
namespace {
void receiveCompletion(){
    const unsigned s=se.get(kSIrqStatus), m=se.get(kMIrqStatus);
    unsigned rx=se.get(kDmaRxIrqStat),tx=se.get(kDmaTxIrqStat);
    if(s)se.set(kSIrqClear,s);
    if(m)se.set(kMIrqClear,m);
    if(rx)se.set(kDmaRxIrqClr,rx);
    if(tx)se.set(kDmaTxIrqClr,tx);
    observedRxIrqs.statusBits|=s;
    if(s&rxErrorMask){
        observedRxIrqs.errorBits|=s&rxErrorMask;++observedRxIrqs.errorReads;
        if(s&rxFifoWriteError)++observedRxIrqs.overrunReads;
    }
    if(transmitting){txDmaBits|=tx;txMainBits|=m;}
    rxDmaBits|=rx;
    if(tx&kDmaBusError){++txAhb;ioFault="TX DMA bus error";}
    if(rx&kDmaBusError){++rxAhb;ioFault="RX DMA bus error";halted=true;}
    const bool bad=(s&(3u<<9)) || (rx&kDmaParity);
    if(bad)++rxParity;
    if((s&(3u<<11)) || (rx&kDmaBreak))++rxBreak;
    if(rxSubmitted && (rx&(kDmaDone|kDmaEot)) && !halted) {
        lastRxLength=se.get(kDmaRxLenIn);
        if(!rxCompletions)firstRxLength=lastRxLength;
        ++rxCompletions;rxSubmitted=false;
        if(!lastRxLength || lastRxLength>erhaikbdma::rxSize)++rxBadLength;
        else if(!bad){erhaikbdma::fetchRx(received,lastRxLength);rxAt=0;rxAvailable=lastRxLength;}
        if(se.get(kGeniStatus)&kSCmdActive){
            erhaikbdma::armRx();
            submitDma(se,false,erhaikbdma::rxBus,erhaikbdma::rxSize);rxSubmitted=true;
        } else {ioFault="RX secondary command stopped";halted=true;}
    }
    se.set(kSeIrqEn,halted?0:(transmitting?kIrqAll:kIrqRx));
}
}
unsigned read(uint8_t *out,unsigned capacity) {
    if(!receiver || !capacity)return 0;
    if(!rxAvailable && !halted)receiveCompletion();
    unsigned n=rxAvailable<capacity?rxAvailable:capacity;
    if(n){memcpy(out,received+rxAt,n);rxAt+=n;rxAvailable-=n;}
    return n;
}
bool send(const uint8_t *bytes,unsigned size,void (*drainRx)(),TxObservation *obs) {
    if(!receiver || halted || txSubmitted || !size || size>erhaikbdma::txSize || (se.get(kGeniStatus)&kMCmdActive))return false;
    if(obs) {
        obs->txCtl=txPin.region.get(0);obs->rxCtl=rxPin.region.get(0);
        obs->directionCtl=direction.region.get(0);obs->supplyCtl=supply.region.get(0);
        obs->directionBefore=direction.region.get(4);obs->ioMacro=se.get(kUartIoMacro);
        obs->outputControl=se.get(kOutputCtrl);obs->txCfg=se.get(kUartTxTransCfg);
        obs->wordLength=se.get(kUartTxWordLen);obs->pack0=se.get(kTxPack0);obs->pack1=se.get(kTxPack1);
        obs->forceDefault=se.get(kForceDefault);obs->clkCtrlRo=se.get(geniClkCtrlRo);
        obs->cgc=se.get(kCgcCtrl);
        obs->loopback=se.get(kUartLoopback);obs->manualRfr=se.get(kUartManualRfr);
        obs->sIrqEnable=se.get(kSIrqEn);
    }
    direction.level(true);
    const uint64_t highAt=obs?micros():0;
    IODelay(450);
    if(obs)obs->directionHigh=direction.region.get(4);
    transmitting=true;txDmaBits=txMainBits=0;
    se.set(kMIrqClear,se.get(kMIrqStatus));se.set(kDmaTxIrqClr,se.get(kDmaTxIrqStat));
    if(obs)obs->irqAfterClear=se.get(kMIrqStatus);
    se.set(kSeIrqEn,kIrqAll);
    erhaikbdma::putTx(bytes,size);
    se.set(kUartTxTransLen,size);
    if(obs)obs->highToCmdUs=unsigned(micros()-highAt);
    se.set(kMCmd0,kUartStartTx<<kOpcodeShift);
    submitDma(se,true,erhaikbdma::txBus,size);txSubmitted=true;
    const uint64_t startUs=micros(),end=startUs+20000;
    if(obs)obs->highToDmaUs=unsigned(startUs-highAt);
    uint64_t doneAt=0;
    auto samplePads=[&](uint64_t now){
        unsigned at=unsigned(now-startUs);
        const bool first=!obs->txPad.low && !obs->txPad.high;
        if(!first){
            unsigned gap=at-obs->padLastUs;
            if(gap>obs->padMaxGapUs)obs->padMaxGapUs=gap;
        } else obs->padFirstUs=at;
        obs->padLastUs=at;
        obs->txPad.add(txPin.region.get(4)&1u);
        obs->rxPad.add(rxPin.region.get(4)&1u);
        const unsigned dir=direction.region.get(4);
        obs->directionPad.add(dir&1u);
        if(!(dir&2u))++obs->directionLatchLow;
        const unsigned rail=supply.region.get(4);
        obs->supplyPad.add(rail&1u);
        if(!(rail&2u))++obs->supplyLatchLow;
        obs->dirConfigs.add(direction.region.get(0),first);
        obs->supplyConfigs.add(supply.region.get(0),first);
    };
    if(obs){
        uint64_t now=micros();
        if(now-startUs<300)samplePads(now);
    }
    bool done=false;
    for(;;) {
        unsigned seen=generation();
        drainRx();
        if(halted || (txDmaBits&kDmaBusError) || (txMainBits&0x0e))break;
        // Linux tx_empty observes the serializer FIFO. Wait for the main command
        // to retire as well, even if DMA finished while bytes were still on the wire.
        if((txDmaBits&kDmaDone) && !(se.get(kGeniStatus)&kMCmdActive) &&
           !(se.get(kTxFifoStatus)&kTxWordsMask)){
            done=true;if(obs)doneAt=micros();break;
        }
        uint64_t now=micros();if(now>=end)break;
        // Observe the first control transfer while the worker would otherwise sleep.
        // An IRQ ends this sampling burst so RX and line completion are serviced.
        if(obs && now-startUs<300){
            do {
                samplePads(now);
                now=micros();
            } while(now-startUs<300 && generation()==seen);
            continue;
        }
        wait(seen,unsigned((end-now+999)/1000));
    }
    if(obs) {
        obs->bytes=size;obs->done=done;obs->elapsedUs=unsigned(micros()-startUs);
        obs->irqAtEnd=txMainBits;obs->geniStatus=se.get(kGeniStatus);
        obs->command=se.get(kMCmd0);obs->gpLength=se.get(kMGpLength);
        obs->fifo=se.get(kTxFifoStatus);obs->ios=se.get(kGeniIos);
        obs->dmaStatus=txDmaBits;obs->dmaDone=(txDmaBits&kDmaDone)!=0;obs->dmaLenIn=se.get(kDmaTxLenIn);
    }
    transmitting=false;
    if(done)txSubmitted=false;
    else if(cancel(kMCmdActive,kMCmdCtrl,kMIrqStatus,kMIrqClear) && resetDma(true))txSubmitted=false;
    else {halted=true;ioFault="TX DMA stop unconfirmed";}
    se.set(kSeIrqEn,halted?0:kIrqRx);
    IODelay(300);direction.level(false);
    if(obs){
        if(done)obs->doneToLowUs=unsigned(micros()-doneAt);
        obs->directionLow=direction.region.get(4);
    }
    return done;
}
}
