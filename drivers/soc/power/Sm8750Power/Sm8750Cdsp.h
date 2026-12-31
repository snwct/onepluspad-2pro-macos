/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Internal interface between ErhaiAdsp (IPCC dispatcher) and the SM8750 CDSP owner. */
#ifndef SM8750_CDSP_H
#define SM8750_CDSP_H
#include <stdint.h>
#include "Sm8750CdspContract.h"

#ifdef __cplusplus
extern "C" {
#endif

void sm8750_cdsp_ipcc_irq(uint32_t id);

#ifdef __cplusplus
}
#endif
#endif
