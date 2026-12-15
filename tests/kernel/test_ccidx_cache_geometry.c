// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for ARMv8.3 FEAT_CCIDX CCSIDR_EL1 decoding
// (osfmk/arm/arm64_ccidx_policy.h).

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arm64_ccidx_policy.h"

static uint64_t
make_ccsidr_ccidx(uint32_t line_bytes, uint32_t ways, uint32_t numsets)
{
	assert(line_bytes >= 16u && (line_bytes & (line_bytes - 1u)) == 0u);
	assert(ways >= 1u && ways <= (1u << 21));
	assert(numsets >= 1u && numsets <= (1u << 24));
	uint32_t ls_bits = (uint32_t)__builtin_ctz(line_bytes) - 4u;
	return ((uint64_t)(ls_bits & 0x7u)) |
	       (((uint64_t)(ways - 1u) & 0x1fffffULL) << 3) |
	       (((uint64_t)(numsets - 1u) & 0xffffffULL) << 32);
}

static uint64_t
make_ccsidr_legacy(uint32_t line_bytes, uint32_t ways, uint32_t numsets, uint32_t ctype)
{
	assert(line_bytes >= 16u && (line_bytes & (line_bytes - 1u)) == 0u);
	assert(ways >= 1u && ways <= (1u << 10));
	assert(numsets >= 1u && numsets <= (1u << 15));
	uint32_t ls_bits = (uint32_t)__builtin_ctz(line_bytes) - 4u;
	return ((uint64_t)(ls_bits & 0x7u)) |
	       (((uint64_t)(ways - 1u) & 0x3ffULL) << 3) |
	       (((uint64_t)(numsets - 1u) & 0x7fffULL) << 13) |
	       (((uint64_t)(ctype & 0xfu)) << 28);
}

static uint64_t
cache_bytes(uint32_t linesz, uint32_t assoc, uint32_t numsets)
{
	return (uint64_t)numsets * (uint64_t)linesz * (uint64_t)assoc;
}

static void
test_mmfr2_ccidx_gating(void)
{
	/* Only bits [23:20] select FEAT_CCIDX; neighboring MMFR2 nibbles must not trigger it. */
	assert(!arm64_mmfr2_has_ccidx(0ULL));
	assert(!arm64_mmfr2_has_ccidx(~(0xfULL << 20)));
	assert(arm64_mmfr2_has_ccidx(1ULL << 20));
	assert(arm64_mmfr2_has_ccidx(0xfULL << 20));
}

static void
test_oryon_ccidx_geometries(void)
{
	const uint64_t mmfr2_ccidx = 1ULL << 20;
	uint32_t linesz = 0, assoc = 0, numsets = 0, ctype = 0;

	/* Oryon L1D: 96 KiB (64 B line, 6-way x 256 sets) */
	uint64_t l1d_6w = make_ccsidr_ccidx(64u, 6u, 256u);
	arm64_decode_ccsidr(mmfr2_ccidx, l1d_6w, &linesz, &assoc, &numsets, &ctype);
	assert(linesz == 64u && assoc == 6u && numsets == 256u && ctype == 0x4u);
	assert(cache_bytes(linesz, assoc, numsets) == 96ULL * 1024ULL);

	/* Oryon L1D alternate: 96 KiB (64 B line, 12-way x 128 sets) */
	uint64_t l1d_12w = make_ccsidr_ccidx(64u, 12u, 128u);
	arm64_decode_ccsidr(mmfr2_ccidx, l1d_12w, &linesz, &assoc, &numsets, &ctype);
	assert(linesz == 64u && assoc == 12u && numsets == 128u);
	assert(cache_bytes(linesz, assoc, numsets) == 96ULL * 1024ULL);

	/* Oryon L1I: 192 KiB (64 B line, 6-way x 512 sets) */
	uint64_t l1i = make_ccsidr_ccidx(64u, 6u, 512u);
	arm64_decode_ccsidr(mmfr2_ccidx, l1i, &linesz, &assoc, &numsets, NULL);
	assert(linesz == 64u && assoc == 6u && numsets == 512u);
	assert(cache_bytes(linesz, assoc, numsets) == 192ULL * 1024ULL);

	/* Oryon L2: 12 MiB non-power-of-two sets (64 B line, 16-way x 12288 sets) */
	uint64_t l2_nonpow2_sets = make_ccsidr_ccidx(64u, 16u, 12288u);
	arm64_decode_ccsidr(mmfr2_ccidx, l2_nonpow2_sets, &linesz, &assoc, &numsets, NULL);
	assert(linesz == 64u && assoc == 16u && numsets == 12288u);
	assert(cache_bytes(linesz, assoc, numsets) == 12ULL * 1024ULL * 1024ULL);

	/* Oryon L2: 12 MiB non-power-of-two ways (64 B line, 12-way x 16384 sets) */
	uint64_t l2_nonpow2_ways = make_ccsidr_ccidx(64u, 12u, 16384u);
	arm64_decode_ccsidr(mmfr2_ccidx, l2_nonpow2_ways, &linesz, &assoc, &numsets, NULL);
	assert(linesz == 64u && assoc == 12u && numsets == 16384u);
	assert(cache_bytes(linesz, assoc, numsets) == 12ULL * 1024ULL * 1024ULL);

	/* Oryon L2: 12 MiB with 128 B line (16-way x 6144 sets, non-power-of-two) */
	uint64_t l2_128b = make_ccsidr_ccidx(128u, 16u, 6144u);
	arm64_decode_ccsidr(mmfr2_ccidx, l2_128b, &linesz, &assoc, &numsets, NULL);
	assert(linesz == 128u && assoc == 16u && numsets == 6144u);
	assert(cache_bytes(linesz, assoc, numsets) == 12ULL * 1024ULL * 1024ULL);

	/* Wide CCIDX fields: 21-bit Assoc and 24-bit NumSets, plus RES0 bits [31:24] / [63:56] ignored */
	uint64_t wide = make_ccsidr_ccidx(64u, 2048u, 65536u) | (0xffULL << 24) | (0xffULL << 56);
	arm64_decode_ccsidr(mmfr2_ccidx, wide, &linesz, &assoc, &numsets, &ctype);
	assert(linesz == 64u && assoc == 2048u && numsets == 65536u && ctype == 0x4u);

	/* Maximum CCIDX field encodings */
	uint64_t max_ccidx = make_ccsidr_ccidx(2048u, 1u << 21, 1u << 24);
	arm64_decode_ccsidr(mmfr2_ccidx, max_ccidx, &linesz, &assoc, &numsets, NULL);
	assert(linesz == 2048u && assoc == (1u << 21) && numsets == (1u << 24));
}

static void
test_legacy_ccsidr(void)
{
	const uint64_t mmfr2_legacy = 0ULL;
	uint32_t linesz = 0, assoc = 0, numsets = 0, ctype = 0;

	uint64_t l1 = make_ccsidr_legacy(64u, 4u, 128u, 0x4u);
	arm64_decode_ccsidr(mmfr2_legacy, l1, &linesz, &assoc, &numsets, &ctype);
	assert(linesz == 64u && assoc == 4u && numsets == 128u && ctype == 0x4u);
	assert(cache_bytes(linesz, assoc, numsets) == 32ULL * 1024ULL);

	/* Direct-mapped 1-way legacy cache with write-through ctype; upper 32 bits ignored */
	uint64_t dm = make_ccsidr_legacy(32u, 1u, 64u, 0x8u) | (0xffffffffULL << 32);
	arm64_decode_ccsidr(mmfr2_legacy, dm, &linesz, &assoc, &numsets, &ctype);
	assert(linesz == 32u && assoc == 1u && numsets == 64u && ctype == 0x8u);

	/* Feeding a CCIDX-encoded CCSIDR to legacy mode must not produce the CCIDX NumSets */
	uint64_t ccidx_val = make_ccsidr_ccidx(64u, 16u, 12288u);
	arm64_decode_ccsidr(mmfr2_legacy, ccidx_val, &linesz, &assoc, &numsets, NULL);
	assert(numsets == 1u);
}

int
main(void)
{
	test_mmfr2_ccidx_gating();
	test_oryon_ccidx_geometries();
	test_legacy_ccsidr();
	return 0;
}
