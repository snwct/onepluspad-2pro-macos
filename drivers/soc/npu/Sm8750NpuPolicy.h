/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable Sm8750Npu user-client admission and selector policy.
 * Shared by Sm8750Npu.cpp and drivers/soc/npu/tests/npu_policy_host.cpp. */
#ifndef SM8750_NPU_POLICY_H
#define SM8750_NPU_POLICY_H
#include <stdint.h>
#include <Sm8750CdspContract.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int sm8750_npu_client_type_valid(uint32_t type)
{
    return type == SM8750_NPU_CLIENT_ACTIVE || type == SM8750_NPU_CLIENT_READONLY;
}

static inline int sm8750_npu_client_acquires_cdsp(uint32_t type)
{
    return type == SM8750_NPU_CLIENT_ACTIVE;
}

static inline int sm8750_npu_selector_allowed(uint32_t type, uint32_t selector)
{
    if (selector > SM8750_NPU_SEL_RECOVER) return 0;
    if (type == SM8750_NPU_CLIENT_ACTIVE) return 1;
    if (type == SM8750_NPU_CLIENT_READONLY)
        return selector == SM8750_NPU_SEL_STATUS;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif
