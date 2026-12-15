/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for Sm8750Sensors default accelerometer batching (SS_ACCEL_BATCH_MS) and
 * QTimer-based per-sample timestamping of batched multi-sample indications. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SensorsPb.h"
#include "SensorsSsc.h"
#include "SensorsStream.h"

static uint64_t g_now_ms = 1000;
static uint8_t g_last_req[256];
static uint32_t g_last_req_len;
static int g_last_stream = -1;
static SsOutputs g_out;

static uint32_t fbits(float f)
{
    uint32_t u = 0;
    memcpy(&u, &f, sizeof u);
    return u;
}

static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8u * i));
}

static uint64_t op_now(void *ctx) { (void)ctx; return g_now_ms; }
static int op_may(void *ctx) { (void)ctx; return 1; }
static void op_result(void *ctx, int ok) { (void)ctx; assert(ok == 1); }
static void op_trace(void *ctx, const char *line) { (void)ctx; (void)line; }
static void op_publish(void *ctx, const SsOutputs *o) { (void)ctx; g_out = *o; }
static void op_close(void *ctx, int stream) { (void)ctx; (void)stream; }

static int op_send(void *ctx, int stream, const uint8_t *data, uint32_t len)
{
    (void)ctx;
    assert(len <= sizeof g_last_req);
    g_last_stream = stream;
    memcpy(g_last_req, data, len);
    g_last_req_len = len;
    return 0;
}

static const SsOps kOps = {
    NULL, op_now, op_send, op_may, op_result, op_trace, op_publish, op_close
};

static const SscSuid kAccel = {0x0123456789abcdefull, 0xfedcba9876543210ull};

typedef struct {
    uint16_t txn;
    uint32_t msg_id;
    int has_batching;
    uint64_t batch_us;
} ParsedReq;

static ParsedReq parse_request(const uint8_t *data, uint32_t len)
{
    ParsedReq r;
    memset(&r, 0, sizeof r);
    SscQmi q;
    assert(ssc_qmi_parse(data, len, &q) == 0 && q.type == SSC_QMI_REQUEST && q.message == SSC_QMI_REQ);
    uint32_t sz = 0;
    const uint8_t *tlv = ssc_qmi_tlv(&q, 0x01, &sz);
    assert(tlv && sz >= 2 && (uint32_t)(tlv[0] | (tlv[1] << 8)) == sz - 2);
    r.txn = q.transaction;
    SpbIn in, sub, qin;
    uint32_t field = 0, wire = 0;
    spb_in(&in, tlv + 2, sz - 2);
    while (spb_next(&in, &field, &wire) == 1) {
        const uint8_t *b = NULL;
        uint32_t bn = 0;
        if (field == 2) {
            assert(spb_fixed32_value(&in, wire, &r.msg_id) == 0);
        } else if (field == 4) {
            assert(spb_bytes_value(&in, wire, &b, &bn) == 0);
            spb_in(&sub, b, bn);
            while (spb_next(&sub, &field, &wire) == 1) {
                const uint8_t *pb = NULL;
                uint32_t pn = 0;
                assert(spb_bytes_value(&sub, wire, &pb, &pn) == 0);
                if (field == 1) {
                    r.has_batching = 1;
                    spb_in(&qin, pb, pn);
                    assert(spb_next(&qin, &field, &wire) == 1 && field == 1);
                    assert(spb_varint_value(&qin, wire, &r.batch_us) == 0);
                }
            }
        } else {
            assert(spb_skip(&in, wire) == 0);
        }
    }
    return r;
}

static void respond_ok(SsEngine *e, uint16_t txn)
{
    uint8_t q[32];
    uint32_t n = 0;
    q[n++] = SSC_QMI_RESPONSE; q[n++] = (uint8_t)txn; q[n++] = (uint8_t)(txn >> 8);
    q[n++] = 0x20; q[n++] = 0; q[n++] = 18; q[n++] = 0;
    q[n++] = 0x02; q[n++] = 4; q[n++] = 0; q[n++] = 0; q[n++] = 0; q[n++] = 0; q[n++] = 0;
    q[n++] = 0x10; q[n++] = 8; q[n++] = 0; wr64(q + n, 0x42ull); n += 8;
    ss_receive(e, SS_ACCEL, q, n);
}

static void deliver_batch(SsEngine *e, const float vec[3], const uint64_t *timestamps, unsigned count)
{
    uint8_t body[700], ind[800];
    SpbOut o;
    spb_out(&o, body, sizeof body);
    uint32_t mark = spb_open(&o, 1);
    spb_put_fixed64(&o, 1, kAccel.low);
    spb_put_fixed64(&o, 2, kAccel.high);
    spb_close(&o, mark);
    for (unsigned i = 0; i < count; ++i) {
        uint8_t payload[32];
        SpbOut po;
        spb_out(&po, payload, sizeof payload);
        for (unsigned k = 0; k < 3; ++k) spb_put_fixed32(&po, 1, fbits(vec[k]));
        spb_put_varint(&po, 2, 3);
        const uint32_t plen = spb_done(&po);
        assert(plen > 0);
        mark = spb_open(&o, 2);
        spb_put_fixed32(&o, 1, SSC_MSG_SENSOR_EVENT);
        spb_put_fixed64(&o, 2, timestamps[i]);
        spb_put_bytes(&o, 3, payload, plen);
        spb_close(&o, mark);
    }
    const uint32_t blen = spb_done(&o);
    assert(blen > 0);
    uint32_t n = 0;
    const uint32_t tlvs = 11u + 5u + blen;
    ind[n++] = SSC_QMI_INDICATION; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0x21; ind[n++] = 0;
    wr16(ind + n, tlvs); n += 2;
    ind[n++] = 0x01; ind[n++] = 8; ind[n++] = 0; wr64(ind + n, 0x42ull); n += 8;
    ind[n++] = 0x02; wr16(ind + n, blen + 2u); n += 2; wr16(ind + n, blen); n += 2;
    memcpy(ind + n, body, blen);
    n += blen;
    ss_receive(e, SS_ACCEL, ind, n);
}

static void send_25hz_batch(SsEngine *e, const float vec[3], uint64_t *qtimer_ms)
{
    uint64_t ts[6];
    for (unsigned k = 0; k < 6; ++k) ts[k] = (*qtimer_ms + (uint64_t)k * 40ull) * 19200ull;
    *qtimer_ms += 240;
    g_now_ms += 240;
    deliver_batch(e, vec, ts, 6);
}

static void start_accel(SsEngine *e, const SsConfig *cfg)
{
    g_last_stream = -1;
    g_last_req_len = 0;
    ss_init(e, &kOps, cfg);
    g_out = e->out;
    ss_port_opened(e, SS_ACCEL);
    ss_service(e, SS_ACCEL, 1, 1);
    ss_sensor(e, SS_ACCEL, 1, &kAccel, SSC_STREAM_STREAMING, fbits(25.0f));
    const SsConditions cond = {0, 1, 1, 1, 0, 0};
    ss_conditions(e, &cond);
    ss_tick(e);
    assert(g_last_stream == SS_ACCEL && g_last_req_len > 0);
}

int main(void)
{
    /* 1. Default configuration enables 250 ms hub batching (SS_ACCEL_BATCH_MS), while 0 disables it. */
    SsConfig cfg;
    ss_defaults(&cfg);
    assert(cfg.accel_batch_ms == SS_ACCEL_BATCH_MS);

    SsEngine eng;
    start_accel(&eng, &cfg);
    ParsedReq r = parse_request(g_last_req, g_last_req_len);
    assert(r.msg_id == SSC_MSG_SENSOR_CONFIG && r.has_batching && r.batch_us == (uint64_t)SS_ACCEL_BATCH_MS * 1000ull);
    respond_ok(&eng, r.txn);

    /* 2. Batched 25 Hz delivery (6 samples @ 40 ms QTimer spacing every 240 ms, matching OPD2413 bmi3x0):
     *    QTimer per-sample timestamps let rotation satisfy SNO_HOLD_MS (250 ms) inside Batch 2 (480 ms)
     *    rather than slipping an extra batch (720 ms) when all samples shared one host arrival timestamp. */
    const float v_top[3] = {9.81f, 0.0f, 0.0f};
    const float v_left[3] = {0.0f, 9.81f, 0.0f};
    const float v_bot[3] = {-9.81f, 0.0f, 0.0f};
    uint64_t qtimer_ms = 10000;

    send_25hz_batch(&eng, v_top, &qtimer_ms);
    assert(g_out.edge == PS_EDGE_NONE);
    send_25hz_batch(&eng, v_top, &qtimer_ms);
    assert(g_out.edge == PS_EDGE_TOP);

    const uint64_t rot_start = g_now_ms;
    send_25hz_batch(&eng, v_left, &qtimer_ms);
    assert(g_out.edge == PS_EDGE_TOP);
    send_25hz_batch(&eng, v_left, &qtimer_ms);
    assert(g_out.edge == PS_EDGE_LEFT && g_now_ms - rot_start == 480);

    /* 3. Mid-batch candidate change followed <200 ms later by same-candidate zero-ts and backward
     *    QTimer jump: sample_ms must stay monotonic >= accel_last_ms so SensorsOrient.c never
     *    underflows unsigned (now_ms - since_ms) into an instant spurious rotation. */
    {
        /* Batch of 4 LEFT (current edge) + 2 BOT (new candidate starting at +160 ms past arrival at). */
        uint8_t body[700], ind[800];
        SpbOut o;
        spb_out(&o, body, sizeof body);
        uint32_t mark = spb_open(&o, 1);
        spb_put_fixed64(&o, 1, kAccel.low);
        spb_put_fixed64(&o, 2, kAccel.high);
        spb_close(&o, mark);
        for (unsigned k = 0; k < 6; ++k) {
            const float *vec = k < 4 ? v_left : v_bot;
            uint8_t payload[32];
            SpbOut po;
            spb_out(&po, payload, sizeof payload);
            for (unsigned j = 0; j < 3; ++j) spb_put_fixed32(&po, 1, fbits(vec[j]));
            spb_put_varint(&po, 2, 3);
            const uint32_t plen = spb_done(&po);
            mark = spb_open(&o, 2);
            spb_put_fixed32(&o, 1, SSC_MSG_SENSOR_EVENT);
            spb_put_fixed64(&o, 2, (qtimer_ms + (uint64_t)k * 40ull) * 19200ull);
            spb_put_bytes(&o, 3, payload, plen);
            spb_close(&o, mark);
        }
        const uint32_t blen = spb_done(&o);
        uint32_t n = 0;
        const uint32_t tlvs = 11u + 5u + blen;
        ind[n++] = SSC_QMI_INDICATION; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0x21; ind[n++] = 0;
        wr16(ind + n, tlvs); n += 2;
        ind[n++] = 0x01; ind[n++] = 8; ind[n++] = 0; wr64(ind + n, 0x42ull); n += 8;
        ind[n++] = 0x02; wr16(ind + n, blen + 2u); n += 2; wr16(ind + n, blen); n += 2;
        memcpy(ind + n, body, blen);
        n += blen;
        qtimer_ms += 240;
        g_now_ms += 240;
        ss_receive(&eng, SS_ACCEL, ind, n);
        assert(g_out.edge == PS_EDGE_LEFT);

        /* 3a. 50 ms later (at < since_ms!), same-candidate zero-ts event must NOT underflow/flip early. */
        const uint64_t zero_ts[1] = {0};
        g_now_ms += 50;
        deliver_batch(&eng, v_bot, zero_ts, 1);
        assert(g_out.edge == PS_EDGE_LEFT);

        /* 3b. 10 ms later (still at < since_ms!), same-candidate backward QTimer jump must NOT underflow/flip early. */
        qtimer_ms = 500;
        const uint64_t back_ts[1] = {qtimer_ms * 19200ull};
        g_now_ms += 10;
        deliver_batch(&eng, v_bot, back_ts, 1);
        assert(g_out.edge == PS_EDGE_LEFT);

        /* 3c. Once >= SNO_HOLD_MS advances monotonically from re-anchor, BOT commits cleanly. */
        qtimer_ms += SNO_HOLD_MS;
        const uint64_t hold_ts[1] = {qtimer_ms * 19200ull};
        g_now_ms += SNO_HOLD_MS;
        deliver_batch(&eng, v_bot, hold_ts, 1);
        assert(g_out.edge == PS_EDGE_BOTTOM);
    }

    /* 4. Zero QTimer timestamps still drive full orientation hold cleanly via monotonic host wall-clock. */
    const uint64_t zero_ts[1] = {0};
    g_now_ms += 400;
    deliver_batch(&eng, v_top, zero_ts, 1);
    assert(g_out.edge == PS_EDGE_BOTTOM);
    g_now_ms += SNO_HOLD_MS;
    deliver_batch(&eng, v_top, zero_ts, 1);
    assert(g_out.edge == PS_EDGE_TOP);

    /* 5. Explicit accel_batch_ms = 0 omits the QMI batching field. */
    cfg.accel_batch_ms = 0;
    start_accel(&eng, &cfg);
    r = parse_request(g_last_req, g_last_req_len);
    assert(r.msg_id == SSC_MSG_SENSOR_CONFIG && !r.has_batching);

    puts("PASS sensors-accel-batch: 250 ms default batching, 25 Hz Batch-2 rotation via monotonic QTimer, underflow-safe fallback");
    return 0;
}
