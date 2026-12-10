// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, non-blocking state machine for the CPS8601 inductive pen charger on OPD2413.
// Keeps zero IOKit or OS dependencies so every bring-up, charging, fault, timeout,
// charger_pd restart, and s2idle transition runs deterministically under host tests.
// Hardware reference: linux-sm8750 drivers/power/supply/cps8601.c and stock OPD2413
// oplus_wireless_pen.ko (cps_wls_irq_handler, init_work_func, set_boost_work_func).
#pragma once
#include "Cps8601Regs.h"
#include "PenLink.h"
#include <stdint.h>

namespace erhaipencharger {

enum class Phase : uint8_t {
    WaitReady,
    HboostInit,
    WakeLead,
    WakeWait,
    ProbeId,
    ResetLow,
    ResetHigh,
    Running,
    InitBackoff,
    Suspending,
    Suspended,
    Failed,
};

enum class StopReason : uint8_t {
    None,
    Full,
    ChargeStop,
    EptFault,
    EptLvp,
    Timeout,
};

inline const char *phaseName(Phase p)
{
    switch (p) {
    case Phase::WaitReady: return "wait-ready";
    case Phase::HboostInit: return "hboost-init";
    case Phase::WakeLead: return "wake-lead";
    case Phase::WakeWait: return "wake-wait";
    case Phase::ProbeId: return "probe-id";
    case Phase::ResetLow: return "reset-low";
    case Phase::ResetHigh: return "reset-high";
    case Phase::Running: return "running";
    case Phase::InitBackoff: return "init-backoff";
    case Phase::Suspending: return "suspending";
    case Phase::Suspended: return "suspended";
    case Phase::Failed: return "failed";
    }
    return "unknown";
}

inline const char *stopReasonName(StopReason r)
{
    switch (r) {
    case StopReason::None: return "none";
    case StopReason::Full: return "full";
    case StopReason::ChargeStop: return "charge-stop";
    case StopReason::EptFault: return "ept-fault";
    case StopReason::EptLvp: return "ept-lvp";
    case StopReason::Timeout: return "timeout";
    }
    return "unknown";
}

struct Config {
    uint16_t ocpThreshold;
    uint16_t ovpThreshold;
    uint16_t lvpThreshold;
    uint16_t fodThreshold;
    uint8_t hboostDefaultCode;
    uint8_t hboostAttachCode;
};

struct Hardware {
    void *ctx;
    int (*read8)(void *ctx, uint16_t reg, uint8_t *val);
    int (*write8)(void *ctx, uint16_t reg, uint8_t val);
    void (*setSleep)(void *ctx, bool high);
    void (*setScan)(void *ctx, bool high);
    void (*setSwEn)(void *ctx, bool high);
    void (*setOffState)(void *ctx, bool high);
    void (*armIrq)(void *ctx, bool clearLatch);
    void (*maskIrq)(void *ctx);
    uint32_t (*requestHboost)(void *ctx, uint8_t code);
};

struct Status {
    Phase phase = Phase::WaitReady;
    bool ready = false;
    bool attached = false;
    bool charging = false;
    bool full = false;
    bool mislocated = false;
    StopReason stopReason = StopReason::None;
    uint16_t fwVersion = 0;
    uint8_t caliTimes = 0;
    int32_t penSoc = -1;
    uint64_t bleMac = 0;
    uint8_t hboostCode = 0;
    uint16_t txVoltageMv = 0;
    uint16_t txCurrentMa = 0;
    uint8_t pingCount = 0;
    uint16_t pingWidth = 0;
    uint16_t eptCode = 0;
    uint32_t hboostErrors = 0;
    uint32_t mislocatedCount = 0;
    uint64_t irqCount = 0;
    uint32_t initRetries = 0;
    uint32_t lastError = 0;

    bool operator==(const Status &o) const
    {
        return phase == o.phase && ready == o.ready && attached == o.attached && charging == o.charging &&
               full == o.full && mislocated == o.mislocated && stopReason == o.stopReason &&
               fwVersion == o.fwVersion && caliTimes == o.caliTimes && penSoc == o.penSoc && bleMac == o.bleMac &&
               hboostCode == o.hboostCode && txVoltageMv == o.txVoltageMv && txCurrentMa == o.txCurrentMa &&
               pingCount == o.pingCount && pingWidth == o.pingWidth && eptCode == o.eptCode &&
               hboostErrors == o.hboostErrors && mislocatedCount == o.mislocatedCount && irqCount == o.irqCount &&
               initRetries == o.initRetries && lastError == o.lastError;
    }
    bool operator!=(const Status &o) const { return !(*this == o); }
};

class Session {
public:
    static constexpr uint32_t kIdle = UINT32_MAX;

    Session(const Hardware &hw, const Config &cfg) : hw_(hw), cfg_(cfg) {}

    const Status &status() const { return st_; }
    bool sleepAckReady() const { return st_.phase == Phase::Suspended; }

    void beginSuspend(uint64_t nowMs, const erhaipower::PenHboostState &hb)
    {
        resumePending_ = false;
        if (st_.phase == Phase::Suspended || st_.phase == Phase::Suspending) return;
        const bool reusingDrop = backoffDropPending_ && hboostReqSeq_ != 0 && hboostReqCode_ == 0;
        const bool hadOtherInFlight = !reusingDrop && hboostReqSeq_ != 0;
        backoffDropPending_ = false;
        quiesceChip();
        if (reusingDrop && hb.ready && hb.pd == activePd_) {
            st_.phase = Phase::Suspending;
            return;
        }
        if (hboostActive_ && hb.ready && hb.pd == activePd_) {
            st_.phase = Phase::Suspending;
            hboostReqCode_ = 0;
            hboostReqSeq_ = hw_.requestHboost(hw_.ctx, 0);
            if (hboostReqSeq_ != 0) {
                // Allow one prior serialized GLINK request plus this code=0 release to complete.
                deadlineMs_ = nowMs + (hadOtherInFlight ? 2u * kHboostTimeoutMs : kHboostTimeoutMs);
                return;
            }
        }
        hboostActive_ = false;
        st_.hboostCode = 0;
        hboostReqSeq_ = 0;
        st_.phase = Phase::Suspended;
    }

    void resume()
    {
        if (st_.phase == Phase::Suspending) {
            resumePending_ = true;
            return;
        }
        if (st_.phase != Phase::Suspended && st_.phase != Phase::Failed) return;
        resumePending_ = false;
        st_.initRetries = 0;
        resetTransientHboost();
        st_.phase = Phase::WaitReady;
    }

    // Advances the state machine and returns the delay in ms until the next timed transition (or kIdle).
    uint32_t step(uint64_t nowMs, const erhaipower::PenHboostState &hb, bool irqPending)
    {
        switch (st_.phase) {
        case Phase::WaitReady:
            if (!hb.ready) return kIdle;
            activePd_ = hb.pd;
            resetTransientHboost();
            st_.phase = Phase::HboostInit;
            return stepHboostInit(nowMs, hb);

        case Phase::HboostInit:
        case Phase::WakeLead:
        case Phase::WakeWait:
        case Phase::ProbeId:
        case Phase::ResetLow:
        case Phase::ResetHigh:
        case Phase::Running:
            if (!hb.ready || hb.pd != activePd_) {
                quiesceChip();
                hboostActive_ = false;
                st_.hboostCode = 0;
                st_.initRetries = 0;
                resetTransientHboost();
                st_.phase = Phase::WaitReady;
                return hb.ready ? 0u : kIdle;
            }
            if (st_.phase == Phase::HboostInit) return stepHboostInit(nowMs, hb);
            if (st_.phase == Phase::WakeLead) {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                hw_.setSwEn(hw_.ctx, true);
                st_.phase = Phase::WakeWait;
                deadlineMs_ = nowMs + kWakeWaitMs;
                return remainingMs(nowMs, deadlineMs_);
            }
            if (st_.phase == Phase::WakeWait) {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                idTries_ = 0;
                deadlineMs_ = nowMs;
                st_.phase = Phase::ProbeId;
                return stepProbeId(nowMs, hb);
            }
            if (st_.phase == Phase::ProbeId) {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                return stepProbeId(nowMs, hb);
            }
            if (st_.phase == Phase::ResetLow) {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                hw_.setSwEn(hw_.ctx, true);
                st_.phase = Phase::ResetHigh;
                deadlineMs_ = nowMs + kHwResetPulseMs;
                return remainingMs(nowMs, deadlineMs_);
            }
            if (st_.phase == Phase::ResetHigh) {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                st_.ready = true;
                st_.initRetries = 0;
                wantHboostCode_ = cfg_.hboostDefaultCode;
                resetTransientHboost();
                // Arm IRQ and clear any sw_en reset glitch before releasing off_state so a pen already
                // seated on the coil delivers a clean RX_ATTACH edge while hboost can raise to 10 V.
                hw_.armIrq(hw_.ctx, true);
                hw_.setOffState(hw_.ctx, false);
                st_.phase = Phase::Running;
                return irqPending ? stepRunning(nowMs, hb, true) : 0u;
            }
            return stepRunning(nowMs, hb, irqPending);

        case Phase::InitBackoff:
            return stepInitBackoff(nowMs, hb);

        case Phase::Suspending:
            return stepSuspending(nowMs, hb);

        case Phase::Suspended:
            return kIdle;

        case Phase::Failed:
            if (hb.ready && hb.pd != activePd_) {
                st_.initRetries = 0;
                st_.phase = Phase::WaitReady;
                return 0u;
            }
            return kIdle;
        }
        return kIdle;
    }

private:
    static uint32_t remainingMs(uint64_t nowMs, uint64_t deadlineMs)
    {
        if (nowMs >= deadlineMs) return 0u;
        const uint64_t diff = deadlineMs - nowMs;
        return diff > UINT32_MAX - 1u ? UINT32_MAX - 1u : uint32_t(diff);
    }

    int read16(uint16_t reg, uint16_t *out)
    {
        uint8_t lo = 0, hi = 0;
        int ret = hw_.read8(hw_.ctx, reg, &lo);
        if (ret) return ret;
        ret = hw_.read8(hw_.ctx, uint16_t(reg + 1u), &hi);
        if (ret) return ret;
        *out = uint16_t(lo | (uint16_t(hi) << 8));
        return 0;
    }

    int write16(uint16_t reg, uint16_t val)
    {
        int ret = hw_.write8(hw_.ctx, reg, uint8_t(val));
        if (ret) return ret;
        return hw_.write8(hw_.ctx, uint16_t(reg + 1u), uint8_t(val >> 8));
    }

    void powerOff()
    {
        // Stock init_fail / cps8601_power_off (cps8601.c:340-343): sw_en low before other lines and rail drop.
        hw_.setSwEn(hw_.ctx, false);
        hw_.setSleep(hw_.ctx, false);
        hw_.setScan(hw_.ctx, false);
        hw_.setOffState(hw_.ctx, false);
    }

    void clearDockState()
    {
        st_.attached = false;
        st_.charging = false;
        st_.full = false;
        st_.mislocated = false;
        st_.stopReason = StopReason::None;
        st_.penSoc = -1;
        st_.bleMac = 0;
        st_.txVoltageMv = 0;
        st_.txCurrentMa = 0;
        st_.pingCount = 0;
        st_.pingWidth = 0;
        st_.eptCode = 0;
        haveCheck_ = false;
        frameCheck_ = 0;
        frameAddr_ = 0;
        lvpRetried_ = false;
        chargeStartMs_ = 0;
    }

    void quiesceChip()
    {
        hw_.maskIrq(hw_.ctx);
        powerOff();
        clearDockState();
        st_.ready = false;
    }

    void resetTransientHboost()
    {
        hboostReqSeq_ = 0;
        hboostReqCode_ = 0;
        hboostRound_ = 0;
        hboostRetryAtMs_ = 0;
        hboostForceRetry_ = false;
    }

    uint32_t failInit(uint64_t nowMs, const erhaipower::PenHboostState &hb, uint32_t errCode)
    {
        st_.lastError = errCode;
        const bool hadInFlight = hboostReqSeq_ != 0;
        quiesceChip();
        resetTransientHboost();
        backoffDropPending_ = hboostActive_ && hb.ready;
        if (backoffDropPending_) {
            hboostReqCode_ = 0;
            hboostReqSeq_ = hw_.requestHboost(hw_.ctx, 0);
            if (hboostReqSeq_ != 0) {
                deadlineMs_ = nowMs + (hadInFlight ? 2u * kHboostTimeoutMs : kHboostTimeoutMs);
                st_.phase = Phase::InitBackoff;
                return remainingMs(nowMs, deadlineMs_);
            }
            backoffDropPending_ = false;
        }
        hboostActive_ = false;
        st_.hboostCode = 0;
        return enterInitBackoffOrFail(nowMs);
    }

    uint32_t enterInitBackoffOrFail(uint64_t nowMs)
    {
        if (st_.initRetries < kInitMaxRetries) {
            ++st_.initRetries;
            deadlineMs_ = nowMs + kInitRetryMs;
            st_.phase = Phase::InitBackoff;
            return remainingMs(nowMs, deadlineMs_);
        }
        st_.phase = Phase::Failed;
        return kIdle;
    }

    uint32_t stepHboostInit(uint64_t nowMs, const erhaipower::PenHboostState &hb)
    {
        if (hboostReqSeq_ != 0) {
            if (hb.doneSeq == hboostReqSeq_) {
                hboostReqSeq_ = 0;
                if (hb.status == erhaipower::PenHboostStatus::Ok) {
                    hboostActive_ = (cfg_.hboostDefaultCode != 0);
                    st_.hboostCode = cfg_.hboostDefaultCode;
                    // Hold off_state high across WakeLead/WakeWait/ProbeId/hw_reset so an already-seated
                    // pen cannot start a 7 V transfer before IRQ is armed in Running (cps8601.c:311-317).
                    hw_.setOffState(hw_.ctx, true);
                    hw_.setSleep(hw_.ctx, true);
                    st_.phase = Phase::WakeLead;
                    deadlineMs_ = nowMs + kWakeLeadMs;
                    return remainingMs(nowMs, deadlineMs_);
                }
                if (hb.status == erhaipower::PenHboostStatus::TimedOut) {
                    if (hboostRound_ >= kHboostMaxRounds) return failInit(nowMs, hb, 2u);
                } else {
                    ++st_.hboostErrors;
                    if (hboostRound_ >= kHboostMaxRounds) return failInit(nowMs, hb, 1u);
                    hboostRetryAtMs_ = nowMs + kHboostRetryMs;
                    return remainingMs(nowMs, hboostRetryAtMs_);
                }
            } else {
                if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
                // Silent ADSP drop during early boot: retry next round immediately.
                hboostReqSeq_ = 0;
                if (hboostRound_ >= kHboostMaxRounds) return failInit(nowMs, hb, 2u);
            }
        }
        if (nowMs < hboostRetryAtMs_) return remainingMs(nowMs, hboostRetryAtMs_);
        ++hboostRound_;
        hboostReqCode_ = cfg_.hboostDefaultCode;
        hboostReqSeq_ = hw_.requestHboost(hw_.ctx, cfg_.hboostDefaultCode);
        if (hboostReqSeq_ == 0) {
            if (hboostRound_ >= kHboostMaxRounds) return failInit(nowMs, hb, 3u);
            hboostRetryAtMs_ = nowMs + kHboostRetryMs;
            return remainingMs(nowMs, hboostRetryAtMs_);
        }
        deadlineMs_ = nowMs + kHboostTimeoutMs;
        return remainingMs(nowMs, deadlineMs_);
    }

    uint32_t stepProbeId(uint64_t nowMs, const erhaipower::PenHboostState &hb)
    {
        uint16_t id = 0;
        int ret = read16(kRegChipId, &id);
        if (ret || id != kChipId) {
            ++idTries_;
            if (idTries_ < kIdRetries) {
                deadlineMs_ = nowMs + kIdRetryMs;
                return remainingMs(nowMs, deadlineMs_);
            }
            return failInit(nowMs, hb, 4u);
        }
        uint16_t fw = 0;
        if (read16(kRegFwVer, &fw)) return failInit(nowMs, hb, 5u);
        st_.fwVersion = fw;
        uint8_t cali = 0;
        if (!hw_.read8(hw_.ctx, kRegCaliTimes, &cali)) st_.caliTimes = cali;

        // Write protection thresholds in stock/Linux order (cps8601.c:992-995).
        if (write16(kRegOcpTh, cfg_.ocpThreshold) || write16(kRegLvpTh, cfg_.lvpThreshold) ||
            write16(kRegOvpTh, cfg_.ovpThreshold) || write16(kRegFodTh, cfg_.fodThreshold)) {
            return failInit(nowMs, hb, 6u);
        }

        // Clear any stale pre-init IRQ bits while the MCU is awake (sleep=1) before entering scan mode.
        (void)write16(kRegIrqClear, kIrqClearAll);
        uint16_t staleIrq = 0;
        if (!read16(kRegIrqStatus, &staleIrq) && staleIrq != 0) (void)write16(kRegIrqAck, staleIrq);

        // Enable ping scan, release sleep, and pulse sw_en while keeping off_state high until Running.
        hw_.setScan(hw_.ctx, true);
        hw_.setOffState(hw_.ctx, true);
        hw_.setSleep(hw_.ctx, false);
        hw_.setSwEn(hw_.ctx, false);
        st_.phase = Phase::ResetLow;
        deadlineMs_ = nowMs + kHwResetPulseMs;
        return remainingMs(nowMs, deadlineMs_);
    }

    uint32_t stepInitBackoff(uint64_t nowMs, const erhaipower::PenHboostState &hb)
    {
        if (backoffDropPending_) {
            if (hb.ready && hb.pd == activePd_ && hboostReqSeq_ != 0 && hb.doneSeq != hboostReqSeq_ &&
                nowMs < deadlineMs_) {
                return remainingMs(nowMs, deadlineMs_);
            }
            backoffDropPending_ = false;
            hboostReqSeq_ = 0;
            hboostActive_ = false;
            st_.hboostCode = 0;
            if (hb.ready && hb.pd != activePd_) {
                st_.initRetries = 0;
                st_.phase = Phase::WaitReady;
                return 0u;
            }
            return enterInitBackoffOrFail(nowMs);
        }
        if (hb.ready && hb.pd != activePd_) {
            st_.initRetries = 0;
            st_.phase = Phase::WaitReady;
            return 0u;
        }
        if (nowMs < deadlineMs_) return remainingMs(nowMs, deadlineMs_);
        st_.phase = Phase::WaitReady;
        return hb.ready ? 0u : kIdle;
    }

    uint32_t stepSuspending(uint64_t nowMs, const erhaipower::PenHboostState &hb)
    {
        if (hb.ready && hb.pd == activePd_ && hboostReqSeq_ != 0 && hb.doneSeq != hboostReqSeq_ &&
            nowMs < deadlineMs_) {
            return remainingMs(nowMs, deadlineMs_);
        }
        hboostReqSeq_ = 0;
        hboostActive_ = false;
        st_.hboostCode = 0;
        if (resumePending_) {
            resumePending_ = false;
            st_.initRetries = 0;
            resetTransientHboost();
            st_.phase = Phase::WaitReady;
            return hb.ready ? 0u : kIdle;
        }
        st_.phase = Phase::Suspended;
        return kIdle;
    }

    void sampleTxTelemetry()
    {
        uint16_t v = 0, c = 0;
        if (!read16(kRegTxVoltage, &v)) st_.txVoltageMv = v;
        if (!read16(kRegTxCurrent, &c)) st_.txCurrentMa = c;
    }

    void handleRxFrame()
    {
        if (!st_.attached) return;
        uint8_t raw[kRxFrameBytes] = {};
        for (unsigned i = 0; i < kRxFrameBytes; ++i) {
            if (hw_.read8(hw_.ctx, uint16_t(kRegRxFrame + i), &raw[i])) return;
        }
        const AskFrame f = decodeAskFrame(raw);
        if (f.kind == AskKind::SocStop) {
            st_.penSoc = int32_t(f.soc);
            // Stock cps_wls_irq_handler: (0x28, 0x17, soc) stops wireless power transfer via off_state=1.
            hw_.setOffState(hw_.ctx, true);
            st_.charging = false;
            st_.txVoltageMv = 0;
            st_.txCurrentMa = 0;
            chargeStartMs_ = 0;
            st_.full = f.soc >= 100u;
            st_.stopReason = st_.full ? StopReason::Full : StopReason::ChargeStop;
        } else if (f.kind == AskKind::MacCheck) {
            frameCheck_ = f.macCheck;
            haveCheck_ = true;
            if (st_.attached && frameAddr_ != 0 && validateBleMac(frameAddr_, frameCheck_))
                st_.bleMac = frameAddr_;
        } else if (f.kind == AskKind::MacAddr) {
            frameAddr_ = f.macAddr;
            if (st_.attached && haveCheck_ && validateBleMac(frameAddr_, frameCheck_))
                st_.bleMac = frameAddr_;
        }
    }

    void handleEpt()
    {
        uint16_t ept = 0;
        if (read16(kRegEptCode, &ept)) return;
        st_.eptCode = ept;
        if (ept & kEptFaultMask) {
            hw_.setOffState(hw_.ctx, true);
            hw_.setScan(hw_.ctx, true);
            st_.charging = false;
            st_.txVoltageMv = 0;
            st_.txCurrentMa = 0;
            chargeStartMs_ = 0;
            st_.stopReason = StopReason::EptFault;
        } else if (ept & kEptLvpBit) {
            hw_.setOffState(hw_.ctx, true);
            hw_.setScan(hw_.ctx, true);
            st_.charging = false;
            st_.txVoltageMv = 0;
            st_.txCurrentMa = 0;
            st_.stopReason = StopReason::EptLvp;
            if (st_.attached && !lvpRetried_ && hboostReqSeq_ == 0) {
                lvpRetried_ = true;
                wantHboostCode_ = cfg_.hboostAttachCode;
                hboostRound_ = 0;
                hboostRetryAtMs_ = 0;
                hboostForceRetry_ = true;
            }
        }
    }

    void handleIrq(uint64_t nowMs)
    {
        ++st_.irqCount;
        // Stock & cps8601.c:907-913 order: clear pending first, read 16-bit status, ack by writing status back.
        if (write16(kRegIrqClear, kIrqClearAll)) return;
        uint16_t status = 0;
        if (read16(kRegIrqStatus, &status)) return;
        (void)write16(kRegIrqAck, status);

        if (status & kIrqRxAttach) {
            clearDockState();
            hw_.setOffState(hw_.ctx, false);
            uint8_t cnt = 0;
            uint16_t width = 0;
            if (!hw_.read8(hw_.ctx, kRegPingCnt, &cnt)) st_.pingCount = cnt;
            if (!read16(kRegPingWidth, &width)) st_.pingWidth = width;
            st_.attached = true;
            st_.charging = true;
            chargeStartMs_ = nowMs;
            wantHboostCode_ = cfg_.hboostAttachCode;
            hboostRound_ = 0;
            hboostRetryAtMs_ = 0;
            hboostForceRetry_ = (hboostReqSeq_ != 0 && hboostReqCode_ != cfg_.hboostAttachCode);
        }
        // Process ASK frame and EPT status before RX_DETACH so a coalesced detach still clears
        // CTRL EPT latch and leaves off_state=0 with no stale dock state.
        if (status & kIrqRxFrame) handleRxFrame();
        if (status & kIrqChgState) handleEpt();
        if (status & kIrqRxDetach) {
            const bool hadEpt =
                st_.eptCode != 0 || st_.stopReason == StopReason::EptFault || st_.stopReason == StopReason::EptLvp;
            if (hadEpt) {
                uint8_t ctrl = 0;
                if (!hw_.read8(hw_.ctx, kRegCtrl, &ctrl)) {
                    const uint8_t next = uint8_t((ctrl | kCtrlClearEpt) & ~kCtrlLatchOffMask);
                    (void)hw_.write8(hw_.ctx, kRegCtrl, next);
                }
            }
            hw_.setOffState(hw_.ctx, false);
            clearDockState();
            wantHboostCode_ = cfg_.hboostDefaultCode;
            hboostRound_ = 0;
            hboostRetryAtMs_ = 0;
            // If a higher-voltage request is in flight and later times out, still force the 7 V drop.
            hboostForceRetry_ = (hboostReqSeq_ != 0 && hboostReqCode_ != cfg_.hboostDefaultCode);
        }
        if (status & kIrqMislocated) {
            if (!(status & kIrqRxDetach)) st_.mislocated = true;
            ++st_.mislocatedCount;
        }
        if (st_.attached && st_.charging && st_.stopReason == StopReason::None &&
            (status & (kIrqRxFrame | kIrqChgState | kIrqPingOk))) {
            sampleTxTelemetry();
        }
    }

    uint32_t stepRunning(uint64_t nowMs, const erhaipower::PenHboostState &hb, bool irqPending)
    {
        if (irqPending) handleIrq(nowMs);

        if (st_.attached && st_.charging && chargeStartMs_ != 0 && nowMs >= chargeStartMs_ + kMaxChargeMs) {
            hw_.setOffState(hw_.ctx, true);
            st_.charging = false;
            st_.txVoltageMv = 0;
            st_.txCurrentMa = 0;
            chargeStartMs_ = 0;
            st_.stopReason = StopReason::Timeout;
        }

        // Complete or time out any in-flight hboost transition.
        if (hboostReqSeq_ != 0) {
            if (hb.doneSeq == hboostReqSeq_) {
                const uint8_t doneCode = hboostReqCode_;
                hboostReqSeq_ = 0;
                if (hb.status == erhaipower::PenHboostStatus::Ok) {
                    hboostActive_ = (doneCode != 0);
                    st_.hboostCode = doneCode;
                    hboostRound_ = 0;
                    hboostRetryAtMs_ = 0;
                    if (doneCode == wantHboostCode_) hboostForceRetry_ = false;
                    if (doneCode == cfg_.hboostAttachCode && st_.attached) {
                        if (st_.stopReason == StopReason::EptLvp) {
                            hw_.setOffState(hw_.ctx, false);
                            st_.charging = true;
                            st_.stopReason = StopReason::None;
                            if (chargeStartMs_ == 0) chargeStartMs_ = nowMs;
                        }
                        if (st_.charging && st_.stopReason == StopReason::None) sampleTxTelemetry();
                    }
                } else if (hb.status == erhaipower::PenHboostStatus::TimedOut) {
                    if (hboostRound_ >= kHboostMaxRounds) {
                        ++st_.hboostErrors;
                        hboostForceRetry_ = false;
                    }
                } else {
                    ++st_.hboostErrors;
                    if (hboostRound_ < kHboostMaxRounds) hboostRetryAtMs_ = nowMs + kHboostRetryMs;
                    else hboostForceRetry_ = false;
                }
            } else if (nowMs >= deadlineMs_) {
                hboostReqSeq_ = 0;
                if (hboostRound_ >= kHboostMaxRounds) {
                    ++st_.hboostErrors;
                    hboostForceRetry_ = false;
                }
            }
        }

        // Launch a new hboost transition if target differs or LVP/forced retry is pending.
        if (hboostReqSeq_ == 0 && (st_.hboostCode != wantHboostCode_ || hboostForceRetry_) &&
            hboostRound_ < kHboostMaxRounds && nowMs >= hboostRetryAtMs_) {
            ++hboostRound_;
            hboostReqCode_ = wantHboostCode_;
            hboostReqSeq_ = hw_.requestHboost(hw_.ctx, wantHboostCode_);
            if (hboostReqSeq_ != 0) {
                deadlineMs_ = nowMs + kHboostTimeoutMs;
            } else if (hboostRound_ < kHboostMaxRounds) {
                hboostRetryAtMs_ = nowMs + kHboostRetryMs;
            } else {
                hboostForceRetry_ = false;
            }
        }

        uint32_t next = kIdle;
        auto soonest = [&](uint64_t atMs) {
            const uint32_t d = remainingMs(nowMs, atMs);
            if (d < next) next = d;
        };
        if (hboostReqSeq_ != 0) soonest(deadlineMs_);
        else if ((st_.hboostCode != wantHboostCode_ || hboostForceRetry_) && hboostRound_ < kHboostMaxRounds &&
                 hboostRetryAtMs_ > nowMs)
            soonest(hboostRetryAtMs_);
        if (st_.attached && st_.charging && chargeStartMs_ != 0) soonest(chargeStartMs_ + kMaxChargeMs);
        return next;
    }

    Hardware hw_;
    Config cfg_;
    Status st_{};
    uint32_t activePd_ = 0;
    bool hboostActive_ = false;
    bool backoffDropPending_ = false;
    bool resumePending_ = false;
    bool haveCheck_ = false;
    bool lvpRetried_ = false;
    bool hboostForceRetry_ = false;
    uint8_t wantHboostCode_ = 0;
    uint8_t hboostReqCode_ = 0;
    unsigned idTries_ = 0;
    unsigned hboostRound_ = 0;
    uint32_t hboostReqSeq_ = 0;
    uint32_t frameCheck_ = 0;
    uint64_t frameAddr_ = 0;
    uint64_t deadlineMs_ = 0;
    uint64_t hboostRetryAtMs_ = 0;
    uint64_t chargeStartMs_ = 0;
};

}  // namespace erhaipencharger
