// SPDX-License-Identifier: MIT
// Host ASan+UBSan test for Turnip 0054 compact variable-length submit payload and dsb oshst barrier.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <vector>

#include "NativeAdrenoABI.h"

using kern_return_t = int;
using VkResult = int;
static constexpr kern_return_t KERN_SUCCESS = 0;
static constexpr kern_return_t kIOReturnBadArgument = 1;
static constexpr kern_return_t kIOReturnBusy = 2;
static constexpr VkResult VK_SUCCESS = 0;
static constexpr VkResult VK_ERROR_DEVICE_LOST = -4;

struct vk_device {
    bool lost = false;
};
struct tu_device {
    vk_device vk{};
};
struct tu_queue {
    tu_device *device = nullptr;
};

static struct {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    uint32_t inflight[8]{};
    unsigned inflight_count = 0;
} dw;

static struct {
    uint32_t last_method = 0;
    size_t last_in_size = 0;
    size_t last_out_size = 0;
    std::vector<uint8_t> captured_in;
    uint64_t next_fence = 10;
    bool inject_busy_once = false;
    unsigned dw_calls = 0;
    unsigned wait_calls = 0;
} mock_call;

static VkResult vk_device_set_lost(vk_device *dev, const char *, ...)
{
    dev->lost = true;
    return VK_ERROR_DEVICE_LOST;
}

static kern_return_t dw_call(uint32_t method, const void *in, size_t in_size, void *out, size_t out_size)
{
    ++mock_call.dw_calls;
    mock_call.last_method = method;
    mock_call.last_in_size = in_size;
    mock_call.last_out_size = out_size;
    mock_call.captured_in.assign(static_cast<const uint8_t *>(in),
                                 static_cast<const uint8_t *>(in) + in_size);
    if (mock_call.inject_busy_once) {
        mock_call.inject_busy_once = false;
        return kIOReturnBusy;
    }
    auto *rep = static_cast<NativeAdrenoAbiSubmitReply *>(out);
    rep->fence = mock_call.next_fence++;
    return KERN_SUCCESS;
}

static VkResult dw_wait_fence_locked_free(struct tu_device *, uint32_t, uint64_t)
{
    ++mock_call.wait_calls;
    return VK_SUCCESS;
}

#include "darwin_submit_chunk.inc"

static unsigned virtgpu_submit_calls = 0;
static kern_return_t dwv_submit(const NativeAdrenoAbiSubmit *req, NativeAdrenoAbiSubmitReply *reply)
{
    if (!req->buffer_count || req->buffer_count > NativeAdrenoAbiMaxBuffers)
        return kIOReturnBadArgument;
    ++virtgpu_submit_calls;
    reply->fence = 77;
    return KERN_SUCCESS;
}

static kern_return_t test_virtgpu_submit_dispatch(const void *in, size_t in_size, void *out, size_t out_size)
{
    kern_return_t kr = kIOReturnBadArgument;
    switch (uint32_t(NativeAdrenoMethodSubmit)) {
#include "virtgpu_submit_case.inc"
    default:
        break;
    }
    return kr;
}

int main()
{
    tu_device dev{};
    tu_queue q{&dev};

    // 1. Single-IB submit sends exact 56 bytes (header 32 B + 1 * 24 B) with all header fields zeroed.
    {
        NativeAdrenoAbiSubmitBuffer ib{0x1111, 0x800000, 128};
        uint32_t fence = 0;
        mock_call = {};
        assert(darwin_submit_chunk(&q, &ib, 1, &fence) == VK_SUCCESS);
        assert(fence == 10);
        assert(mock_call.last_method == NativeAdrenoMethodSubmit);
        assert(mock_call.last_in_size == 56);
        assert(mock_call.last_out_size == sizeof(NativeAdrenoAbiSubmitReply));
        assert(mock_call.captured_in.size() == 56);
        uint32_t cnt = 0, rsv = 99;
        uint64_t qid = 99, wf = 99, wt = 99;
        std::memcpy(&cnt, mock_call.captured_in.data() + 0, 4);
        std::memcpy(&rsv, mock_call.captured_in.data() + 4, 4);
        std::memcpy(&qid, mock_call.captured_in.data() + 8, 8);
        std::memcpy(&wf, mock_call.captured_in.data() + 16, 8);
        std::memcpy(&wt, mock_call.captured_in.data() + 24, 8);
        assert(cnt == 1 && rsv == 0 && qid == 0 && wf == 0 && wt == 0);
        NativeAdrenoAbiSubmitBuffer got{};
        std::memcpy(&got, mock_call.captured_in.data() + 32, sizeof(got));
        assert(got.handle == ib.handle && got.iova == ib.iova && got.bytes == ib.bytes);
    }

    // 2. 4-IB submit sends exact 128 bytes.
    {
        NativeAdrenoAbiSubmitBuffer ibs[4] = {
            {1, 0x1000, 16}, {2, 0x2000, 32}, {3, 0x3000, 48}, {4, 0x4000, 64}
        };
        uint32_t fence = 0;
        mock_call = {};
        assert(darwin_submit_chunk(&q, ibs, 4, &fence) == VK_SUCCESS);
        assert(mock_call.last_in_size == 128);
        for (unsigned i = 0; i < 4; ++i) {
            NativeAdrenoAbiSubmitBuffer got{};
            std::memcpy(&got, mock_call.captured_in.data() + 32 + i * 24, sizeof(got));
            assert(got.handle == ibs[i].handle && got.iova == ibs[i].iova && got.bytes == ibs[i].bytes);
        }
    }

    // 3. Full 128-IB submit sends exact 3,104 bytes.
    {
        NativeAdrenoAbiSubmitBuffer ibs[NativeAdrenoAbiMaxBuffers]{};
        for (unsigned i = 0; i < NativeAdrenoAbiMaxBuffers; ++i)
            ibs[i] = {i + 1u, 0x10000ull + i * 64ull, 64};
        uint32_t fence = 0;
        mock_call = {};
        assert(darwin_submit_chunk(&q, ibs, NativeAdrenoAbiMaxBuffers, &fence) == VK_SUCCESS);
        assert(mock_call.last_in_size == sizeof(NativeAdrenoAbiSubmit));
    }

    // 4. Busy retry preserves exact compact size.
    {
        NativeAdrenoAbiSubmitBuffer ib{7, 0x9000, 32};
        uint32_t fence = 0;
        mock_call = {};
        mock_call.inject_busy_once = true;
        dw.inflight[0] = 5;
        dw.inflight_count = 1;
        assert(darwin_submit_chunk(&q, &ib, 1, &fence) == VK_SUCCESS);
        assert(mock_call.dw_calls == 2 && mock_call.wait_calls == 1 && mock_call.last_in_size == 56);
        dw.inflight_count = 0;
    }

    // 5. Out-of-range count (0 or 129) refused before dw_call.
    {
        NativeAdrenoAbiSubmitBuffer ib{1, 0x1000, 4};
        uint32_t fence = 0;
        mock_call = {};
        assert(darwin_submit_chunk(&q, &ib, 0, &fence) == VK_ERROR_DEVICE_LOST && mock_call.dw_calls == 0);
        assert(darwin_submit_chunk(&q, &ib, NativeAdrenoAbiMaxBuffers + 1, &fence) == VK_ERROR_DEVICE_LOST &&
               mock_call.dw_calls == 0);
    }

    // 6. VirtGPU fallback submit dispatch accepts compact (56 B) and legacy (3,104 B), rejects bad sizes.
    {
        NativeAdrenoAbiSubmit full{};
        full.buffer_count = 1;
        full.buffers[0] = {1, 0x1000, 64};
        NativeAdrenoAbiSubmitReply rep{};
        std::vector<uint8_t> compact(56, 0);
        std::memcpy(compact.data(), &full, 56);

        virtgpu_submit_calls = 0;
        assert(test_virtgpu_submit_dispatch(compact.data(), 56, &rep, sizeof(rep)) == KERN_SUCCESS);
        assert(virtgpu_submit_calls == 1 && rep.fence == 77);
        assert(test_virtgpu_submit_dispatch(&full, sizeof(full), &rep, sizeof(rep)) == KERN_SUCCESS);
        assert(virtgpu_submit_calls == 2);
        // Truncated (31 B, 55 B), zero count, overflow count (129), oversized (3,105 B)
        assert(test_virtgpu_submit_dispatch(compact.data(), 31, &rep, sizeof(rep)) == kIOReturnBadArgument);
        assert(test_virtgpu_submit_dispatch(compact.data(), 55, &rep, sizeof(rep)) == kIOReturnBadArgument);
        full.buffer_count = 0;
        assert(test_virtgpu_submit_dispatch(&full, 32, &rep, sizeof(rep)) == kIOReturnBadArgument);
        full.buffer_count = NativeAdrenoAbiMaxBuffers + 1;
        assert(test_virtgpu_submit_dispatch(&full, sizeof(full), &rep, sizeof(rep)) == kIOReturnBadArgument);
        std::vector<uint8_t> over(sizeof(NativeAdrenoAbiSubmit) + 1, 0);
        full.buffer_count = 1;
        std::memcpy(over.data(), &full, 56);
        assert(test_virtgpu_submit_dispatch(over.data(), over.size(), &rep, sizeof(rep)) == kIOReturnBadArgument);
        assert(virtgpu_submit_calls == 2);
    }

    std::printf("PASS: turnip compact-submit-and-barrier (56B/128B/3104B submit, dsb oshst, virtgpu variable-length)\n");
    return 0;
}
