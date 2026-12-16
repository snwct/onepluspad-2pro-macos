// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64_bcopy_phys_policy.h"

#define TEST_PAGE_SIZE          4096ULL
#define TEST_PP_ATTR_WIMG_MASK  0x003fu
#define TEST_VM_WIMG_MASK       0x00ffu
#define TEST_VM_WIMG_DEFAULT    0x0002u
#define TEST_VM_WIMG_WCOMB      0x0006u
#define TEST_VM_WIMG_IO         0x0007u
#define TEST_VM_WIMG_WTHRU      0x000bu
#define TEST_VM_WIMG_INNERWBACK 0x0012u
#define TEST_PP_ATTR_EXTRA_BITS 0xffc0u

static void
test_pp_attr_wimg_classification(void)
{
	assert(arm64_pp_attr_is_default_wimg(0x0000u, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(arm64_pp_attr_is_default_wimg(TEST_PP_ATTR_EXTRA_BITS, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(arm64_pp_attr_is_default_wimg(TEST_VM_WIMG_DEFAULT, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(arm64_pp_attr_is_default_wimg((uint16_t)(TEST_PP_ATTR_EXTRA_BITS | TEST_VM_WIMG_DEFAULT),
	    TEST_PP_ATTR_WIMG_MASK, TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));

	assert(!arm64_pp_attr_is_default_wimg(TEST_VM_WIMG_WCOMB, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(!arm64_pp_attr_is_default_wimg(TEST_VM_WIMG_IO, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(!arm64_pp_attr_is_default_wimg(TEST_VM_WIMG_WTHRU, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
	assert(!arm64_pp_attr_is_default_wimg(TEST_VM_WIMG_INNERWBACK, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT));
}

static void
test_contiguous_wimg_runs(void)
{
	enum { NPAGES = 300 };
	volatile uint16_t pp_attr_buf[NPAGES];
	volatile uint16_t *pp_attr = pp_attr_buf;

	const uint64_t base = 0x80000000ULL;
	const uint64_t end = base + NPAGES * TEST_PAGE_SIZE;

	for (size_t i = 0; i < NPAGES; i++) {
		pp_attr[i] = (i & 1u) ? (uint16_t)(TEST_PP_ATTR_EXTRA_BITS | TEST_VM_WIMG_DEFAULT) : 0x0300u;
	}

	/* 1 MiB (256 pages) contiguous run coalesces in a single call. */
	uint64_t one_mib = 256ULL * TEST_PAGE_SIZE;
	assert(arm64_bcopy_phys_default_wimg_run(base, one_mib, TEST_PAGE_SIZE,
	    base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == one_mib);

	/* Unaligned start & unaligned multi-page length. */
	assert(arm64_bcopy_phys_default_wimg_run(base + 123ULL, 5ULL * TEST_PAGE_SIZE + 77ULL,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 5ULL * TEST_PAGE_SIZE + 77ULL);

	/* Insert a WCOMB page at index 17 and an IO page at index 20. */
	pp_attr[17] = TEST_VM_WIMG_WCOMB;
	pp_attr[20] = TEST_VM_WIMG_IO;

	uint64_t start10 = base + 10ULL * TEST_PAGE_SIZE + 512ULL;
	uint64_t expected_to_17 = 7ULL * TEST_PAGE_SIZE - 512ULL;
	assert(arm64_bcopy_phys_default_wimg_run(start10, one_mib, TEST_PAGE_SIZE,
	    base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == expected_to_17);

	assert(arm64_bcopy_phys_default_wimg_run(base + 17ULL * TEST_PAGE_SIZE, TEST_PAGE_SIZE,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 0ULL);

	assert(arm64_bcopy_phys_default_wimg_run(base + 18ULL * TEST_PAGE_SIZE, 10ULL * TEST_PAGE_SIZE,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 2ULL * TEST_PAGE_SIZE);

	uint64_t hole = base + 12ULL * TEST_PAGE_SIZE;
	assert(arm64_bcopy_phys_default_wimg_run(start10, one_mib, TEST_PAGE_SIZE,
	    base, hole, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 2ULL * TEST_PAGE_SIZE - 512ULL);

	assert(arm64_bcopy_phys_default_wimg_run(base - TEST_PAGE_SIZE, TEST_PAGE_SIZE,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 0ULL);
	assert(arm64_bcopy_phys_default_wimg_run(end, TEST_PAGE_SIZE,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 0ULL);
	assert(arm64_bcopy_phys_default_wimg_run(base, 0ULL,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 0ULL);
	assert(arm64_bcopy_phys_default_wimg_run(base, TEST_PAGE_SIZE,
	    3000ULL, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == 0ULL);
	assert(arm64_bcopy_phys_default_wimg_run(base + 21ULL * TEST_PAGE_SIZE, UINT64_MAX,
	    TEST_PAGE_SIZE, base, end, pp_attr, TEST_PP_ATTR_WIMG_MASK,
	    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT) == (NPAGES - 21ULL) * TEST_PAGE_SIZE);
}

static void
test_rw_physmap_bounds(void)
{
	const uint64_t pbase = 0xfffffe0020000000ULL;
	const uint64_t pend  = 0xfffffe0420000000ULL;

	assert(arm64_bcopy_phys_dst_in_rw_physmap(pbase, 1024ULL * 1024ULL, pbase, pend, false));
	assert(arm64_bcopy_phys_dst_in_rw_physmap(pend - 4096ULL, 4096ULL, pbase, pend, false));

	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase - 4096ULL, 4096ULL, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(0xfffffd0000000000ULL, 4096ULL, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pend - 4096ULL, 8192ULL, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pend, 4096ULL, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase + 4096ULL, UINT64_MAX, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase, 0ULL, pbase, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase, 4096ULL, 0ULL, pend, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase, 4096ULL, pend, pbase, false));
	assert(!arm64_bcopy_phys_dst_in_rw_physmap(pbase, 4096ULL, pbase, pend, true));
}

static void
test_simulated_mixed_copy_equivalence(void)
{
	enum { NPAGES = 64 };
	const size_t total = NPAGES * TEST_PAGE_SIZE;
	uint8_t *src_mem = malloc(total);
	uint8_t *dst_mem = malloc(total);
	assert(src_mem && dst_mem);

	for (size_t i = 0; i < total; i++) {
		src_mem[i] = (uint8_t)((i * 131u + 17u) & 0xffu);
		dst_mem[i] = 0x5au;
	}

	volatile uint16_t src_attr[NPAGES];
	volatile uint16_t dst_attr[NPAGES];
	for (size_t i = 0; i < NPAGES; i++) {
		src_attr[i] = 0;
		dst_attr[i] = 0;
	}
	src_attr[10] = TEST_VM_WIMG_WCOMB;
	dst_attr[31] = TEST_VM_WIMG_IO;

	const uint64_t base = 0x100000000ULL;
	const uint64_t end = base + total;

	uint64_t src_off = 777ULL;
	uint64_t dst_off = 1333ULL;
	uint64_t rem = 50ULL * TEST_PAGE_SIZE + 99ULL;
	uint64_t s = base + src_off;
	uint64_t d = base + dst_off;
	unsigned int iterations = 0;
	unsigned int copy_windows = 0;

	while (rem > 0) {
		iterations++;
		uint64_t sr = arm64_bcopy_phys_default_wimg_run(s, rem, TEST_PAGE_SIZE,
		    base, end, src_attr, TEST_PP_ATTR_WIMG_MASK,
		    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT);
		uint64_t cnt = sr;
		if (cnt == 0) {
			copy_windows++;
			cnt = TEST_PAGE_SIZE - (s & (TEST_PAGE_SIZE - 1ULL));
		}
		uint64_t dcap = (cnt < rem) ? cnt : rem;
		uint64_t dr = arm64_bcopy_phys_default_wimg_run(d, dcap, TEST_PAGE_SIZE,
		    base, end, dst_attr, TEST_PP_ATTR_WIMG_MASK,
		    TEST_VM_WIMG_MASK, TEST_VM_WIMG_DEFAULT);
		uint64_t cnt2 = dr;
		if (cnt2 == 0) {
			copy_windows++;
			cnt2 = TEST_PAGE_SIZE - (d & (TEST_PAGE_SIZE - 1ULL));
		}
		if (cnt > cnt2) {
			cnt = cnt2;
		}
		if (cnt > rem) {
			cnt = rem;
		}
		memcpy(dst_mem + (d - base), src_mem + (s - base), (size_t)cnt);
		s += cnt;
		d += cnt;
		rem -= cnt;
	}

	assert(memcmp(dst_mem + dst_off, src_mem + src_off, 50ULL * TEST_PAGE_SIZE + 99ULL) == 0);
	assert(dst_mem[dst_off - 1] == 0x5au);
	assert(dst_mem[dst_off + 50ULL * TEST_PAGE_SIZE + 99ULL] == 0x5au);
	assert(iterations <= 8);
	assert(copy_windows >= 2);

	free(src_mem);
	free(dst_mem);
}

int
main(void)
{
	test_pp_attr_wimg_classification();
	test_contiguous_wimg_runs();
	test_rw_physmap_bounds();
	test_simulated_mixed_copy_equivalence();
	printf("test_bcopy_phys_fastpath: PASS\n");
	return 0;
}
