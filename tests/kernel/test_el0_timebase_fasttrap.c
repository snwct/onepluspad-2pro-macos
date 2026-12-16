// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "arm64_timebase_fasttrap_policy.h"

static uint64_t
ref_scale_5_4(uint64_t counter)
{
	return (counter / 4ULL) * 5ULL + ((counter % 4ULL) * 5ULL) / 4ULL;
}

static void
test_kdebug_typefilter_gate(void)
{
	uint8_t tf[8192];
	memset(tf, 0, sizeof(tf));

	assert(ARM64_FASTTRAP_KDBG_SYNC_ARM_CSC == 0x0103);
	assert(ARM64_FASTTRAP_KDBG_SYNC_ARM_BYTE == 32);
	assert(ARM64_FASTTRAP_KDBG_SYNC_ARM_BIT == 3);

	/* kdebug disabled or non-TRACE bits only (e.g., KDEBUG_ENABLE_PPT = 0x08). */
	assert(!arm64_fasttrap_kdebug_traced(0u, 1u, NULL));
	assert(!arm64_fasttrap_kdebug_traced(0x08u, 1u, NULL));
	assert(!arm64_fasttrap_kdebug_traced(0x01u, ARM64_FASTTRAP_KDEMIT_DISABLE, NULL));

	/* Realistic macOS tailspind typefilter: S0x0180, S0x01a1, S0x01a4, S0x01b2, C0x03. */
	tf[0x0180 >> 3] |= (uint8_t)(1u << (0x0180 & 7));
	tf[0x01a1 >> 3] |= (uint8_t)(1u << (0x01a1 & 7));
	tf[0x01a4 >> 3] |= (uint8_t)(1u << (0x01a4 & 7));
	tf[0x01b2 >> 3] |= (uint8_t)(1u << (0x01b2 & 7));
	memset(&tf[0x03 * 32], 0xff, 32);
	/* Adjacent bits in byte 32 (0x0100..0x0102, 0x0104..0x0107) must not trip bit 3. */
	tf[32] = (uint8_t)(0xffu & ~(1u << 3));
	assert(!arm64_fasttrap_kdebug_traced(0x01u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tf));

	/* Enabling CSC 0x0103 (DBG_MACH_EXCP_SYNC_ARM) must force slow-path fallback. */
	tf[32] |= (uint8_t)(1u << 3);
	assert(arm64_fasttrap_kdebug_traced(0x01u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tf));

	/* NULL typefilter or non-typefilter emit modes (ALL=1, RANGE=3, EXACT=4) must fall back. */
	assert(arm64_fasttrap_kdebug_traced(0x01u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, NULL));
	assert(arm64_fasttrap_kdebug_traced(0x01u, 1u, tf));
	assert(arm64_fasttrap_kdebug_traced(0x01u, 3u, tf));
	assert(arm64_fasttrap_kdebug_traced(0x01u, 4u, tf));
}

static void
test_esr_and_classify(void)
{
	const uint64_t esr_svc64_swi80 = (0x15ULL << 26) | (1ULL << 25) | 0x80ULL;
	uint8_t tailspin_tf[8192];
	memset(tailspin_tf, 0, sizeof(tailspin_tf));
	tailspin_tf[0x0180 >> 3] = 0x01u;

	assert(ARM64_FASTTRAP_ESR_SVC64_SWI80 == esr_svc64_swi80);
	assert((((uint64_t)ARM64_FASTTRAP_ESR_SVC64_SWI80_HI << 16) |
	    (uint64_t)ARM64_FASTTRAP_ESR_SVC64_SWI80_LO) == esr_svc64_swi80);

	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_SCALE_5TO4);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -4, true, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_SCALE_5TO4);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 1,
	    ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_SCALE_5TO4);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -4, true, 1,
	    ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_SCALE_5TO4);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 1, 1) ==
	    ARM64_FASTTRAP_SCALE_1TO1);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -4, true, 0, 0, NULL, 0, 0, 1, 1) ==
	    ARM64_FASTTRAP_SCALE_1TO1);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 5, 5) ==
	    ARM64_FASTTRAP_SCALE_1TO1);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 4, 4) ==
	    ARM64_FASTTRAP_SCALE_1TO1);

	assert(arm64_fasttrap_classify(esr_svc64_swi80, -4, false, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, false, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_SCALE_5TO4);

	const int32_t bad_traps[] = { 0, 1, -1, -2, -5, -10, -29, -31, 0x7fffffff, INT32_MIN };
	for (size_t i = 0; i < sizeof(bad_traps) / sizeof(bad_traps[0]); i++) {
		assert(arm64_fasttrap_classify(esr_svc64_swi80, bad_traps[i], true,
		    0, 0, NULL, 0, 0, 5, 4) == ARM64_FASTTRAP_FALLBACK);
	}

	assert(arm64_fasttrap_classify(esr_svc64_swi80 ^ 1ULL, -3, true, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80 | (1ULL << 32), -3, true, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80 & ~(1ULL << 25), -3, true, 0, 0, NULL, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify((0x24ULL << 26) | (1ULL << 25) | 0x80ULL, -3, true,
	    0, 0, NULL, 0, 0, 5, 4) == ARM64_FASTTRAP_FALLBACK);

	/* Active untyped kdebug, range/exact kdebug, or CSC 0x0103 typefilter bit -> fallback. */
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 1, 1, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 1, 3, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 1, 4, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	tailspin_tf[32] |= (uint8_t)(1u << 3);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 1,
	    ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tailspin_tf, 0, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);

	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 1, 0, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 1, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -4, true, 0, 0, NULL, 0, 0x80u, 5, 4) ==
	    ARM64_FASTTRAP_FALLBACK);

	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 4, 5) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 3, 2) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 5, 3) ==
	    ARM64_FASTTRAP_FALLBACK);
	assert(arm64_fasttrap_classify(esr_svc64_swi80, -3, true, 0, 0, NULL, 0, 0, 10, 8) ==
	    ARM64_FASTTRAP_FALLBACK);
}

static void
test_timebase_scaling_and_offsets(void)
{
	for (uint64_t c = 0; c <= 100000ULL; c++) {
		uint64_t fast = arm64_timebase_from_counter_with_base(c, 5, 4, 0);
		assert(fast == ref_scale_5_4(c));
	}

	const uint64_t edges[] = {
		0ULL, 1ULL, 2ULL, 3ULL, 4ULL, 5ULL, 7ULL, 8ULL,
		0x00000000ffffffffULL, 0x0000000100000000ULL,
		0x123456789abcdef0ULL, 0x123456789abcdef1ULL,
		0x123456789abcdef2ULL, 0x123456789abcdef3ULL,
		0x3fffffffffffffffULL, 0x4000000000000000ULL,
		0xccccccccccccccccULL, 0xcccccccccccccccdULL,
		0xfffffffffffffffcULL, 0xfffffffffffffffdULL,
		0xfffffffffffffffeULL, 0xffffffffffffffffULL,
	};
	for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
		uint64_t c = edges[i];
		uint64_t base = 0x100000000ULL + i * 19200000ULL;
		uint64_t asleep = 24000000ULL * (i + 1ULL);

		assert(arm64_timebase_from_counter_with_base(c, 5, 4, base) ==
		    ref_scale_5_4(c) + base);
		assert(arm64_conttime_from_counter(c, 5, 4, base, asleep) ==
		    ref_scale_5_4(c) + base + asleep);

		assert(arm64_timebase_from_counter_with_base(c, 1, 1, base) == c + base);
		assert(arm64_conttime_from_counter(c, 1, 1, base, asleep) == c + base + asleep);

		uint64_t ref32 = (c / 2ULL) * 3ULL + ((c % 2ULL) * 3ULL) / 2ULL;
		assert(arm64_timebase_from_counter_with_base(c, 3, 2, base) == ref32 + base);
	}

	assert(arm64_timebase_from_counter_with_base(19200000ULL, 5, 4, 1000ULL) == 24001000ULL);
	assert(arm64_conttime_from_counter(19200000ULL, 5, 4, 1000ULL, 48000000ULL) == 72001000ULL);
}

int
main(void)
{
	test_kdebug_typefilter_gate();
	test_esr_and_classify();
	test_timebase_scaling_and_offsets();
	printf("test_el0_timebase_fasttrap: PASS\n");
	return 0;
}
