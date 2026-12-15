// SPDX-License-Identifier: APSL-2.0
// Host test for early-boot LLCC GPU (SCID 9) and GPUHTW (SCID 11) planning and verification.

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sm8750_pm_blockers.h"

static void
test_gpu_slice_fresh(void)
{
	/* SCID 9 (LLCC_GPU, 5632 KiB, WRS_EN + WRS_CACHEABLE_EN) on 4 banks with CPUSS WRS bit 1 already set. */
	const uint32_t orig_wrs = 1u << 1;
	const uint32_t orig_wrs_cache = 1u << 2;
	struct sm8750_llcc_gpu_plan p = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0u, 0u, 0u, orig_wrs, orig_wrs_cache);
	assert(p.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(p.banks == 4u);
	assert(p.write_attr1 && p.attr1_want == 0xFFFFFFFFu);
	assert(p.write_attr2 && p.attr2_want == 0x00001100u);
	assert(p.write_attr3 && p.attr3_want == 0x00005800u);
	assert(p.write_wrs_en && p.wrs_en_want == (orig_wrs | (1u << 9)));
	assert(p.write_wrs_cache && p.wrs_cache_want == (orig_wrs_cache | (1u << 9)));
	assert(sm8750_llcc_verify_gpu_slice(&p, p.attr1_want, p.attr2_want, p.attr3_want,
	    p.wrs_en_want, p.wrs_cache_want));
	assert(!sm8750_llcc_verify_gpu_slice(&p, p.attr1_want, p.attr2_want, 0u,
	    p.wrs_en_want, p.wrs_cache_want));
	assert(!sm8750_llcc_verify_gpu_slice(&p, p.attr1_want, p.attr2_want, p.attr3_want,
	    orig_wrs, p.wrs_cache_want));
}

static void
test_gpuhtw_slice_fresh_and_bank_scaling(void)
{
	/* SCID 11 (LLCC_GPUHTW, 512 KiB, no WRS bits) scales ATTR3 inversely with bank count. */
	struct sm8750_llcc_gpu_plan p2 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPUHTW_SCID, SM8750_LLCC_GPUHTW_CAP_KIB, false, false,
	    0x06010000u, 2u << 28, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0u, 0u, 0u, 0u, 0u);
	struct sm8750_llcc_gpu_plan p4 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPUHTW_SCID, SM8750_LLCC_GPUHTW_CAP_KIB, false, false,
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0u, 0u, 0u, 0u, 0u);
	struct sm8750_llcc_gpu_plan p8 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPUHTW_SCID, SM8750_LLCC_GPUHTW_CAP_KIB, false, false,
	    0x06010000u, 8u << 28, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0u, 0u, 0u, 0u, 0u);
	assert(p2.status == SM8750_LLCC_PLAN_PROGRAM && p2.attr3_want == 0x1000u);
	assert(p4.status == SM8750_LLCC_PLAN_PROGRAM && p4.attr3_want == 0x0800u);
	assert(p8.status == SM8750_LLCC_PLAN_PROGRAM && p8.attr3_want == 0x0400u);
	assert(!p4.write_wrs_en && !p4.write_wrs_cache);
	assert(sm8750_llcc_verify_gpu_slice(&p4, p4.attr1_want, p4.attr2_want, p4.attr3_want, 0u, 0u));
}

static void
test_already_configured_and_firmware_kept(void)
{
	/* Already configured (even if active, and with ATTR1 == 0xFFFFFFFF): do not flag BAD_HW, report ALREADY_RESERVED. */
	struct sm8750_llcc_gpu_plan done = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_ACTIVE,
	    0u, 0xFFFFFFFFu, 0x1100u, 0x5800u, 1u << 9, 1u << 9);
	assert(done.status == SM8750_LLCC_PLAN_ALREADY_RESERVED);
	assert(!done.write_attr1 && !done.write_attr2 && !done.write_attr3 &&
	    !done.write_wrs_en && !done.write_wrs_cache);

	/* Partial firmware programming keeps non-zero attributes and fills only missing registers. */
	struct sm8750_llcc_gpu_plan partial = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0x0000FFFFu, 0x3100u, 0u, 0u, 1u << 9);
	assert(partial.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(!partial.write_attr1 && partial.attr1_want == 0x0000FFFFu);
	assert(!partial.write_attr2 && partial.attr2_want == 0x3100u);
	assert(partial.write_attr3 && partial.attr3_want == 0x5800u);
	assert(partial.write_wrs_en && partial.wrs_en_want == (1u << 9));
	assert(!partial.write_wrs_cache);
}

static void
test_refuse_cases(void)
{
	/* Active slice needing writes: refuse. */
	struct sm8750_llcc_gpu_plan active = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_ACTIVE,
	    0u, 0u, 0u, 0u, 0u, 0u);
	assert(active.status == SM8750_LLCC_PLAN_ACTIVE);

	/* Invalid bank count when ATTR3 must be written. */
	struct sm8750_llcc_gpu_plan bad_banks = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPUHTW_SCID, SM8750_LLCC_GPUHTW_CAP_KIB, false, false,
	    0x06010000u, 0u, SM8750_LLCC_STATUS_DEACTIVE,
	    0u, 0u, 0u, 0u, 0u, 0u);
	assert(bad_banks.status == SM8750_LLCC_PLAN_BAD_BANKS);

	/* All-1s bus fault or pre-v6 hardware. */
	struct sm8750_llcc_gpu_plan bad_hw1 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0xFFFFFFFFu, 4u << 28, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(bad_hw1.status == SM8750_LLCC_PLAN_BAD_HW);

	struct sm8750_llcc_gpu_plan bad_hw2 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, 0u,
	    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u);
	assert(bad_hw2.status == SM8750_LLCC_PLAN_BAD_HW);

	struct sm8750_llcc_gpu_plan bad_hw3 = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(bad_hw3.status == SM8750_LLCC_PLAN_BAD_HW);
}

static void
test_bcast_or_partial_bank_active_and_kill_switch(void)
{
	/* Partial-bank active: bank 0 is active, banks 1..3 are inactive.
	 * BCAST_AND would read 0 (missing the active bank), whereas BCAST_OR returns ACTIVE|DEACTIVE:
	 * sm8750_llcc_plan_gpu_slice MUST refuse writing TRP_ATTR* whenever BCAST_OR has ACTIVE set. */
	const uint32_t bank_stat[4] = {
		SM8750_LLCC_STATUS_ACTIVE,
		SM8750_LLCC_STATUS_DEACTIVE,
		SM8750_LLCC_STATUS_DEACTIVE,
		SM8750_LLCC_STATUS_DEACTIVE,
	};
	const uint32_t bcast_and = bank_stat[0] & bank_stat[1] & bank_stat[2] & bank_stat[3];
	const uint32_t bcast_or = bank_stat[0] | bank_stat[1] | bank_stat[2] | bank_stat[3];
	assert((bcast_and & SM8750_LLCC_STATUS_ACTIVE) == 0u);
	assert((bcast_or & SM8750_LLCC_STATUS_ACTIVE) != 0u);

	struct sm8750_llcc_gpu_plan partial_active = sm8750_llcc_plan_gpu_slice(
	    SM8750_LLCC_GPU_SCID, SM8750_LLCC_GPU_CAP_KIB, true, true,
	    0x06010000u, 4u << 28, bcast_or,
	    0u, 0u, 0u, 0u, 0u, 0u);
	assert(partial_active.status == SM8750_LLCC_PLAN_ACTIVE);

	/* Kill-switch: sm8750-gpu-llcc=0 skips SCID 9/11 completely while sm8750-llcc-early=1 still programs SCID 12. */
	assert(sm8750_llcc_early_gpu_enabled(1u, 1u));
	assert(!sm8750_llcc_early_gpu_enabled(1u, 0u));
	assert(!sm8750_llcc_early_gpu_enabled(0u, 1u));
	assert(!sm8750_llcc_early_gpu_enabled(0u, 0u));

	struct sm8750_llcc_plan island = sm8750_llcc_plan_island1(
	    0x06010000u, 4u << 28, SM8750_LLCC_STATUS_DEACTIVE, 0u, 0xFFFFFFFFu, 0u, 0u);
	assert(island.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(island.attr0_want == SM8750_LLCC_ISLAND1_RES && island.attr1_want == SM8750_LLCC_ISLAND1_BONUS);
}

int
main(void)
{
	test_gpu_slice_fresh();
	test_gpuhtw_slice_fresh_and_bank_scaling();
	test_already_configured_and_firmware_kept();
	test_refuse_cases();
	test_bcast_or_partial_bank_active_and_kill_switch();
	puts("test_llcc_gpu: OK");
	return 0;
}
