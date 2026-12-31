// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for Sm8750NpuPolicy.h client admission, on-demand acquisition rules, and selector gating.
#include "Sm8750NpuPolicy.h"
#include <cassert>
#include <cstdio>

int main()
{
    assert(sizeof(Sm8750CdspStatus) <= 4096u);
    assert(sizeof(Sm8750CdspDspInfo) <= 4096u);
    assert(sizeof(Sm8750CdspInvokeReq) <= 4096u);
    assert(sizeof(Sm8750CdspInvokeResp) <= 4096u);

    assert(sm8750_npu_client_type_valid(SM8750_NPU_CLIENT_ACTIVE));
    assert(sm8750_npu_client_type_valid(SM8750_NPU_CLIENT_READONLY));
    assert(!sm8750_npu_client_type_valid(2u));
    assert(!sm8750_npu_client_type_valid(0xffffffffu));

    assert(sm8750_npu_client_acquires_cdsp(SM8750_NPU_CLIENT_ACTIVE));
    assert(!sm8750_npu_client_acquires_cdsp(SM8750_NPU_CLIENT_READONLY));

    // Read-only clients may only inspect status without waking an idle CDSP on open,
    // and are refused all active FastRPC / DMA selectors.
    assert(sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_STATUS));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_RECOVER));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_PROBE));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_GET_DSP_INFO));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_DMA_ALLOC));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_INVOKE));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_READONLY, SM8750_NPU_SEL_RECOVER + 1u));

    // Active clients are allowed every valid selector up through RECOVER.
    for (uint32_t s = 0; s <= SM8750_NPU_SEL_RECOVER; ++s)
        assert(sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_ACTIVE, s));
    assert(!sm8750_npu_selector_allowed(SM8750_NPU_CLIENT_ACTIVE, SM8750_NPU_SEL_RECOVER + 1u));

    std::printf("PASS Sm8750Npu policy host tests\n");
    return 0;
}
