// SPDX-License-Identifier: MIT
// Host contract test for Turnip Darwin VA small/large BO segregation (patch 0054).
// Extracts the production darwin_va_* and darwin_allocate_iova implementations directly
// from patched tu_knl_darwin.cc and exercises real BST/RB-tree lookups and WindowServer
// peak-and-drain fragmentation workloads under ASan + UBSan.

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <vector>

#ifndef container_of
#define container_of(ptr, type, field) \
   ((type *)((char *)(ptr) - offsetof(type, field)))
#endif

static constexpr uint64_t os_page_size = 4096;

enum VkResult {
   VK_SUCCESS = 0,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS = -1000257000,
};

enum tu_bo_alloc_flags {
   TU_BO_ALLOC_NO_FLAGS = 0,
   TU_BO_ALLOC_REPLAYABLE = 1 << 2,
};

#define p_atomic_inc_return(p) __atomic_add_fetch((p), 1, __ATOMIC_RELAXED)
static inline void mesa_loge(const char *, ...) {}

// Minimal binary search tree implementing Mesa's src/util/rb_tree.h interface
// (including real left/right/parent links used by darwin_va_smallest_fit and
// darwin_va_hole_at_or_below, plus rb_tree_first/last and rb_node_next/prev).
struct rb_node {
   struct rb_node *left;
   struct rb_node *right;
   struct rb_node *parent;
};

struct rb_tree {
   struct rb_node *root;
};

#define rb_node_data(type, node, field) container_of(node, type, field)

static inline void rb_tree_init(struct rb_tree *T) { T->root = nullptr; }

static inline struct rb_node *rb_tree_first(struct rb_tree *T)
{
   struct rb_node *n = T->root;
   while (n && n->left)
      n = n->left;
   return n;
}

static inline struct rb_node *rb_tree_last(struct rb_tree *T)
{
   struct rb_node *n = T->root;
   while (n && n->right)
      n = n->right;
   return n;
}

static inline struct rb_node *rb_node_next(struct rb_node *n)
{
   if (!n)
      return nullptr;
   if (n->right) {
      n = n->right;
      while (n->left)
         n = n->left;
      return n;
   }
   while (n->parent && n == n->parent->right)
      n = n->parent;
   return n->parent;
}

static inline struct rb_node *rb_node_prev(struct rb_node *n)
{
   if (!n)
      return nullptr;
   if (n->left) {
      n = n->left;
      while (n->right)
         n = n->right;
      return n;
   }
   while (n->parent && n == n->parent->left)
      n = n->parent;
   return n->parent;
}

template <typename Cmp>
static inline void rb_tree_insert(struct rb_tree *T, struct rb_node *node, Cmp cmp)
{
   node->left = node->right = node->parent = nullptr;
   struct rb_node **link = &T->root;
   struct rb_node *parent = nullptr;
   while (*link) {
      parent = *link;
      // Match Mesa rb_tree_insert: cmp(existing, new) < 0 puts new on the left.
      if (cmp(parent, node) < 0)
         link = &parent->left;
      else
         link = &parent->right;
   }
   node->parent = parent;
   *link = node;
}

static inline void rb_transplant(struct rb_tree *T, struct rb_node *u, struct rb_node *v)
{
   if (!u->parent)
      T->root = v;
   else if (u == u->parent->left)
      u->parent->left = v;
   else
      u->parent->right = v;
   if (v)
      v->parent = u->parent;
}

static inline void rb_tree_remove(struct rb_tree *T, struct rb_node *z)
{
   if (!z->left) {
      rb_transplant(T, z, z->right);
   } else if (!z->right) {
      rb_transplant(T, z, z->left);
   } else {
      struct rb_node *y = z->right;
      while (y->left)
         y = y->left;
      if (y->parent != z) {
         rb_transplant(T, y, y->right);
         y->right = z->right;
         y->right->parent = y;
      }
      rb_transplant(T, z, y);
      y->left = z->left;
      y->left->parent = y;
   }
   z->left = z->right = z->parent = nullptr;
}

struct darwin_va_hole {
   struct rb_node by_address;
   struct rb_node by_size;
   uint64_t start;
   uint64_t size;
};

struct darwin_va {
   struct rb_tree address;
   struct rb_tree size;
   bool seeded;
   uint64_t allocs, frees, merges, holes, used;
};

struct tu_physical_device {
   uint64_t va_start;
   uint64_t va_size;
};

struct tu_device {
   struct tu_physical_device *physical_device;
};

static struct darwin_va darwin_conn_va;
static pthread_mutex_t darwin_va_lock = PTHREAD_MUTEX_INITIALIZER;

#include "tu_va_slice.inc"

static void free_iova(uint64_t iova, uint64_t size)
{
   pthread_mutex_lock(&darwin_va_lock);
   darwin_va_free(&darwin_conn_va, iova, size);
   pthread_mutex_unlock(&darwin_va_lock);
}

static void reset_va()
{
   while (struct rb_node *n = rb_tree_first(&darwin_conn_va.address))
      darwin_va_del(&darwin_conn_va, rb_node_data(struct darwin_va_hole, n, by_address));
   memset(&darwin_conn_va, 0, sizeof(darwin_conn_va));
   rb_tree_init(&darwin_conn_va.address);
   rb_tree_init(&darwin_conn_va.size);
}

static uint64_t largest_hole()
{
   struct rb_node *last = rb_tree_last(&darwin_conn_va.size);
   return last ? rb_node_data(struct darwin_va_hole, last, by_size)->size : 0;
}

static void test_basic_segregation_and_boundary()
{
   reset_va();
   struct tu_physical_device pdev = {0x20000000ull, 0xe0000000ull};   // 3.50 GiB WindowServer slot 0
   struct tu_device dev = {&pdev};

   uint64_t a_small1 = 0, a_small_1m = 0, a_large_1m4k = 0, a_large_64m = 0;
   assert(darwin_allocate_iova(&dev, 16ull << 10, 0, TU_BO_ALLOC_NO_FLAGS, &a_small1) == VK_SUCCESS);
   assert(darwin_allocate_iova(&dev, 1ull << 20, 0, TU_BO_ALLOC_NO_FLAGS, &a_small_1m) == VK_SUCCESS);
   assert(darwin_allocate_iova(&dev, (1ull << 20) + 4096, 0, TU_BO_ALLOC_NO_FLAGS, &a_large_1m4k) == VK_SUCCESS);
   assert(darwin_allocate_iova(&dev, 64ull << 20, 0, TU_BO_ALLOC_NO_FLAGS, &a_large_64m) == VK_SUCCESS);

   // Small BOs (<= 1 MiB) pack strictly at the top of the window; > 1 MiB start from the bottom.
   assert(a_small1 == 0x100000000ull - (16ull << 10));
   assert(a_small_1m == a_small1 - (1ull << 20));
   assert(a_large_1m4k == 0x20000000ull);
   assert(a_large_64m == 0x20000000ull + (1ull << 20) + 4096);

   // Freeing the first large BO leaves a hole at the low end; a new small BO MUST NOT pin inside that low hole!
   free_iova(a_large_1m4k, (1ull << 20) + 4096);
   uint64_t a_small2 = 0;
   assert(darwin_allocate_iova(&dev, 8ull << 10, 0, TU_BO_ALLOC_NO_FLAGS, &a_small2) == VK_SUCCESS);
   assert(a_small2 == a_small_1m - (8ull << 10));

   // Replayable with client_iova == 0 uses best-fit high (smallest fitting hole -> the freed 1 MiB + 4 KiB low hole),
   // distinct from non-replayable <= 1 MiB (highest-address hole via darwin_va_alloc_high).
   uint64_t a_rep0 = 0;
   assert(darwin_allocate_iova(&dev, 32ull << 10, 0, TU_BO_ALLOC_REPLAYABLE, &a_rep0) == VK_SUCCESS);
   assert(a_rep0 == a_large_1m4k + (1ull << 20) + 4096 - (32ull << 10));

   // Replayable explicit client_iova still works cleanly.
   const uint64_t pinned = 0x80000000ull;
   uint64_t got = 0;
   assert(darwin_allocate_iova(&dev, 64ull << 10, pinned, TU_BO_ALLOC_REPLAYABLE, &got) == VK_SUCCESS && got == pinned);
   assert(darwin_allocate_iova(&dev, 64ull << 10, pinned, TU_BO_ALLOC_REPLAYABLE, &got) ==
          VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS);

   // Exhaustion returns VK_ERROR_OUT_OF_DEVICE_MEMORY and sets *iova = 0.
   uint64_t too_big = 0xdeadbeefull;
   assert(darwin_allocate_iova(&dev, 4ull << 30, 0, TU_BO_ALLOC_NO_FLAGS, &too_big) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(too_big == 0);

   free_iova(pinned, 64ull << 10);
   free_iova(a_rep0, 32ull << 10);
   free_iova(a_small2, 8ull << 10);
   free_iova(a_large_64m, 64ull << 20);
   free_iova(a_small_1m, 1ull << 20);
   free_iova(a_small1, 16ull << 10);
   assert(darwin_conn_va.used == 0 && darwin_conn_va.holes == 1 && largest_hole() == pdev.va_size);
}

static void test_high_alloc_multi_hole_alignment_and_fallback()
{
   reset_va();
   struct darwin_va *va = &darwin_conn_va;

   // Invalid arguments and empty tree return 0.
   assert(darwin_va_alloc_high(va, 0, 4096) == 0);
   assert(darwin_va_alloc_high(va, 4096, 0) == 0);
   assert(darwin_va_alloc_high(va, 4096, 6144) == 0);
   assert(darwin_va_alloc_high(va, 4096, 4096) == 0);

   // Multi-hole rb_node_prev traversal:
   //   low  hole: [0x20000000, 0x20100000) (1 MiB)
   //   mid  hole: [0x60000000, 0x60020000) (128 KiB)
   //   high hole: [0x90000000, 0x90004000) (16 KiB - too small for 64 KiB)
   assert(darwin_va_add(va, 0x20000000ull, 1ull << 20));
   assert(darwin_va_add(va, 0x60000000ull, 128ull << 10));
   assert(darwin_va_add(va, 0x90000000ull, 16ull << 10));
   // OOM early-out via rb_tree_last(&va->size): asking for > 1 MiB returns 0 without modifying holes.
   assert(darwin_va_alloc_high(va, 2ull << 20, 4096) == 0 && va->holes == 3);

   // 64 KiB must skip the 16 KiB top hole via rb_node_prev and carve from the top of the 128 KiB middle hole.
   const uint64_t got_mid = darwin_va_alloc_high(va, 64ull << 10, 4096);
   assert(got_mid == 0x60010000ull);
   // 16 KiB still fits in the top hole.
   const uint64_t got_top = darwin_va_alloc_high(va, 16ull << 10, 4096);
   assert(got_top == 0x90000000ull);

   // Alignment skip (at < hole->start): unaligned 64 KiB high hole [0x80001000, 0x80011000) rounds down to
   // 0x80000000 < hole->start under 64 KiB alignment, so it skips via rb_node_prev to [0x60000000, 0x60010000).
   assert(darwin_va_add(va, 0x80001000ull, 64ull << 10));
   const uint64_t got_aligned = darwin_va_alloc_high(va, 64ull << 10, 64ull << 10);
   assert(got_aligned == 0x60000000ull);

   // Now only the unaligned 64 KiB high hole [0x80001000, 0x80011000) and the 1 MiB low hole remain.
   // A second 64 KiB / 64 KiB-aligned request skips the unaligned high hole and falls back to the top of the low hole.
   const uint64_t got_low_fallback = darwin_va_alloc_high(va, 64ull << 10, 64ull << 10);
   assert(got_low_fallback == 0x200f0000ull);

   // A 128 KiB / 4 KiB-aligned request skips the 64 KiB high hole and also falls back into the low hole when high is full.
   const uint64_t got_low_full = darwin_va_alloc_high(va, 128ull << 10, 4096);
   assert(got_low_full == 0x200d0000ull);

   // Post-loop alignment exhaustion: biggest hole >= size passes early-out, yet no hole satisfies at >= hole->start.
   reset_va();
   assert(darwin_va_add(va, 0x80001000ull, 64ull << 10));
   assert(darwin_va_alloc_high(va, 64ull << 10, 64ull << 10) == 0 && va->holes == 1);

   reset_va();
}

static void test_windowserver_peak_and_drain_no_fragmentation()
{
   reset_va();
   // WindowServer slot 0 on pagani-gpu-va=256: 3.50 GiB [0x20000000, 0x100000000).
   struct tu_physical_device pdev = {0x20000000ull, 0xe0000000ull};
   struct tu_device dev = {&pdev};

   struct Alloc {
      uint64_t iova;
      uint64_t size;
   };
   std::vector<Alloc> long_lived_large, transient_large, cached_small;

   // 1. Baseline compositor surfaces (~1.0 GiB live).
   const uint64_t base_sizes[] = {96ull << 20, 96ull << 20, 64ull << 20, 56ull << 20, 32ull << 20, 32ull << 20,
                                  32ull << 20, 28ull << 20, 28ull << 20, 24ull << 20, 24ull << 20, 16ull << 20};
   for (int round = 0; round < 2; ++round) {
      for (uint64_t sz : base_sizes) {
         uint64_t addr = 0;
         assert(darwin_allocate_iova(&dev, sz, 0, TU_BO_ALLOC_NO_FLAGS, &addr) == VK_SUCCESS);
         long_lived_large.push_back({addr, sz});
      }
   }

   // 2. Transient 4K video peak: interleave transient 12-64 MiB surfaces with tiny 8K/16K/32K/128K BOs
   //    (recycling some small BOs mid-loop so high-zone holes exercise rb_node_prev alongside cached small BOs).
   const uint64_t small_sizes[] = {8ull << 10, 16ull << 10, 16ull << 10, 32ull << 10, 128ull << 10};
   const uint64_t video_sizes[] = {12ull << 20, 24ull << 20, 32ull << 20, 64ull << 20};
   for (unsigned i = 0; i < 48; ++i) {
      uint64_t laddr = 0;
      const uint64_t lsz = video_sizes[i % 4];
      assert(darwin_allocate_iova(&dev, lsz, 0, TU_BO_ALLOC_NO_FLAGS, &laddr) == VK_SUCCESS);
      transient_large.push_back({laddr, lsz});
      // Periodically free an older transient surface so holes exist before the next small BO burst.
      if (i >= 4 && (i % 2 == 0)) {
         Alloc old = transient_large.front();
         transient_large.erase(transient_large.begin());
         free_iova(old.iova, old.size);
      }
      // Free one older small BO every 4 rounds to create high-zone holes that larger small BOs skip via rb_node_prev.
      if (i >= 4 && (i % 4 == 0) && !cached_small.empty()) {
         Alloc old_s = cached_small.front();
         cached_small.erase(cached_small.begin());
         free_iova(old_s.iova, old_s.size);
      }
      for (unsigned j = 0; j < 16; ++j) {
         uint64_t saddr = 0;
         const uint64_t ssz = small_sizes[(i + j) % 5];
         assert(darwin_allocate_iova(&dev, ssz, 0, TU_BO_ALLOC_NO_FLAGS, &saddr) == VK_SUCCESS);
         cached_small.push_back({saddr, ssz});
      }
   }

   // 3. Drain all transient video surfaces while keeping all remaining cached small BOs pinned.
   for (const Alloc &a : transient_large)
      free_iova(a.iova, a.size);
   transient_large.clear();

   const uint64_t free_bytes = pdev.va_size - darwin_conn_va.used;
   const uint64_t max_hole = largest_hole();
   // Without segregation, cached_small pins across freed video holes shatter max_hole far below free_bytes.
   // With segregation, every cached small BO stays in the high zone (at most tiny holes between small BOs),
   // leaving one contiguous > 2 GiB hole for large surfaces (within 1 MiB of total free_bytes).
   assert(max_hole + (1ull << 20) >= free_bytes);
   assert(max_hole > (2000ull << 20));

   // 4. Subsequent 64 MiB RGBA16Float HDR composite target allocation succeeds easily below the small zone.
   uint64_t hdr = 0;
   assert(darwin_allocate_iova(&dev, 64ull << 20, 0, TU_BO_ALLOC_NO_FLAGS, &hdr) == VK_SUCCESS);
   uint64_t min_small = UINT64_MAX;
   for (const Alloc &a : cached_small)
      if (a.iova < min_small) min_small = a.iova;
   assert(hdr + (64ull << 20) <= min_small);

   free_iova(hdr, 64ull << 20);
   for (const Alloc &a : long_lived_large)
      free_iova(a.iova, a.size);
   for (const Alloc &a : cached_small)
      free_iova(a.iova, a.size);
   assert(darwin_conn_va.used == 0 && darwin_conn_va.holes == 1 && largest_hole() == pdev.va_size);
}

int main()
{
   test_basic_segregation_and_boundary();
   test_high_alloc_multi_hole_alignment_and_fallback();
   test_windowserver_peak_and_drain_no_fragmentation();
   std::puts("test_va_segregation: PASS");
   return 0;
}
