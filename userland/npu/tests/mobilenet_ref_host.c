/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for MobileNetV2 C11 CPU reference engine, model validator, and logit comparator. */
#include "../mobilenetv2_ref.h"
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t f32_to_fp16(float x)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof bits);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127;
    const uint32_t mant = bits & 0x007fffffu;
    if (exp > 15) return (uint16_t)(sign | 0x7bffu);
    if (exp < -14) return (uint16_t)sign;
    return (uint16_t)(sign | ((uint32_t)(exp + 15) << 10) | ((mant + 0x1000u) >> 13));
}

static void write_u16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, sizeof v);
}

typedef struct {
    uint8_t *blob;
    size_t size;
    uint32_t op0_w_off;
    uint32_t op5_w_off;
    uint32_t op5_b_off;
} TestModel;

static TestModel build_valid_model(void)
{
    const uint32_t num_ops = 6u;
    const uint32_t num_classes = 8u;
    const uint32_t w_off_base = 512u;
    const size_t total_sz = 16384u;
    uint8_t *blob = (uint8_t *)calloc(1u, total_sz);
    assert(blob != NULL);

    /* 112*112 = 12544 is a multiple of 64; 4 * 12544 * 2 = 100352 is 128-byte aligned. */
    const uint32_t slot_sz = 4u * sm8750_htp_model_padded(112u * 112u) * 2u;
    Sm8750HtpModelHeader hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.magic = SM8750_HTP_MODEL_MAGIC;
    hdr.version = SM8750_HTP_MODEL_VERSION;
    hdr.num_ops = num_ops;
    hdr.num_classes = num_classes;
    hdr.slot_bytes[0] = slot_sz;
    hdr.slot_bytes[1] = slot_sz;
    hdr.slot_bytes[2] = slot_sz;
    hdr.weights_offset = w_off_base;
    hdr.weights_bytes = (uint32_t)(total_sz - w_off_base);
    memcpy(blob, &hdr, sizeof hdr);

    Sm8750HtpOpDesc *ops = (Sm8750HtpOpDesc *)(blob + sizeof hdr);
    uint8_t *wbase = blob + w_off_base;
    uint32_t cur = 0u;

    /* Op 0: CONV3x3_S2 (3,224,224 -> 4,112,112), stride=2, pad=0, relu6=1.
     * With RGB=(255,0,255) -> normalized (+1.0, -1.0, +1.0):
     *   ch0: 1.0*R + 0.5  = 1.5
     *   ch1: -2.0*G + 0.5 = 2.5
     *   ch2: 2.0*B + 5.0  = 7.0 -> relu6 -> 6.0
     *   ch3: -1.0*R + 0.25 = -0.75 -> relu6 -> 0.0 */
    const uint32_t op0_w_off = cur;
    ops[0] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_CONV3X3_S2, 3u, 0u, 0u,
        3u, 224u, 224u, 4u, 112u, 112u,
        2u, 0u, 0u, 1u, cur, cur + 256u
    };
    write_u16(wbase + cur + ((0u * 3u + 0u) * 9u + 0u) * 2u, f32_to_fp16(1.0f));
    write_u16(wbase + cur + ((1u * 3u + 1u) * 9u + 0u) * 2u, f32_to_fp16(-2.0f));
    write_u16(wbase + cur + ((2u * 3u + 2u) * 9u + 0u) * 2u, f32_to_fp16(2.0f));
    write_u16(wbase + cur + ((3u * 3u + 0u) * 9u + 0u) * 2u, f32_to_fp16(-1.0f));
    write_u16(wbase + cur + 256u + 0u * 2u, f32_to_fp16(0.5f));
    write_u16(wbase + cur + 256u + 1u * 2u, f32_to_fp16(0.5f));
    write_u16(wbase + cur + 256u + 2u * 2u, f32_to_fp16(5.0f));
    write_u16(wbase + cur + 256u + 3u * 2u, f32_to_fp16(0.25f));
    cur += 512u;

    /* Op 1: DWCONV3x3 (4,112,112 -> 4,112,112), center tap=0.5, bias={0.5,0.5,0.5,1.0}, relu6=1
     * -> {1.25, 1.75, 3.5, 1.0}. */
    ops[1] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_DWCONV3X3, 0u, 0u, 1u,
        4u, 112u, 112u, 4u, 112u, 112u,
        1u, 1u, 1u, 1u, cur, cur + 256u
    };
    const float b1[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    for (uint32_t c = 0; c < 4u; ++c) {
        write_u16(wbase + cur + (c * 9u + 4u) * 2u, f32_to_fp16(0.5f));
        write_u16(wbase + cur + 256u + c * 2u, f32_to_fp16(b1[c]));
    }
    cur += 512u;

    /* Op 2: PWCONV1x1 (4 -> 4), identity + w[0,3]=0.5, bias={0,0.25,-0.5,0}, relu6=0
     * -> {1.75, 2.0, 3.0, 1.0}. */
    ops[2] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_PWCONV1X1, 1u, 0u, 2u,
        4u, 112u, 112u, 4u, 112u, 112u,
        1u, 0u, 0u, 0u, cur, cur + 256u
    };
    for (uint32_t c = 0; c < 4u; ++c)
        write_u16(wbase + cur + (c * 4u + c) * 2u, f32_to_fp16(1.0f));
    write_u16(wbase + cur + (0u * 4u + 3u) * 2u, f32_to_fp16(0.5f));
    write_u16(wbase + cur + 256u + 0u * 2u, f32_to_fp16(0.0f));
    write_u16(wbase + cur + 256u + 1u * 2u, f32_to_fp16(0.25f));
    write_u16(wbase + cur + 256u + 2u * 2u, f32_to_fp16(-0.5f));
    write_u16(wbase + cur + 256u + 3u * 2u, f32_to_fp16(0.0f));
    cur += 512u;

    /* Op 3: ADD slot 0 + slot 2 -> slot 1 => {3.25, 4.5, 9.0, 1.0}. */
    ops[3] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_ADD, 0u, 2u, 1u,
        4u, 112u, 112u, 4u, 112u, 112u,
        0u, 0u, 0u, 0u, 0u, 0u
    };

    /* Op 4: AVGPOOL slot 1 -> slot 0 => {3.25, 4.5, 9.0, 1.0}. */
    ops[4] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_AVGPOOL, 1u, 0u, 0u,
        4u, 112u, 112u, 4u, 1u, 1u,
        0u, 0u, 0u, 0u, 0u, 0u
    };

    /* Op 5: FC1x1 (4 -> 8):
     *   class 2: 0.5 * 9.0 + 1.0 = 5.5
     *   class 5: 1.0 * 3.25 + 1.0 * 9.0 + 0.25 = 12.5 (unique winner) */
    const uint32_t op5_w_off = cur;
    const uint32_t op5_b_off = cur + 1024u;
    ops[5] = (Sm8750HtpOpDesc){
        SM8750_HTP_OP_FC1X1, 0u, 0u, 2u,
        4u, 1u, 1u, num_classes, 1u, 1u,
        1u, 0u, 0u, 0u, op5_w_off, op5_b_off
    };
    write_u16(wbase + op5_w_off + (2u * 64u + 2u) * 2u, f32_to_fp16(0.5f));
    write_u16(wbase + op5_w_off + (0u * 64u + 5u) * 2u, f32_to_fp16(1.0f));
    write_u16(wbase + op5_w_off + (2u * 64u + 5u) * 2u, f32_to_fp16(1.0f));
    write_u16(wbase + op5_b_off + 2u * 2u, f32_to_fp16(1.0f));
    write_u16(wbase + op5_b_off + 5u * 2u, f32_to_fp16(0.25f));

    TestModel tm = {blob, total_sz, op0_w_off, op5_w_off, op5_b_off};
    return tm;
}

static void assert_invalid_blob(const uint8_t *blob, size_t size)
{
    Sm8750HtpModelHeader hdr;
    assert(sm8750_htp_model_validate(blob, size, &hdr) < 0);
    MobilenetRefModel m;
    assert(mobilenet_ref_init(&m, blob, size) < 0);
    assert(m.weights == NULL);
    for (uint32_t s = 0; s < 4u; ++s)
        assert(m.slots[s] == NULL);
}

static void test_valid_chain_unaligned_snapshot_and_subnormal(void)
{
    TestModel tm = build_valid_model();

    /* Copy into an intentionally unaligned buffer (offset +1) to verify UB-free decoding. */
    uint8_t *unaligned_backing = (uint8_t *)malloc(tm.size + 1u);
    assert(unaligned_backing != NULL);
    uint8_t *unaligned = unaligned_backing + 1u;
    memcpy(unaligned, tm.blob, tm.size);

    /* Inject smallest positive and negative FP16 subnormals (+/-2^-24) in unused FC biases. */
    Sm8750HtpModelHeader hdr;
    memcpy(&hdr, unaligned, sizeof hdr);
    write_u16(unaligned + hdr.weights_offset + tm.op5_b_off + 0u * 2u, 0x0001u);
    write_u16(unaligned + hdr.weights_offset + tm.op5_b_off + 1u * 2u, 0x8001u);

    MobilenetRefModel m;
    assert(mobilenet_ref_init(&m, unaligned, tm.size) == 0);

    /* Mutate header and descriptors in caller buffer after init: inference must use its snapshot. */
    memset(unaligned, 0xff, sizeof(Sm8750HtpModelHeader) + 6u * sizeof(Sm8750HtpOpDesc));

    uint8_t *rgb = (uint8_t *)malloc(224u * 224u * 3u);
    assert(rgb != NULL);
    for (size_t p = 0; p < 224u * 224u; ++p) {
        rgb[p * 3u + 0u] = 255u;
        rgb[p * 3u + 1u] = 0u;
        rgb[p * 3u + 2u] = 255u;
    }

    float logits[8] = {0};
    const int top1 = mobilenet_ref_infer(&m, rgb, logits);
    assert(top1 == 5);

    const float subnormal = ldexpf(1.0f, -24);
    const float expected[8] = {subnormal, -subnormal, 5.5f, 0.0f, 0.0f, 12.5f, 0.0f, 0.0f};
    assert(logits[0] == subnormal);
    assert(logits[1] == -subnormal);
    for (uint32_t c = 2u; c < 8u; ++c)
        assert(fabsf(logits[c] - expected[c]) < 1e-4f);

    float test_logits[8] = {0};
    memcpy(test_logits, logits, sizeof logits);
    test_logits[5] += 0.01f;
    double cos_sim = 0.0;
    float max_err = 0.0f;
    uint32_t rt1 = 0u, tt1 = 0u;
    assert(mobilenet_compare_logits(logits, test_logits, 8u, &cos_sim, &max_err, &rt1, &tt1) == 0);
    assert(rt1 == 5u && tt1 == 5u && cos_sim > 0.9999 && fabsf(max_err - 0.01f) < 1e-5f);

    /* Zero vectors return 0 with cosine 0.0. */
    const float zeros[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    cos_sim = 1.0;
    assert(mobilenet_compare_logits(zeros, zeros, 4u, &cos_sim, &max_err, &rt1, &tt1) == 0);
    assert(cos_sim == 0.0 && max_err == 0.0f && rt1 == 0u && tt1 == 0u);

    /* Comparator rejects empty, NULL, non-finite, and FLT_MAX-overflowing inputs without clobbering outputs. */
    cos_sim = 0.42;
    max_err = 1.25f;
    rt1 = 7u;
    tt1 = 6u;
    assert(mobilenet_compare_logits(NULL, zeros, 4u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    assert(mobilenet_compare_logits(zeros, NULL, 4u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    assert(mobilenet_compare_logits(zeros, zeros, 0u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    const float nan_vec[2] = {1.0f, NAN};
    const float inf_vec[2] = {1.0f, INFINITY};
    const float fin_vec[2] = {1.0f, 2.0f};
    assert(mobilenet_compare_logits(nan_vec, fin_vec, 2u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    assert(mobilenet_compare_logits(fin_vec, inf_vec, 2u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    const float huge_pos[1] = {3.0e38f};
    const float huge_neg[1] = {-3.0e38f};
    assert(mobilenet_compare_logits(huge_pos, huge_neg, 1u, &cos_sim, &max_err, &rt1, &tt1) < 0);
    assert(cos_sim == 0.42 && max_err == 1.25f && rt1 == 7u && tt1 == 6u);

    /* Null / destroyed model infer fails cleanly. */
    assert(mobilenet_ref_infer(NULL, rgb, logits) < 0);
    assert(mobilenet_ref_infer(&m, NULL, logits) < 0);
    assert(mobilenet_ref_infer(&m, rgb, NULL) < 0);
    mobilenet_ref_destroy(&m);
    assert(mobilenet_ref_infer(&m, rgb, logits) < 0);

    free(rgb);
    free(unaligned_backing);
    free(tm.blob);
}

static void test_header_and_bounds_negative_cases(void)
{
    TestModel base = build_valid_model();
    uint8_t *mut = (uint8_t *)malloc(base.size);
    assert(mut != NULL);

    /* Null / truncated / oversized header */
    assert_invalid_blob(NULL, base.size);
    assert_invalid_blob(base.blob, sizeof(Sm8750HtpModelHeader) - 1u);
    assert_invalid_blob(base.blob, (size_t)SM8750_HTP_MODEL_MAX_BYTES + 1u);

    /* Bad magic */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->magic ^= 1u;
    assert_invalid_blob(mut, base.size);

    /* Bad version */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->version = 2u;
    assert_invalid_blob(mut, base.size);

    /* Non-zero reserved fields */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->reserved[0] = 1u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->reserved[6] = 0xdeadbeefu;
    assert_invalid_blob(mut, base.size);

    /* Bad num_ops / num_classes */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_ops = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_ops = SM8750_HTP_MODEL_MAX_OPS + 1u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_classes = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_classes = SM8750_HTP_MODEL_MAX_CLASSES + 1u;
    assert_invalid_blob(mut, base.size);

    /* weights_offset / weights_bytes 128B alignment, overlap, truncation, overflow */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->weights_offset += 64u;
    ((Sm8750HtpModelHeader *)mut)->weights_bytes -= 64u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->weights_offset = (uint32_t)sizeof(Sm8750HtpModelHeader);
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    assert_invalid_blob(mut, base.size - 128u);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->weights_offset = 0xffffff80u;
    ((Sm8750HtpModelHeader *)mut)->weights_bytes = 0x100u;
    assert_invalid_blob(mut, base.size);

    /* Slot size checks: zero, non-128B-aligned, above cap, smaller than output tensor */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->slot_bytes[0] = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->slot_bytes[1] += 64u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->slot_bytes[2] = SM8750_HTP_MODEL_MAX_SLOT_BYTES + 128u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->slot_bytes[0] -= 128u;
    assert_invalid_blob(mut, base.size);

    free(mut);
    free(base.blob);
}

static void test_op_and_graph_negative_cases(void)
{
    TestModel base = build_valid_model();
    uint8_t *mut = (uint8_t *)malloc(base.size);
    assert(mut != NULL);

    /* Bad op kind */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].kind = 99u;
    assert_invalid_blob(mut, base.size);

    /* Out-of-range slots & stray in1_slot on non-ADD */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].in_slot = 4u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].out_slot = 3u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[3].in1_slot = 4u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].in1_slot = 1u;
    assert_invalid_blob(mut, base.size);

    /* Uninitialized predecessor slot */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].in_slot = 1u;
    assert_invalid_blob(mut, base.size);

    /* Illegal in-place overwrite (unary, ADD in0/in1, FC) */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].out_slot = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[3].out_slot = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[3].out_slot = 2u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[5].out_slot = 0u;
    assert_invalid_blob(mut, base.size);

    /* Truncated / unaligned / inverted / overflowing weight and bias offsets */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].weight_off += 64u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].bias_off =
        ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].weight_off;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].bias_off =
        ((Sm8750HtpModelHeader *)mut)->weights_bytes;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[5].weight_off = 0xffffff80u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[5].bias_off = 0xffffff80u;
    assert_invalid_blob(mut, base.size);

    /* Non-zero weight_off / bias_off / relu6 on ADD and AVGPOOL */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[3].weight_off = 128u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[4].relu6 = 1u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[5].relu6 = 1u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].relu6 = 2u;
    assert_invalid_blob(mut, base.size);

    /* Zero dimensions and multiplication overflow */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].oc = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    Sm8750HtpOpDesc *op0 = &((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0];
    op0->oc = 0x10000u;
    op0->oh = 0x10000u;
    op0->ow = 2u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[5].oc = 0xffffffe0u;
    assert_invalid_blob(mut, base.size);

    /* Geometry mismatches */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].oh = 113u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].stride = 1u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].stride = 3u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[0].pad_top = 2u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].oc = 8u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[1].pad_top = 0u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[2].oh = 56u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpOpDesc *)(mut + sizeof(Sm8750HtpModelHeader)))[4].oh = 2u;
    assert_invalid_blob(mut, base.size);

    /* Final op must be FC1X1 matching num_classes, and no earlier op may be FC1X1 */
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_ops = 5u;
    assert_invalid_blob(mut, base.size);
    memcpy(mut, base.blob, base.size);
    ((Sm8750HtpModelHeader *)mut)->num_classes = 7u;
    assert_invalid_blob(mut, base.size);

    /* Conv3x3 dimension helper edge cases */
    assert(sm8750_htp_model_check_conv3x3_dim(224u, 112u, 2u, 0u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(224u, 112u, 2u, 1u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 4u, 2u, 1u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 4u, 2u, 0u) < 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 3u, 2u, 0u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 7u, 1u, 1u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 7u, 1u, 0u) < 0);
    assert(sm8750_htp_model_check_conv3x3_dim(7u, 5u, 1u, 0u) == 0);
    assert(sm8750_htp_model_check_conv3x3_dim(1u, 1u, 1u, 0u) < 0);
    assert(sm8750_htp_model_check_conv3x3_dim(1u, 1u, 1u, 1u) == 0);

    free(mut);
    free(base.blob);
}

static void assert_infer_rejects_without_clobbering(MobilenetRefModel *m, const uint8_t *rgb)
{
    float logits[8];
    for (uint32_t c = 0; c < 8u; ++c) logits[c] = 123.5f + (float)c;
    assert(mobilenet_ref_infer(m, rgb, logits) < 0);
    for (uint32_t c = 0; c < 8u; ++c) assert(logits[c] == 123.5f + (float)c);
}

static void test_nonfinite_logits_rejected(void)
{
    uint8_t *rgb = (uint8_t *)calloc(224u * 224u * 3u, 1u);
    assert(rgb != NULL);
    for (size_t p = 0; p < 224u * 224u; ++p) rgb[p * 3u] = 255u;

    /* 1. NaN FP16 weight in FC1X1 */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op5_w_off + (0u * 64u + 5u) * 2u, 0x7e00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    /* 2. +Inf FP16 weight in FC1X1 */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op5_w_off + (0u * 64u + 5u) * 2u, 0x7c00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    /* 3. NaN FP16 bias in FC1X1 */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op5_b_off + 3u * 2u, 0x7e00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    /* 4. -Inf FP16 bias in FC1X1 */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op5_b_off + 3u * 2u, 0xfc00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    /* 5. NaN weight injected at Op 0 (relu6=1) propagates through the graph and is rejected */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op0_w_off, 0x7e00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    /* 6. +Inf weight injected at Op 0 (relu6=1) must not be clamped to 6.0 */
    {
        TestModel tm = build_valid_model();
        Sm8750HtpModelHeader hdr;
        memcpy(&hdr, tm.blob, sizeof hdr);
        write_u16(tm.blob + hdr.weights_offset + tm.op0_w_off, 0x7c00u);
        MobilenetRefModel m;
        assert(mobilenet_ref_init(&m, tm.blob, tm.size) == 0);
        assert_infer_rejects_without_clobbering(&m, rgb);
        mobilenet_ref_destroy(&m);
        free(tm.blob);
    }

    free(rgb);
}

int main(void)
{
    test_valid_chain_unaligned_snapshot_and_subnormal();
    test_header_and_bounds_negative_cases();
    test_op_and_graph_negative_cases();
    test_nonfinite_logits_rejected();
    printf("PASS mobilenet_ref host tests\n");
    return 0;
}
