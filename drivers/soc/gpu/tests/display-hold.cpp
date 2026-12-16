// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "DisplayHold.h"

int main()
{
  // 1. end() binds strictly to the calling process's latest seqno, isolated from other processes.
  {
    DisplayHoldTracker dh;
    const void *clientA = reinterpret_cast<const void *>(0x1001);
    const void *clientB = reinterpret_cast<const void *>(0x1002);
    dh.noteSubmit(100, 0, 40);
    dh.noteSubmit(200, 0, 999);
    const uint64_t t1 = dh.take(clientA, 100);
    assert(t1 != 0);
    dh.noteSubmit(100, 0, 55);
    dh.noteSubmit(200, 0, 1200);
    uint64_t bound = 0;
    assert(dh.end(clientA, 100, t1, &bound));
    assert(bound == 55);

    const uint64_t t2 = dh.take(clientB, 200);
    assert(t2 != 0);
    const auto snap = dh.snapshot();
    assert(snap.watermark == t2);
    assert(snap.fenceCount == 1);
    assert(snap.fences[0].ring == 0 && snap.fences[0].seqno == 55);
    assert(dh.abandon(clientB, t2));
  }

  // 2. Multi-ring: per-ring fences reported independently without cross-ring comparison, plus 32-bit wrap.
  {
    DisplayHoldTracker dh;
    const void *ws = reinterpret_cast<const void *>(0x2001);
    const uint64_t t1 = dh.take(ws, 88);
    dh.noteSubmit(88, 0, 1000);
    dh.noteSubmit(88, 1, 5);  // Smaller numerically than ring 0, must still be kept separately.
    assert(dh.end(ws, 88, t1));

    const uint64_t t2 = dh.take(ws, 88);
    DisplayHoldFence out[kDisplayHoldMaxRings]{};
    uint32_t count = 0;
    dh.collectFences(t2, out, &count);
    assert(count == 2);
    assert(out[0].ring == 0 && out[0].seqno == 1000);
    assert(out[1].ring == 1 && out[1].seqno == 5);
    assert(dh.abandon(ws, t2));

    // Separate stream starting near 32-bit boundary wraps cleanly from 0xfffffff0 -> 0x10.
    DisplayHoldTracker wrapDh;
    wrapDh.noteSubmit(89, 0, 0xfffffff0u);
    const uint64_t wt1 = wrapDh.take(ws, 89);
    assert(wrapDh.end(ws, 89, wt1));
    wrapDh.noteSubmit(89, 0, 0x10u);
    const uint64_t wt2 = wrapDh.take(ws, 89);
    assert(wrapDh.end(ws, 89, wt2));
    const uint64_t wt3 = wrapDh.take(ws, 89);
    wrapDh.collectFences(wt3, out, &count);
    assert(count == 1 && out[0].ring == 0 && out[0].seqno == 0x10u);
    assert(wrapDh.abandon(ws, wt3));
  }

  // 3. abandon() releases slot without binding any seqno.
  {
    DisplayHoldTracker dh;
    const void *c = reinterpret_cast<const void *>(0x3001);
    dh.noteSubmit(50, 0, 77);
    const uint64_t t1 = dh.take(c, 50);
    assert(!dh.drained(t1));
    assert(dh.abandon(c, t1));
    assert(dh.drained(t1));
    DisplayHoldFence out[kDisplayHoldMaxRings]{};
    uint32_t count = 0;
    dh.collectFences(t1, out, &count);
    assert(count == 0);
  }

  // 4. Atomic (watermark, fences): ended tickets > watermark never pollute collectFences(watermark).
  {
    DisplayHoldTracker dh;
    const void *c = reinterpret_cast<const void *>(0x4001);
    const void *c2 = reinterpret_cast<const void *>(0x4002);
    const uint64_t t1 = dh.take(c, 10);
    const auto snap = dh.snapshot();
    assert(snap.watermark == t1);

    const uint64_t t2 = dh.take(c2, 11);
    assert(t2 > snap.watermark);
    dh.noteSubmit(11, 0, 888);
    assert(dh.end(c2, 11, t2));

    dh.noteSubmit(10, 0, 123);
    assert(dh.end(c, 10, t1));
    assert(dh.drained(snap.watermark));
    DisplayHoldFence out[kDisplayHoldMaxRings]{};
    uint32_t count = 0;
    dh.collectFences(snap.watermark, out, &count);
    assert(count == 1 && out[0].ring == 0 && out[0].seqno == 123);
  }

  // 5. 32-slot per-client cap: take() returns 0; fallback never produces an unheld flip.
  {
    DisplayHoldTracker dh;
    const void *c1 = reinterpret_cast<const void *>(0x5001);
    const void *c2 = reinterpret_cast<const void *>(0x5002);
    uint64_t last = 0;
    for (uint32_t i = 0; i < kDisplayHoldCapacityPerClient; ++i) {
      const uint64_t t = dh.take(c1, 88);
      assert(t != 0);
      last = t;
    }
    // 33rd concurrent take on same client refuses (returns 0 -> frontend falls back to sync).
    assert(dh.take(c1, 88) == 0);
    // Display snapshot STILL sees an active watermark holding back any flip until slots drain!
    assert(dh.snapshot().watermark == last);
    assert(!dh.drained(last));

    // Another client can still take up to 32 slots while c1 holds its 32.
    assert(dh.take(c2, 99) != 0);

    // Process exit releases all 32 slots of c1 without releasing c2's slot.
    assert(dh.hasActiveHolds());
    assert(dh.releaseOwner(c1) == kDisplayHoldCapacityPerClient);
    assert(dh.drained(last));
    assert(dh.slotCount == 1);
    assert(dh.hasActiveHolds());
    assert(dh.releaseOwner(c2) == 1);
    assert(!dh.hasActiveHolds());
  }

  // 6. hasActiveHolds() fast-path and UID eligibility contract.
  {
    DisplayHoldTracker dh;
    const void *c = reinterpret_cast<const void *>(0x6001);
    assert(!dh.hasActiveHolds());
    assert(displayHoldUidEligible(0));
    assert(displayHoldUidEligible(88));
    assert(!displayHoldUidEligible(501));
    const uint64_t t1 = dh.take(c, 88);
    assert(t1 != 0 && dh.hasActiveHolds());
    assert(dh.abandon(c, t1));
    assert(!dh.hasActiveHolds());
    const uint64_t t2 = dh.take(c, 88);
    assert(t2 != 0 && dh.hasActiveHolds());
    dh.noteSubmit(88, 0, 42);
    assert(dh.end(c, 88, t2));
    assert(!dh.hasActiveHolds());
  }

  std::printf("gpu display-hold host tests passed\n");
  return 0;
}
