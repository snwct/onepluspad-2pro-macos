/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable C11 FP32 CPU reference for packed MobileNetV2 binary models. */
#include "mobilenetv2_ref.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static inline uint16_t read_u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static inline float fp16_to_f32(uint16_t h)
{
    const uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x03ffu;
    uint32_t bits;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t e = 127u - 14u;
            uint32_t m = mant;
            while ((m & 0x0400u) == 0u) { m <<= 1; --e; }
            m &= 0x03ffu;
            bits = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &bits, sizeof out);
    return out;
}

static float relu6(float x)
{
    /* Do not turn a non-finite activation into a plausible finite score. */
    if (!isfinite(x)) return x;
    return x < 0.0f ? 0.0f : (x > 6.0f ? 6.0f : x);
}

int mobilenet_ref_init(MobilenetRefModel *m, const uint8_t *blob, size_t blob_bytes)
{
    if (!m) return -1;
    memset(m, 0, sizeof *m);
    if (sm8750_htp_model_decode(blob, blob_bytes, &m->hdr, m->ops) != 0) {
        memset(m, 0, sizeof *m);
        return -1;
    }

    m->weights = blob + m->hdr.weights_offset;
    /* The reference uses dense FP32 planes. A padded FP16 slot always
     * holds at least as many elements as its dense counterpart. */
    for (uint32_t s = 0; s <= SM8750_HTP_MODEL_INPUT_SLOT; ++s) {
        const size_t elems = s == SM8750_HTP_MODEL_INPUT_SLOT
            ? SM8750_HTP_MODEL_INPUT_C * SM8750_HTP_MODEL_INPUT_H * SM8750_HTP_MODEL_INPUT_W
            : m->hdr.slot_bytes[s] / sizeof(uint16_t);
        m->slots[s] = calloc(elems, sizeof(float));
        if (!m->slots[s]) {
            mobilenet_ref_destroy(m);
            return -1;
        }
    }
    return 0;
}

void mobilenet_ref_destroy(MobilenetRefModel *m)
{
    if (!m) return;
    for (uint32_t s = 0; s <= SM8750_HTP_MODEL_INPUT_SLOT; ++s) {
        free(m->slots[s]);
        m->slots[s] = NULL;
    }
    memset(m, 0, sizeof *m);
}

static void ref_conv3x3_s2(const Sm8750HtpOpDesc *op, const float *in, float *out,
                           const uint8_t *w_bytes, const uint8_t *b_bytes)
{
    const size_t in_stride = (size_t)op->ih * op->iw;
    const size_t out_stride = (size_t)op->oh * op->ow;
    for (uint32_t oc = 0; oc < op->oc; ++oc) {
        const float bias = fp16_to_f32(read_u16(b_bytes + (size_t)oc * 2u));
        float *dst = out + (size_t)oc * out_stride;
        for (uint32_t oh = 0; oh < op->oh; ++oh) {
            for (uint32_t ow = 0; ow < op->ow; ++ow) {
                float acc = bias;
                for (uint32_t ic = 0; ic < op->ic; ++ic) {
                    const float *src = in + (size_t)ic * in_stride;
                    const uint8_t *wk = w_bytes + (((size_t)oc * op->ic + ic) * 9u) * 2u;
                    for (uint32_t ky = 0; ky < 3u; ++ky) {
                        const int64_t iy = (int64_t)oh * (int64_t)op->stride + (int64_t)ky - (int64_t)op->pad_top;
                        if (iy < 0 || iy >= (int64_t)op->ih) continue;
                        for (uint32_t kx = 0; kx < 3u; ++kx) {
                            const int64_t ix = (int64_t)ow * (int64_t)op->stride + (int64_t)kx - (int64_t)op->pad_left;
                            if (ix < 0 || ix >= (int64_t)op->iw) continue;
                            acc += src[(size_t)iy * op->iw + (size_t)ix] *
                                   fp16_to_f32(read_u16(wk + (ky * 3u + kx) * 2u));
                        }
                    }
                }
                dst[(size_t)oh * op->ow + ow] = op->relu6 ? relu6(acc) : acc;
            }
        }
    }
}

static void ref_dwconv3x3(const Sm8750HtpOpDesc *op, const float *in, float *out,
                          const uint8_t *w_bytes, const uint8_t *b_bytes)
{
    const size_t in_stride = (size_t)op->ih * op->iw;
    const size_t out_stride = (size_t)op->oh * op->ow;
    for (uint32_t c = 0; c < op->oc; ++c) {
        const float *src = in + (size_t)c * in_stride;
        float *dst = out + (size_t)c * out_stride;
        const float bias = fp16_to_f32(read_u16(b_bytes + (size_t)c * 2u));
        float w[9];
        const uint8_t *wk = w_bytes + ((size_t)c * 9u) * 2u;
        for (uint32_t k = 0; k < 9u; ++k) w[k] = fp16_to_f32(read_u16(wk + k * 2u));
        for (uint32_t oh = 0; oh < op->oh; ++oh) {
            for (uint32_t ow = 0; ow < op->ow; ++ow) {
                float acc = bias;
                for (uint32_t ky = 0; ky < 3u; ++ky) {
                    const int64_t iy = (int64_t)oh * (int64_t)op->stride + (int64_t)ky - (int64_t)op->pad_top;
                    if (iy < 0 || iy >= (int64_t)op->ih) continue;
                    const float *row = src + (size_t)iy * op->iw;
                    for (uint32_t kx = 0; kx < 3u; ++kx) {
                        const int64_t ix = (int64_t)ow * (int64_t)op->stride + (int64_t)kx - (int64_t)op->pad_left;
                        if (ix < 0 || ix >= (int64_t)op->iw) continue;
                        acc += row[(size_t)ix] * w[ky * 3u + kx];
                    }
                }
                dst[(size_t)oh * op->ow + ow] = op->relu6 ? relu6(acc) : acc;
            }
        }
    }
}

static void ref_pwconv1x1(const Sm8750HtpOpDesc *op, const float *in, float *out,
                          const uint8_t *w_bytes, const uint8_t *b_bytes)
{
    const size_t hw = (size_t)op->oh * op->ow;
    for (uint32_t oc = 0; oc < op->oc; ++oc) {
        float *dst = out + (size_t)oc * hw;
        const float bias = fp16_to_f32(read_u16(b_bytes + (size_t)oc * 2u));
        for (size_t p = 0; p < hw; ++p) dst[p] = bias;
        const uint8_t *wrow = w_bytes + ((size_t)oc * op->ic) * 2u;
        for (uint32_t ic = 0; ic < op->ic; ++ic) {
            const float w = fp16_to_f32(read_u16(wrow + (size_t)ic * 2u));
            const float *src = in + (size_t)ic * hw;
            for (size_t p = 0; p < hw; ++p) dst[p] += w * src[p];
        }
        if (op->relu6) {
            for (size_t p = 0; p < hw; ++p) dst[p] = relu6(dst[p]);
        }
    }
}

int mobilenet_ref_infer(MobilenetRefModel *m, const uint8_t *rgb224, float *logits_out)
{
    if (!m || !rgb224 || !logits_out || !m->weights ||
        !m->slots[0] || !m->slots[1] || !m->slots[2] || !m->slots[SM8750_HTP_MODEL_INPUT_SLOT])
        return -1;

    const size_t hw_in = (size_t)SM8750_HTP_MODEL_INPUT_H * SM8750_HTP_MODEL_INPUT_W;
    const float scale = 1.0f / 127.5f;
    float *r_dst = m->slots[SM8750_HTP_MODEL_INPUT_SLOT] + 0u * hw_in;
    float *g_dst = m->slots[SM8750_HTP_MODEL_INPUT_SLOT] + 1u * hw_in;
    float *b_dst = m->slots[SM8750_HTP_MODEL_INPUT_SLOT] + 2u * hw_in;
    for (size_t p = 0; p < hw_in; ++p) {
        r_dst[p] = (float)rgb224[p * 3u + 0u] * scale - 1.0f;
        g_dst[p] = (float)rgb224[p * 3u + 1u] * scale - 1.0f;
        b_dst[p] = (float)rgb224[p * 3u + 2u] * scale - 1.0f;
    }

    uint32_t final_slot = 0u;
    for (uint32_t idx = 0; idx < m->hdr.num_ops; ++idx) {
        const Sm8750HtpOpDesc op = m->ops[idx];

        const uint8_t *w_bytes = m->weights + op.weight_off;
        const uint8_t *b_bytes = m->weights + op.bias_off;
        final_slot = op.out_slot;

        switch (op.kind) {
        case SM8750_HTP_OP_CONV3X3_S2:
            ref_conv3x3_s2(&op, m->slots[op.in_slot], m->slots[op.out_slot], w_bytes, b_bytes);
            break;
        case SM8750_HTP_OP_DWCONV3X3:
            ref_dwconv3x3(&op, m->slots[op.in_slot], m->slots[op.out_slot], w_bytes, b_bytes);
            break;
        case SM8750_HTP_OP_PWCONV1X1:
            ref_pwconv1x1(&op, m->slots[op.in_slot], m->slots[op.out_slot], w_bytes, b_bytes);
            break;
        case SM8750_HTP_OP_ADD: {
            const size_t hw = (size_t)op.ih * op.iw;
            const float *a = m->slots[op.in_slot];
            const float *b = m->slots[op.in1_slot];
            float *dst = m->slots[op.out_slot];
            for (uint32_t c = 0; c < op.oc; ++c) {
                const size_t base = (size_t)c * hw;
                for (size_t p = 0; p < hw; ++p) dst[base + p] = a[base + p] + b[base + p];
            }
            break;
        }
        case SM8750_HTP_OP_AVGPOOL: {
            const size_t hw = (size_t)op.ih * op.iw;
            const float inv = 1.0f / (float)hw;
            const float *src = m->slots[op.in_slot];
            float *dst = m->slots[op.out_slot];
            for (uint32_t c = 0; c < op.oc; ++c) {
                float sum = 0.0f;
                const float *plane = src + (size_t)c * hw;
                for (size_t p = 0; p < hw; ++p) sum += plane[p];
                dst[c] = sum * inv;
            }
            break;
        }
        case SM8750_HTP_OP_FC1X1: {
            const size_t oc_pad = sm8750_htp_model_padded(op.oc);
            const float *src = m->slots[op.in_slot];
            float *dst = m->slots[op.out_slot];
            for (uint32_t oc = 0; oc < op.oc; ++oc)
                dst[oc] = fp16_to_f32(read_u16(b_bytes + (size_t)oc * 2u));
            for (uint32_t ic = 0; ic < op.ic; ++ic) {
                const float x = src[ic];
                const uint8_t *wrow = w_bytes + ((size_t)ic * oc_pad) * 2u;
                for (uint32_t oc = 0; oc < op.oc; ++oc)
                    dst[oc] += x * fp16_to_f32(read_u16(wrow + (size_t)oc * 2u));
            }
            break;
        }
        default:
            return -1;
        }
    }

    const float *out = m->slots[final_slot];
    uint32_t best = 0u;
    for (uint32_t c = 0; c < m->hdr.num_classes; ++c) {
        if (!isfinite(out[c])) return -1;
        if (out[c] > out[best]) best = c;
    }
    memcpy(logits_out, out, m->hdr.num_classes * sizeof(float));
    return (int)best;
}

int mobilenet_compare_logits(const float *ref, const float *test, uint32_t n,
                             double *cosine_out, float *max_abs_err_out,
                             uint32_t *ref_top1_out, uint32_t *test_top1_out)
{
    if (!ref || !test || !n) return -1;
    double dot = 0.0, nr = 0.0, nt = 0.0;
    float max_err = 0.0f;
    uint32_t rbest = 0u, tbest = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const double r = (double)ref[i], t = (double)test[i];
        if (!isfinite(r) || !isfinite(t)) return -1;
        dot += r * t;
        nr += r * r;
        nt += t * t;
        const double e = fabs(r - t);
        if (e > FLT_MAX) return -1;
        if (e > max_err) max_err = (float)e;
        if (ref[i] > ref[rbest]) rbest = i;
        if (test[i] > test[tbest]) tbest = i;
    }
    if (cosine_out) *cosine_out = (nr > 0.0 && nt > 0.0) ? (dot / (sqrt(nr) * sqrt(nt))) : 0.0;
    if (max_abs_err_out) *max_abs_err_out = max_err;
    if (ref_top1_out) *ref_top1_out = rbest;
    if (test_top1_out) *test_top1_out = tbest;
    return 0;
}
