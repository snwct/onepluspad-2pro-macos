// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for 4 KiB FEAT_TLBIRANGE parameter encoding and CTR_EL0
// IDC/DIC/L1Ip gating logic (osfmk/arm64/arm64_tlbi_ctr_policy.h).

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arm64_tlbi_ctr_policy.h"

static void
decode_rtlbi(uint64_t param, uint32_t *asid, uint32_t *tg, uint32_t *scale,
    uint32_t *num, uint32_t *ttl, uint64_t *addr)
{
	*asid = (uint32_t)((param >> 48) & 0xffffULL);
	*tg = (uint32_t)((param >> 46) & 0x3ULL);
	*scale = (uint32_t)((param >> 44) & 0x3ULL);
	*num = (uint32_t)((param >> 39) & 0x1fULL);
	*ttl = (uint32_t)((param >> 37) & 0x3ULL);
	*addr = param & ARM64_RTLBI_ADDR_MASK;
}

static void
test_rtlbi_4k_boundaries(void)
{
	/* 47-bit user VA (TTBR0) and 39-bit kernel VA (TTBR1) on 4 KiB pages */
	const uint64_t user_va = 0x00007fff12345000ULL;
	const uint64_t kern_va = 0xffffff8004567000ULL;
	const uint32_t asid = 0x1234u;

	const uint32_t boundaries[] = {
		2u, 3u, 4u, 63u, 64u, 65u, 128u, 2047u, 2048u, 2049u,
		65535u, 65536u, 65537u, (1u << 21) - 1u, 1u << 21
	};

	for (size_t i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); i++) {
		uint32_t npages = boundaries[i];
		uint64_t p_user = arm64_rtlbi_encode_param(npages, asid, user_va, 12ULL);
		uint32_t d_asid, d_tg, d_scale, d_num, d_ttl;
		uint64_t d_addr;
		decode_rtlbi(p_user, &d_asid, &d_tg, &d_scale, &d_num, &d_ttl, &d_addr);
		assert(d_asid == asid);
		assert(d_tg == 1u); /* TG = 0b01 for 4 KiB granule */
		assert(d_ttl == 0u);
		assert(d_scale <= 3u);
		assert(d_num <= 31u);
		/* Bit 36 = VA[48] == 0 for TTBR0 47-bit user VA */
		assert((d_addr >> 36) == 0ULL);
		assert(d_addr == (user_va >> 12));

		uint64_t granule = 1ULL << ((5u * d_scale) + 1u);
		uint64_t covered = ((uint64_t)d_num + 1ULL) * granule;
		assert(covered >= (uint64_t)npages);
		assert(covered - (uint64_t)npages < granule);

		/* Kernel TTBR1 VA must keep bit 36 (VA[48]) set to 1 */
		uint64_t p_kern = arm64_rtlbi_encode_param(npages, 0u, kern_va, 12ULL);
		decode_rtlbi(p_kern, &d_asid, &d_tg, &d_scale, &d_num, &d_ttl, &d_addr);
		assert(d_asid == 0u);
		assert(d_tg == 1u);
		assert((d_addr >> 36) == 1ULL);
		assert(d_addr == ((kern_va >> 12) & ARM64_RTLBI_ADDR_MASK));
	}

	/* Spot-check exact SCALE/NUM transitions for 4 KiB pages */
	uint32_t a, tg, sc, nm, ttl;
	uint64_t ad;
	decode_rtlbi(arm64_rtlbi_encode_param(2u, 1u, 0x1000ULL, 12ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(sc == 0u && nm == 0u && ad == 1ULL);

	decode_rtlbi(arm64_rtlbi_encode_param(64u, 1u, 0x1000ULL, 12ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(sc == 0u && nm == 31u);

	decode_rtlbi(arm64_rtlbi_encode_param(65u, 1u, 0x1000ULL, 12ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(sc == 1u && nm == 1u); /* 2 * 64 = 128 pages */

	decode_rtlbi(arm64_rtlbi_encode_param(1u << 21, 0xffffu, 0x1000ULL, 12ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(a == 0xffffu && sc == 3u && nm == 31u); /* 32 * 65536 = 2^21 pages = 8 GiB */

	/* 16 KiB and 64 KiB TG encodings remain intact */
	decode_rtlbi(arm64_rtlbi_encode_param(4u, 2u, 0x4000ULL, 14ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(tg == 2u && ad == 1ULL);
	decode_rtlbi(arm64_rtlbi_encode_param(4u, 2u, 0x10000ULL, 16ULL), &a, &tg, &sc, &nm, &ttl, &ad);
	assert(tg == 3u && ad == 1ULL);
}

static void
test_ctr_idc_dic_gating(void)
{
	/* PIPT (3<<14), IminLine=4 (64 B = 1<<6), IDC=1 (bit 28), DIC=1 (bit 29) */
	const uint64_t ctr_full = (3ULL << 14) | 4ULL | ARM64_CTR_IDC_BIT | ARM64_CTR_DIC_BIT;
	arm64_ctr_flags_t f = arm64_ctr_classify(ctr_full, 6u);
	assert(f.pipt_ok && f.idc && f.dic);

	/* PIPT + IDC only (DIC=0) */
	const uint64_t ctr_idc_only = (3ULL << 14) | 4ULL | ARM64_CTR_IDC_BIT;
	f = arm64_ctr_classify(ctr_idc_only, 6u);
	assert(f.pipt_ok && f.idc && !f.dic);

	/* PIPT + DIC only (IDC=0) */
	const uint64_t ctr_dic_only = (3ULL << 14) | 4ULL | ARM64_CTR_DIC_BIT;
	f = arm64_ctr_classify(ctr_dic_only, 6u);
	assert(f.pipt_ok && !f.idc && f.dic);

	/* Neither IDC nor DIC, VIPT (2<<14) -> pipt_ok false */
	const uint64_t ctr_vipt = (2ULL << 14) | 4ULL;
	f = arm64_ctr_classify(ctr_vipt, 6u);
	assert(!f.pipt_ok && !f.idc && !f.dic);

	/* PIPT but IminLine too small (32 B < 64 B) -> pipt_ok false */
	const uint64_t ctr_small_line = (3ULL << 14) | 3ULL | ARM64_CTR_IDC_BIT | ARM64_CTR_DIC_BIT;
	f = arm64_ctr_classify(ctr_small_line, 6u);
	assert(!f.pipt_ok && f.idc && f.dic);

	/* Tri-state latch: all 6 (state, supported) transitions including 1 -> -1 downgrade */
	assert(arm64_ctr_latch_next(0, true) == 1);
	assert(arm64_ctr_latch_next(1, true) == 1);
	assert(arm64_ctr_latch_next(1, false) == -1);
	assert(arm64_ctr_latch_next(-1, true) == -1);
	assert(arm64_ctr_latch_next(-1, false) == -1);
	assert(arm64_ctr_latch_next(0, false) == -1);
}

int
main(void)
{
	test_rtlbi_4k_boundaries();
	test_ctr_idc_dic_gating();
	return 0;
}
