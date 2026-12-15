// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Private kernel boundary, not a user ABI. The descriptor and cacheable view name the
// same V4 arena ledger entry; neither the CPU pointer nor the IOVA is a PA.
#pragma once
#include <stdint.h>
class IOMemoryDescriptor;
namespace sm8750video { namespace codec { struct Config; } namespace session { struct EncParams; } namespace native {
struct EncOutput {
  const volatile uint8_t *cpu = nullptr;
  uint32_t bytes = 0, index = ~0u, flags = 0;
  uint64_t token = 0;
};
struct Layout {
  uint32_t width = 320, height = 240, stride = 384, scanlines = 256;
  uint32_t codedWidth = 320, codedHeight = 240, cropLeft = 0, cropTop = 0;
  uint32_t yOffset = 0, uvOffset = 98304, bytes = 147456;
  uint32_t codec = 0x61766331; // avc1 or hvc1
  uint32_t format = 0x34323076, bitdepth = 8, rawCount = 0; // 420v, linear NV12
};
struct Frame {
  IOMemoryDescriptor *memory = nullptr; // retained until frameRelease (null on direct zero-copy)
  const volatile uint8_t *cpu = nullptr; // borrowed cacheable view, valid until release
  uint32_t length = 0, iova = 0;
  uint64_t token = 0;
  uint32_t index = ~0u;
  bool noOutput = false; // explicit firmware NOSHOW, still owns its RAW loan
  int zeroCopySlot = -1;
  Layout layout;
  bool hasFrame() const { return memory != nullptr || noOutput || zeroCopySlot >= 0; }
};
} }
extern "C" {
bool sm8750_video_native_ready(void);
// Reserve the exclusive core without powering it. Native session IDs are fresh.
int sm8750_video_native_open(uint32_t *session);
// Metadata-only control path, before a successful VT StartSession reply. Opens
// HFI and starts input, with no AU or output. Close also handles zero input.
int sm8750_video_native_prepare(uint32_t session, const sm8750video::codec::Config *format);
// Worker-only. First submit completes PSC/output setup;
// subsequent submissions return 1 for input back-pressure, without mutation.
int sm8750_video_native_submit(uint32_t session, const uint8_t *bytes, uint32_t size, uint64_t token,
                              const sm8750video::codec::Config *format);
// Always pump HFI, including while the guest owes Dbuf/Demt. 0=picture, 1=none.
int sm8750_video_native_poll(uint32_t session, sm8750video::native::Frame *frame);
int sm8750_video_native_frame_release(uint32_t session, sm8750video::native::Frame *frame);
bool sm8750_video_native_layout(uint32_t session, sm8750video::native::Layout *out);
bool sm8750_video_native_zerocopy_init(uint32_t session);
int sm8750_video_native_zerocopy_bind(uint32_t session, IOMemoryDescriptor *md, uint64_t offset,
                                     uint32_t bytes, uint32_t *outIova, int *outSlot);
void sm8750_video_native_zerocopy_release_inflight(uint32_t session, int slot);
int sm8750_video_native_raw_free_index(uint32_t session);
int sm8750_video_native_raw_requeue(uint32_t session, uint32_t index, uint32_t extIova, int extSlot);
int sm8750_video_native_frame_release_ext(uint32_t session, sm8750video::native::Frame *frame,
                                         uint32_t nextExtIova, int nextSlot, bool requeue);
void sm8750_video_native_cancel(uint32_t session);
int sm8750_video_native_drain(uint32_t session);
// 1=ACK+LAST and inputs returned, 0=pending, negative=error. Explicit no-output
// tokens are returned individually only after the ACK/LAST fence.
int sm8750_video_native_drain_status(uint32_t session, uint64_t *noOutputToken);
// Always attempts STOP/CLOSE and PAS/routes/TLB teardown. On unconfirmed quiesce
// all DMA and dependencies remain retained and subsequent opens are refused.
int sm8750_video_native_close(uint32_t session);
// Event wait/wake for the VT worker (decoder IRQ, client messages, stop, progress timeout).
uint32_t sm8750_video_native_event_seq(void);
void sm8750_video_native_wake(void);
// Blocks until event_seq != seen or deadlineUs (uptime us; UINT64_MAX = no timeout).
// Returns: 0 already signaled, 1 blocked and awakened, 2 blocked and timed out,
//          3 deadline already elapsed without blocking.
int sm8750_video_native_wait(uint32_t seen, uint64_t deadlineUs);
// Active HFI progress deadline in uptime us (UINT64_MAX when idle).
uint64_t sm8750_video_native_deadline_us(uint32_t session);
// Total decoder interrupts acknowledged by the primary handler since boot.
uint64_t sm8750_video_native_irq_count(void);
// Hardware H.264 encoder native lifecycle (shares exclusive core ownership via sm8750_video_native_open).
int sm8750_video_native_enc_prepare(uint32_t session, const sm8750video::session::EncParams *params);
int sm8750_video_native_enc_acquire_input(uint32_t session, uint32_t *index, uint8_t **cpu, uint32_t *capacity);
void sm8750_video_native_enc_abort_input(uint32_t session, uint32_t index);
int sm8750_video_native_enc_submit_input(uint32_t session, uint32_t index, uint64_t token, bool forceKeyFrame,
                                        uint32_t dynamicBitrate, int32_t dynamicGop, uint32_t dynamicColorInfo = 0);
// Pass out==nullptr to pump HFI RX without dequeuing completed bitstream frames.
int sm8750_video_native_enc_poll(uint32_t session, sm8750video::native::EncOutput *out);
int sm8750_video_native_enc_release_output(uint32_t session, uint32_t index);
void sm8750_video_native_enc_cancel(uint32_t session);
int sm8750_video_native_enc_close(uint32_t session);
uint64_t sm8750_video_native_enc_deadline_us(uint32_t session);
}
