// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Sm8750Dpu service's flip interface (B1b, docs/drivers/dpu.md section 4.1), header only: no link dependency. The caller finds the
// service by its class name (IOService::serviceMatching("Sm8750Dpu"), registered only with sm8750-dpu=2; flips served with sm8750-dpu=2) and calls
//   service->callPlatformFunction("Sm8750DpuFlip", false, request, handoff, nullptr, nullptr)
// with a Sm8750DpuFlipRequest. It returns kIOReturnSuccess when the request was understood; the outcome is request->result:
//   surface != nullptr   scan that IOSurface out directly: its pages are mapped into an IOVA window of the DPU's SMMU bank (once per
//                        surface), the CPU caches over the rows the DPU fetches are cleaned, the pipes that scan the boot framebuffer
//                        are pointed at it with one CTL flush, and the call returns once the hardware latched it (at the next frame
//                        start; at most 84 ms, Linux's kickoff timeout). kSm8750DpuFlipShown: on the panel now, the previous surface
//                        free. kSm8750DpuFlipPaused asks the caller to keep the frame queued for wake. Other refusals use the boot
//                        framebuffer fallback (the caller copies the frame there and asks for it back with surface = nullptr).
//   surface == nullptr   back to the boot framebuffer (the caller has just copied a frame there): returns once latched, at once when it
//                        is on the panel already. kSm8750DpuFlipShown.
// A missed latch refuses that frame only (kSm8750DpuFlipLatch: the caller copies it); an underrun is counted and the frame stays. An
// SMMU fault puts the boot framebuffer back and refuses every later request (kSm8750DpuFlipOff).
// Blocking (a latch wait): call it from a thread, never with a command gate or a spinlock held, never from an interrupt.
// NativeGopDisplay calls it from its copy thread, after the GPU's fence wait (native-gop-display-flip=1).
#ifndef SM8750_DPU_FLIP_CLIENT_H
#define SM8750_DPU_FLIP_CLIENT_H
#include <stddef.h>
#include <stdint.h>

#define kSm8750DpuServiceClass "Sm8750Dpu"
#define kSm8750DpuFlipFunction "Sm8750DpuFlip"
#define kSm8750DpuFlipVersion 5u

// Hardware vsync subscription and vblank keep-alive for NativeGopDisplay. Non-blocking; safe to call from the
// work loop or swap path while a flip waits. Callback runs in primary interrupt context with Sm8750Dpu's IRQ lock held.
#define kSm8750DpuVsyncFunction "Sm8750DpuVsync"
#define kSm8750DpuVsyncVersion 1u
// Linux drivers/gpu/drm/msm/ sets vblank_disable_immediate = true (0 ms off-delay) using hardware line-counter
// readback, whereas legacy drm_vblank.c defaults to 5000 ms. NativeGopDisplay timestamps fVsyncAbs from INTF1
// IRQs and re-arms on the work loop, so departing from 0 ms to 100 ms (12 frames at 120 Hz, matching DpuFlip.h
// Cadence::kGapUs) keeps active 24-120 Hz cadences free of TOP_INTR_EN churn while gating off between 0.5-1 Hz
// idle repaints once calibrated.
constexpr uint32_t kSm8750DpuVsyncOffDelayMs = 100;

enum Sm8750DpuVsyncOp : uint32_t {
  kSm8750DpuVsyncRegister = 0,   // set/clear primary-IRQ callback and query state
  kSm8750DpuVsyncActivity = 1,   // mark display active: keep INTF1 vsync IRQ on for idleFrames (0 -> default)
  kSm8750DpuVsyncDisable = 2,    // clear keep-alive (e.g. display off or teardown)
  kSm8750DpuVsyncQuery = 3,      // read latest (timestampAbs, seq, irqLive, active) without mutating state
};

typedef void (*Sm8750DpuVsyncCallback)(void *context, uint64_t timestampAbs, uint64_t seq);

struct Sm8750DpuVsyncRequest {
  uint32_t size;                // sizeof(Sm8750DpuVsyncRequest)
  uint32_t version;             // kSm8750DpuVsyncVersion
  uint32_t op;                  // Sm8750DpuVsyncOp
  uint32_t idleFrames;          // for Activity (0 -> kSm8750DpuVsyncOffDelayMs of frames)
  Sm8750DpuVsyncCallback callback;
  void *context;
  // out
  uint64_t timestampAbs;        // latest hardware vsync mach_absolute_time() (0 if none yet)
  uint64_t seq;                 // monotonic hardware vsync sequence number
  uint32_t irqLive;             // 1 if Sm8750Dpu is serving, not paused, and SPI 83 vsync IRQ is live
  uint32_t active;              // 1 if INTF1 vsync IRQ is currently enabled
};

// Kernel-only readout for NativeGopDisplay. The callback runs outside the flip lock while the window's
// surface, wiring and CPU map are held. A null surface selects the boot framebuffer. changed is set
// when the scanout changed during the callback; the copied frame is kept.
#define kSm8750DpuScanoutFunction "Sm8750DpuScanout"
class OSObject;
class IOMemoryMap;
struct Sm8750DpuScanoutRequest {
  int (*read)(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride,
              uint32_t width, uint32_t height);
  void *context;
  int error;                  // callback result
  bool changed;               // scanout changed while reading (caller keeps the frame)
};
// Optional second argument to Sm8750DpuScanout for the boot-gated snapshot diagnostic.
// A sample is available only when the corresponding try-lock succeeded.
enum class Sm8750DpuScanoutBusy : uint8_t { none, initialLock, finalLock, changed };
struct Sm8750DpuScanoutSample {
  bool available = false;
  bool surface = false;
  uint32_t base = 0, stride = 0, state = 0;
  uint64_t flips = 0, reshows = 0, toBoot = 0;
};
struct Sm8750DpuScanoutDiagnostics {
  Sm8750DpuScanoutBusy busy = Sm8750DpuScanoutBusy::none;
  Sm8750DpuScanoutSample before, after;
};
// Optional pointer-sized value in handoff. Legacy callers pass nullptr. Only pass this at a producer handoff with known completion.
constexpr uintptr_t kSm8750DpuFlipProducerComplete = 1;

enum Sm8750DpuFlipResult : uint32_t {
  kSm8750DpuFlipShown = 0,     // latched: on the panel
  kSm8750DpuFlipOff,           // not serving: sm8750-dpu-flip below 4, not ready yet, or off for the boot after a failure
  kSm8750DpuFlipFormat,        // not 'BGRA' (8-bit): 'RGhA' half float, 'b3a8' and the rest are copied
  kSm8750DpuFlipPlanes,        // a planar surface
  kSm8750DpuFlipSize,          // source ROI or backing does not fit the guarded SMMU window
  kSm8750DpuFlipStride,        // row bytes above 0xffff, below the surface's pixel width, or not a multiple of 64
  kSm8750DpuFlipAlign,         // the pixels' offset in the memory is not a multiple of 64
  kSm8750DpuFlipMemory,        // the memory could not be prepared, listed (4 KiB pages inside XNU's RAM) or mapped
  kSm8750DpuFlipSlots,         // no window free (all are on screen or pending)
  kSm8750DpuFlipClean,         // required pixel clean failed
  kSm8750DpuFlipLatch,         // the hardware did not latch: reverted, off for the boot
  kSm8750DpuFlipFault,         // an SMMU fault: reverted, off for the boot
  kSm8750DpuFlipUnderrun,      // an underrun: reverted, off for the boot
  kSm8750DpuFlipVersionMismatch,
  kSm8750DpuFlipPaused,        // panel asleep or unsafe: keep the request and retry after wake
  kSm8750DpuFlipResults
};

enum Sm8750DpuCursorOp : uint32_t {
  kSm8750DpuCursorKeep = 0,    // leave hardware cursor unchanged
  kSm8750DpuCursorHide = 1,    // unstage DMA4/DMA5 atomically with this flip
  kSm8750DpuCursorShow = 2,    // program/clean DMA4/DMA5 atomically with this flip
};

struct Sm8750DpuCursorRequest {
  uint32_t op;                // Sm8750DpuCursorOp
  void *surface;              // cursor IOSurface (OSObject); retained while mapped in cursor slot
  void *memory;               // cursor IOMemoryDescriptor
  uint64_t offset;            // pixel byte offset inside memory
  uint64_t rowBytes, width, height;
  uint32_t format;            // must be 'BGRA'
  int32_t panelX, panelY;     // surface pixel (0, 0) position on panel
  int32_t glyphX, glyphY, glyphW, glyphH;  // visible glyph rect inside surface
};

struct Sm8750DpuFlipRequest {
  uint32_t size;              // sizeof(Sm8750DpuFlipRequest)
  uint32_t version;           // kSm8750DpuFlipVersion
  // in (keepBase != 0: keep current flipped base surface and update cursor only; single-half pure coordinate moves
  //     arm the single 32-bit OUT_XY write + CTL_FLUSH without blocking for VSYNC and return latched == 0 to coalesce
  //     with the next VSYNC or desktop flip, while in-place redraws, slot/shape changes, seam/clip changes and hides
  //     wait synchronously for VSYNC with latched == 1;
  //     else surface == nullptr: back to boot framebuffer, surface != nullptr: flip base surface)
  uint32_t keepBase;
  void *surface;              // the IOSurface (an OSObject): the window cache's key; retained while it has a window
  void *memory;               // its IOMemoryDescriptor (retained and prepared while it has a window)
  uint64_t offset;            // the pixels' offset in that memory (IOSurface base offset)
  uint64_t rowBytes, width, height;
  uint32_t format;            // the IOSurface pixel format, e.g. 'BGRA'
  uint32_t planes;            // its plane count (0 or 1 for 'BGRA')
  uint32_t copyUs;            // the caller's mean copy time so far (0: unknown): what a flip saves, for Sm8750Dpu's log
  // Full-panel source ROI; zero width/height keeps the legacy native request.
  uint32_t sourceX, sourceY, sourceWidth, sourceHeight;
  Sm8750DpuCursorRequest cursor;
  // out
  uint32_t result;            // Sm8750DpuFlipResult
  uint32_t latchUs;           // flush to latch
  uint32_t workUs;            // the CPU time of the flip itself (map, clean, program)
  uint32_t latched;           // 1 only after a new target latched synchronously; 0 for a reshow or non-blocking pure cursor move
  uint64_t latchTimeAbs;      // mach_absolute_time() of the hardware vsync IRQ that latched this flip (0 if reshow/non-blocking/polled)
  uint64_t latchSeq;          // hardware vsync sequence number at latch (0 if none)
};

inline bool sm8750DpuFlipResultFits(uint32_t bytes)
{
  return bytes >= offsetof(Sm8750DpuFlipRequest, result) + sizeof(uint32_t);
}

inline const char *sm8750DpuFlipResultName(uint32_t r)
{
  static const char *const names[kSm8750DpuFlipResults] = {"shown", "off", "format", "planes", "size", "stride", "align", "memory",
                                                           "slots", "clean", "latch", "fault", "underrun", "version", "paused"};
  return r < kSm8750DpuFlipResults ? names[r] : "?";
}

// How a surface's memory is prepared (wired) by a driver that is not its only holder: Sm8750Dpu for a window, NativeGopDisplay's copy
// for its kept map. XNU's IOGeneralMemoryDescriptor remembers a FIRST prepare of kIODirectionOut as "prepared read only" until the last
// complete, and refuses every later prepare that may write (kIODirectionNone: the memory's own direction, InOut for an IOSurface) with
// kIOReturnNotWritable and an "IOMemoryDescriptor ... prepared read only" report. So a read-only first holder locks the others out:
// 2026-11-15 (zcflip1, zcflip-nc1) Sm8750Dpu's windows prepared WindowServer's three frames kIODirectionOut at the first flips, kept
// them for reuse, and every later copy of a frame failed to map (black for the rest of the boot). The rule: prepare with the memory's
// own direction; read-only only when that is refused (someone else made it read-only, or it cannot be written). prepare(readOnly)
// returns true on success. sm8750PrepareNone: not prepared (nothing to complete).
enum Sm8750Prepared : uint8_t { sm8750PrepareNone = 0, sm8750PrepareShared, sm8750PrepareReadOnly };
template <class Prepare>
inline Sm8750Prepared sm8750PrepareSurface(Prepare prepare)
{
  if (prepare(false)) return sm8750PrepareShared;
  if (prepare(true)) return sm8750PrepareReadOnly;
  return sm8750PrepareNone;
}

#endif
