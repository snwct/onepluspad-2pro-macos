// SPDX-License-Identifier: MIT
// Host contract test for Turnip Darwin cached-coherent own BOs:
// verifies BoAlloc (NativeAdrenoBoAllocCached), BoMap (wb=1, sh=3),
// IOConnectMapMemory64 (kIOMapDefaultCache vs kIOMapWriteCombineCache),
// fail-closed behavior when has_cached_coherent_memory is false, and
// strict BO cache isolation between cached-coherent and write-combined BOs.

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <vector>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif
#ifndef MIN2
#define MIN2(A, B) ((A) < (B) ? (A) : (B))
#endif

typedef int kern_return_t;
typedef uint32_t io_connect_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef void *dispatch_queue_t;
typedef void *dispatch_source_t;

struct u_rwlock { int dummy; };
static inline void u_rwlock_rdlock(struct u_rwlock *) {}
static inline void u_rwlock_rdunlock(struct u_rwlock *) {}

static constexpr kern_return_t KERN_SUCCESS = 0;
static constexpr kern_return_t kIOReturnNoMemory = (kern_return_t)0xe00002bdu;
static constexpr kern_return_t kIOReturnNoResources = (kern_return_t)0xe00002beu;
static constexpr kern_return_t kIOReturnBusy = (kern_return_t)0xe00002d1u;

enum {
   kIOMapDefaultCache = 0x00000000u,
   kIOMapAnywhere = 0x00000001u,
   kIOMapWriteCombineCache = 0x00000400u,
};

enum VkResult {
   VK_SUCCESS = 0,
   VK_NOT_READY = 1,
   VK_TIMEOUT = 2,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_DEVICE_LOST = -4,
   VK_ERROR_MEMORY_MAP_FAILED = -5,
};

typedef uint32_t VkMemoryPropertyFlags;
enum {
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001u,
   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002u,
   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004u,
   VK_MEMORY_PROPERTY_HOST_CACHED_BIT = 0x00000008u,
};

enum tu_bo_alloc_flags {
   TU_BO_ALLOC_NO_FLAGS = 0,
   TU_BO_ALLOC_ALLOW_DUMP = 1 << 0,
   TU_BO_ALLOC_GPU_READ_ONLY = 1 << 1,
   TU_BO_ALLOC_REPLAYABLE = 1 << 2,
   TU_BO_ALLOC_INTERNAL_RESOURCE = 1 << 3,
   TU_BO_ALLOC_IMPLICIT_SYNC = 1 << 4,
   TU_BO_ALLOC_NO_32B_ROLLOVER = 1 << 5,
};

#include "NativeAdrenoABI.h"

template <typename T>
static inline T p_atomic_read(const T *v) { return __atomic_load_n(v, __ATOMIC_ACQUIRE); }
template <typename T>
static inline bool p_atomic_dec_zero(T *v) { return __atomic_sub_fetch(v, 1, __ATOMIC_ACQ_REL) == 0; }

#define MESA_TRACE_FUNC() do {} while (0)
#define TU_RMV(...) do {} while (0)
#define vk_error(dev, err) ((void)(dev), (err))
#define vk_errorf(dev, err, fmt, ...) ((void)(dev), (err))
static inline bool debug_get_bool_option(const char *, bool d) { return d; }
static uint64_t g_now_ns = 1000000ull;
static inline uint64_t os_time_get_nano(void) { return g_now_ns += 1000ull; }

struct vk_device { bool lost; };
static inline VkResult vk_device_set_lost(struct vk_device *dev, const char *, ...) {
   dev->lost = true;
   return VK_ERROR_DEVICE_LOST;
}
struct vk_object_base {};

struct tu_physical_device {
   uint64_t va_start;
   uint64_t va_size;
   uint64_t max_bo_size;
   bool has_cached_coherent_memory;
};

struct tu_bo {
   uint32_t gem_handle;
   uint64_t size;
   uint64_t iova;
   const char *name;
   int32_t refcnt;
   bool implicit_sync;
   struct vk_object_base *base;
   uint64_t unique_id;
   uint64_t darwin_handle;
   uint64_t darwin_alloc_size;
   bool darwin_read_only;
   bool darwin_cached_coherent;
   void *map;
   uint32_t darwin_token;
   bool never_unmap;
};

struct tu_sparse_vma {
   struct {
      uint64_t iova;
      uint64_t size;
      bool backs_lazy_bo;
   } msm;
};

struct tu_device {
   struct vk_device vk;
   struct tu_physical_device *physical_device;
   void *darwin_retire;
   struct u_rwlock dma_bo_lock;
};

struct darwin_retired_bo {
   uint64_t handle, iova, size;
   void *mapping;
   uint32_t token, fence;
   bool cacheable, read_only, cached_coherent;
};

struct darwin_cached_bo {
   uint64_t handle, iova, size, stamp;
   void *mapping;
   uint32_t token;
   bool read_only, cached_coherent;
   uint64_t cached_ns;
};

struct darwin_bo_cache_stats {
   uint64_t lookups, hits, inserts, evictions, flushes, bytes_peak;
   uint64_t small_lookups, small_hits, small_evictions;
   uint64_t aged, trims, reclaims_asked, reclaims_seen, retries, retry_wins;
};

struct darwin_retire_state {
   pthread_mutex_t lock;
   struct darwin_retired_bo *entries;
   unsigned capacity, head, count;
   VkResult failure;
   uint64_t enqueued, reaped, pressure_waits;
   struct darwin_cached_bo *cache;
   unsigned cache_count, cache_capacity;
   uint64_t cache_bytes, cache_stamp;
   uint64_t small_bytes;
   uint32_t pressure_seen;
   struct darwin_bo_cache_stats cache_stats;
   dispatch_queue_t trim_queue;
   dispatch_source_t trim_timer;
   bool trim_armed;
   uint64_t last_alloc_ns;
   struct tu_device *dev;
};

static struct {
   io_connect_t conn;
   pthread_mutex_t lock;
   uint32_t last_fence;
} dw = { .conn = 1, .lock = PTHREAD_MUTEX_INITIALIZER, .last_fence = 0 };

struct MockLog {
   std::vector<NativeAdrenoAbiBoAlloc> allocs;
   std::vector<NativeAdrenoAbiBoMap> maps;
   std::vector<uint32_t> cpu_map_options;
   uint64_t next_handle = 1;
   uint64_t next_iova = 0x20000000ull;
   uint32_t next_token = 10;
   mach_vm_address_t next_addr = 0x10000000ull;
   size_t frees = 0;
} g_log;

static struct tu_bo g_bo_slots[64];

static kern_return_t dw_call(uint32_t method, const void *in, size_t, void *out, size_t) {
   switch (method) {
   case NativeAdrenoMethodBoAlloc: {
      const auto *req = static_cast<const NativeAdrenoAbiBoAlloc *>(in);
      g_log.allocs.push_back(*req);
      auto *rep = static_cast<NativeAdrenoAbiBoAllocReply *>(out);
      rep->handle = g_log.next_handle++;
      g_bo_slots[rep->handle].gem_handle = 0;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoMap: {
      const auto *req = static_cast<const NativeAdrenoAbiBoMap *>(in);
      g_log.maps.push_back(*req);
      auto *rep = static_cast<NativeAdrenoAbiBoMapReply *>(out);
      rep->iova = req->iova;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoCpuMap: {
      auto *rep = static_cast<NativeAdrenoAbiBoCpuMapReply *>(out);
      rep->token = g_log.next_token++;
      rep->bytes = 16384;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoCpuUnmap:
      return KERN_SUCCESS;
   case NativeAdrenoMethodBoFree:
      ++g_log.frees;
      return KERN_SUCCESS;
   default:
      return KERN_SUCCESS;
   }
}

static kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t, int, mach_vm_address_t *addr,
                                          mach_vm_size_t *len, uint32_t options) {
   g_log.cpu_map_options.push_back(options);
   *addr = g_log.next_addr;
   g_log.next_addr += 0x10000ull;
   *len = 0x10000ull;
   return KERN_SUCCESS;
}
static kern_return_t IOConnectUnmapMemory64(io_connect_t, uint32_t, int, mach_vm_address_t) { return KERN_SUCCESS; }
static int mach_task_self(void) { return 1; }
static bool dw_connection_failed(kern_return_t) { return false; }

static uint64_t darwin_size_class(uint64_t s) { return (s + 4095ull) & ~4095ull; }
static bool darwin_small(uint64_t s) { return s <= (1ull << 20); }
static uint64_t darwin_cache_small_budget(void) { return 16ull << 20; }
static uint64_t darwin_cache_budget(void) { return 96ull << 20; }
static void darwin_cache_log(struct darwin_retire_state *) {}
static void darwin_trim_arm(struct darwin_retire_state *) {}
static void darwin_cache_trim(struct tu_device *, struct darwin_retire_state *) {}
static void darwin_cache_age(struct tu_device *, struct darwin_retire_state *) {}
static bool darwin_past_bo_limit(struct tu_device *, uint64_t, const char *) { return false; }
static void darwin_note_large_bo(struct tu_device *, uint64_t) {}
static struct tu_bo *tu_device_lookup_bo(struct tu_device *, uint32_t handle) { return &g_bo_slots[handle]; }
static const char *tu_debug_bos_add(struct tu_device *, uint64_t, const char *name) { return name; }
static void tu_debug_bos_del(struct tu_device *, struct tu_bo *) {}
static void tu_dump_bo_init(struct tu_device *, struct tu_bo *) {}
static void tu_dump_bo_del(struct tu_device *, struct tu_bo *) {}
static void darwin_check_bo_live(struct tu_bo *, bool) {}
static VkResult dw_wait_fence_raw(struct tu_device *, uint32_t, uint64_t) { return VK_SUCCESS; }
static bool darwin_capacity_retry_staged(struct tu_device *, const char *, uint64_t, unsigned, unsigned *) { return false; }
static void darwin_capacity_done(struct tu_device *, unsigned, bool) {}
static VkResult tu_darwin_capacity_result(struct tu_device *, VkResult r) { return r; }
static VkResult darwin_map_failure(struct tu_device *, uint64_t, uint64_t, uint64_t, kern_return_t, bool = true) {
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}
static VkResult darwin_allocate_iova(struct tu_device *, uint64_t size, uint64_t, enum tu_bo_alloc_flags, uint64_t *iova) {
   *iova = g_log.next_iova;
   g_log.next_iova += size;
   return VK_SUCCESS;
}
static void darwin_free_iova(struct tu_device *, uint64_t, uint64_t) {}
static bool darwin_va_spans_4g(uint64_t iova, uint64_t size) { return size && (iova >> 32) != ((iova + size - 1) >> 32); }

#include "tu_knl_darwin_cached_slice.inc"

static void init_dev(struct tu_device &dev, struct tu_physical_device &pdev, struct darwin_retire_state &retire, bool coherent) {
   memset(&pdev, 0, sizeof(pdev));
   pdev.va_start = 0x20000000ull;
   pdev.va_size = 1ull << 30;
   pdev.max_bo_size = 256ull << 20;
   pdev.has_cached_coherent_memory = coherent;

   memset(&retire, 0, sizeof(retire));
   pthread_mutex_init(&retire.lock, nullptr);
   retire.dev = &dev;

   memset(&dev, 0, sizeof(dev));
   dev.physical_device = &pdev;
   dev.darwin_retire = &retire;

   g_log = MockLog{};
   memset(g_bo_slots, 0, sizeof(g_bo_slots));
}

static void fini_retire(struct darwin_retire_state &retire) {
   free(retire.entries);
   free(retire.cache);
   pthread_mutex_destroy(&retire.lock);
}

int main() {
   const VkMemoryPropertyFlags kCachedCoherent =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   const VkMemoryPropertyFlags kWriteCombined =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

   /* 1. Coherent device: cached-coherent BO uses NativeAdrenoBoAllocCached, wb=1/sh=3, kIOMapDefaultCache;
    *    WC BO uses contiguous=0, wb=0/sh=2, kIOMapWriteCombineCache; and BO cache keeps them strictly isolated. */
   {
      struct tu_device dev;
      struct tu_physical_device pdev;
      struct darwin_retire_state retire;
      init_dev(dev, pdev, retire, true);

      struct tu_bo *cached_bo = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &cached_bo, 16384, 0, 0, kCachedCoherent, TU_BO_ALLOC_NO_FLAGS, nullptr, "cached") == VK_SUCCESS);
      assert(cached_bo && cached_bo->darwin_cached_coherent);
      assert(g_log.allocs.size() == 1 && g_log.allocs[0].contiguous == NativeAdrenoBoAllocCached);
      assert(g_log.maps.size() == 1 && g_log.maps[0].writeback == 1u && g_log.maps[0].shareability == 3u);
      assert(darwin_bo_map(&dev, cached_bo, nullptr) == VK_SUCCESS);
      assert(g_log.cpu_map_options.size() == 1);
      assert(g_log.cpu_map_options[0] == (kIOMapAnywhere | kIOMapDefaultCache));
      const uint64_t cached_handle = cached_bo->darwin_handle;
      void *cached_ptr = cached_bo->map;

      /* Return cached_bo to the BO cache (fence 0 -> immediately reaped into cache). */
      darwin_bo_finish(&dev, cached_bo);
      assert(retire.cache_count == 1 && retire.cache[0].cached_coherent);

      /* Request a WC BO of the exact same size: MUST MISS the cached BO in the cache! */
      struct tu_bo *wc_bo = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &wc_bo, 16384, 0, 0, kWriteCombined, TU_BO_ALLOC_NO_FLAGS, nullptr, "wc") == VK_SUCCESS);
      assert(wc_bo && !wc_bo->darwin_cached_coherent && wc_bo->darwin_handle != cached_handle);
      assert(g_log.allocs.size() == 2 && g_log.allocs[1].contiguous == 0u);
      assert(g_log.maps.size() == 2 && g_log.maps[1].writeback == 0u && g_log.maps[1].shareability == 2u);
      assert(darwin_bo_map(&dev, wc_bo, nullptr) == VK_SUCCESS);
      assert(g_log.cpu_map_options.size() == 2);
      assert(g_log.cpu_map_options[1] == (kIOMapAnywhere | kIOMapWriteCombineCache));
      const uint64_t wc_handle = wc_bo->darwin_handle;

      /* Return wc_bo to the cache: cache now holds one cached BO and one WC BO of the same size. */
      darwin_bo_finish(&dev, wc_bo);
      assert(retire.cache_count == 2);

      /* Request a cached-coherent BO: MUST HIT cached_handle with its cached CPU mapping, zero new BoAlloc. */
      struct tu_bo *reused_cached = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &reused_cached, 16384, 0, 0, kCachedCoherent, TU_BO_ALLOC_NO_FLAGS, nullptr, "cached2") == VK_SUCCESS);
      assert(reused_cached && reused_cached->darwin_handle == cached_handle && reused_cached->darwin_cached_coherent);
      assert(reused_cached->map == cached_ptr && g_log.allocs.size() == 2);

      /* Request a WC BO: MUST HIT wc_handle, zero new BoAlloc. */
      struct tu_bo *reused_wc = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &reused_wc, 16384, 0, 0, kWriteCombined, TU_BO_ALLOC_NO_FLAGS, nullptr, "wc2") == VK_SUCCESS);
      assert(reused_wc && reused_wc->darwin_handle == wc_handle && !reused_wc->darwin_cached_coherent);
      assert(g_log.allocs.size() == 2);

      /* Unmapped cached BO reused from cache still maps kIOMapDefaultCache on first darwin_bo_map. */
      struct tu_bo *unmapped_cached = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &unmapped_cached, 8192, 0, 0, kCachedCoherent, TU_BO_ALLOC_NO_FLAGS, nullptr, "u1") == VK_SUCCESS);
      const uint64_t unmapped_handle = unmapped_cached->darwin_handle;
      assert(unmapped_cached->map == nullptr && unmapped_cached->darwin_cached_coherent);
      darwin_bo_finish(&dev, unmapped_cached);
      struct tu_bo *unmapped_reused = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &unmapped_reused, 8192, 0, 0, kCachedCoherent, TU_BO_ALLOC_NO_FLAGS, nullptr, "u2") == VK_SUCCESS);
      assert(unmapped_reused->darwin_handle == unmapped_handle && unmapped_reused->darwin_cached_coherent);
      assert(darwin_bo_map(&dev, unmapped_reused, nullptr) == VK_SUCCESS);
      assert(g_log.cpu_map_options.back() == (kIOMapAnywhere | kIOMapDefaultCache));

      darwin_bo_finish(&dev, reused_cached);
      darwin_bo_finish(&dev, reused_wc);
      darwin_bo_finish(&dev, unmapped_reused);
      fini_retire(retire);
   }

   /* 2. Non-coherent device: fail-closed to WC even if HOST_CACHED | HOST_COHERENT bits are set. */
   {
      struct tu_device dev;
      struct tu_physical_device pdev;
      struct darwin_retire_state retire;
      init_dev(dev, pdev, retire, false);

      struct tu_bo *bo = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &bo, 16384, 0, 0, kCachedCoherent, TU_BO_ALLOC_NO_FLAGS, nullptr, "noncoh") == VK_SUCCESS);
      assert(bo && !bo->darwin_cached_coherent);
      assert(g_log.allocs.size() == 1 && g_log.allocs[0].contiguous == 0u);
      assert(g_log.maps.size() == 1 && g_log.maps[0].writeback == 0u && g_log.maps[0].shareability == 2u);
      assert(darwin_bo_map(&dev, bo, nullptr) == VK_SUCCESS);
      assert(g_log.cpu_map_options.size() == 1 && g_log.cpu_map_options[0] == (kIOMapAnywhere | kIOMapWriteCombineCache));

      darwin_bo_finish(&dev, bo);
      fini_retire(retire);
   }

   /* 3. Command stream BOs (TU_BO_ALLOC_GPU_READ_ONLY, mem_property == 0, as tu_cs.cc allocates)
    *    must prefer already-CPU-mapped cached BOs over unmapped ones so tu_bo_map() does not
    *    repeatedly call IOConnectMapMemory64. */
   {
      struct tu_device dev;
      struct tu_physical_device pdev;
      struct darwin_retire_state retire;
      init_dev(dev, pdev, retire, true);

      struct tu_bo *mapped_cs = nullptr;
      struct tu_bo *unmapped_cs = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &mapped_cs, 65536, 0, 0, 0,
                            (enum tu_bo_alloc_flags)(TU_BO_ALLOC_GPU_READ_ONLY | TU_BO_ALLOC_ALLOW_DUMP),
                            nullptr, "cs-mapped") == VK_SUCCESS);
      assert(darwin_bo_map(&dev, mapped_cs, nullptr) == VK_SUCCESS);
      const uint64_t mapped_handle = mapped_cs->darwin_handle;
      void *mapped_ptr = mapped_cs->map;

      assert(darwin_bo_init(&dev, nullptr, &unmapped_cs, 65536, 0, 0, 0,
                            (enum tu_bo_alloc_flags)(TU_BO_ALLOC_GPU_READ_ONLY | TU_BO_ALLOC_ALLOW_DUMP),
                            nullptr, "cs-unmapped") == VK_SUCCESS);
      assert(unmapped_cs->map == nullptr);

      /* Put mapped BO first, then unmapped BO second (newer stamp) so a broken want_mapping==false
       * would pick the newer unmapped BO instead of the mapped one. */
      darwin_bo_finish(&dev, mapped_cs);
      darwin_bo_finish(&dev, unmapped_cs);
      assert(retire.cache_count == 2);

      const size_t maps_before = g_log.cpu_map_options.size();
      struct tu_bo *reused_cs = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &reused_cs, 65536, 0, 0, 0,
                            (enum tu_bo_alloc_flags)(TU_BO_ALLOC_GPU_READ_ONLY | TU_BO_ALLOC_ALLOW_DUMP),
                            nullptr, "cs-reuse") == VK_SUCCESS);
      assert(reused_cs && reused_cs->darwin_handle == mapped_handle && reused_cs->map == mapped_ptr);
      assert(g_log.cpu_map_options.size() == maps_before);

      darwin_bo_finish(&dev, reused_cs);
      fini_retire(retire);
   }

   std::puts("PASS: turnip cached-coherent BOs and read-only CS want_mapping cache preference");
   return 0;
}
