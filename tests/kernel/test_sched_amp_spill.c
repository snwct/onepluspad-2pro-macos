// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sched_amp_spill_policy.h"

#define PSET_LOAD_NUMERATOR_SHIFT  16
#define PSET_LOAD_FRACTIONAL_SHIFT 4

#define STOCK_SPILL_COUNT          3
#define STOCK_IDLE_STEAL           1
#define STOCK_SPILL_STEAL          1
#define STOCK_SPILL_DEFERRED_IPI   1

static int
ewma_step(int prev_raw, int running, int runq)
{
	int load = (running + runq) << PSET_LOAD_NUMERATOR_SHIFT;
	return (prev_raw + load) >> 1;
}

static int
raw_to_avg(int raw)
{
	return raw >> (PSET_LOAD_NUMERATOR_SHIFT - PSET_LOAD_FRACTIONAL_SHIFT);
}

static void
test_compile_time_policy_and_stock_thresholds(void)
{
#if defined(ARM64_BOARD_CONFIG_BCM2837)
	assert(SCHED_AMP_IMMEDIATE_SATURATED_SPILL == true);
#else
	assert(SCHED_AMP_IMMEDIATE_SATURATED_SPILL == false);
#endif
	assert(sched_amp_calc_spill_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, STOCK_SPILL_COUNT) == 35);
	assert(sched_amp_calc_steal_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, true,
	    STOCK_SPILL_STEAL, STOCK_IDLE_STEAL) == 33);
	assert(sched_amp_calc_steal_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, false,
	    STOCK_SPILL_STEAL, STOCK_IDLE_STEAL) == 33);
}

static void
test_2t_steady_state_never_spills_or_steals(void)
{
	const int spill_th = sched_amp_calc_spill_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, STOCK_SPILL_COUNT);
	const int steal_th = sched_amp_calc_steal_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, false,
	    STOCK_SPILL_STEAL, STOCK_IDLE_STEAL);
	const int spill_steal_th = sched_amp_calc_steal_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, true,
	    STOCK_SPILL_STEAL, STOCK_IDLE_STEAL);

	/*
	 * Steady-state 2T workload on 2 Prime cores: load_avg converges to
	 * 2.00 (32/16), idle_mask == 0, runq == 0, dispatching == 0.
	 * MUST NEVER spill, MUST NEVER try to steal (avoiding pset_lock bounces),
	 * MUST NEVER steal under lock, and MUST keep deferred IPI enabled.
	 */
	const int load_2t = 32;
	assert(!sched_amp_pcore_has_saturated_waiter(0ULL, 0, 0));
	assert(!sched_amp_should_spill_load(load_2t, spill_th, 0ULL, 0, 0, true));
	assert(!sched_amp_should_try_steal(load_2t, steal_th, 0ULL, 0, 0, true));
	assert(!sched_amp_should_try_steal(load_2t, spill_steal_th, 0ULL, 0, 0, true));
	assert(!sched_amp_can_steal_locked(load_2t, steal_th, 0ULL, 0, 0, true));
	assert(!sched_amp_can_steal_locked(load_2t, spill_steal_th, 0ULL, 0, 0, true));
	assert(sched_amp_use_deferred_spill_ipi(true, STOCK_SPILL_DEFERRED_IPI, false, true));

	/* 2T wakeup while 1 or 2 Prime cores are still DISPATCHING (runq == disp): never spills/steals. */
	assert(!sched_amp_should_spill_load(load_2t, spill_th, 0ULL, 1, 1, true));
	assert(!sched_amp_should_try_steal(load_2t, steal_th, 0ULL, 1, 1, true));
	assert(!sched_amp_can_steal_locked(load_2t, steal_th, 0ULL, 1, 1, true));
	assert(!sched_amp_should_spill_load(load_2t, spill_th, 0ULL, 2, 2, true));
	assert(!sched_amp_should_try_steal(load_2t, steal_th, 0ULL, 2, 2, true));
	assert(!sched_amp_can_steal_locked(load_2t, steal_th, 0ULL, 2, 2, true));
}

static void
test_cold_idle_burst_and_ipi_policy(void)
{
	const int spill_th = sched_amp_calc_spill_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, STOCK_SPILL_COUNT);
	const int steal_th = sched_amp_calc_steal_threshold(2, PSET_LOAD_FRACTIONAL_SHIFT, true,
	    STOCK_SPILL_STEAL, STOCK_IDLE_STEAL);

	int raw = 0;

	/* Thread 1 arrives on Prime 0; Prime 1 is idle (bit 1 set). */
	raw = ewma_step(raw, 0, 1); /* 8/16 */
	assert(raw_to_avg(raw) == 8);
	assert(!sched_amp_should_spill_load(raw_to_avg(raw), spill_th, 0x2ULL, 1, 1, true));
	assert(!sched_amp_should_try_steal(raw_to_avg(raw), steal_th, 0x2ULL, 1, 1, true));
	assert(!sched_amp_can_steal_locked(raw_to_avg(raw), steal_th, 0x2ULL, 1, 1, true));

	/* Thread 2 arrives on Prime 1 while Prime 0 is running; Prime 1 is dispatching. */
	raw = ewma_step(raw, 1, 1); /* 20/16 */
	assert(raw_to_avg(raw) == 20);
	assert(!sched_amp_should_spill_load(raw_to_avg(raw), spill_th, 0ULL, 1, 1, true));
	assert(!sched_amp_should_try_steal(raw_to_avg(raw), steal_th, 0ULL, 1, 1, true));
	assert(!sched_amp_can_steal_locked(raw_to_avg(raw), steal_th, 0ULL, 1, 1, true));

	/* Thread 3 arrives while both Prime cores are busy (runq=1, disp=0). */
	raw = ewma_step(raw, 2, 1); /* 34/16 = 2.125 */
	assert(raw_to_avg(raw) == 34);
	assert(!sched_amp_should_spill_load(raw_to_avg(raw), spill_th, 0ULL, 1, 0, false));
	assert(sched_amp_should_spill_load(raw_to_avg(raw), spill_th, 0ULL, 1, 0, true));
	assert(!sched_amp_use_deferred_spill_ipi(true, STOCK_SPILL_DEFERRED_IPI, true, true));
	assert(sched_amp_should_try_steal(raw_to_avg(raw), steal_th, 0ULL, 1, 0, true));
	assert(sched_amp_can_steal_locked(raw_to_avg(raw), steal_th, 0ULL, 1, 0, true));

	/* Colder burst (EWMA 24/16 < 33/16) with both Prime cores dispatching and Thread 3 queued. */
	assert(sched_amp_should_spill_load(24, spill_th, 0ULL, 3, 2, true));
	assert(sched_amp_should_try_steal(24, steal_th, 0ULL, 3, 2, true));
	assert(sched_amp_can_steal_locked(24, steal_th, 0ULL, 3, 2, true));
	assert(!sched_amp_should_try_steal(24, steal_th, 0ULL, 3, 2, false));
	assert(!sched_amp_can_steal_locked(24, steal_th, 0ULL, 3, 2, false));

	/* Non-saturated spill still defers IPI. */
	assert(sched_amp_use_deferred_spill_ipi(true, STOCK_SPILL_DEFERRED_IPI, false, true));
	assert(sched_amp_use_deferred_spill_ipi(true, STOCK_SPILL_DEFERRED_IPI, true, false));
	assert(!sched_amp_use_deferred_spill_ipi(true, 0, false, true));
	assert(!sched_amp_use_deferred_spill_ipi(false, STOCK_SPILL_DEFERRED_IPI, false, true));

	/* If any recommended Prime core is idle, never spill and never steal under lock. */
	assert(!sched_amp_should_spill_load(48, spill_th, 0x1ULL, 2, 0, true));
	assert(!sched_amp_can_steal_locked(48, steal_th, 0x1ULL, 2, 0, true));

	/* 4T..8T sustained burst: every additional waiter spills & steals immediately. */
	for (int waiters = 1; waiters <= 6; waiters++) {
		raw = ewma_step(raw, 2, waiters);
		assert(sched_amp_should_spill_load(raw_to_avg(raw), spill_th, 0ULL, waiters, 0, true));
		assert(sched_amp_should_try_steal(raw_to_avg(raw), steal_th, 0ULL, waiters, 0, true));
		assert(sched_amp_can_steal_locked(raw_to_avg(raw), steal_th, 0ULL, waiters, 0, true));
	}
}

int
main(void)
{
	test_compile_time_policy_and_stock_thresholds();
	test_2t_steady_state_never_spills_or_steals();
	test_cold_idle_burst_and_ipi_policy();
	printf("test_sched_amp_spill: PASS\n");
	return 0;
}
