/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared host <-> Hexagon HTP constrained model binary format and validator. */
#ifndef SM8750_HTP_MODEL_H
#define SM8750_HTP_MODEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SM8750_HTP_MODEL_MAGIC 0x32564E4Du /* "MNV2" */
#define SM8750_HTP_MODEL_VERSION 1u
/* Parser budgets, not hardware limits. Bound the descriptor snapshot to
 * 16 KiB, the file to 256 MiB and each expanded FP32 scratch slot to 64 MiB. */
#define SM8750_HTP_MODEL_MAX_BYTES (256u * 1024u * 1024u)
#define SM8750_HTP_MODEL_MAX_OPS 256u
#define SM8750_HTP_MODEL_MAX_CLASSES 10000u
#define SM8750_HTP_MODEL_NUM_SLOTS 3u
#define SM8750_HTP_MODEL_INPUT_SLOT 3u
#define SM8750_HTP_MODEL_INPUT_C 3u
#define SM8750_HTP_MODEL_INPUT_H 224u
#define SM8750_HTP_MODEL_INPUT_W 224u
#define SM8750_HTP_MODEL_MAX_SLOT_BYTES (32u * 1024u * 1024u)

/* MNV2 v1 is little-endian. Slot capacities describe FP16 storage, with
 * each CHW plane (the channel vector for global pooling) padded to 64 lanes.
 * Weight and bias offsets count bytes from the 128-byte aligned weight area.
 * Bias vectors and each input-major FC row also occupy whole 64-lane blocks. */
enum {
    SM8750_HTP_OP_CONV3X3_S2 = 1u,
    SM8750_HTP_OP_DWCONV3X3 = 2u,
    SM8750_HTP_OP_PWCONV1X1 = 3u,
    SM8750_HTP_OP_ADD = 4u,
    SM8750_HTP_OP_AVGPOOL = 5u,
    SM8750_HTP_OP_FC1X1 = 6u,
};

typedef struct {
    uint32_t magic;            /* SM8750_HTP_MODEL_MAGIC */
    uint32_t version;          /* SM8750_HTP_MODEL_VERSION */
    uint32_t num_ops;
    uint32_t num_classes;
    uint32_t slot_bytes[SM8750_HTP_MODEL_NUM_SLOTS];
    uint32_t weights_offset;
    uint32_t weights_bytes;
    uint32_t reserved[7];
} Sm8750HtpModelHeader;

typedef struct {
    uint32_t kind;
    uint32_t in_slot;
    uint32_t in1_slot;
    uint32_t out_slot;
    uint32_t ic;
    uint32_t ih;
    uint32_t iw;
    uint32_t oc;
    uint32_t oh;
    uint32_t ow;
    uint32_t stride;
    uint32_t pad_top;
    uint32_t pad_left;
    uint32_t relu6;
    uint32_t weight_off;
    uint32_t bias_off;
} Sm8750HtpOpDesc;

#ifdef __cplusplus
static_assert(sizeof(Sm8750HtpModelHeader) == 64u, "Sm8750HtpModelHeader size must be 64 bytes");
static_assert(alignof(Sm8750HtpModelHeader) == 4u, "Sm8750HtpModelHeader align must be 4 bytes");
static_assert(sizeof(Sm8750HtpOpDesc) == 64u, "Sm8750HtpOpDesc size must be 64 bytes");
static_assert(alignof(Sm8750HtpOpDesc) == 4u, "Sm8750HtpOpDesc align must be 4 bytes");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(Sm8750HtpModelHeader) == 64u, "Sm8750HtpModelHeader size must be 64 bytes");
_Static_assert(_Alignof(Sm8750HtpModelHeader) == 4u, "Sm8750HtpModelHeader align must be 4 bytes");
_Static_assert(sizeof(Sm8750HtpOpDesc) == 64u, "Sm8750HtpOpDesc size must be 64 bytes");
_Static_assert(_Alignof(Sm8750HtpOpDesc) == 4u, "Sm8750HtpOpDesc align must be 4 bytes");
#endif

static inline int sm8750_htp_model_check_conv3x3_dim(uint32_t in, uint32_t out,
                                                     uint32_t stride, uint32_t pad)
{
    /* Input sizes come from the 224x224 image and can only shrink. SAME
     * splits one extra cell either way, but two cells require one on each side. */
    if (pad > 1u || (stride != 1u && stride != 2u)) return -1;
    if (!pad && in >= 3u && out == (in - 3u) / stride + 1u) return 0;
    if (out != (in + stride - 1u) / stride) return -1;
    return (pad == 1u || (stride == 2u && !(in & 1u))) ? 0 : -1;
}

static inline uint32_t sm8750_htp_model_padded(uint32_t n)
{
    /* Only used for validated channel counts and image planes. */
    return (n + 63u) & ~63u;
}

/* The caller keeps blob stable during decoding. If supplied, ops has room
 * for MAX_OPS descriptors. Use either output only after successful validation. */
static inline int sm8750_htp_model_decode(const uint8_t *blob, size_t blob_bytes,
                                          Sm8750HtpModelHeader *hdr_out, Sm8750HtpOpDesc *ops)
{
    Sm8750HtpModelHeader hdr;
    if (!blob || blob_bytes < sizeof hdr || blob_bytes > SM8750_HTP_MODEL_MAX_BYTES)
        return -1;
    __builtin_memcpy(&hdr, blob, sizeof hdr);
    if (hdr.magic != SM8750_HTP_MODEL_MAGIC || hdr.version != SM8750_HTP_MODEL_VERSION ||
        !hdr.num_ops || hdr.num_ops > SM8750_HTP_MODEL_MAX_OPS ||
        !hdr.num_classes || hdr.num_classes > SM8750_HTP_MODEL_MAX_CLASSES)
        return -1;
    for (size_t i = 0; i < sizeof hdr.reserved / sizeof hdr.reserved[0]; ++i)
        if (hdr.reserved[i]) return -1;
    const size_t ops_end = sizeof hdr + hdr.num_ops * sizeof(Sm8750HtpOpDesc);
    if ((hdr.weights_offset | hdr.weights_bytes) & 127u ||
        hdr.weights_offset < ops_end || hdr.weights_offset > blob_bytes ||
        hdr.weights_bytes != blob_bytes - hdr.weights_offset)
        return -1;
    for (uint32_t i = 0; i < SM8750_HTP_MODEL_NUM_SLOTS; ++i)
        if (!hdr.slot_bytes[i] || hdr.slot_bytes[i] > SM8750_HTP_MODEL_MAX_SLOT_BYTES ||
            (hdr.slot_bytes[i] & 127u)) return -1;

    /* A zero channel count means the slot has no producer. Only slot 3
     * exists at entry. Record the latest shape after validating each write. */
    struct Shape { uint32_t c, h, w; };
    struct Shape slots[] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0},
        {SM8750_HTP_MODEL_INPUT_C, SM8750_HTP_MODEL_INPUT_H, SM8750_HTP_MODEL_INPUT_W}};
    for (uint32_t i = 0; i < hdr.num_ops; ++i) {
        Sm8750HtpOpDesc op;
        __builtin_memcpy(&op, blob + sizeof hdr + i * sizeof op, sizeof op);
        if (op.out_slot >= SM8750_HTP_MODEL_NUM_SLOTS || op.in_slot > SM8750_HTP_MODEL_INPUT_SLOT ||
            op.out_slot == op.in_slot || !op.ic || !op.oc || !op.oh || !op.ow || op.relu6 > 1u)
            return -1;
        const struct Shape in = slots[op.in_slot];
        if (op.ic != in.c || op.ih != in.h || op.iw != in.w) return -1;
        if (op.kind == SM8750_HTP_OP_ADD) {
            if (op.in1_slot > SM8750_HTP_MODEL_INPUT_SLOT || op.out_slot == op.in1_slot)
                return -1;
            const struct Shape other = slots[op.in1_slot];
            if (op.ic != other.c || op.ih != other.h || op.iw != other.w) return -1;
        } else if (op.in1_slot) return -1;

        /* Bound every factor before multiplying. Spatial dimensions never
         * grow. Channels are bounded by the largest FP16 slot, so even
         * 9 * ic * oc fits uint64_t on a 32-bit target. */
        if (op.oh > op.ih || op.ow > op.iw || op.oc > hdr.slot_bytes[op.out_slot] / 2u)
            return -1;
        const uint32_t padded_c = sm8750_htp_model_padded(op.oc);
        const uint32_t plane = sm8750_htp_model_padded(op.oh * op.ow);
        const uint64_t elems = op.kind == SM8750_HTP_OP_AVGPOOL ? padded_c : (uint64_t)op.oc * plane;
        if (elems > hdr.slot_bytes[op.out_slot] / 2u) return -1;

        uint64_t weights = 0;
        if ((op.kind == SM8750_HTP_OP_FC1X1) != (i + 1u == hdr.num_ops)) return -1;
        switch (op.kind) {
        case SM8750_HTP_OP_CONV3X3_S2:
        case SM8750_HTP_OP_DWCONV3X3:
            if (sm8750_htp_model_check_conv3x3_dim(op.ih, op.oh, op.stride, op.pad_top) ||
                sm8750_htp_model_check_conv3x3_dim(op.iw, op.ow, op.stride, op.pad_left))
                return -1;
            if (op.kind == SM8750_HTP_OP_CONV3X3_S2) {
                if (op.stride != 2u) return -1;
                weights = (uint64_t)op.oc * op.ic * 9u;
            } else {
                if (op.ic != op.oc) return -1;
                weights = (uint64_t)op.oc * 9u;
            }
            break;
        case SM8750_HTP_OP_PWCONV1X1:
        case SM8750_HTP_OP_FC1X1:
            if (op.stride != 1u || op.pad_top || op.pad_left || op.oh != op.ih || op.ow != op.iw)
                return -1;
            if (op.kind == SM8750_HTP_OP_FC1X1) {
                if (op.ih != 1u || op.iw != 1u || op.oc != hdr.num_classes || op.relu6)
                    return -1;
                weights = (uint64_t)op.ic * padded_c;
            } else {
                weights = (uint64_t)op.ic * op.oc;
            }
            break;
        case SM8750_HTP_OP_ADD:
        case SM8750_HTP_OP_AVGPOOL:
            if (op.ic != op.oc || op.stride || op.pad_top || op.pad_left || op.relu6 ||
                op.weight_off || op.bias_off) return -1;
            if (op.kind == SM8750_HTP_OP_ADD) {
                if (op.oh != op.ih || op.ow != op.iw) return -1;
            } else if (op.oh != 1u || op.ow != 1u) return -1;
            break;
        default:
            return -1;
        }
        if (weights) {
            /* v1 packs the padded bias after the weights. Compare in 64
             * bits before any pointer arithmetic, including on Hexagon. */
            if ((op.weight_off | op.bias_off) & 127u ||
                op.weight_off + weights * 2u > op.bias_off ||
                (uint64_t)op.bias_off + padded_c * 2u > hdr.weights_bytes)
                return -1;
        }
        slots[op.out_slot].c = op.oc;
        slots[op.out_slot].h = op.oh;
        slots[op.out_slot].w = op.ow;
        if (ops) ops[i] = op;
    }
    if (hdr_out) *hdr_out = hdr;
    return 0;
}

static inline int sm8750_htp_model_validate(const uint8_t *blob, size_t blob_bytes,
                                            Sm8750HtpModelHeader *hdr_out)
{
    return sm8750_htp_model_decode(blob, blob_bytes, hdr_out, NULL);
}

#ifdef __cplusplus
}
#endif

#endif
