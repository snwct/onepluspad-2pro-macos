// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the CPS8601 inductive pen charger state machine, 16-bit BE TimedI2c wire
// framing, ASK MAC/SOC codec, EPT/LVP protection, 120-minute timeout, charger_pd recovery,
// and s2idle suspend/resume contract.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "Cps8601Regs.h"
#include "PenChargerSession.h"
#include "ErhaiPenChargerBoard.h"
#include "TimedI2c.h"

namespace {

using namespace erhaipencharger;
using erhaipower::PenHboostState;
using erhaipower::PenHboostStatus;

// ---- Simulated 16-bit big-endian I2C slave on TimedI2c open-drain lines ----

struct WireSlave {
    uint8_t address = kI2cAddress;
    uint8_t regs[0x100] = {};
    uint64_t ticks = 0;

    bool masterSda = true, masterScl = true;
    bool slaveSda = true;
    bool prevSda = true, prevScl = true;

    enum State { Idle, AddrByte, RegHi, RegLo, WriteData, ReadData } state = Idle;
    uint8_t shift = 0;
    unsigned bits = 0;
    bool ackPhase = false;
    bool ackLow = false;
    bool rwRead = false;
    uint16_t regAddr = 0;
    unsigned rxCount = 0;
    unsigned txCount = 0;

    bool sdaLine() const { return masterSda && slaveSda; }
    bool sclLine() const { return masterScl; }

    void update()
    {
        const bool sda = sdaLine(), scl = sclLine();
        if (prevScl && scl && prevSda && !sda) {
            // START / repeated START
            state = AddrByte;
            shift = 0;
            bits = 0;
            ackPhase = false;
            slaveSda = true;
        } else if (prevScl && scl && !prevSda && sda) {
            // STOP
            state = Idle;
            ackPhase = false;
            slaveSda = true;
        } else if (!prevScl && scl) {
            // SCL rising edge: sample master data/ack
            if (state == ReadData) {
                if (ackPhase) {
                    if (sda) state = Idle;  // NACK from master ends read
                    else {
                        ++regAddr;
                        shift = regs[regAddr & 0xff];
                        bits = 0;
                    }
                }
            } else if (state != Idle && !ackPhase) {
                shift = uint8_t((shift << 1) | (sda ? 1 : 0));
                if (++bits == 8) {
                    ackPhase = true;
                    ackLow = false;
                    if (state == AddrByte) {
                        if ((shift >> 1) == address) {
                            rwRead = (shift & 1u) != 0;
                            ackLow = true;
                        } else {
                            state = Idle;
                        }
                    } else if (state == RegHi) {
                        regAddr = uint16_t(shift) << 8;
                        ackLow = true;
                    } else if (state == RegLo) {
                        regAddr |= shift;
                        ackLow = true;
                    } else if (state == WriteData) {
                        regs[regAddr & 0xff] = shift;
                        ++txCount;
                        ++regAddr;
                        ackLow = true;
                    }
                }
            }
        } else if (prevScl && !scl) {
            // SCL falling edge: drive slave SDA for ACK or read data bit
            if (state == ReadData) {
                if (ackPhase) {
                    ackPhase = false;
                    slaveSda = (shift & 0x80u) != 0;
                    shift <<= 1;
                    bits = 1;
                } else if (bits < 8) {
                    slaveSda = (shift & 0x80u) != 0;
                    shift <<= 1;
                    ++bits;
                } else {
                    slaveSda = true;  // release SDA for master ACK/NACK
                    ackPhase = true;
                    ++rxCount;
                }
            } else if (ackPhase) {
                if (!slaveSda) {
                    // Finish ACK bit, advance state
                    slaveSda = true;
                    ackPhase = false;
                    bits = 0;
                    shift = 0;
                    if (state == AddrByte) {
                        if (rwRead) {
                            state = ReadData;
                            shift = regs[regAddr & 0xff];
                            slaveSda = (shift & 0x80u) != 0;
                            shift <<= 1;
                            bits = 1;
                        } else {
                            state = RegHi;
                        }
                    } else if (state == RegHi) {
                        state = RegLo;
                    } else if (state == RegLo) {
                        state = WriteData;
                    }
                } else if (ackLow) {
                    slaveSda = false;
                } else {
                    ackPhase = false;
                }
            } else {
                slaveSda = true;
            }
        }
        prevSda = sdaLine();
        prevScl = sclLine();
    }
};

void testBoardConfigAndTimedI2cWire()
{
    // Verify generated ErhaiPenChargerBoard.h matches boards/erhai/board.toml [stylus.charger].
    assert(kTlmm == 0x0f100000ULL);
    assert(kI2cAddress == 0x41u);
    assert(kI2cPins[0] == 70u && kI2cPins[1] == 71u);
    assert(kIrqGpio == 172u);
    assert(kSleepGpio == 106u);
    assert(kScanGpio == 56u);
    assert(kSwEnGpio == 105u);
    assert(kOffStateGpio == 107u);
    assert(kBoardConfig.ocpThreshold == 500u);
    assert(kBoardConfig.ovpThreshold == 12000u);
    assert(kBoardConfig.lvpThreshold == 4000u);
    assert(kBoardConfig.fodThreshold == 400u);
    assert(kBoardConfig.hboostDefaultCode == 100u);
    assert(kBoardConfig.hboostAttachCode == 160u);

    WireSlave slave;
    slave.regs[0x00] = 0x01;
    slave.regs[0x01] = 0x86;
    slave.regs[0x02] = 0x1e;
    slave.regs[0x03] = 0x01;

    erhaipump::TimedI2c i2c;
    const erhaipump::I2cTiming timing = {10, 5, 4, 1, 4, 5, 4, 5, 1000};
    i2c.configure({&slave,
        [](void *ctx, bool rel) { auto *s = static_cast<WireSlave *>(ctx); s->masterSda = rel; s->update(); },
        [](void *ctx, bool rel) { auto *s = static_cast<WireSlave *>(ctx); s->masterScl = rel; s->update(); },
        [](void *ctx) { return static_cast<WireSlave *>(ctx)->sdaLine(); },
        [](void *ctx) { return static_cast<WireSlave *>(ctx)->sclLine(); },
        [](void *ctx) { return ++static_cast<WireSlave *>(ctx)->ticks; }}, timing);

    auto read8 = [&](uint8_t dev, uint16_t reg, uint8_t *v) {
        const uint8_t addr[2] = {uint8_t(reg >> 8), uint8_t(reg)};
        return i2c.writeRead(dev, addr, 2, v, 1);
    };
    auto write8 = [&](uint8_t dev, uint16_t reg, uint8_t v) {
        const uint8_t tx[3] = {uint8_t(reg >> 8), uint8_t(reg), v};
        return i2c.write(dev, tx, 3);
    };

    uint8_t lo = 0, hi = 0;
    assert(read8(kI2cAddress, kRegChipId, &lo) == 0);
    assert(read8(kI2cAddress, kRegChipId + 1, &hi) == 0);
    assert(uint16_t(lo | (uint16_t(hi) << 8)) == kChipId);

    assert(write8(kI2cAddress, kRegOcpTh, uint8_t(500u & 0xffu)) == 0);
    assert(write8(kI2cAddress, kRegOcpTh + 1, uint8_t(500u >> 8)) == 0);
    assert(slave.regs[kRegOcpTh] == 0xf4u && slave.regs[kRegOcpTh + 1] == 0x01u);

    // Wrong slave address must NACK with kI2cNxio.
    assert(read8(0x42u, kRegChipId, &lo) == erhaipump::kI2cNxio);
}

// Helper: inverse of CPS8601 nibble interleave for constructing valid ASK MAC address frames.
void encodeMacAddrFrame(uint64_t mac, uint8_t out[kRxFrameBytes])
{
    memset(out, 0, kRxFrameBytes);
    out[0] = kAskHdrMac;
    out[1] = kAskCmdMacHi;
    out[5] = kAskHdrMac;
    out[6] = kAskCmdMacLo;
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t loByte = uint8_t(mac >> (8u * i));
        const uint8_t hiByte = uint8_t(mac >> (24u + 8u * i));
        out[2 + i] = uint8_t(((loByte & 0xf0u) >> 4) | ((hiByte & 0x0fu) << 4));
        out[7 + i] = uint8_t(((loByte & 0x0fu) << 4) | ((hiByte & 0xf0u) >> 4));
    }
}

void encodeMacCheckFrame(uint64_t mac, uint8_t out[kRxFrameBytes])
{
    memset(out, 0, kRxFrameBytes);
    const uint32_t chk = uint32_t(((mac >> 24) ^ mac) & 0xffffffu);
    out[0] = kAskHdrMac;
    out[1] = kAskCmdMacCheck;
    out[2] = uint8_t(chk);
    out[3] = uint8_t(chk >> 8);
    out[4] = uint8_t(chk >> 16);
}

void testAskCodecs()
{
    const uint64_t vectors[] = {0x123456789abcULL, 0xa1b2c3d4e5f6ULL, 0x00ff01fe02fdULL};
    for (uint64_t mac : vectors) {
        uint8_t addrFrame[kRxFrameBytes], chkFrame[kRxFrameBytes];
        encodeMacAddrFrame(mac, addrFrame);
        encodeMacCheckFrame(mac, chkFrame);

        const AskFrame fa = decodeAskFrame(addrFrame);
        const AskFrame fc = decodeAskFrame(chkFrame);
        assert(fa.kind == AskKind::MacAddr && fa.macAddr == mac);
        assert(fc.kind == AskKind::MacCheck);
        assert(validateBleMac(fa.macAddr, fc.macCheck));
        assert(!validateBleMac(fa.macAddr, fc.macCheck ^ 1u));
    }

    char formatted[18] = {};
    formatBleMac(0x123456789abcULL, formatted);
    assert(strcmp(formatted, "12:34:56:78:9A:BC") == 0);

    // Zero and all-FF MACs are rejected even with matching XOR check (0).
    assert(!validateBleMac(0ULL, 0u));
    assert(!validateBleMac(kInvalidBleMac, 0u));

    // (0x28, 0x17, soc) stop frame.
    uint8_t stopFrame[kRxFrameBytes] = {0x28, 0x17, 100};
    const AskFrame fs = decodeAskFrame(stopFrame);
    assert(fs.kind == AskKind::SocStop && fs.soc == 100u);

    // Malformed frames must decode as Unknown.
    uint8_t bad[kRxFrameBytes] = {0x48, 0xb6, 1, 2, 3, 0x48, 0x00, 4, 5, 6, 0};
    assert(decodeAskFrame(bad).kind == AskKind::Unknown);
    bad[0] = 0x99;
    assert(decodeAskFrame(bad).kind == AskKind::Unknown);
}

// ---- Mock CPS8601 + GPIO + Hboost harness ----

struct GpioEvent {
    char pin;   // 'L'=sleep, 'C'=scan, 'E'=sw_en, 'O'=off_state, 'A'=armIrq, 'M'=maskIrq
    bool val;
};

struct MockRig {
    uint8_t regs[0x100] = {};
    bool sleep = false, scan = false, swEn = false, offState = false;
    bool irqArmed = false;
    unsigned irqClearCount = 0;
    int failIdReads = 0;
    bool failAllI2c = false;
    bool failHboostSubmit = false;
    uint32_t nextSeq = 0;
    uint8_t lastHboostCode = 0xffu;
    std::vector<uint8_t> hboostCodes;
    std::vector<GpioEvent> events;
    std::vector<uint16_t> writes;
    uint16_t lastIrqClear = 0;
    uint16_t lastIrqAck = 0;

    MockRig()
    {
        set16(kRegChipId, kChipId);
        set16(kRegFwVer, 0x011eu);
        regs[kRegCaliTimes] = 1u;
        regs[kRegCtrl] = 0x00u;
    }

    void set16(uint16_t reg, uint16_t val)
    {
        regs[reg] = uint8_t(val);
        regs[reg + 1] = uint8_t(val >> 8);
    }

    uint16_t get16(uint16_t reg) const
    {
        return uint16_t(regs[reg] | (uint16_t(regs[reg + 1]) << 8));
    }

    void setRxFrame(const uint8_t frame[kRxFrameBytes])
    {
        memcpy(&regs[kRegRxFrame], frame, kRxFrameBytes);
    }

    Hardware hw()
    {
        return {this,
            [](void *ctx, uint16_t reg, uint8_t *val) -> int {
                auto *r = static_cast<MockRig *>(ctx);
                if (r->failAllI2c) return -6;
                if (reg == kRegChipId && r->failIdReads > 0) {
                    --r->failIdReads;
                    return -6;
                }
                *val = r->regs[reg & 0xff];
                return 0;
            },
            [](void *ctx, uint16_t reg, uint8_t val) -> int {
                auto *r = static_cast<MockRig *>(ctx);
                if (r->failAllI2c) return -6;
                r->regs[reg & 0xff] = val;
                r->writes.push_back(reg);
                if (reg == kRegIrqClear + 1) r->lastIrqClear = r->get16(kRegIrqClear);
                if (reg == kRegIrqAck + 1) r->lastIrqAck = r->get16(kRegIrqAck);
                return 0;
            },
            [](void *ctx, bool h) {
                auto *r = static_cast<MockRig *>(ctx);
                r->sleep = h;
                r->events.push_back({'L', h});
            },
            [](void *ctx, bool h) {
                auto *r = static_cast<MockRig *>(ctx);
                r->scan = h;
                r->events.push_back({'C', h});
            },
            [](void *ctx, bool h) {
                auto *r = static_cast<MockRig *>(ctx);
                r->swEn = h;
                r->events.push_back({'E', h});
            },
            [](void *ctx, bool h) {
                auto *r = static_cast<MockRig *>(ctx);
                r->offState = h;
                r->events.push_back({'O', h});
            },
            [](void *ctx, bool clearLatch) {
                auto *r = static_cast<MockRig *>(ctx);
                r->irqArmed = true;
                if (clearLatch) ++r->irqClearCount;
                r->events.push_back({'A', clearLatch});
            },
            [](void *ctx) {
                auto *r = static_cast<MockRig *>(ctx);
                r->irqArmed = false;
                r->events.push_back({'M', false});
            },
            [](void *ctx, uint8_t code) -> uint32_t {
                auto *r = static_cast<MockRig *>(ctx);
                if (r->failHboostSubmit) return 0;
                r->lastHboostCode = code;
                r->hboostCodes.push_back(code);
                return ++r->nextSeq;
            }};
    }
};

// Drive a session from WaitReady all the way into Running cleanly.
void bringUpToRunning(MockRig &rig, Session &s, PenHboostState &hb, uint64_t &now)
{
    hb.ready = true;
    uint32_t d = s.step(now, hb, false);
    assert(s.status().phase == Phase::HboostInit);
    assert(d == kHboostTimeoutMs);
    assert(rig.lastHboostCode == kBoardConfig.hboostDefaultCode);

    // Ack 7V hboost -> WakeLead (20 ms, sleep=1, sw_en=0, off_state=1 to prevent 7V transfer pre-IRQ).
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = rig.lastHboostCode;
    hb.status = PenHboostStatus::Ok;
    d = s.step(now, hb, false);
    assert(s.status().phase == Phase::WakeLead);
    assert(d == kWakeLeadMs);
    assert(rig.sleep && !rig.swEn && rig.offState);

    // Advance 20 ms -> sw_en rises -> WakeWait (2500 ms).
    now += kWakeLeadMs;
    d = s.step(now, hb, false);
    assert(s.status().phase == Phase::WakeWait);
    assert(d == kWakeWaitMs);
    assert(rig.sleep && rig.swEn && rig.offState);

    // Advance 2500 ms -> ProbeId -> ResetLow (50 ms); off_state stays high and IRQ stays masked until Running.
    now += kWakeWaitMs;
    d = s.step(now, hb, false);
    assert(s.status().phase == Phase::ResetLow);
    assert(d == kHwResetPulseMs);
    assert(rig.scan && !rig.sleep && !rig.swEn && rig.offState && !rig.irqArmed);
    assert(rig.lastIrqClear == kIrqClearAll);

    // Advance 50 ms -> ResetHigh (50 ms), sw_en rises while off_state stays high.
    now += kHwResetPulseMs;
    const unsigned clearsBefore = rig.irqClearCount;
    d = s.step(now, hb, false);
    assert(s.status().phase == Phase::ResetHigh);
    assert(d == kHwResetPulseMs);
    assert(rig.swEn && rig.offState && !rig.irqArmed);

    // Advance 50 ms -> Running arms IRQ, clears reset latch, releases off_state, and returns 0.
    now += kHwResetPulseMs;
    d = s.step(now, hb, false);
    assert(s.status().phase == Phase::Running);
    assert(s.status().ready);
    assert(rig.irqArmed && !rig.offState && rig.irqClearCount == clearsBefore + 1);
    assert(d == 0u);
    d = s.step(now, hb, false);
    assert(d == Session::kIdle);
}

void testColdBootRetriesAndOrder()
{
    MockRig rig;
    rig.failIdReads = 2;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    uint64_t now = 1000;

    // Stays in WaitReady while GLINK is not ready.
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(s.status().phase == Phase::WaitReady);
    assert(rig.hboostCodes.empty());

    // GLINK comes up -> round 1 times out silently after 512 ms -> round 2 retries immediately.
    hb.ready = true;
    hb.pd = 1;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == 1 && rig.hboostCodes[0] == 100u);

    now += kHboostTimeoutMs;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == 2);

    // Round 2 refused by ADSP -> waits 500 ms before round 3.
    now += 10;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    hb.status = PenHboostStatus::Refused;
    hb.adspError = 5u;
    assert(s.step(now, hb, false) == kHboostRetryMs);
    assert(s.status().hboostErrors == 1u);
    assert(rig.hboostCodes.size() == 2);

    // Round 3 after 500 ms succeeds.
    now += kHboostRetryMs;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == 3);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.status = PenHboostStatus::Ok;
    assert(s.step(now, hb, false) == kWakeLeadMs);
    assert(s.status().phase == Phase::WakeLead);
    assert(rig.sleep && !rig.swEn && rig.offState);

    // 19 ms is still too early for sw_en.
    now += kWakeLeadMs - 1;
    assert(s.step(now, hb, false) == 1u);
    assert(!rig.swEn);
    now += 1;
    assert(s.step(now, hb, false) == kWakeWaitMs);
    assert(rig.swEn);

    // After 2500 ms: first 2 CHIP_ID reads NACK (100 ms apart), 3rd succeeds.
    now += kWakeWaitMs;
    assert(s.step(now, hb, false) == kIdRetryMs);
    assert(s.status().phase == Phase::ProbeId);
    now += kIdRetryMs;
    assert(s.step(now, hb, false) == kIdRetryMs);
    assert(s.status().phase == Phase::ProbeId);
    now += kIdRetryMs;
    assert(s.step(now, hb, false) == kHwResetPulseMs);
    assert(s.status().phase == Phase::ResetLow);

    // Verify FW version, cali times, and all 4 protection thresholds were written.
    assert(s.status().fwVersion == 0x011eu);
    assert(s.status().caliTimes == 1u);
    assert(rig.get16(kRegOcpTh) == 500u);
    assert(rig.get16(kRegLvpTh) == 4000u);
    assert(rig.get16(kRegOvpTh) == 12000u);
    assert(rig.get16(kRegFodTh) == 400u);

    now += kHwResetPulseMs;
    assert(s.step(now, hb, false) == kHwResetPulseMs);
    now += kHwResetPulseMs;
    assert(s.step(now, hb, false) == 0u);
    assert(s.status().phase == Phase::Running && s.status().ready && rig.irqArmed && !rig.offState);
    assert(s.step(now, hb, false) == Session::kIdle);
}

void testInitBackoffFailedAndPdRecovery()
{
    MockRig rig;
    rig.failAllI2c = true;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.ready = true;
    hb.pd = 1;
    uint64_t now = 100;

    for (unsigned attempt = 0; attempt <= kInitMaxRetries; ++attempt) {
        assert(s.step(now, hb, false) == kHboostTimeoutMs);
        now += 5;
        hb.doneSeq = rig.nextSeq;
        hb.doneCode = 100u;
        hb.status = PenHboostStatus::Ok;
        assert(s.step(now, hb, false) == kWakeLeadMs);
        now += kWakeLeadMs;
        assert(s.step(now, hb, false) == kWakeWaitMs);
        now += kWakeWaitMs;
        for (unsigned t = 0; t < kIdRetries - 1; ++t) {
            assert(s.step(now, hb, false) == kIdRetryMs);
            now += kIdRetryMs;
        }
        // Final ID failure -> quiesceChip (sw_en drops low first) + hboost(0) drop.
        rig.events.clear();
        assert(s.step(now, hb, false) == kHboostTimeoutMs);
        assert(s.status().phase == Phase::InitBackoff);
        assert(rig.lastHboostCode == 0u);
        assert(!rig.irqArmed && !rig.swEn && !rig.sleep && !rig.scan && !rig.offState);
        // Verify sw_en dropped low before other GPIOs (events[0] = maskIrq, events[1] = sw_en=0).
        assert(rig.events.size() >= 2 && rig.events[0].pin == 'M' && rig.events[1].pin == 'E' && !rig.events[1].val);

        // Ack hboost(0) drop.
        now += 5;
        hb.doneSeq = rig.nextSeq;
        hb.doneCode = 0u;
        hb.status = PenHboostStatus::Ok;
        const uint32_t next = s.step(now, hb, false);
        if (attempt < kInitMaxRetries) {
            assert(s.status().phase == Phase::InitBackoff);
            assert(s.status().initRetries == attempt + 1);
            assert(next == kInitRetryMs);
            now += kInitRetryMs;
            assert(s.step(now, hb, false) == 0u);
            assert(s.status().phase == Phase::WaitReady);
        } else {
            assert(s.status().phase == Phase::Failed);
            assert(next == Session::kIdle);
        }
    }

    // Now simulate charger_pd restart with hardware fixed -> leaves Failed and reaches Running.
    rig.failAllI2c = false;
    hb.pd = 2;
    assert(s.step(now, hb, false) == 0u);
    assert(s.status().phase == Phase::WaitReady && s.status().initRetries == 0u);
    bringUpToRunning(rig, s, hb, now);
}

void testAttachMacFullStopAndDelayedAckRace()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 1000;
    bringUpToRunning(rig, s, hb, now);

    // Attach IRQ: raises hboost to 10V (code 160), reads ping count/width.
    rig.regs[kRegPingCnt] = 3u;
    rig.set16(kRegPingWidth, 0x0123u);
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    uint32_t d = s.step(now, hb, true);
    assert(rig.lastIrqClear == kIrqClearAll);
    assert(rig.lastIrqAck == kIrqRxAttach);
    assert(s.status().attached && s.status().charging && !s.status().full);
    assert(s.status().pingCount == 3u && s.status().pingWidth == 0x0123u);
    assert(rig.lastHboostCode == 160u);
    assert(d == kHboostTimeoutMs);
    const uint32_t attachSeq = rig.nextSeq;

    // Deliver (0x28, 0x17, 100) full stop BEFORE the 10V hboost ACK arrives!
    uint8_t fullFrame[kRxFrameBytes] = {0x28, 0x17, 100};
    rig.setRxFrame(fullFrame);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    now += 10;
    (void)s.step(now, hb, true);
    assert(rig.offState);
    assert(s.status().attached && !s.status().charging && s.status().full);
    assert(s.status().penSoc == 100 && s.status().stopReason == StopReason::Full);

    // Delayed 10V hboost ACK arrives now: MUST NOT clear off_state or resume charging!
    now += 5;
    hb.doneSeq = attachSeq;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Ok;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(rig.offState);
    assert(!s.status().charging && s.status().full && s.status().stopReason == StopReason::Full);
    assert(s.status().hboostCode == 160u);

    // Deliver ASK MAC in order (MacAddr first, MacCheck second) -> validates!
    const uint64_t mac1 = 0xdeadbeef1234ULL;
    uint8_t frameA[kRxFrameBytes], frameC[kRxFrameBytes];
    encodeMacAddrFrame(mac1, frameA);
    encodeMacCheckFrame(mac1, frameC);
    rig.setRxFrame(frameA);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(s.status().bleMac == 0ULL);
    rig.setRxFrame(frameC);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(s.status().bleMac == mac1);

    // Detach -> drops off_state=0, clears state, drops hboost back to 7V (code 100).
    rig.set16(kRegIrqStatus, kIrqRxDetach);
    assert(s.step(now, hb, true) == kHboostTimeoutMs);
    assert(!rig.offState && !s.status().attached && !s.status().charging && !s.status().full);
    assert(s.status().penSoc == -1 && s.status().bleMac == 0ULL);
    assert(rig.lastHboostCode == 100u);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(s.status().hboostCode == 100u);

    // Second attach: MacCheck first, then MacAddr, plus TX telemetry and non-100% ChargeStop.
    rig.set16(kRegTxVoltage, 9850u);
    rig.set16(kRegTxCurrent, 145u);
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);
    assert(s.status().txVoltageMv == 9850u && s.status().txCurrentMa == 145u);

    const uint64_t mac2 = 0x112233445566ULL;
    encodeMacCheckFrame(mac2, frameC);
    encodeMacAddrFrame(mac2, frameA);
    // Corrupt check must not populate bleMac.
    uint8_t badCheck[kRxFrameBytes];
    memcpy(badCheck, frameC, kRxFrameBytes);
    badCheck[2] ^= 0x01u;
    rig.setRxFrame(badCheck);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    rig.setRxFrame(frameA);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(s.status().bleMac == 0ULL);

    // Valid check arrives -> populates bleMac.
    rig.setRxFrame(frameC);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(s.status().bleMac == mac2);

    // (0x28, 0x17, 65) -> ChargeStop (not full).
    uint8_t stop65[kRxFrameBytes] = {0x28, 0x17, 65};
    rig.setRxFrame(stop65);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(rig.offState && !s.status().charging && !s.status().full);
    assert(s.status().penSoc == 65 && s.status().stopReason == StopReason::ChargeStop);
}

void testDetachBeforeAttachAckSerializesHboost()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 2000;
    bringUpToRunning(rig, s, hb, now);

    const size_t beforeCount = rig.hboostCodes.size();
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    assert(rig.hboostCodes.size() == beforeCount + 1 && rig.lastHboostCode == 160u);
    const uint32_t seq10v = rig.nextSeq;

    // Detach arrives while 10V is still in flight: MUST NOT pipeline a second GLINK request.
    now += 20;
    rig.set16(kRegIrqStatus, kIrqRxDetach);
    (void)s.step(now, hb, true);
    assert(!s.status().attached);
    assert(rig.hboostCodes.size() == beforeCount + 1);

    // Once 10V ACK finishes, immediately drops back to 7V.
    now += 10;
    hb.doneSeq = seq10v;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Ok;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == beforeCount + 2 && rig.lastHboostCode == 100u);

    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(s.status().hboostCode == 100u);
}

void testEptFaultHighByteAndCtrlSafety()
{
    MockRig rig;
    // Seed CTRL with forbidden latch-off bits 1 and 3 set (0x0b) to verify masking.
    rig.regs[kRegCtrl] = 0x0bu;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 3000;
    bringUpToRunning(rig, s, hb, now);

    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);

    // 2-byte EPT fault in high byte only (0x0800 -> lo=0x00, hi=0x08).
    rig.set16(kRegEptCode, 0x0800u);
    rig.set16(kRegIrqStatus, kIrqChgState);
    (void)s.step(now, hb, true);
    assert(s.status().eptCode == 0x0800u);
    assert(s.status().stopReason == StopReason::EptFault);
    assert(rig.offState && rig.scan && !s.status().charging);

    // Detach writes CTRL = (0x0b | 0x20) & ~0x0a == 0x21 (clears EPT latch, never sets bits 1/3).
    rig.set16(kRegIrqStatus, kIrqRxDetach);
    (void)s.step(now, hb, true);
    assert(rig.regs[kRegCtrl] == 0x21u);
    assert((rig.regs[kRegCtrl] & kCtrlLatchOffMask) == 0u);
    assert(!rig.offState && !s.status().attached);
}

void testEptLvpSingleRetryAndSecondInhibit()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 4000;
    bringUpToRunning(rig, s, hb, now);

    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);

    const size_t reqsBefore = rig.hboostCodes.size();
    rig.set16(kRegEptCode, kEptLvpBit);
    rig.set16(kRegTxVoltage, 9900u);
    rig.set16(kRegTxCurrent, 120u);
    rig.set16(kRegIrqStatus, kIrqChgState);
    assert(s.step(now, hb, true) == kHboostTimeoutMs);
    assert(rig.offState && rig.scan && !s.status().charging);
    assert(s.status().stopReason == StopReason::EptLvp);
    assert(rig.hboostCodes.size() == reqsBefore + 1 && rig.lastHboostCode == 160u);

    // Retry ACK succeeds -> releases off_state=0 and resumes charging WITHOUT extending 120-min cap.
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Ok;
    const uint32_t d = s.step(now, hb, false);
    assert(!rig.offState && s.status().charging && s.status().stopReason == StopReason::None);
    assert(s.status().txVoltageMv == 9900u && s.status().txCurrentMa == 120u);
    assert(d == kMaxChargeMs - 10u);

    // Second LVP on the same attach MUST NOT retry again; stays safely inhibited.
    rig.set16(kRegIrqStatus, kIrqChgState);
    assert(s.step(now, hb, true) == Session::kIdle);
    assert(rig.hboostCodes.size() == reqsBefore + 1);
    assert(rig.offState && !s.status().charging && s.status().stopReason == StopReason::EptLvp);
}

void testChargeTimeoutAndMislocated()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 5000;
    bringUpToRunning(rig, s, hb, now);

    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    const uint64_t startMs = now;
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);

    // Mislocated event increments counter and flags state.
    rig.set16(kRegIrqStatus, kIrqMislocated);
    (void)s.step(now, hb, true);
    assert(s.status().mislocated && s.status().mislocatedCount == 1u);

    // 1 ms before 120-minute cap: still charging.
    now = startMs + kMaxChargeMs - 1;
    assert(s.step(now, hb, false) == 1u);
    assert(s.status().charging && !rig.offState);

    // At 120 minutes: stops charging via off_state=1.
    now = startMs + kMaxChargeMs;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(rig.offState && !s.status().charging && s.status().stopReason == StopReason::Timeout);
    assert(s.status().txVoltageMv == 0u && s.status().txCurrentMa == 0u);
}

void testSuspendResumeAndPdRestartMidInit()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 6000;
    bringUpToRunning(rig, s, hb, now);

    // Attach and charge, then suspend.
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);
    assert(s.status().charging);

    rig.events.clear();
    s.beginSuspend(now, hb);
    assert(s.status().phase == Phase::Suspending && !s.sleepAckReady());
    assert(!rig.irqArmed && !rig.swEn && !rig.sleep && !rig.scan && !rig.offState);
    assert(rig.events.size() >= 2 && rig.events[0].pin == 'M' && rig.events[1].pin == 'E' && !rig.events[1].val);
    assert(rig.lastHboostCode == 0u);

    // Ack hboost(0) -> Suspended -> sleepAckReady().
    now += 4;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 0u;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(s.status().phase == Phase::Suspended && s.sleepAckReady() && s.status().hboostCode == 0u);

    // Resume -> re-runs full init into Running.
    s.resume();
    assert(s.status().phase == Phase::WaitReady);
    bringUpToRunning(rig, s, hb, now);

    // Suspend with unresponsive ADSP MUST still release sleep ack at 512 ms bound!
    s.beginSuspend(now, hb);
    assert(s.status().phase == Phase::Suspending && !s.sleepAckReady());
    now += kHboostTimeoutMs - 1;
    assert(s.step(now, hb, false) == 1u && !s.sleepAckReady());
    now += 1;
    assert(s.step(now, hb, false) == Session::kIdle);
    assert(s.status().phase == Phase::Suspended && s.sleepAckReady());

    // Resume into WakeWait, then simulate charger_pd restart mid-init -> immediately quiesces to WaitReady.
    s.resume();
    (void)s.step(now, hb, false);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    hb.status = PenHboostStatus::Ok;
    (void)s.step(now, hb, false);
    now += kWakeLeadMs;
    (void)s.step(now, hb, false);
    assert(s.status().phase == Phase::WakeWait && rig.swEn);

    hb.pd = 2;
    assert(s.step(now, hb, false) == 0u);
    assert(s.status().phase == Phase::WaitReady && !rig.swEn && !rig.sleep && s.status().hboostCode == 0u);
    bringUpToRunning(rig, s, hb, now);

    // charger_pd restart mid-Running also quiesces and recovers cleanly.
    hb.pd = 3;
    assert(s.step(now, hb, false) == 0u);
    assert(s.status().phase == Phase::WaitReady && !s.status().ready && !rig.irqArmed);
    bringUpToRunning(rig, s, hb, now);
}

void testResetHighLatchedIrqNotLost()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.ready = true;
    hb.pd = 1;
    uint64_t now = 7000;

    // Advance up to ResetHigh.
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    hb.status = PenHboostStatus::Ok;
    assert(s.step(now, hb, false) == kWakeLeadMs);
    now += kWakeLeadMs;
    assert(s.step(now, hb, false) == kWakeWaitMs);
    now += kWakeWaitMs;
    assert(s.step(now, hb, false) == kHwResetPulseMs);
    now += kHwResetPulseMs;
    assert(s.step(now, hb, false) == kHwResetPulseMs);
    assert(s.status().phase == Phase::ResetHigh);

    // Suppose GPIO 172 latched RX_ATTACH during the 50 ms ResetHigh window (so run() passed irqPending=false).
    // ResetHigh -> Running MUST return 0 (not kIdle) so run() immediately drains the latch in Running!
    now += kHwResetPulseMs;
    assert(s.step(now, hb, false) == 0u);
    assert(s.status().phase == Phase::Running);

    rig.set16(kRegIrqStatus, kIrqRxAttach);
    assert(s.step(now, hb, true) == kHboostTimeoutMs);
    assert(s.status().attached && s.status().charging && rig.lastHboostCode == 160u);
}

void testCoalescedDetachWithEptAndSocStop()
{
    MockRig rig;
    rig.regs[kRegCtrl] = 0x0bu;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 8000;
    bringUpToRunning(rig, s, hb, now);

    // Attach, then receive CHG_STATE(EPT 0x0800) + RX_DETACH in the SAME IRQ status word.
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);

    rig.set16(kRegEptCode, 0x0800u);
    rig.set16(kRegIrqStatus, kIrqChgState | kIrqRxDetach);
    (void)s.step(now, hb, true);
    // EPT read before detach: CTRL got EPT clear with latch-off bits masked, off_state=0, dock cleared!
    assert(rig.regs[kRegCtrl] == 0x21u);
    assert(!rig.offState && !s.status().attached && !s.status().charging && s.status().stopReason == StopReason::None);
    assert(rig.lastHboostCode == 100u);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    (void)s.step(now, hb, false);

    // Attach, then receive RX_FRAME(0x28, 0x17, 100) + RX_DETACH in the SAME IRQ status word.
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    (void)s.step(now, hb, false);

    uint8_t fullFrame[kRxFrameBytes] = {0x28, 0x17, 100};
    rig.setRxFrame(fullFrame);
    rig.set16(kRegIrqStatus, kIrqRxFrame | kIrqRxDetach);
    (void)s.step(now, hb, true);
    assert(!rig.offState && !s.status().attached && !s.status().full && s.status().penSoc == -1);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    (void)s.step(now, hb, false);

    // Stray RX_FRAME while detached must NOT set off_state=1 or penSoc.
    rig.setRxFrame(fullFrame);
    rig.set16(kRegIrqStatus, kIrqRxFrame);
    (void)s.step(now, hb, true);
    assert(!rig.offState && !s.status().full && s.status().penSoc == -1);
}

void testDetachDuringInFlightAttachTimeoutStillDropsTo7V()
{
    MockRig rig;
    Session s(rig.hw(), kBoardConfig);
    PenHboostState hb = {};
    hb.pd = 1;
    uint64_t now = 9000;
    bringUpToRunning(rig, s, hb, now);

    // Attach starts 10V (seq1); detach arrives immediately while 10V is in flight.
    const size_t before = rig.hboostCodes.size();
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    assert(rig.hboostCodes.size() == before + 1 && rig.lastHboostCode == 160u);
    const uint32_t seq10v = rig.nextSeq;

    now += 10;
    rig.set16(kRegIrqStatus, kIrqRxDetach);
    (void)s.step(now, hb, true);
    assert(!s.status().attached);

    // In-flight 10V request times out at 512 ms -> st_.hboostCode is still 100, yet Session MUST still
    // issue code=100; if round 1 is Refused, MUST retry round 2 after 500 ms until Ok!
    now += kHboostTimeoutMs;
    hb.doneSeq = seq10v;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::TimedOut;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == before + 2 && rig.lastHboostCode == 100u);

    // Round 1 of forced 7V drop is Refused -> waits 500 ms, then retries round 2 and succeeds.
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    hb.status = PenHboostStatus::Refused;
    assert(s.step(now, hb, false) == kHboostRetryMs);
    assert(s.status().hboostErrors == 1u);
    now += kHboostRetryMs;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    assert(rig.hboostCodes.size() == before + 3 && rig.lastHboostCode == 100u);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 100u;
    hb.status = PenHboostStatus::Ok;
    assert(s.step(now, hb, false) == Session::kIdle);

    // Also verify LVP forced retry survives a round-1 Refused and recovers on round 2.
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, hb, true);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Ok;
    (void)s.step(now, hb, false);

    rig.set16(kRegEptCode, kEptLvpBit);
    rig.set16(kRegIrqStatus, kIrqChgState);
    assert(s.step(now, hb, true) == kHboostTimeoutMs);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Refused;
    assert(s.step(now, hb, false) == kHboostRetryMs);
    now += kHboostRetryMs;
    assert(s.step(now, hb, false) == kHboostTimeoutMs);
    now += 5;
    hb.doneSeq = rig.nextSeq;
    hb.doneCode = 160u;
    hb.status = PenHboostStatus::Ok;
    (void)s.step(now, hb, false);
    assert(!rig.offState && s.status().charging && s.status().stopReason == StopReason::None);
}

void testAttachThenSuspendWithBridgeAndBackoffReuse()
{
    // End-to-end verification with real erhaipower::PenHboostBridge: attach(160) followed 2 ms later
    // by beginSuspend(0) must NOT allow the reply for 160 to prematurely release s2idle!
    MockRig rig;
    erhaipower::PenHboostBridge bridge;
    bridge.onReset(1, true);
    struct BridgeCtx {
        MockRig *rig;
        erhaipower::PenHboostBridge *bridge;
    } bctx = {&rig, &bridge};

    Hardware hw = rig.hw();
    hw.ctx = &bctx;
    hw.read8 = [](void *ctx, uint16_t reg, uint8_t *v) {
        auto *c = static_cast<BridgeCtx *>(ctx);
        return c->rig->hw().read8(c->rig, reg, v);
    };
    hw.write8 = [](void *ctx, uint16_t reg, uint8_t v) {
        auto *c = static_cast<BridgeCtx *>(ctx);
        return c->rig->hw().write8(c->rig, reg, v);
    };
    hw.setSleep = [](void *ctx, bool h) { static_cast<BridgeCtx *>(ctx)->rig->hw().setSleep(static_cast<BridgeCtx *>(ctx)->rig, h); };
    hw.setScan = [](void *ctx, bool h) { static_cast<BridgeCtx *>(ctx)->rig->hw().setScan(static_cast<BridgeCtx *>(ctx)->rig, h); };
    hw.setSwEn = [](void *ctx, bool h) { static_cast<BridgeCtx *>(ctx)->rig->hw().setSwEn(static_cast<BridgeCtx *>(ctx)->rig, h); };
    hw.setOffState = [](void *ctx, bool h) { static_cast<BridgeCtx *>(ctx)->rig->hw().setOffState(static_cast<BridgeCtx *>(ctx)->rig, h); };
    hw.armIrq = [](void *ctx, bool cl) { static_cast<BridgeCtx *>(ctx)->rig->hw().armIrq(static_cast<BridgeCtx *>(ctx)->rig, cl); };
    hw.maskIrq = [](void *ctx) { static_cast<BridgeCtx *>(ctx)->rig->hw().maskIrq(static_cast<BridgeCtx *>(ctx)->rig); };
    hw.requestHboost = [](void *ctx, uint8_t code) -> uint32_t {
        auto *c = static_cast<BridgeCtx *>(ctx);
        c->rig->hboostCodes.push_back(code);
        return c->bridge->submit(code);
    };

    Session s(hw, kBoardConfig);
    uint64_t now = 10000;

    // Cold bring-up driven through real PenHboostBridge.
    (void)s.step(now, bridge.snapshot(), false);
    auto act = bridge.nextAction(true, now);
    assert(act.send && act.code == 100u);
    now += 3;
    assert(bridge.onReply(0));
    assert(s.step(now, bridge.snapshot(), false) == kWakeLeadMs);
    now += kWakeLeadMs;
    assert(s.step(now, bridge.snapshot(), false) == kWakeWaitMs);
    now += kWakeWaitMs;
    assert(s.step(now, bridge.snapshot(), false) == kHwResetPulseMs);
    now += kHwResetPulseMs;
    assert(s.step(now, bridge.snapshot(), false) == kHwResetPulseMs);
    now += kHwResetPulseMs;
    assert(s.step(now, bridge.snapshot(), false) == 0u);
    assert(s.step(now, bridge.snapshot(), false) == Session::kIdle);

    // Pen attaches -> bridge sends code=160 (seq1).
    rig.set16(kRegIrqStatus, kIrqRxAttach);
    (void)s.step(now, bridge.snapshot(), true);
    act = bridge.nextAction(true, now);
    assert(act.send && act.code == 160u);

    // 2 ms later, system enters s2idle -> beginSuspend submits code=0 (seq2), held behind seq1!
    now += 2;
    s.beginSuspend(now, bridge.snapshot());
    assert(!s.sleepAckReady());
    act = bridge.nextAction(true, now);
    assert(!act.send);

    // ADSP reply to seq1 (160) arrives -> sleepAckReady() MUST STAY FALSE!
    now += 3;
    assert(bridge.onReply(0));
    assert(s.step(now, bridge.snapshot(), false) > 0u);
    assert(!s.sleepAckReady());

    // Now bridge sends seq2 (code=0) and ADSP replies to code=0 -> sleepAckReady() becomes TRUE!
    act = bridge.nextAction(true, now);
    assert(act.send && act.code == 0u);
    now += 3;
    assert(bridge.onReply(0));
    assert(s.step(now, bridge.snapshot(), false) == Session::kIdle);
    assert(s.sleepAckReady() && s.status().phase == Phase::Suspended);

    // Also verify InitBackoff hboost(0) reuse on beginSuspend() (no duplicate code=0 request).
    MockRig rig2;
    rig2.failAllI2c = true;
    Session s2(rig2.hw(), kBoardConfig);
    PenHboostState hb2 = {};
    hb2.ready = true;
    hb2.pd = 1;
    uint64_t t2 = 20000;
    (void)s2.step(t2, hb2, false);
    t2 += 5;
    hb2.doneSeq = rig2.nextSeq;
    hb2.doneCode = 100u;
    hb2.status = PenHboostStatus::Ok;
    (void)s2.step(t2, hb2, false);
    t2 += kWakeLeadMs;
    (void)s2.step(t2, hb2, false);
    t2 += kWakeWaitMs;
    for (unsigned i = 0; i < kIdRetries; ++i) {
        (void)s2.step(t2, hb2, false);
        t2 += kIdRetryMs;
    }
    assert(s2.status().phase == Phase::InitBackoff && rig2.lastHboostCode == 0u);
    const size_t dropsBefore = rig2.hboostCodes.size();
    s2.beginSuspend(t2, hb2);
    assert(s2.status().phase == Phase::Suspending && rig2.hboostCodes.size() == dropsBefore);
    hb2.doneSeq = rig2.nextSeq;
    hb2.doneCode = 0u;
    assert(s2.step(t2 + 5, hb2, false) == Session::kIdle && s2.sleepAckReady());

    // Early TimedOut from bridge (1 ms before local deadline) immediately retries round 2 without waiting.
    {
        MockRig rig3;
        Session s3(rig3.hw(), kBoardConfig);
        PenHboostState hb3 = {};
        hb3.ready = true;
        hb3.pd = 1;
        uint64_t t3 = 30000;
        assert(s3.step(t3, hb3, false) == kHboostTimeoutMs);
        assert(rig3.hboostCodes.size() == 1);
        t3 += kHboostTimeoutMs - 1;
        hb3.doneSeq = rig3.nextSeq;
        hb3.doneCode = 100u;
        hb3.status = PenHboostStatus::TimedOut;
        assert(s3.step(t3, hb3, false) == kHboostTimeoutMs);
        assert(rig3.hboostCodes.size() == 2);

        // beginSuspend after charger_pd moved (hb3.pd != activePd_) must NOT send stale code=0 to new pd.
        hb3.doneSeq = rig3.nextSeq;
        hb3.status = PenHboostStatus::Ok;
        (void)s3.step(t3 + 5, hb3, false);
        const size_t beforeSusp = rig3.hboostCodes.size();
        hb3.pd = 2;
        s3.beginSuspend(t3 + 6, hb3);
        assert(s3.sleepAckReady() && rig3.hboostCodes.size() == beforeSusp);
    }
}

}  // namespace

int main()
{
    testBoardConfigAndTimedI2cWire();
    testAskCodecs();
    testColdBootRetriesAndOrder();
    testInitBackoffFailedAndPdRecovery();
    testAttachMacFullStopAndDelayedAckRace();
    testDetachBeforeAttachAckSerializesHboost();
    testEptFaultHighByteAndCtrlSafety();
    testEptLvpSingleRetryAndSecondInhibit();
    testChargeTimeoutAndMislocated();
    testSuspendResumeAndPdRestartMidInit();
    testResetHighLatchedIrqNotLost();
    testCoalescedDetachWithEptAndSocStop();
    testDetachDuringInFlightAttachTimeoutStillDropsTo7V();
    testAttachThenSuspendWithBridgeAndBackoffReuse();
    puts("pen_charger host tests passed");
    return 0;
}
