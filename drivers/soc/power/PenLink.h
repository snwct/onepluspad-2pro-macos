// SPDX-License-Identifier: BSD-2-Clause-Patent
// The link between ErhaiPower (sole owner of PMIC_RTR_ADSP_APPS) and ErhaiPenCharger
// (the CPS8601 inductive pen charger). ErhaiPower exports these C calls and forwards
// PMIC GLINK owner 0x8011 hboost requests/replies without depending on the pen driver.
// Wire format reference: linux-sm8750 drivers/power/supply/cps8601.c (CPS8601_HBOOST_OWNER,
// CPS8601_HBOOST_OPCODE, cps8601_glink_rx, cps8601_hboost_req) and stock OPD2413
// oplus_wireless_pen.ko (set_boost_work_func, wireless_pen_send_hboost_volt_req,
// wireless_pen_glink_callback).
#pragma once
#include <stdint.h>

namespace erhaipower {

// PMIC GLINK header fields for the wireless pen hboost rail (cps8601.c:77-78,255-258).
constexpr uint32_t kPenHboostOwner = 0x8011u;
constexpr uint32_t kPenHboostType = 1u;          // PMIC_GLINK_REQ_RESP
constexpr uint32_t kPenHboostOpcode = 0x10007u;  // OEM_HBOOST_VOUT_SET_REQ
constexpr uint32_t kPenHboostMsgBytes = 16u;     // 12-byte PMIC GLINK header + 4-byte payload/result

// Voltage code conversion parameters (stock set_boost_work_func 0x13d8-0x140c; u8 code is passed
// directly to wireless_pen_send_hboost_volt_req): code 0 releases the rail; otherwise
// clamp((mV - 2000) / 50, 0, 255) (range 2000..14750 mV).
constexpr uint32_t kPenHboostBaseMv = 2000u;
constexpr uint32_t kPenHboostStepMv = 50u;
constexpr uint32_t kPenHboostMaxMv = 14750u;
// Single-request ADSP reply timeout (cps8601.c:276 wait_for_completion_timeout 512 ms).
constexpr uint32_t kPenHboostReplyTimeoutMs = 512u;

enum class PenHboostStatus : uint8_t {
    None,
    Ok,
    Refused,
    NotReady,
    SendFailed,
    TimedOut,
};

struct PenHboostState {
    bool ready;                 // PMIC_RTR_ADSP_APPS is up and charger_pd is running (ErhaiPower pdUp)
    uint32_t pd;                // charger_pd generation (moves on charger_pd restart)
    uint32_t doneSeq;           // sequence of the last completed hboost request (0: none)
    uint8_t doneCode;           // voltage code of doneSeq
    PenHboostStatus status;     // outcome of doneSeq
    uint32_t adspError;         // raw ret_code from ADSP when status == Refused
};

constexpr uint8_t hboostCodeFromMv(uint32_t mv)
{
    if (mv <= kPenHboostBaseMv) return 0;
    if (mv >= kPenHboostMaxMv) return 255;
    return uint8_t((mv - kPenHboostBaseMv) / kPenHboostStepMv);
}

constexpr uint32_t hboostMvFromCode(uint8_t code)
{
    return code == 0 ? 0u : kPenHboostBaseMv + uint32_t(code) * kPenHboostStepMv;
}

inline void encodePenHboostReq(uint8_t out[kPenHboostMsgBytes], uint8_t code)
{
    auto put32 = [&](unsigned off, uint32_t v) {
        out[off + 0] = uint8_t(v);
        out[off + 1] = uint8_t(v >> 8);
        out[off + 2] = uint8_t(v >> 16);
        out[off + 3] = uint8_t(v >> 24);
    };
    put32(0, kPenHboostOwner);
    put32(4, kPenHboostType);
    put32(8, kPenHboostOpcode);
    out[12] = code;
    out[13] = 0;
    out[14] = 0;
    out[15] = 0;
}

inline bool decodePenHboostResp(const uint8_t *bytes, uint32_t size, uint32_t *retCode)
{
    if (!bytes || !retCode || size < kPenHboostMsgBytes) return false;
    auto le32 = [&](unsigned off) {
        return uint32_t(bytes[off]) | (uint32_t(bytes[off + 1]) << 8) |
               (uint32_t(bytes[off + 2]) << 16) | (uint32_t(bytes[off + 3]) << 24);
    };
    if (le32(0) != kPenHboostOwner || le32(8) != kPenHboostOpcode) return false;
    *retCode = le32(12);
    return true;
}

// Serializes untagged GLINK 0x8011 requests so at most one request is in flight on the wire
// (matching stock wireless_pen_send_hboost_volt_req and cps8601.c:268-291). A newer submit()
// while a request is in flight waits until that request replies or times out at 512 ms,
// preventing an earlier reply from mis-correlating to a superseding request (e.g. s2idle code 0).
struct PenHboostBridge {
    struct Action {
        bool send;
        uint32_t seq;
        uint8_t code;
        bool notify;
    };

    bool ready = false;
    uint32_t pd = 0;
    uint32_t reqSeq = 0;
    uint32_t sentSeq = 0;
    uint8_t reqCode = 0;
    bool inFlight = false;
    uint32_t inFlightSeq = 0;
    uint8_t inFlightCode = 0;
    uint64_t inFlightSentMs = 0;
    uint32_t doneSeq = 0;
    uint8_t doneCode = 0;
    PenHboostStatus status = PenHboostStatus::None;
    uint32_t adspError = 0;

    uint32_t submit(uint8_t code)
    {
        if (++reqSeq == 0) ++reqSeq;
        reqCode = code;
        return reqSeq;
    }

    PenHboostState snapshot() const
    {
        return {ready, pd, doneSeq, doneCode, status, adspError};
    }

    bool onReset(uint32_t newPd, bool newReady)
    {
        const bool pdChanged = pd != newPd;
        const bool staleQueued = pdChanged && reqSeq != sentSeq;
        const bool changed = ready != newReady || pdChanged || inFlight || staleQueued;
        ready = newReady;
        pd = newPd;
        if (inFlight) {
            inFlight = false;
            doneSeq = inFlightSeq;
            doneCode = inFlightCode;
            status = PenHboostStatus::NotReady;
            adspError = 0;
        }
        if (staleQueued) {
            sentSeq = reqSeq;
            doneSeq = reqSeq;
            doneCode = reqCode;
            status = PenHboostStatus::NotReady;
            adspError = 0;
        }
        return changed;
    }

    bool onReply(uint32_t retCode)
    {
        if (!inFlight) return false;
        inFlight = false;
        doneSeq = inFlightSeq;
        doneCode = inFlightCode;
        status = retCode == 0 ? PenHboostStatus::Ok : PenHboostStatus::Refused;
        adspError = retCode;
        return true;
    }

    Action nextAction(bool isReady, uint64_t nowMs)
    {
        Action act = {};
        if (inFlight && nowMs >= inFlightSentMs + kPenHboostReplyTimeoutMs) {
            inFlight = false;
            doneSeq = inFlightSeq;
            doneCode = inFlightCode;
            status = PenHboostStatus::TimedOut;
            adspError = 0;
            act.notify = true;
        }
        if (inFlight) return act;
        if (reqSeq != sentSeq) {
            const uint32_t seq = sentSeq = reqSeq;
            const uint8_t code = reqCode;
            if (!isReady) {
                doneSeq = seq;
                doneCode = code;
                status = PenHboostStatus::NotReady;
                adspError = 0;
                act.notify = true;
                return act;
            }
            inFlight = true;
            inFlightSeq = seq;
            inFlightCode = code;
            inFlightSentMs = nowMs;
            act.send = true;
            act.seq = seq;
            act.code = code;
        }
        return act;
    }

    bool onSendResult(uint32_t seq, uint8_t code, int rc)
    {
        if (!rc) return false;
        if (inFlight && inFlightSeq == seq) {
            inFlight = false;
            doneSeq = seq;
            doneCode = code;
            status = PenHboostStatus::SendFailed;
            adspError = 0;
            return true;
        }
        return false;
    }

    uint32_t remainingTimeoutMs(uint64_t nowMs) const
    {
        if (!inFlight) return 0u;
        const uint64_t deadline = inFlightSentMs + kPenHboostReplyTimeoutMs;
        if (nowMs >= deadline) return 1u;
        const uint64_t diff = deadline - nowMs;
        return diff > UINT32_MAX ? UINT32_MAX : uint32_t(diff);
    }
};

}  // namespace erhaipower

extern "C" {
// Registers the pen charger wake callback (never called under runtime.lock). May attach before ErhaiPower starts.
bool erhai_power_pen_attach(void (*wake)(void *ctx), void *ctx);
// Withdraws the wake callback; on return no wake call runs or follows.
void erhai_power_pen_detach(void);
// Submits a new hboost voltage code (0 releases rail). Returns assigned sequence (>0), or 0 before ErhaiPower starts.
uint32_t erhai_power_pen_hboost_request(uint8_t code);
// Snapshots GLINK readiness, charger_pd generation, and the last completed request outcome.
void erhai_power_pen_hboost_state(erhaipower::PenHboostState *out);
}
