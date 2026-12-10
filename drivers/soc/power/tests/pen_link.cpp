// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for PenLink.h PMIC GLINK 0x8011 hboost wire codecs and voltage code scaling.
// Build: c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. pen_link.cpp
#include "PenLink.h"
#include <cstdio>
#include <cstring>

using namespace erhaipower;

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void testVoltageCodes()
{
    check(hboostCodeFromMv(0) == 0, "0 mV -> code 0 (release rail)");
    check(hboostCodeFromMv(1999) == 0, "below base 2000 mV clamps to 0");
    check(hboostCodeFromMv(2000) == 0, "exact base 2000 mV -> code 0");
    check(hboostCodeFromMv(7000) == 100, "default 7000 mV -> code 100 (cps8601.c:80)");
    check(hboostCodeFromMv(10000) == 160, "attach 10000 mV -> code 160 (cps8601.c:79)");
    check(hboostCodeFromMv(14750) == 255, "max 14750 mV -> code 255");
    check(hboostCodeFromMv(20000) == 255, "above max clamps to 255");

    check(hboostMvFromCode(0) == 0, "code 0 -> 0 mV");
    check(hboostMvFromCode(100) == 7000, "code 100 -> 7000 mV");
    check(hboostMvFromCode(160) == 10000, "code 160 -> 10000 mV");
    check(hboostMvFromCode(255) == 14750, "code 255 -> 14750 mV");
}

void testEncodeRequest()
{
    uint8_t msg[kPenHboostMsgBytes];
    std::memset(msg, 0xaa, sizeof msg);
    encodePenHboostReq(msg, 160);
    const uint8_t expected[16] = {
        0x11, 0x80, 0x00, 0x00,  // owner 0x8011 LE
        0x01, 0x00, 0x00, 0x00,  // type 1 (REQ_RESP) LE
        0x07, 0x00, 0x01, 0x00,  // opcode 0x10007 LE
        0xa0, 0x00, 0x00, 0x00,  // code 160 + 3 zero reserved bytes
    };
    check(std::memcmp(msg, expected, sizeof expected) == 0, "request 160 wire layout matches GLINK 0x8011");

    encodePenHboostReq(msg, 0);
    check(msg[12] == 0 && msg[13] == 0 && msg[14] == 0 && msg[15] == 0, "request 0 clears code and reserved bytes");
}

void testDecodeResponse()
{
    uint32_t ret = 0xdeadbeefu;
    const uint8_t okResp[16] = {
        0x11, 0x80, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    check(decodePenHboostResp(okResp, sizeof okResp, &ret) && ret == 0, "valid ACK ret_code=0");

    // Non-zero high-bit ADSP error code must survive lossless as uint32_t.
    const uint8_t errResp[16] = {
        0x11, 0x80, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00,  // type field ignored by stock wireless_pen_glink_callback and cps8601_glink_rx
        0x07, 0x00, 0x01, 0x00,
        0x05, 0x00, 0x00, 0x80,
    };
    check(decodePenHboostResp(errResp, sizeof errResp, &ret) && ret == 0x80000005u, "valid refusal ret_code=0x80000005");

    // Reject short frame, null pointers, wrong owner, wrong opcode.
    ret = 123;
    check(!decodePenHboostResp(okResp, 15, &ret) && ret == 123, "short 15-byte response rejected");
    check(!decodePenHboostResp(nullptr, 16, &ret), "null buffer rejected");
    check(!decodePenHboostResp(okResp, 16, nullptr), "null out pointer rejected");

    uint8_t wrongOwner[16];
    std::memcpy(wrongOwner, okResp, sizeof wrongOwner);
    wrongOwner[0] = 0x0e;  // PBM_OWNER 0x800e
    check(!decodePenHboostResp(wrongOwner, sizeof wrongOwner, &ret), "wrong owner 0x800e rejected");

    uint8_t wrongOp[16];
    std::memcpy(wrongOp, okResp, sizeof wrongOp);
    wrongOp[8] = 0x08;
    check(!decodePenHboostResp(wrongOp, sizeof wrongOp, &ret), "wrong opcode 0x10008 rejected");
}

void testBridgeSerializationAndTimeout()
{
    PenHboostBridge b;
    check(b.onReset(1, true), "initial reset marks ready");
    check(b.remainingTimeoutMs(1000) == 0, "idle bridge needs no timeout wakeup");

    // Counterexample A: attach(160) in flight, then s2idle submits code=0 two ms later.
    // Bridge must hold code=0 until seq=1 completes so ADSP's reply to 160 never acks code=0!
    const uint32_t seq1 = b.submit(160);
    auto a1 = b.nextAction(true, 1000);
    check(a1.send && a1.seq == seq1 && a1.code == 160 && !a1.notify, "seq1 (160) sent immediately");
    check(b.remainingTimeoutMs(1002) == kPenHboostReplyTimeoutMs - 2, "remaining timeout tracks 512 ms");

    const uint32_t seq2 = b.submit(0);
    auto aHold = b.nextAction(true, 1002);
    check(!aHold.send && !aHold.notify, "seq2 (0) held while seq1 (160) is still in flight");

    // Reply for seq1 arrives -> completes seq1 ONLY, never seq2.
    check(b.onReply(0), "reply consumes seq1");
    auto st = b.snapshot();
    check(st.doneSeq == seq1 && st.doneCode == 160 && st.status == PenHboostStatus::Ok, "seq1 completed Ok");

    // Next pump immediately sends queued seq2 (code=0), then seq2 gets its own genuine reply.
    auto a2 = b.nextAction(true, 1005);
    check(a2.send && a2.seq == seq2 && a2.code == 0 && !a2.notify, "seq2 (0) sent right after seq1 replied");
    check(b.onReply(0), "reply consumes seq2");
    st = b.snapshot();
    check(st.doneSeq == seq2 && st.doneCode == 0 && st.status == PenHboostStatus::Ok, "seq2 completed Ok");

    // Extra unsolicited reply when idle is ignored.
    check(!b.onReply(0x99), "idle unsolicited reply ignored");
    check(b.snapshot().doneSeq == seq2 && b.snapshot().status == PenHboostStatus::Ok, "idle state unchanged");

    // Timeout expiry + coalescing: seq3 (160) hangs -> seq4 (100) & seq5 (0) queued -> at +512 ms,
    // seq3 expires with TimedOut and only latest seq5 (0) transmits.
    const uint32_t seq3 = b.submit(160);
    auto a3 = b.nextAction(true, 2000);
    check(a3.send && a3.seq == seq3, "seq3 sent");
    (void)b.submit(100);
    const uint32_t seq5 = b.submit(0);
    auto aStill = b.nextAction(true, 2000 + kPenHboostReplyTimeoutMs - 1);
    check(!aStill.send && !aStill.notify, "not timed out at 511 ms");
    auto aExp = b.nextAction(true, 2000 + kPenHboostReplyTimeoutMs);
    check(aExp.notify && aExp.send && aExp.seq == seq5 && aExp.code == 0, "512 ms timeout expires seq3 and sends seq5");
    check(b.snapshot().doneSeq == seq3 && b.snapshot().status == PenHboostStatus::TimedOut, "seq3 reported TimedOut");

    // Send failure clears inFlight and reports SendFailed.
    check(b.onSendResult(seq5, 0, -5), "send failure notifies");
    st = b.snapshot();
    check(!b.inFlight && st.doneSeq == seq5 && st.status == PenHboostStatus::SendFailed, "SendFailed recorded");

    // Refusal preserves raw ADSP error code.
    const uint32_t seq6 = b.submit(100);
    auto a6 = b.nextAction(true, 3000);
    check(a6.send && a6.seq == seq6, "seq6 sent");
    check(b.onReply(0x80000005u), "refusal reply consumes seq6");
    st = b.snapshot();
    check(st.doneSeq == seq6 && st.status == PenHboostStatus::Refused && st.adspError == 0x80000005u, "Refused + error");

    // charger_pd restart (onReset) fails in-flight with NotReady, and pending request while !ready fails NotReady.
    const uint32_t seq7 = b.submit(160);
    (void)b.nextAction(true, 4000);
    const uint32_t seq8 = b.submit(0);
    check(b.onReset(2, false), "reset on pd change reports changed");
    st = b.snapshot();
    check(!st.ready && st.pd == 2 && st.doneSeq == seq8 && st.status == PenHboostStatus::NotReady,
          "stale queued request invalidated on pd change");
    auto a8 = b.nextAction(false, 4001);
    check(!a8.send && !a8.notify, "no stale request left to send after pd change");

    // Instantaneous pd bounce (pd 2 -> pd 3, ready=true) must NOT send old-pd queued code=160 to pd 3!
    check(b.onReset(2, true), "pd 2 ready");
    (void)b.submit(100);
    (void)b.nextAction(true, 5000);
    const uint32_t stale160 = b.submit(160);
    check(b.onReset(3, true), "instant pd 2->3 bounce reports changed");
    st = b.snapshot();
    check(st.ready && st.pd == 3 && st.doneSeq == stale160 && st.status == PenHboostStatus::NotReady,
          "queued old-pd 160 invalidated on pd 2->3");
    auto aBounce = b.nextAction(true, 5001);
    check(!aBounce.send && !aBounce.notify, "old-pd 160 never sent to pd 3");
    (void)seq7;
}

}  // namespace

int main()
{
    testVoltageCodes();
    testEncodeRequest();
    testDecodeResponse();
    testBridgeSerializationAndTimeout();
    if (failures) {
        std::printf("pen_link: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("pen_link: all checks passed\n");
    return 0;
}
