/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Public CDSP FastRPC transport and DMA contract. The CDSP owner serializes
 * GLINK callbacks on its own thread and isolates DMA through an apps SMMU
 * stage-1 context bank for compute-cb@2. */
#ifndef SM8750_CDSP_CONTRACT_H
#define SM8750_CDSP_CONTRACT_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SM8750_CDSP_STATUS_VERSION 2u
#define SM8750_CDSP_CHANNEL_NAME "fastrpcglink-apps-dsp"
#define SM8750_CDSP_MAX_DSP_ATTRS 256u
#define SM8750_CDSP_MAX_ARGS 16u
#define SM8750_CDSP_MAX_INLINE_BYTES 3072u

enum {
    SM8750_CDSP_SESSION_ROOT_PD = 0u,
    SM8750_CDSP_SESSION_USER_PD = 1u,
};

enum {
    SM8750_CDSP_ARG_INLINE = 0u,
    SM8750_CDSP_ARG_DMA_BUF = 1u,
    SM8750_CDSP_ARG_DMA_HANDLE = 2u,
};

enum {
    SM8750_CDSP_MMAP_ADD_PAGES = 0u,
    SM8750_CDSP_MMAP_MUNMAP = 1u,
    SM8750_CDSP_MMAP_MEM_MAP = 2u,
    SM8750_CDSP_MMAP_MEM_UNMAP = 3u,
};

/* ErhaiNpuUserClient externalMethod selectors. */
enum {
    ERHAI_NPU_SEL_STATUS = 0u,
    ERHAI_NPU_SEL_PROBE = 1u,
    ERHAI_NPU_SEL_GET_DSP_INFO = 2u,
    ERHAI_NPU_SEL_SESSION_INIT = 3u,
    ERHAI_NPU_SEL_DMA_ALLOC = 4u,
    ERHAI_NPU_SEL_DMA_FREE = 5u,
    ERHAI_NPU_SEL_INVOKE = 6u,
    ERHAI_NPU_SEL_MMAP = 7u,
    ERHAI_NPU_SEL_SESSION_RELEASE = 8u,
};

typedef struct Sm8750CdspChannel Sm8750CdspChannel;
typedef struct {
    void (*state)(void *context, int up);
    void (*receive)(void *context, const uint8_t *data, uint32_t length);
} Sm8750CdspClient;

typedef struct {
    uint32_t version;
    int32_t stage;              /* 0 before start, positive bring-up stage, negative failure */
    int32_t error;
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
    uint64_t cdsp_span;
    char text[96];
} Sm8750CdspStatus;

typedef struct {
    int32_t remote_retval;
    uint32_t count;
    uint32_t attrs[SM8750_CDSP_MAX_DSP_ATTRS];
} Sm8750CdspDspInfo;

typedef struct {
    uint32_t mode;              /* SM8750_CDSP_SESSION_* */
    uint32_t file_buf_id;       /* optional DMA buf id containing shell ELF */
    uint32_t file_len;
    uint32_t attrs;             /* FASTRPC_MODE_* flags (e.g. 0x8 unsigned PD) */
    uint32_t sig_len;
    uint32_t reserved;
    char name[64];
} Sm8750CdspSessionInitReq;

typedef struct {
    int32_t remote_retval;
    uint32_t client_id;
} Sm8750CdspSessionInitResp;

typedef struct {
    uint32_t bytes;
    uint32_t flags;
} Sm8750CdspDmaAllocReq;

typedef struct {
    uint32_t buf_id;            /* also the clientMemoryForType selector */
    uint32_t size;
    uint64_t iova;
    uint64_t bus_addr;
} Sm8750CdspDmaAllocResp;

typedef struct {
    uint32_t buf_id;
} Sm8750CdspDmaFreeReq;

typedef struct {
    uint32_t op;                /* SM8750_CDSP_MMAP_* */
    uint32_t buf_id;
    uint32_t flags;
    uint32_t offset;
    uint64_t vaddr;
    uint64_t size;
} Sm8750CdspMmapReq;

typedef struct {
    int32_t remote_retval;
    uint32_t reserved;
    uint64_t vaddr_out;
} Sm8750CdspMmapResp;

typedef struct {
    uint32_t kind;              /* SM8750_CDSP_ARG_* */
    uint32_t buf_id;            /* DMA buf id when kind != INLINE */
    uint32_t offset;            /* offset into inline data[] or DMA buffer */
    uint32_t length;
} Sm8750CdspInvokeArgDesc;

typedef struct {
    uint32_t handle;
    uint32_t sc;
    uint32_t arg_count;
    uint32_t inline_bytes;
    Sm8750CdspInvokeArgDesc args[SM8750_CDSP_MAX_ARGS];
    uint8_t data[SM8750_CDSP_MAX_INLINE_BYTES];
} Sm8750CdspInvokeReq;

typedef struct {
    int32_t remote_retval;
    uint32_t inline_bytes;
    uint32_t out_offsets[SM8750_CDSP_MAX_ARGS];
    uint32_t out_lengths[SM8750_CDSP_MAX_ARGS];
    uint8_t data[SM8750_CDSP_MAX_INLINE_BYTES];
} Sm8750CdspInvokeResp;

void sm8750_cdsp_status(Sm8750CdspStatus *out);
int sm8750_cdsp_invoke_attach(int32_t *remote_retval);
int sm8750_cdsp_get_dsp_info(Sm8750CdspDspInfo *out);

int sm8750_cdsp_session_open(uint32_t *session_id);
void sm8750_cdsp_session_close(uint32_t session_id);
int sm8750_cdsp_session_init(uint32_t session_id, const Sm8750CdspSessionInitReq *req, Sm8750CdspSessionInitResp *resp);
int sm8750_cdsp_session_release(uint32_t session_id, int32_t *remote_retval);
int sm8750_cdsp_dma_alloc(uint32_t session_id, uint32_t bytes, Sm8750CdspDmaAllocResp *resp);
int sm8750_cdsp_dma_free(uint32_t session_id, uint32_t buf_id);
void *sm8750_cdsp_dma_retain_descriptor(uint32_t session_id, uint32_t buf_id);
int sm8750_cdsp_session_mmap(uint32_t session_id, const Sm8750CdspMmapReq *req, Sm8750CdspMmapResp *resp);
int sm8750_cdsp_session_invoke(uint32_t session_id, const Sm8750CdspInvokeReq *req, Sm8750CdspInvokeResp *resp);

#ifdef __cplusplus
}
#endif
#endif
