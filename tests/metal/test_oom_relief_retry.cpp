// SPDX-License-Identifier: MIT
// Host contract test for NativeBridgeMetalFrontend allocation-OOM relief and single retry.
// Exercises the exact production relieveMemoryForOom(), retryOnDeviceOom(), and
// retryPurgeableOnDeviceOom() extracted from NativeBridgeMetalFrontend.mm under ASan + UBSan.

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#define NMB_PURGE_AGAIN_FAILED 0x100ull

struct NmbDevice {};

static NmbDevice gFakeDevice;
static NmbDevice *gDevice = &gFakeDevice;
static std::atomic<uint64_t> gTrimmedBlocks{0};
static std::atomic<uint64_t> gPressureEvents[3];

static bool gLastDeviceOom = false;
static size_t gNextImportsDropped = 0;
static uint64_t gNextPurgeDiscarded = 0;
static uint32_t gNextTrimmedBlocks = 0;
static size_t gNextKeptReleased = 0;

static int gTrimImportsCalls = 0;
static bool gLastTrimImportsAll = false;
static int gPurgeCalls = 0;
static uint32_t gLastPurgeCause = 99;
static uint64_t gLastPurgeIdleMs = 99;
static int gTrimMemCalls = 0;
static int gReleaseKeptCalls = 0;

static bool nmb_last_error_is_device_oom(void) { return gLastDeviceOom; }

static size_t trimHeldImports(bool all)
{
   ++gTrimImportsCalls;
   gLastTrimImportsAll = all;
   return gNextImportsDropped;
}

static uint64_t native_bridge_metal_purge(uint32_t cause, uint64_t idleMs)
{
   ++gPurgeCalls;
   gLastPurgeCause = cause;
   gLastPurgeIdleMs = idleMs;
   return gNextPurgeDiscarded;
}

static uint32_t nmb_device_trim_memory(const NmbDevice *, uint32_t)
{
   ++gTrimMemCalls;
   return gNextTrimmedBlocks;
}

static size_t nmb_device_release_kept_memory(const NmbDevice *)
{
   ++gReleaseKeptCalls;
   return gNextKeptReleased;
}

#include "oom_relieve_fn.inc"
#include "oom_retry_helpers.inc"

static void reset_state()
{
   gDevice = &gFakeDevice;
   gTrimmedBlocks.store(0);
   for (auto &e : gPressureEvents) e.store(0);
   gLastDeviceOom = false;
   gNextImportsDropped = 0;
   gNextPurgeDiscarded = 0;
   gNextTrimmedBlocks = 0;
   gNextKeptReleased = 0;
   gTrimImportsCalls = 0;
   gLastTrimImportsAll = false;
   gPurgeCalls = 0;
   gLastPurgeCause = 99;
   gLastPurgeIdleMs = 99;
   gTrimMemCalls = 0;
   gReleaseKeptCalls = 0;
}

static void assert_no_pressure_pollution()
{
   assert(gPressureEvents[0].load() == 0);
   assert(gPressureEvents[1].load() == 0);
   assert(gPressureEvents[2].load() == 0);
   if (gPurgeCalls > 0) {
      assert(gLastPurgeCause == 2u && gLastPurgeIdleMs == 0u);
      assert(gLastTrimImportsAll);
   }
}

int main()
{
   int dummy = 42;

   // 1. Immediate success: zero relief calls.
   reset_state();
   int attempts = 0;
   int *r = retryOnDeviceOom([&]() -> int * {
      ++attempts;
      return &dummy;
   });
   assert(r == &dummy && attempts == 1 && gTrimImportsCalls == 0 && gPurgeCalls == 0);

   // 2. Non-device-OOM failure (e.g. MemoryKind::Heap, DeviceLost, Invalid): zero relief calls, no retry.
   reset_state();
   gLastDeviceOom = false;
   gNextKeptReleased = 5;
   attempts = 0;
   r = retryOnDeviceOom([&]() -> int * {
      ++attempts;
      return nullptr;
   });
   assert(r == nullptr && attempts == 1 && gTrimImportsCalls == 0 && gPurgeCalls == 0);

   // 3. Device OOM when relief reclaims NOTHING (all 4 channels return 0):
   //    must NOT retry fn() a second time (avoids doubling Turnip 0048 capacity-retry stalls).
   reset_state();
   gLastDeviceOom = true;
   attempts = 0;
   r = retryOnDeviceOom([&]() -> int * {
      ++attempts;
      return nullptr;
   });
   assert(r == nullptr && attempts == 1);
   assert(gTrimImportsCalls == 1 && gPurgeCalls == 1 && gTrimMemCalls == 1 && gReleaseKeptCalls == 1);
   assert_no_pressure_pollution();

   // 4. Device OOM where each of the 4 reclaim channels individually triggers a single retry and succeeds.
   for (int ch = 0; ch < 4; ++ch) {
      reset_state();
      if (ch == 0) gNextImportsDropped = 1;
      if (ch == 1) gNextPurgeDiscarded = 16ull << 20;
      if (ch == 2) gNextTrimmedBlocks = 2;
      if (ch == 3) gNextKeptReleased = 3;
      attempts = 0;
      r = retryOnDeviceOom([&]() -> int * {
         ++attempts;
         if (attempts == 1) {
            gLastDeviceOom = true;
            return nullptr;
         }
         gLastDeviceOom = false;
         return &dummy;
      });
      assert(r == &dummy && attempts == 2);
      assert(gTrimImportsCalls == 1 && gPurgeCalls == 1 && gTrimMemCalls == 1 && gReleaseKeptCalls == 1);
      assert(gTrimmedBlocks.load() == gNextTrimmedBlocks);
      assert_no_pressure_pollution();
   }

   // 5. Persistent device OOM even after relief reclaims memory: bounded to 2 attempts, never loops.
   reset_state();
   gNextKeptReleased = 4;
   attempts = 0;
   r = retryOnDeviceOom([&]() -> int * {
      ++attempts;
      gLastDeviceOom = true;
      return nullptr;
   });
   assert(r == nullptr && attempts == 2 && gTrimImportsCalls == 1 && gReleaseKeptCalls == 1);
   assert_no_pressure_pollution();

   // 6. retryPurgeableOnDeviceOom: normal Empty answer (no AGAIN_FAILED) -> no relief, no retry.
   reset_state();
   gLastDeviceOom = true;
   gNextKeptReleased = 2;
   attempts = 0;
   uint64_t ans = retryPurgeableOnDeviceOom([&]() -> uint64_t {
      ++attempts;
      return 4u;  // MTLPurgeableStateEmpty
   });
   assert(ans == 4u && attempts == 1 && gPurgeCalls == 0);

   // 7. retryPurgeableOnDeviceOom: AGAIN_FAILED + non-OOM -> no relief, no retry.
   reset_state();
   gLastDeviceOom = false;
   gNextKeptReleased = 2;
   attempts = 0;
   ans = retryPurgeableOnDeviceOom([&]() -> uint64_t {
      ++attempts;
      return 4u | NMB_PURGE_AGAIN_FAILED;
   });
   assert(ans == (4u | NMB_PURGE_AGAIN_FAILED) && attempts == 1 && gPurgeCalls == 0);

   // 8. retryPurgeableOnDeviceOom: AGAIN_FAILED + OOM + nothing reclaimed -> 1 relief, NO second attempt.
   reset_state();
   gLastDeviceOom = true;
   attempts = 0;
   ans = retryPurgeableOnDeviceOom([&]() -> uint64_t {
      ++attempts;
      return 4u | NMB_PURGE_AGAIN_FAILED;
   });
   assert(ans == (4u | NMB_PURGE_AGAIN_FAILED) && attempts == 1 && gPurgeCalls == 1);
   assert_no_pressure_pollution();

   // 9. retryPurgeableOnDeviceOom: AGAIN_FAILED + OOM + reclaimed -> retries once and recovers.
   reset_state();
   gNextPurgeDiscarded = 4ull << 20;
   attempts = 0;
   ans = retryPurgeableOnDeviceOom([&]() -> uint64_t {
      ++attempts;
      if (attempts == 1) {
         gLastDeviceOom = true;
         return 4u | NMB_PURGE_AGAIN_FAILED;
      }
      gLastDeviceOom = false;
      return 4u;
   });
   assert(ans == 4u && attempts == 2 && gPurgeCalls == 1);
   assert_no_pressure_pollution();

   std::puts("test_oom_relief_retry: PASS");
   return 0;
}
