// SPDX-License-Identifier: GPL-2.0-only
// Touchpad switch layout: vendor pogo_keyboard_core.c (OnePlusOSS
// android_kernel_modules_and_devicetree_oneplus_sm8750 cc463675855a),
// pogo_keyboard_mod_data_process and pogo_keyboard_set_touch_status.
#include "../PogoProtocol.h"
#include "../CoverAttach.h"
#include <Sm8750TlmmIrq.h>
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <vector>

static std::vector<uint8_t> wire(uint8_t src,uint8_t dst,uint8_t cmd,std::initializer_list<uint8_t> payload) {
    std::vector<uint8_t> f={0xf1,src,dst,cmd,uint8_t(payload.size())};
    f.insert(f.end(),payload);
    auto crc=erhaiwire::crc16(f.data(),f.size());
    f.insert(f.end(),{uint8_t(crc>>8),uint8_t(crc),0xfe,0xaa,0xaa,0xaa,0xaa});
    f.insert(f.begin(),8,0x55);
    return f;
}
static std::vector<uint8_t> cover(uint8_t cmd,std::initializer_list<uint8_t> payload) {
    return wire(erhaiwire::cover,erhaiwire::host,cmd,payload);
}
int main() {
    erhaiwire::Parser parser{};
    unsigned frames=0;
    auto feed=[&](const std::vector<uint8_t> &f){for(auto b:f)if(parser.push(b))++frames;};
    // Heartbeat with the 13-byte payload seen on the line (33-byte DMA completions):
    // 05 02 status brand mac[6] state, then two bytes the vendor does not read.
    auto heartbeat=cover(0x2f,{5,2,0,2, 1,2,3,4,5,6, 1, 0x40,0});
    assert(heartbeat.size()==33);
    feed(heartbeat);
    assert(frames==1 && parser.junk==0);
    assert(erhaiwire::touchpadDisabled(parser.frame+5,parser.frame[4])==1);
    // Power-on sync: 01 02 brand mac[6] state.
    feed(cover(0x2f,{1,2,2, 1,2,3,4,5,6, 0, 0x40,0}));
    assert(frames==2 && erhaiwire::touchpadDisabled(parser.frame+5,parser.frame[4])==0);
    // Too short to carry the state, and other sync sub-commands.
    uint8_t shortBeat[]={5,2,0,2,1,2,3,4,5,6};
    assert(erhaiwire::touchpadDisabled(shortBeat,sizeof(shortBeat))==-1);
    uint8_t nfc[]={7,0xe0,0,0,0,0,0,0,0,0,0};
    assert(erhaiwire::touchpadDisabled(nfc,sizeof(nfc))==-1);
    // General report 3b 03 0c 01 state, and the unrelated battery report 0x0e.
    uint8_t status[]={0x0c,1,1}, battery[]={0x0e,2,80,0};
    assert(erhaiwire::touchpadStatus(status,3)==1 && erhaiwire::touchpadStatus(battery,4)==-1);
    // The host command is the vendor's 3a 03 11 01 00 in the standard frame.
    uint8_t tx[32];uint16_t crc;
    const unsigned size=erhaiwire::emit(tx,0x3a,erhaiwire::touchpadOn,sizeof(erhaiwire::touchpadOn),crc);
    const uint8_t header[]={0xf1,erhaiwire::host,erhaiwire::cover,0x3a,3,0x11,1,0};
    assert(size==23);
    for(unsigned i=0;i<8;++i)assert(tx[i]==0x55 && tx[8+i]==header[i]);
    for(unsigned i=0;i<size;++i)if(parser.push(tx[i]))++frames;
    assert(frames==3 && parser.frame[1]==erhaiwire::host && parser.frame[3]==0x3a);
    // A touchpad frame whose start code was hit is not a frame: every
    // non-fill byte is counted and the last 16 are kept.
    auto touch=cover(3,{0x02,0xf4,1,0xf4,1,1,0});
    auto damaged=touch;damaged[8]=0x71;
    feed(damaged);
    assert(frames==3 && parser.touchHeaders==0);
    unsigned expected=0;for(unsigned i=8;i<damaged.size();++i)expected+=damaged[i]!=0x55 && damaged[i]!=0xaa;
    assert(parser.junk==expected && parser.junkTail[(parser.junk-1)%16]==0xfe);
    feed(touch);
    assert(frames==4 && parser.touchHeaders==1 && parser.junk==expected);

    // Cover attach state machine + development-only simulation override (-1 hardware, 0 detached, 1 attached).
    erhaiwire::AttachState attach{};
    assert(attach.setHardware(false) && !attach.published);
    assert(!attach.setHardware(false)); // duplicate state deduplicated
    assert(attach.setHardware(true) && attach.published);
    assert(!attach.setHardware(true));
    // Invalid override values are rejected.
    assert(!attach.setOverride(-2) && !attach.setOverride(2));
    // Simulate detach while hardware stays attached.
    assert(attach.setOverride(0) && attach.consumeChange() && !attach.published);
    assert(!attach.consumeChange());
    // Hardware changes while overridden do not leak until override clears.
    assert(!attach.setHardware(false));
    assert(!attach.setHardware(true));
    // Restoring hardware mode (-1) re-exposes live hardware state (attached).
    assert(attach.setOverride(-1) && attach.consumeChange() && attach.published);
    // Simulate attach while hardware is detached.
    assert(attach.setHardware(false) && !attach.published);
    assert(attach.setOverride(1) && attach.consumeChange() && attach.published);
    assert(attach.setOverride(-1) && attach.consumeChange() && !attach.published);

    // User touchpad-toggle persistence across sleep/wake cycles; cleared on physical disconnect.
    erhaiwire::TouchpadPolicy policy{};
    assert(policy.shouldAutoEnable(true, false));
    assert(!policy.shouldAutoEnable(true, true));
    assert(!policy.shouldAutoEnable(false, false));
    // User toggles touchpad off (0x3b/0x0c state=1): suppresses auto-enable across wake.
    policy.onUserToggle(1);
    assert(policy.userDisabled && !policy.shouldAutoEnable(true, false));
    // Out-of-range values leave remembered state intact.
    policy.onUserToggle(-1);
    policy.onUserToggle(2);
    assert(policy.userDisabled);
    // User toggles touchpad back on (state=0): auto-enable allowed again.
    policy.onUserToggle(0);
    assert(!policy.userDisabled && policy.shouldAutoEnable(true, false));
    // Physical disconnect clears remembered disable state for the next cover attachment.
    policy.onUserToggle(1);
    policy.onDisconnect();
    assert(!policy.userDisabled && policy.shouldAutoEnable(true, false));

    // Attach: six low samples 20 ms apart. A UART start that fails waits for new evidence, not for a reboot.
    using Sense = erhaiwire::AttachSense;
    Sense sense;
    auto feedSense = [&](bool low, unsigned n) { Sense::Event e = Sense::none; for (unsigned i = 0; i < n; ++i) e = sense.sample(low); return e; };
    assert(sense.periodMs() == 20 && feedSense(true, 5) == Sense::none && sense.sample(true) == Sense::attach);
    sense.failed();
    assert(sense.periodMs() == 50 && feedSense(true, 100) == Sense::none);   // still attached: nothing new
    assert(feedSense(false, 19) == Sense::none && sense.sample(false) == Sense::detach);   // taken off
    assert(feedSense(true, 5) == Sense::none && sense.sample(true) == Sense::attach);     // put back: tried again
    sense.failed();
    assert(feedSense(true, 30) == Sense::none);
    sense.evidence();                                                                     // the hall sensor changed
    assert(sense.sample(true) == Sense::attach);
    // A powered cover that went silent is sensed again at the recheck rate.
    sense.poweredOff();
    assert(sense.periodMs() == 50 && feedSense(true, 11) == Sense::none && sense.sample(true) == Sense::attach);

    // IRQ-driven detached steady-state watchdog vs active debounce vs polling fallback.
    Sense irqSense;
    assert(!irqSense.steadyIdle() && irqSense.waitMs(true) == 20u && irqSense.waitMs(false) == 20u);
    assert(irqSense.sample(false) == Sense::none && !irqSense.steadyIdle() && irqSense.waitMs(true) == 20u);
    assert(irqSense.sample(false) == Sense::none && !irqSense.steadyIdle() && irqSense.waitMs(true) == 20u);
    // 3rd consecutive high sample confirms detached steady-state -> 60 s watchdog when IRQ live, 20 ms fallback.
    assert(irqSense.sample(false) == Sense::detach && irqSense.steadyIdle());
    assert(irqSense.waitMs(true) == erhaiwire::kIdleWatchdogMs);
    assert(irqSense.waitMs(false) == 20u);
    // First low sample exits steady-state and restores 20 ms debounce for all 6 attach samples.
    assert(irqSense.sample(true) == Sense::none && !irqSense.steadyIdle() && irqSense.waitMs(true) == 20u);
    for (unsigned i = 0; i < 4; ++i) assert(irqSense.sample(true) == Sense::none && irqSense.waitMs(true) == 20u);
    assert(irqSense.sample(true) == Sense::attach);
    // After power-off recheck: stays at 50 ms until 20 high samples confirm detach -> 60 s watchdog.
    irqSense.poweredOff();
    assert(!irqSense.steadyIdle() && irqSense.waitMs(true) == 50u);
    for (unsigned i = 0; i < 19; ++i) assert(irqSense.sample(false) == Sense::none && irqSense.waitMs(true) == 50u);
    assert(irqSense.sample(false) == Sense::detach && irqSense.steadyIdle());
    assert(irqSense.waitMs(true) == erhaiwire::kIdleWatchdogMs);
    // Blocked failed-attach settles to 60 s watchdog after 12 low samples; hall evidence() exits immediately.
    irqSense.failed();
    assert(!irqSense.steadyIdle() && irqSense.waitMs(true) == 50u);
    for (unsigned i = 0; i < 11; ++i) assert(irqSense.sample(true) == Sense::none && !irqSense.steadyIdle());
    assert(irqSense.sample(true) == Sense::none && irqSense.steadyIdle());
    assert(irqSense.waitMs(true) == erhaiwire::kIdleWatchdogMs && irqSense.waitMs(false) == 50u);
    irqSense.evidence();
    assert(!irqSense.steadyIdle() && irqSense.waitMs(true) == 50u);
    assert(irqSense.sample(true) == Sense::attach);

    // Attached wait: sleeps until silence deadline (lastRx + 500 ms) when IRQ live, caps at 50 ms without IRQ.
    assert(erhaiwire::attachedWaitMs(10000, 5000, 10000, false, 0, true) == 500u);
    assert(erhaiwire::attachedWaitMs(10000, 5000, 10000, false, 0, false) == 50u);
    assert(erhaiwire::attachedWaitMs(10470, 5000, 10000, false, 0, true) == 30u);
    assert(erhaiwire::attachedWaitMs(10470, 5000, 10000, false, 0, false) == 30u);
    // During initial 2 s power grace, silence deadline waits until poweredAt + 2000 ms (or 50 ms fallback).
    assert(erhaiwire::attachedWaitMs(5100, 5000, 5100, false, 0, true) == 1900u);
    assert(erhaiwire::attachedWaitMs(5100, 5000, 5100, false, 0, false) == 50u);
    // Pending Caps Lock retry clamps wait to lastLed + 1000 ms.
    assert(erhaiwire::attachedWaitMs(10000, 5000, 10000, true, 9200, true) == 200u);
    assert(erhaiwire::attachedWaitMs(10000, 5000, 10000, true, 9000, true) == 1u);

    // GpioIrqState: attach, powered detect masking (1-wire UART safety), gen()-ordered IRQ servicing
    // (preventing SMP mask-after-rearm races), per-pin detectLive()/hallLive(), late powered attach,
    // s2idle suspend/resume, and stop()-failure polling fallback.
    struct MockGpioOps {
        bool detectArm = false, hallArm = false;
        bool detectLatch = false, hallLatch = false;
        uint32_t dGen = 0, hGen = 0;
        bool detectLiveFlag = true, hallLiveFlag = true;
        unsigned detectMasks = 0, detectArms = 0, detectClears = 0;
        unsigned hallMasks = 0, hallArms = 0, hallClears = 0;
        void maskDetect() { detectArm = false; ++detectMasks; }
        void clearDetect() { detectLatch = false; ++detectClears; }
        void armDetect() { detectArm = true; ++detectArms; }
        uint32_t detectGen() const { return dGen; }
        void maskHall() { hallArm = false; ++hallMasks; }
        void clearHall() { hallLatch = false; ++hallClears; }
        void armHall() { hallArm = true; ++hallArms; }
        uint32_t hallGen() const { return hGen; }
        bool detectLive() const { return detectLiveFlag; }
        bool hallLive() const { return hallLiveFlag; }
        bool isLive() const { return detectLiveFlag && hallLiveFlag; }
        // Simulate summaryHandler() firing on a pin: masks INTR_CFG, sets latch, bumps gen().
        void fireDetect() { detectArm = false; detectLatch = true; ++dGen; }
        void fireHall() { hallArm = false; hallLatch = true; ++hGen; }
    };
    MockGpioOps ops;
    erhaiwire::GpioIrqState irq;
    irq.attach(ops, true);
    assert(irq.live(ops) && irq.detectLive(ops) && irq.hallLive(ops));
    assert(ops.detectArm && ops.hallArm && ops.detectClears == 1 && ops.hallClears == 1);

    // Unrelated wakeups (private wakeGen from UART ISR, hall relay, setPowerState) while a raw latch
    // is pending must NEVER touch detectIrq.gen or clear/rearm the pin (no Shared ABI aliasing / SMP race).
    ops.detectLatch = true;
    ops.hallLatch = true;
    const unsigned dClears0 = ops.detectClears, hClears0 = ops.hallClears;
    auto ev = irq.service(ops);
    assert(!ev.detect && !ev.hall && ops.detectClears == dClears0 && ops.hallClears == hClears0);

    // Hall-only IRQ wakes worker via private wakeGen without bumping detectGen or servicing detect_pin.
    ops.fireHall();
    ev = irq.service(ops);
    assert(!ev.detect && ev.hall && ops.detectClears == dClears0 && ops.hallClears == hClears0 + 1);
    assert(ops.dGen == 0 && ops.hGen == 1);

    // Once summaryHandler() masks + bumps detectGen, service() clears and re-arms detect_pin.
    ops.fireDetect();
    ev = irq.service(ops);
    assert(ev.detect && !ev.hall && !ops.detectLatch && ops.detectArm);
    // Repeated service() without a new gen() bump is a no-op.
    ev = irq.service(ops);
    assert(!ev.detect && !ev.hall);

    // Powering cover on masks detect_pin (shared with 1-wire UART) while keeping hall_gpio armed.
    // detectLive() drops to false (so unpowered sense falls back to polling if stop() fails and leaves
    // detect_pin masked), while hallLive() stays true for powered silence-deadline sleeping.
    irq.setPowered(ops, true);
    assert(!ops.detectArm && ops.hallArm && !irq.detectArmed && irq.hallArmed);
    assert(!irq.detectLive(ops) && irq.hallLive(ops));
    // Regression: failed erhaiuart::stop() leaves detect_pin masked while sense enters steadyIdle ->
    // sense.waitMs(irq.detectLive(ops)) MUST stay on 50 ms polling instead of 60 s blind sleep!
    Sense stopFailSense;
    stopFailSense.failed();
    for (unsigned i = 0; i < 12; ++i) stopFailSense.sample(true);
    assert(stopFailSense.steadyIdle());
    assert(stopFailSense.waitMs(irq.detectLive(ops)) == 50u);
    assert(erhaiwire::attachedWaitMs(10000, 5000, 10000, false, 0, irq.hallLive(ops)) == 500u);

    ops.fireDetect();  // spurious/stale gen while powered must not re-arm detect_pin
    ops.fireHall();
    ev = irq.service(ops);
    assert(!ev.detect && ev.hall && !ops.detectArm && ops.hallArm);

    // Suspend + resume while powered stays true (e.g. erhaiuart::stop() failed before or during sleep,
    // so setGpioPowered(false) was withheld across all sleepWant iterations) MUST keep detect_pin masked
    // and detectLive() false on resume while re-arming hall_gpio.
    irq.suspend(ops);
    assert(!irq.live(ops) && !irq.detectLive(ops) && !irq.hallLive(ops));
    assert(!ops.detectArm && !ops.hallArm && !ops.detectLatch && !ops.hallLatch);
    assert(irq.resume(ops));
    assert(irq.live(ops) && !irq.detectLive(ops) && irq.hallLive(ops));
    assert(!ops.detectArm && ops.hallArm && !irq.detectArmed && irq.hallArmed);
    assert(stopFailSense.waitMs(irq.detectLive(ops)) == 50u);

    // Late TLMM attach after pre-attach setPowered(true) + stop() failure must preserve
    // powered=true and keep detect_pin masked even when currentlyPowered is false.
    {
        MockGpioOps preOps{};
        erhaiwire::GpioIrqState preIrq{};
        preIrq.setPowered(preOps, true);
        preIrq.attach(preOps, true, false);
        assert(preIrq.live(preOps) && !preIrq.detectLive(preOps) && preIrq.hallLive(preOps));
        assert(!preOps.detectArm && preOps.hallArm && preIrq.powered && !preIrq.detectArmed && preIrq.hallArmed);
        assert(stopFailSense.waitMs(preIrq.detectLive(preOps)) == 50u);
    }

    // Suspend masks and clears both detect_pin and hall_gpio before s2idle arms PDC wake.
    irq.suspend(ops);
    assert(!irq.live(ops) && !irq.detectLive(ops) && !irq.hallLive(ops));
    assert(!ops.detectArm && !ops.hallArm && !ops.detectLatch && !ops.hallLatch);
    // Clearing powered while suspended must not re-arm detect_pin before s2idle.
    irq.setPowered(ops, false);
    assert(!ops.detectArm && !ops.hallArm);
    ops.fireHall();
    ev = irq.service(ops);
    assert(!ev.detect && !ev.hall && !ops.detectArm && !ops.hallArm);

    // Resume reprograms and re-arms both hall_gpio and detect_pin (since !powered), snapshotting gen().
    assert(irq.resume(ops));
    assert(irq.live(ops) && irq.detectLive(ops) && irq.hallLive(ops));
    assert(ops.detectArm && ops.hallArm && !ops.hallLatch);
    assert(!irq.resume(ops));  // idempotent when already awake
    ev = irq.service(ops);
    assert(!ev.detect && !ev.hall);

    // Late attach while cover is already powered keeps detect_pin masked and arms only hall_gpio.
    MockGpioOps lateOps;
    erhaiwire::GpioIrqState lateIrq;
    lateIrq.attach(lateOps, true, true);
    assert(lateIrq.live(lateOps) && !lateIrq.detectLive(lateOps) && lateIrq.hallLive(lateOps));
    assert(!lateOps.detectArm && lateOps.hallArm && !lateIrq.detectArmed && lateIrq.hallArmed);
    lateIrq.setPowered(lateOps, false);
    assert(lateOps.detectArm && lateIrq.detectArmed && lateIrq.detectLive(lateOps));

    // Runtime SPI 208 storm / relay exit disables affected pin independently -> polling fallback.
    ops.detectLiveFlag = false;
    assert(!irq.detectLive(ops) && irq.hallLive(ops) && !irq.live(ops));
    ops.detectLiveFlag = true;
    ops.hallLiveFlag = false;
    assert(irq.detectLive(ops) && !irq.hallLive(ops) && !irq.live(ops));
    ops.hallLiveFlag = true;
    assert(irq.live(ops) && irq.detectLive(ops) && irq.hallLive(ops));

    // Attach failure keeps both pins masked and live() false.
    MockGpioOps failOps;
    erhaiwire::GpioIrqState failIrq;
    failIrq.attach(failOps, false);
    assert(!failIrq.live(failOps) && !failIrq.detectLive(failOps) && !failIrq.hallLive(failOps));
    assert(!failOps.detectArm && !failOps.hallArm);
    failIrq.setPowered(failOps, true);
    failIrq.setPowered(failOps, false);
    failIrq.suspend(failOps);
    assert(failIrq.resume(failOps) && !failIrq.live(failOps) && !failOps.detectArm && !failOps.hallArm);

    // Verify TLMM INTR_CFG encoding for GPIO 96 (detect_pin) and GPIO 97 (hall_gpio):
    // both non-reserved, dual-edge, raw status latched, target KPSS, wakeup_enable clear while awake.
    assert(!sm8750tlmm::isReservedGpio(96) && !sm8750tlmm::isReservedGpio(97));
    const uint32_t armedCfg = sm8750tlmm::intrCfg(sm8750irq::tlmm::kCfgWakeupPresent,
                                                  sm8750irq::tlmm::Trigger::both, true, false);
    const uint32_t maskedCfg = sm8750tlmm::intrCfg(sm8750irq::tlmm::kCfgWakeupPresent,
                                                   sm8750irq::tlmm::Trigger::both, false, false);
    assert((armedCfg & sm8750irq::tlmm::kCfgEnable) != 0);
    assert((maskedCfg & sm8750irq::tlmm::kCfgEnable) == 0);
    assert((armedCfg & sm8750irq::tlmm::kCfgWakeupEnable) == 0);
    assert((maskedCfg & sm8750irq::tlmm::kCfgWakeupEnable) == 0);
    assert((armedCfg & sm8750irq::tlmm::kCfgRawStatus) != 0);
    assert((maskedCfg & sm8750irq::tlmm::kCfgRawStatus) != 0);
    assert(((armedCfg & sm8750irq::tlmm::kCfgDetectMask) >> sm8750irq::tlmm::kCfgDetectShift) == 3u);
    assert(sm8750irq::tlmm::targetsKpss(armedCfg));

    puts("cover state PASS");
}
