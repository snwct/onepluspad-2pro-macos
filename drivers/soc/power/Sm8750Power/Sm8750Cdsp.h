/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The SM8750 compute DSP (CDSP) owner. The implementation lives beside the ADSP
 * owner because both remotes share the SMEM/IPCC/SCM helpers, but their PAS,
 * protection domain, SMP2P partition and GLINK edge are independent. */
#ifndef SM8750_CDSP_H
#define SM8750_CDSP_H
#include <stdint.h>
#include "Sm8750CdspContract.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the CDSP once. The call only schedules the bring-up and returns. */
void sm8750_cdsp_start(void);
void sm8750_cdsp_ipcc_irq(uint32_t id);
void sm8750_cdsp_status(Sm8750CdspStatus *out);

Sm8750CdspChannel *sm8750_cdsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                       int initiator, const Sm8750CdspClient *client, void *context);
int sm8750_cdsp_send(Sm8750CdspChannel *channel, const void *data, uint32_t length);

#ifdef __cplusplus
}
#endif
#endif
