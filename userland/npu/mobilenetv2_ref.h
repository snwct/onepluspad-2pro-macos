/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable C11 FP32 CPU reference for MobileNetV2 binary models. */
#ifndef SM8750_MOBILENETV2_REF_H
#define SM8750_MOBILENETV2_REF_H

#include <stddef.h>
#include <stdint.h>
#include "hexagon/sm8750_htp_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    Sm8750HtpModelHeader hdr;
    Sm8750HtpOpDesc ops[SM8750_HTP_MODEL_MAX_OPS];
    const uint8_t *weights;
    float *slots[4];       /* 0..2 activation slots, 3 = input 3x224x224 */
} MobilenetRefModel;

/* Initialize a fresh model. Keep its borrowed weight storage alive and
 * immutable through destroy. Do not share scratch slots across threads. */
int mobilenet_ref_init(MobilenetRefModel *m, const uint8_t *blob, size_t blob_bytes);
void mobilenet_ref_destroy(MobilenetRefModel *m);

/* Runs one 224x224 RGB uint8 image through the fused MobileNetV2 graph on CPU.
 * Writes hdr.num_classes FP32 logits to `logits_out` and returns top-1 class index (<0 on error). */
int mobilenet_ref_infer(MobilenetRefModel *m, const uint8_t *rgb224, float *logits_out);

/* Returns -1 without publishing metrics for empty or non-finite vectors. */
int mobilenet_compare_logits(const float *ref, const float *test, uint32_t n,
                              double *cosine_out, float *max_abs_err_out,
                              uint32_t *ref_top1_out, uint32_t *test_top1_out);

#ifdef __cplusplus
}
#endif

#endif
