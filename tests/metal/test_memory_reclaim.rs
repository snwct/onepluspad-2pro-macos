// SPDX-License-Identifier: BSD-2-Clause-Patent
//! Host unit tests for metal2vulkan-runtime preallocated/ahead block thresholds and idle reclaim.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum FreeCause {
    KeptForRoom,
    KeptStale,
}

fn ahead_room(bytes: u64) -> u64 {
    bytes - bytes / 4
}

include!(env!("MEMORY_RECLAIM_HELPERS"));

const FIRST_BLOCK_BYTES: u64 = 4 << 20;
const BLOCK_BYTES: u64 = 16 << 20;

#[test]
fn empty_first_block_does_not_trigger_near_next() {
    let room_threshold = ahead_room_for_pool(FIRST_BLOCK_BYTES, BLOCK_BYTES);
    assert_eq!(room_threshold, 3 << 20);
    // An untouched 4 MiB preallocated block has 4 MiB of free room >= 3 MiB, so it is not near its next block.
    assert!(FIRST_BLOCK_BYTES >= room_threshold);
    // Once >1 MiB is placed, free room drops below 3 MiB and ahead allocation begins.
    let after_placement = FIRST_BLOCK_BYTES - (1 << 20) - 4096;
    assert!(after_placement < room_threshold);
}

#[test]
fn empty_pool_ahead_room_is_zero_so_sweep_can_reclaim() {
    assert_eq!(ahead_room_for_pool(0, BLOCK_BYTES), 0);
    // At full block size, ahead_room_for_pool matches 3/4 of BLOCK_BYTES (12 MiB).
    assert_eq!(ahead_room_for_pool(BLOCK_BYTES, BLOCK_BYTES), 12 << 20);
    // Oversized blocks are capped by block_bytes.
    assert_eq!(ahead_room_for_pool(BLOCK_BYTES * 2, BLOCK_BYTES), 12 << 20);
}

#[test]
fn untouched_preallocated_block_uses_added_time_for_idle_trim() {
    let t0 = Instant::now();
    let t1 = t0 + Duration::from_secs(2);
    let t2 = t0 + Duration::from_secs(5);

    // Preallocated block never placed in (`emptied == None`) becomes eligible once `added + idle` elapses.
    let since_prealloc = block_idle_since(None, t0);
    assert_eq!(since_prealloc, t0);
    assert!(t1.saturating_duration_since(since_prealloc) >= Duration::from_secs(2));

    // A block that was placed in and later emptied at t2 uses `emptied`, not `added`.
    let since_emptied = block_idle_since(Some(t2), t0);
    assert_eq!(since_emptied, t2);
    assert!(t2.saturating_duration_since(since_emptied) < Duration::from_secs(2));
}

#[test]
fn ahead_idle_since_respects_later_of_growth_or_start() {
    let t0 = Instant::now();
    let t_grow = t0 + Duration::from_secs(3);
    let t_start = t0 + Duration::from_secs(1);

    assert_eq!(ahead_idle_since(None, t_start), t_start);
    assert_eq!(ahead_idle_since(Some(t_grow), t_start), t_grow);
    assert_eq!(ahead_idle_since(Some(t0), t_start), t_start);
}

#[test]
fn host_copy_pool_skips_ahead_until_populated_and_half_full() {
    // Brand-new command queue: host_copy_pool has 0 blocks, must not preallocate 16 MiB ahead.
    assert!(!host_copy_needs_ahead(0, 0, FIRST_BLOCK_BYTES));
    // Once host_copy_pool holds an empty 4 MiB block, room (4 MiB) >= 2 MiB: no ahead block yet.
    assert!(!host_copy_needs_ahead(FIRST_BLOCK_BYTES, FIRST_BLOCK_BYTES, FIRST_BLOCK_BYTES));
    // Once more than half of the 4 MiB block is occupied, preallocate the next block ahead.
    assert!(host_copy_needs_ahead(FIRST_BLOCK_BYTES, (2 << 20) - 4096, FIRST_BLOCK_BYTES));
    // At full 16 MiB block size, threshold is half a 16 MiB block (8 MiB).
    assert!(!host_copy_needs_ahead(BLOCK_BYTES, 8 << 20, BLOCK_BYTES));
    assert!(host_copy_needs_ahead(BLOCK_BYTES, (8 << 20) - 4096, BLOCK_BYTES));
}

#[test]
fn periodic_idle_trim_does_not_thrash_steady_workloads_or_block_on_inflight() {
    let t0 = Instant::now();
    let t_later = t0 + Duration::from_secs(3);
    let idle = Duration::from_secs(2);

    // Steady regular pool at 50% occupancy (8 MiB free < 12 MiB ahead threshold): keep ahead block.
    assert!(!ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: false,
        largest_pooled: BLOCK_BYTES,
        room: 8 << 20,
        block_bytes: BLOCK_BYTES,
        next_bytes: BLOCK_BYTES,
    }));

    // Steady host_copy_pool >50% full (6 MiB free < 8 MiB threshold): keep ahead block.
    assert!(!ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: true,
        largest_pooled: BLOCK_BYTES,
        room: 6 << 20,
        block_bytes: BLOCK_BYTES,
        next_bytes: BLOCK_BYTES,
    }));

    // In-flight ahead making (finished == false) is skipped during periodic trim to avoid joining.
    assert!(!ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: false,
        grew: Some(t0),
        started: t0,
        is_host_copy: false,
        largest_pooled: 0,
        room: 0,
        block_bytes: BLOCK_BYTES,
        next_bytes: FIRST_BLOCK_BYTES,
    }));

    // Emptied pool (take_idle already freed empty blocks -> largest_pooled == 0) reclaims finished ahead block.
    assert!(ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: false,
        largest_pooled: 0,
        room: 0,
        block_bytes: BLOCK_BYTES,
        next_bytes: FIRST_BLOCK_BYTES,
    }));

    // Emptied host_copy_pool reclaims finished ahead block once idle elapses.
    assert!(ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: true,
        largest_pooled: 0,
        room: 0,
        block_bytes: BLOCK_BYTES,
        next_bytes: FIRST_BLOCK_BYTES,
    }));

    // Pool that shrunk back below 25% occupancy (13 MiB free >= 12 MiB threshold) reclaims once idle elapses,
    // but NOT before idle elapses.
    assert!(!ahead_reclaimable(AheadReclaimCheck {
        now: t0 + Duration::from_secs(1),
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: false,
        largest_pooled: BLOCK_BYTES,
        room: 13 << 20,
        block_bytes: BLOCK_BYTES,
        next_bytes: BLOCK_BYTES,
    }));
    assert!(ahead_reclaimable(AheadReclaimCheck {
        now: t_later,
        idle,
        finished: true,
        grew: Some(t0),
        started: t0,
        is_host_copy: false,
        largest_pooled: BLOCK_BYTES,
        room: 13 << 20,
        block_bytes: BLOCK_BYTES,
        next_bytes: BLOCK_BYTES,
    }));
}

#[test]
fn trim_free_cause_distinguishes_pressure_and_idle() {
    assert_eq!(trim_free_cause(Duration::ZERO), FreeCause::KeptForRoom);
    assert_eq!(trim_free_cause(Duration::from_secs(2)), FreeCause::KeptStale);
}
