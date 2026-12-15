// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for architectural PAC/SPECRES commpage decoding and exact
// 5/4 timebase fast path (osfmk/arm64/arm64_commpage_timebase_policy.h).

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arm64_commpage_timebase_policy.h"

static uint64_t
make_isar1(uint64_t apa, uint64_t api, uint64_t gpa, uint64_t gpi, uint64_t specres)
{
	return ((apa & 0xfULL) << ARM64_ISAR1_APA_SHIFT) |
	       ((api & 0xfULL) << ARM64_ISAR1_API_SHIFT) |
	       ((gpa & 0xfULL) << ARM64_ISAR1_GPA_SHIFT) |
	       ((gpi & 0xfULL) << ARM64_ISAR1_GPI_SHIFT) |
	       ((specres & 0xfULL) << ARM64_ISAR1_SPECRES_SHIFT);
}

static uint64_t
make_isar2(uint64_t apa3, uint64_t gpa3)
{
	return ((apa3 & 0xfULL) << ARM64_ISAR2_APA3_SHIFT) |
	       ((gpa3 & 0xfULL) << ARM64_ISAR2_GPA3_SHIFT);
}

static uint64_t
generic_timebase_scale(uint64_t counter, uint32_t num, uint32_t den)
{
	if (num == den) {
		return counter;
	}
	const uint64_t n = num, d = den;
	return counter / d * n + counter % d * n / d;
}

static uint32_t
generic_decrementer_unscale(uint32_t dec_value, uint32_t num, uint32_t den)
{
	uint64_t cv = dec_value;
	if (num != den) {
		cv = (cv * (uint64_t)den + (uint64_t)num - 1ULL) / (uint64_t)num;
		if (cv > 0x7fffffffULL) {
			cv = 0x7fffffffULL;
		}
	}
	return (uint32_t)cv;
}

static void
test_pac_and_specres_decoding(void)
{
	/* Apple Silicon IMPDEF PAC (API=5, GPI=1, SPECRES=1, EnRCTX=0) */
	arm64_pac_specres_features_t f = arm64_decode_pac_specres(
	    make_isar1(0, 5, 0, 1, 1), make_isar2(0, 0), 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && f.fpaccombine);
	assert(f.pacimp && f.generic_pac);
	assert(!f.specres && !f.specres2);

	/* Architectural QARMA5 (APA=5, GPA=1, API=0, GPI=0) -> PACIMP must stay 0 */
	f = arm64_decode_pac_specres(make_isar1(5, 0, 1, 0, 1), make_isar2(0, 0), 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && f.fpaccombine);
	assert(!f.pacimp);
	assert(f.generic_pac);
	assert(!f.specres);

	/* Architectural QARMA5 stepping: PAuth1 (1), EPAC (2), PAuth2 (3), FPAC (4) */
	f = arm64_decode_pac_specres(make_isar1(1, 0, 0, 0, 0), 0ULL, 0ULL);
	assert(f.pauth && !f.pauth2 && !f.fpac && !f.fpaccombine && !f.pacimp && !f.generic_pac);

	f = arm64_decode_pac_specres(make_isar1(3, 0, 1, 0, 0), 0ULL, 0ULL);
	assert(f.pauth && f.pauth2 && !f.fpac && !f.fpaccombine && !f.pacimp && f.generic_pac);

	f = arm64_decode_pac_specres(make_isar1(4, 0, 1, 0, 0), 0ULL, 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && !f.fpaccombine && !f.pacimp && f.generic_pac);

	/* Architectural QARMA3 (APA3=5, GPA3=1, API=0, GPI=0) -> PACIMP must stay 0 */
	f = arm64_decode_pac_specres(make_isar1(0, 0, 0, 0, 1), make_isar2(5, 1), 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && f.fpaccombine);
	assert(!f.pacimp);
	assert(f.generic_pac);

	/* Architectural QARMA3 stepping: PAuth1 (1), EPAC (2), PAuth2 (3), FPAC (4) */
	f = arm64_decode_pac_specres(0ULL, make_isar2(1, 0), 0ULL);
	assert(f.pauth && !f.pauth2 && !f.fpac && !f.fpaccombine && !f.pacimp && !f.generic_pac);

	f = arm64_decode_pac_specres(0ULL, make_isar2(2, 0), 0ULL);
	assert(f.pauth && !f.pauth2 && !f.fpac && !f.fpaccombine);

	f = arm64_decode_pac_specres(0ULL, make_isar2(3, 1), 0ULL);
	assert(f.pauth && f.pauth2 && !f.fpac && !f.fpaccombine && f.generic_pac && !f.pacimp);

	f = arm64_decode_pac_specres(0ULL, make_isar2(4, 1), 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && !f.fpaccombine && f.generic_pac && !f.pacimp);

	/* IMPDEF generic-only (GPI=1, API=0) sets both FEAT_PACIMP and generic_pac per ARM DDI 0487 */
	f = arm64_decode_pac_specres(make_isar1(0, 0, 0, 1, 0), 0ULL, 0ULL);
	assert(!f.pauth && f.pacimp && f.generic_pac);

	/* IMPDEF address-only (API=1, GPI=0) sets FEAT_PAuth and FEAT_PACIMP without generic_pac */
	f = arm64_decode_pac_specres(make_isar1(0, 1, 0, 0, 0), 0ULL, 0ULL);
	assert(f.pauth && !f.pauth2 && f.pacimp && !f.generic_pac);

	/* Architectural QARMA3 + SPECRES=1 with SCTLR_EL1.EnRCTX=0 vs EnRCTX=1 */
	const uint64_t qarma3_isar1 = make_isar1(0, 0, 0, 0, 1);
	const uint64_t qarma3_isar2 = make_isar2(5, 1);
	f = arm64_decode_pac_specres(qarma3_isar1, qarma3_isar2, 0ULL);
	assert(f.pauth && f.pauth2 && f.fpac && f.fpaccombine && !f.pacimp && f.generic_pac);
	assert(!f.specres && !f.specres2);

	f = arm64_decode_pac_specres(qarma3_isar1, qarma3_isar2, ARM64_SCTLR_ENRCTX_BIT);
	assert(f.pauth && f.specres && !f.specres2);

	/* SPECRES2 requires both ISAR1.SPECRES >= 2 and SCTLR_EL1.EnRCTX == 1 */
	f = arm64_decode_pac_specres(make_isar1(0, 0, 0, 0, 2), 0ULL, 0ULL);
	assert(!f.specres && !f.specres2);
	f = arm64_decode_pac_specres(make_isar1(0, 0, 0, 0, 2), 0ULL, ARM64_SCTLR_ENRCTX_BIT);
	assert(f.specres && f.specres2);

	/* No PAC, no SPECRES */
	f = arm64_decode_pac_specres(0ULL, 0ULL, ARM64_SCTLR_ENRCTX_BIT);
	assert(!f.pauth && !f.pauth2 && !f.fpac && !f.fpaccombine &&
	       !f.pacimp && !f.generic_pac && !f.specres && !f.specres2);
}

static void
test_timebase_5_4_equivalence(void)
{
	/* Exhaustive small values covering all residues r in {0, 1, 2, 3} */
	for (uint64_t c = 0; c <= 4096ULL; c++) {
		uint64_t fast = arm64_timebase_from_counter(c, 5u, 4u);
		uint64_t ref = generic_timebase_scale(c, 5u, 4u);
		assert(fast == ref);
	}

	/* Key 32-bit and 64-bit overflow boundary neighborhoods */
	const uint64_t bases[] = {
		0x3333333333333333ULL,
		0x7fffffffULL,
		0x80000000ULL,
		0xffffffffULL,
		0x100000000ULL,
		0xccccccccccccccccULL, /* max counter with exact non-wrapping 5/4 == UINT64_MAX */
		UINT64_MAX,
	};
	for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
		for (int64_t d = -64; d <= 64; d++) {
			uint64_t c = bases[i] + (uint64_t)d;
			uint64_t fast = arm64_timebase_from_counter(c, 5u, 4u);
			uint64_t ref = generic_timebase_scale(c, 5u, 4u);
			assert(fast == ref);
		}
	}
	assert(arm64_timebase_from_counter(0xccccccccccccccccULL, 5u, 4u) == UINT64_MAX);
	assert(arm64_timebase_from_counter(3ULL, 5u, 4u) == 3ULL);
	assert(arm64_timebase_from_counter(4ULL, 5u, 4u) == 5ULL);

	/* Non-5/4 ratios still match generic scaling */
	const uint32_t ratios[][2] = { {1u, 1u}, {3u, 2u}, {10u, 7u}, {1u, 2u} };
	for (size_t i = 0; i < sizeof(ratios) / sizeof(ratios[0]); i++) {
		uint32_t num = ratios[i][0], den = ratios[i][1];
		for (uint64_t c = 0; c < 128ULL; c++) {
			assert(arm64_timebase_from_counter(c, num, den) ==
			       generic_timebase_scale(c, num, den));
		}
	}

	/* Decrementer 5/4 inverse scaling and saturation */
	const uint32_t decs[] = {
		0u, 1u, 2u, 3u, 4u, 5u, 6u, 100u, 24000000u,
		0x7ffffffeu, 0x7fffffffu, 0x9ffffffdu, 0x9ffffffeu, 0xffffffffu
	};
	for (size_t i = 0; i < sizeof(decs) / sizeof(decs[0]); i++) {
		assert(arm64_decrementer_to_counter(decs[i], 5u, 4u) ==
		       generic_decrementer_unscale(decs[i], 5u, 4u));
		assert(arm64_decrementer_to_counter(decs[i], 3u, 2u) ==
		       generic_decrementer_unscale(decs[i], 3u, 2u));
		assert(arm64_decrementer_to_counter(decs[i], 1u, 1u) == decs[i]);
	}
}

int
main(void)
{
	test_pac_and_specres_decoding();
	test_timebase_5_4_equivalence();
	return 0;
}
