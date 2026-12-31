/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Public SM8750 CDSP on-demand lifecycle, FastRPC transport, and SMMU stage-1 DMA contract.
 * CDSP stays powered off until the first active client opens Sm8750Npu (type 0), and shuts
 * down immediately when the last active client closes. Read-only status clients (type 1)
 * inspect status without waking the DSP. */
#ifndef SM8750_CDSP_CONTRACT_H
#define SM8750_CDSP_CONTRACT_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SM8750_CDSP_STATUS_VERSION 3u
#define SM8750_CDSP_CHANNEL_NAME "fastrpcglink-apps-dsp"
#define SM8750_CDSP_MAX_DSP_ATTRS 256u
#define SM8750_CDSP_MAX_ARGS 16u
#define SM8750_CDSP_MAX_INLINE_BYTES 3072u
enum {
    SM8750_NPU_CLIENT_ACTIVE = 0u,      /* acquires CDSP on open, releases on close */
    SM8750_NPU_CLIENT_READONLY = 1u,    /* status only without waking CDSP on open */
};

/* Sm8750NpuUserClient externalMethod selectors. */
enum {
    SM8750_NPU_SEL_STATUS = 0u,
    SM8750_NPU_SEL_PROBE = 1u,
    SM8750_NPU_SEL_GET_DSP_INFO = 2u,
    SM8750_NPU_SEL_SESSION_INIT = 3u,
    SM8750_NPU_SEL_DMA_ALLOC = 4u,
    SM8750_NPU_SEL_DMA_FREE = 5u,
    SM8750_NPU_SEL_INVOKE = 6u,
    SM8750_NPU_SEL_SESSION_RELEASE = 7u,
    SM8750_NPU_SEL_RECOVER = 8u,
};

typedef struct {
    uint32_t version;
    int32_t stage;              /* 0 off/idle, positive bring-up/running stage, negative failure */
    int32_t error;
    uint32_t running;           /* 1 while CDSP firmware + GLINK + SMMU are live */
    uint32_t suspended;         /* 1 during system sleep (kOff) */
    uint32_t faulted;           /* 1 after SMP2P fatal until recovery completes */
    uint32_t generation;        /* incremented on every start/stop/fatal boundary */
    uint32_t start_count;
    uint32_t stop_count;
    uint32_t active_clients;
    uint32_t slave_bits;
    uint32_t glink_up;
    uint32_t glink_version;
    uint32_t rx_messages;
    uint32_t tx_messages;
    uint32_t ready_ms;
    uint32_t cdsp_kib;
    uint32_t fatal_count;
    uint32_t smmu_bank;
    uint32_t iova_base;
    uint32_t iova_bytes;
    uint32_t active_sessions;
    uint32_t dma_buffers;
    uint32_t pending_descriptors;  /* failed TLB sync, retained until confirmed stop */
    uint32_t inflight_invokes;
    uint32_t orphaned_invokes;
    uint32_t late_responses;
    uint64_t cdsp_span;
    char text[96];
} Sm8750CdspStatus;

typedef struct {
    int32_t remote_retval;
    uint32_t count;
    uint32_t attrs[SM8750_CDSP_MAX_DSP_ATTRS];
} Sm8750CdspDspInfo;

typedef struct {
    int32_t remote_retval;
    uint32_t client_id;
} Sm8750CdspSessionInitResp;

typedef struct {
    uint32_t bytes;
} Sm8750CdspDmaAllocReq;

typedef struct {
    uint32_t buf_id;
    uint32_t size;
    uint64_t iova;
    uint64_t bus_addr;
    uint64_t user_va;           /* mapped in the allocating task until free or close */
} Sm8750CdspDmaAllocResp;

typedef struct {
    uint32_t buf_id;
} Sm8750CdspDmaFreeReq;

/* Query the DSP capabilities into a caller-owned DMA buffer. */
typedef struct {
    uint32_t buf_id;
} Sm8750CdspInvokeReq;

typedef struct {
    int32_t remote_retval;
} Sm8750CdspInvokeResp;

/* On-demand lifecycle, sleep, and crash recovery. */
int sm8750_cdsp_acquire(void);
void sm8750_cdsp_release(void);
int sm8750_cdsp_suspend(void);
void sm8750_cdsp_resume(void);
int sm8750_cdsp_recover(void);

void sm8750_cdsp_status(Sm8750CdspStatus *out);
int sm8750_cdsp_invoke_attach(int32_t *remote_retval);
int sm8750_cdsp_get_dsp_info(Sm8750CdspDspInfo *out);

int sm8750_cdsp_session_open(uint32_t *session_id);
void sm8750_cdsp_session_close(uint32_t session_id);
int sm8750_cdsp_session_init(uint32_t session_id, Sm8750CdspSessionInitResp *resp);
int sm8750_cdsp_session_release(uint32_t session_id, int32_t *remote_retval);
int sm8750_cdsp_dma_alloc(uint32_t session_id, uint32_t bytes, Sm8750CdspDmaAllocResp *resp);
int sm8750_cdsp_dma_free(uint32_t session_id, uint32_t buf_id);
void *sm8750_cdsp_dma_retain_descriptor(uint32_t session_id, uint32_t buf_id);
int sm8750_cdsp_session_invoke(uint32_t session_id, const Sm8750CdspInvokeReq *req, Sm8750CdspInvokeResp *resp);

#ifdef __cplusplus
}
#endif
#endif
