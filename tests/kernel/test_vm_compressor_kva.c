// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for runtime compressor KVA budgeting (vm_compressor_kva_policy.h).

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "vm_compressor_kva_policy.h"

#define KiB(n) ((uint64_t)(n) << 10)
#define MiB(n) ((uint64_t)(n) << 20)
#define GiB(n) ((uint64_t)(n) << 30)

static const uint64_t kPage4K = KiB(4);
static const uint64_t kPage16K = KiB(16);
static const uint32_t kSegBuf = (uint32_t)KiB(64);
static const uint32_t kSegAlloc4K = (uint32_t)(KiB(64) + KiB(4));
static const uint32_t kSegAlloc16K = (uint32_t)(KiB(64) + KiB(16));
static const uint32_t kSegAllocX86 = (uint32_t)KiB(64);
static const uint32_t kEntrySize = 8U;

static uint32_t
stock_macos_segments(uint64_t max_mem, uint32_t seg_allocsize)
{
	uint64_t pool;
	if (max_mem <= GiB(4)) {
		pool = 16ULL * max_mem;
	} else if (max_mem <= GiB(8)) {
		pool = 8ULL * max_mem;
	} else if (max_mem <= GiB(32)) {
		pool = 4ULL * max_mem;
	} else {
		pool = 2ULL * max_mem;
	}
	if (pool > GiB(192)) {
		pool = GiB(192);
	}
	return (uint32_t)(pool / seg_allocsize);
}

/*
 * Simulate kmem_add_extra_claims() in osfmk/vm/vm_kern.c and verify:
 * 1. compressor_size <= avail_va / 2 (exact page-aligned claim).
 * 2. When capped, adding even 1 more segment exceeds avail_va / 2 (maximal fit).
 * 3. Remaining free_size >= avail_va / 2 for kmem_ptr + kmem_data with zero
 *    unsigned underflow and all kmem_add_extra_claims assertions satisfied.
 */
static void
verify_kmem_scenario(uint64_t free_size, uint64_t other_claims, uint64_t max_mem,
    uint32_t seg_allocsize, uint64_t fixed_overhead, uint64_t map_page_size,
    uint32_t kmem_ptr_ranges, bool expect_capped)
{
	assert(free_size > other_claims);
	uint64_t avail_va = free_size - other_claims;
	uint32_t stock_segs = stock_macos_segments(max_mem, seg_allocsize);

	uint32_t capped = vm_compressor_kva_cap_segments(avail_va, stock_segs,
	    seg_allocsize, kEntrySize, fixed_overhead, map_page_size);
	assert(capped > 0);
	assert(capped <= stock_segs);

	uint64_t comp_size = vm_compressor_kva_total_size(capped, seg_allocsize,
	    kEntrySize, fixed_overhead, map_page_size);
	assert((comp_size & (map_page_size - 1ULL)) == 0);
	assert(comp_size <= avail_va / 2ULL);

	if (expect_capped) {
		assert(capped < stock_segs);
		uint64_t next_size = vm_compressor_kva_total_size(capped + 1U,
		    seg_allocsize, kEntrySize, fixed_overhead, map_page_size);
		assert(next_size > avail_va / 2ULL);
	} else {
		assert(capped == stock_segs);
	}

	uint64_t total_claims = other_claims + comp_size;
	assert(total_claims < free_size);
	uint64_t rem = free_size - total_claims;
	assert(rem >= avail_va - (avail_va / 2ULL));

	/* Mirror kmem_add_extra_claims() ptr/data range split assertions. */
	uint64_t ptr_range_size = vm_compressor_kva_round_page(
	    rem / (uint64_t)(kmem_ptr_ranges * 2U + 1U), map_page_size);
	uint64_t ptr_total = (uint64_t)kmem_ptr_ranges * ptr_range_size;
	assert(ptr_total < rem);
	uint64_t data_rem = rem - ptr_total;
	uint64_t data_each = (data_rem / 2ULL) & ~(map_page_size - 1ULL);
	assert(ptr_total + 2ULL * data_each <= rem);
}

static void
test_4k_arm64_matrix(void)
{
	/*
	 * 48 GiB 4 KiB arm64 VA window with XNU_VM_GUEST (12 GiB zone map,
	 * ~14.5 GiB total non-compressor claims including kmem_io) across
	 * 4/8/12/16/24/28 GiB RAM, with/without outside DRAM, excluded holes,
	 * and 0..1 GiB physmap KASLR slide.
	 */
	const uint64_t window_48g = GiB(48);
	const uint64_t kext_map = GiB(2);
	const uint64_t other_guest = GiB(14) + MiB(512);
	const uint64_t other_non_guest = GiB(26) + MiB(512); /* 24 GiB ZONE_MAP_VA_SIZE */

	/* 12 GiB OPD2413 (~10 GiB aperture + 0..1 GiB slide + excluded holes). */
	verify_kmem_scenario(window_48g - GiB(10) - kext_map, other_guest,
	    GiB(12), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(12) - kext_map - GiB(1), other_guest,
	    GiB(12), kSegAlloc4K, kSegBuf, kPage4K, 1, true);

	/* 16 GiB OPD2413 (outside DRAM + excluded holes) and 16 GiB VM (full aperture). */
	verify_kmem_scenario(window_48g - GiB(14) - kext_map, other_guest,
	    GiB(16), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(16) - kext_map - GiB(1), other_guest,
	    GiB(16), kSegAlloc4K, kSegBuf, kPage4K, 1, true);

	/* 4 GiB, 8 GiB, 24 GiB, 28 GiB VMs (no outside DRAM): zero underflow. */
	verify_kmem_scenario(window_48g - GiB(4) - kext_map, other_guest,
	    GiB(4), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(8) - kext_map, other_guest,
	    GiB(8), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(24) - kext_map, other_guest,
	    GiB(24), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(28) - kext_map, other_guest,
	    GiB(28), kSegAlloc4K, kSegBuf, kPage4K, 1, true);

	/* !XNU_VM_GUEST (24 GiB zone map) on 8 GiB and 16 GiB RAM. */
	verify_kmem_scenario(window_48g - GiB(8) - kext_map, other_non_guest,
	    GiB(8), kSegAlloc4K, kSegBuf, kPage4K, 1, true);
	verify_kmem_scenario(window_48g - GiB(16) - kext_map, other_non_guest,
	    GiB(16), kSegAlloc4K, kSegBuf, kPage4K, 1, true);

	/* KTRR/CTRR 80 GiB heap scales automatically without a hardcoded ceiling. */
	uint64_t ktrr_free = GiB(80) - GiB(16) - kext_map;
	uint64_t ktrr_avail = ktrr_free - other_guest;
	verify_kmem_scenario(ktrr_free, other_guest,
	    GiB(16), kSegAlloc4K, kSegBuf, kPage4K, 3, true);
	uint32_t ktrr_segs = vm_compressor_kva_cap_segments(ktrr_avail,
	    stock_macos_segments(GiB(16), kSegAlloc4K), kSegAlloc4K, kEntrySize,
	    kSegBuf, kPage4K);
	assert(vm_compressor_kva_total_size(ktrr_segs, kSegAlloc4K, kEntrySize,
	    kSegBuf, kPage4K) > GiB(20));

	/* RECORD_THE_COMPRESSED_DATA extra fixed overhead is respected exactly. */
	uint64_t record_overhead = kSegBuf + kSegAlloc4K + 2ULL * kPage4K;
	verify_kmem_scenario(window_48g - GiB(16) - kext_map, other_guest,
	    GiB(16), kSegAlloc4K, record_overhead, kPage4K, 1, true);
}

static void
test_large_va_passthrough(void)
{
	/* Apple Silicon ARM_LARGE_MEMORY (~2 TiB KVA) is an exact no-op. */
	verify_kmem_scenario(GiB(1800), GiB(64), GiB(16), kSegAlloc16K,
	    kSegBuf, kPage16K, 3, false);
	verify_kmem_scenario(GiB(1800), GiB(64), GiB(64), kSegAlloc16K,
	    kSegBuf, kPage16K, 3, false);
	verify_kmem_scenario(GiB(1800), GiB(64), GiB(192), kSegAlloc16K,
	    kSegBuf, kPage16K, 3, false);

	/*
	 * macOS x86_64 (~512 GiB kernel_map, 128 GiB ZONE_MAP_VA_SIZE -> ~132 GiB
	 * non-compressor claims): <= 64 GiB RAM (128 GiB stock pool) passes
	 * through unchanged; 96 GiB RAM (192 GiB stock pool) is safely bounded.
	 */
	verify_kmem_scenario(GiB(500), GiB(132), GiB(16), kSegAllocX86,
	    kSegBuf, kPage4K, 3, false);
	verify_kmem_scenario(GiB(500), GiB(132), GiB(64), kSegAllocX86,
	    kSegBuf, kPage4K, 3, false);
	verify_kmem_scenario(GiB(500), GiB(132), GiB(96), kSegAllocX86,
	    kSegBuf, kPage4K, 3, true);

	/* Never increases a small current_segments count even when avail_va is huge. */
	assert(vm_compressor_kva_cap_segments(GiB(100), 1000U, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K) == 1000U);
}

static void
test_tight_and_degenerate_bounds(void)
{
	const uint32_t big_segs = 500000U;
	const uint64_t min_one_seg = vm_compressor_kva_total_size(1U, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K);

	/* Zero or tiny avail_va must never clamp upward or underflow. */
	assert(vm_compressor_kva_cap_segments(0, big_segs, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K) == 0);
	assert(vm_compressor_kva_cap_segments(kPage4K, big_segs, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K) == 0);
	assert(vm_compressor_kva_cap_segments(2ULL * kSegBuf, big_segs, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K) == 0);
	assert(vm_compressor_kva_cap_segments(2ULL * min_one_seg - 1ULL, big_segs,
	    kSegAlloc4K, kEntrySize, kSegBuf, kPage4K) == 0);

	/* Exact boundary for 1 segment. */
	assert(vm_compressor_kva_cap_segments(2ULL * min_one_seg, big_segs,
	    kSegAlloc4K, kEntrySize, kSegBuf, kPage4K) == 1U);

	/* Tight 512 MiB remaining VA still succeeds without underflow. */
	verify_kmem_scenario(GiB(15), GiB(15) - MiB(512), GiB(16),
	    kSegAlloc4K, kSegBuf, kPage4K, 1, true);

	/* Invalid inputs fail closed to 0. */
	assert(vm_compressor_kva_cap_segments(GiB(16), 0, kSegAlloc4K,
	    kEntrySize, kSegBuf, kPage4K) == 0);
	assert(vm_compressor_kva_cap_segments(GiB(16), big_segs, 0,
	    kEntrySize, kSegBuf, kPage4K) == 0);
	assert(vm_compressor_kva_cap_segments(GiB(16), big_segs, kSegAlloc4K,
	    kEntrySize, kSegBuf, 0) == 0);
	assert(vm_compressor_kva_cap_segments(GiB(16), big_segs, kSegAlloc4K,
	    kEntrySize, kSegBuf, 4095ULL) == 0);

	/* Monotone saturation on uint64_t overflow (never rounds down below val). */
	assert(vm_compressor_kva_round_page(UINT64_MAX, kPage4K) == UINT64_MAX);
	assert(vm_compressor_kva_round_page(UINT64_MAX - kPage4K + 2ULL, kPage4K) == UINT64_MAX);
	assert(vm_compressor_kva_round_page(UINT64_MAX - kPage4K + 1ULL, kPage4K) ==
	    (UINT64_MAX & ~(kPage4K - 1ULL)));
	assert(vm_compressor_kva_total_size(UINT32_MAX, UINT32_MAX, UINT32_MAX,
	    UINT64_MAX, kPage4K) == UINT64_MAX);
}

int
main(void)
{
	test_4k_arm64_matrix();
	test_large_va_passthrough();
	test_tight_and_degenerate_bounds();
	return 0;
}
