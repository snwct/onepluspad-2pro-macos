// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WifiNet.h"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace sm8750wifi;

static_assert(kNetQueueSlots == SM8750_WIFI_NET_QUEUE_SLOTS, "TX queue size must match Sm8750WifiNet.h");
static_assert(SM8750_WIFI_NET_VERSION == 2u, "network client ABI v2 carries flush, link speed, and checksum flags");
static_assert(SM8750_WIFI_NET_QUEUE_SLOTS == 512u, "TX queue depth matches TCL ring");

namespace {
struct Queue {
  NetFrame slots[8]{};
  NetQueue q{};
  Queue() { q.slot = slots; q.slots = 8; }

  NetOffer offer(uint8_t sequence, bool retry = true, bool open = true)
  {
    return netOffer(q, open, false, retry, 64, [&](NetFrame &f) {
      f.bytes[0] = sequence;
      return true;
    });
  }
};

void pressure()
{
  Queue test;
  NetQueue &q = test.q;
  assert(netShouldWait(q, false));
  for (unsigned i = 0; i < netDataCapacity(q); ++i) {
    assert(test.offer(i) == NetOffer::queued);
    assert(netQueueWake(q, true) == (i == 0));
  }
  assert(!netShouldWait(q, false));
  assert(test.offer(7) == NetOffer::retry && q.stalled && q.highWater == 6);
  uint8_t rekey[64] = {6};
  assert(netQueuePut(q, rekey, sizeof rekey, true));  // one slot for the 802.1X port
  assert(test.offer(7, false) == NetOffer::full);
  assert(test.offer(7) == NetOffer::retry && q.stalled && q.highWater == 7);
  assert(netShouldWait(q, true));  // full hardware, despite pending software frames
  unsigned processed = 0;
  auto send = [&] {
    if (!netQueuePeek(q)) return TxStep::empty;
    assert(netQueuePeek(q)->eapol == (processed == 6));
    assert(netQueuePeek(q)->bytes[0] == processed++);
    netQueuePop(q, true);
    return TxStep::advanced;
  };
  assert(netDrain(2, send) == TxSlice::budget && processed == 2);
  assert(!netQueueResume(q));
  unsigned blockedCalls = 0;
  assert(netDrain(32, [&] { ++blockedCalls; return TxStep::blocked; }) == TxSlice::blocked);
  assert(blockedCalls == 1 && netQueueCount(q) == 5 && q.sent == 2);
  assert(netDrain(2, send) == TxSlice::budget && netQueueResume(q) && !netQueueResume(q));
  assert(test.offer(7) == NetOffer::queued);  // same family-owned head is now copied once
  assert(netDrain(32, send) == TxSlice::empty && processed == 8 && q.sent == 8);
  assert(netShouldWait(q, false));
  assert(netOffer(q, true, false, true, 64, [](NetFrame &) { return false; }) == NetOffer::badFrame);
  assert(netQueueCount(q) == 0 && q.queued == 8);  // failed copy never publishes the slot
  NetQueue noStorage;
  assert(netOffer(noStorage, true, false, true, 64, [](NetFrame &) { return true; }) == NetOffer::full);
  assert(!noStorage.stalled);
  Queue small;
  small.q.slots = 2;  // minimum usable allocation
  assert(small.offer(0) == NetOffer::queued && small.offer(1) == NetOffer::retry);
  assert(!netQueueResume(small.q));
  netQueuePop(small.q, true);
  assert(netQueueResume(small.q));

  // Checksum offload flags: masked on data frames, stripped on control/EAPOL, cleared on pop.
  {
    Queue csum;
    const uint32_t allPlusJunk = SM8750_WIFI_CSUM_IP4 | SM8750_WIFI_CSUM_TCP4 | (1u << 24);
    assert(netOffer(csum.q, true, false, true, 64, [](NetFrame &) { return true; }, allPlusJunk) == NetOffer::queued);
    assert(netQueuePeek(csum.q)->csumFlags == (SM8750_WIFI_CSUM_IP4 | SM8750_WIFI_CSUM_TCP4));
    assert(netOffer(csum.q, true, true, false, 64, [](NetFrame &) { return true; }, allPlusJunk) == NetOffer::queued);
    netQueuePop(csum.q, true);
    assert(csum.slots[0].csumFlags == 0);
    assert(netQueuePeek(csum.q)->eapol && netQueuePeek(csum.q)->csumFlags == 0);
  }

  // Full 512-slot queue hysteresis (matches kDpTclEntries): data capacity 510, resumes at <= 255.
  {
    static NetFrame fullSlots[kNetQueueSlots];
    NetQueue fq{};
    fq.slot = fullSlots;
    fq.slots = kNetQueueSlots;
    assert(netDataCapacity(fq) == 510u);
    for (unsigned i = 0; i < 510u; ++i)
      assert(netOffer(fq, true, false, true, 64, [](NetFrame &) { return true; }) == NetOffer::queued);
    assert(netOffer(fq, true, false, true, 64, [](NetFrame &) { return true; }) == NetOffer::retry && fq.stalled);
    for (unsigned i = 0; i < 254u; ++i) {
      netQueuePop(fq, true);
      assert(!netQueueResume(fq));
    }
    netQueuePop(fq, true);
    assert(netQueueCount(fq) == 255u && netQueueResume(fq) && !netQueueResume(fq));
  }
}

void rxBatching()
{
  const uint8_t frame[64] = {};
  // Empty poll: never acquires or flushes.
  {
    unsigned acquires = 0, delivers = 0, flushes = 0;
    {
      NetRxBatch batch(
          [&] { ++acquires; return true; },
          [&](const uint8_t *, uint32_t, uint32_t) { ++delivers; return true; },
          [&](bool) { ++flushes; });
      (void)batch;
    }
    assert(acquires == 0 && delivers == 0 && flushes == 0);
  }
  // Burst interrupted by EAPOL flush: flushes and releases hold before EAPOL, re-acquires for trailing frames.
  {
    bool held = false;
    unsigned acquires = 0, delivers = 0, clientFlushes = 0, releases = 0;
    {
      NetRxBatch batch(
          [&] { assert(!held); held = true; ++acquires; return true; },
          [&](const uint8_t *, uint32_t len, uint32_t csum) {
            assert(held && len == 64 && csum == SM8750_WIFI_CSUM_TCP4);
            ++delivers;
            return true;
          },
          [&](bool hadFrames) {
            assert(held);
            if (hadFrames) ++clientFlushes;
            held = false;
            ++releases;
          });
      assert(batch.deliver(frame, 64, SM8750_WIFI_CSUM_TCP4));
      assert(batch.deliver(frame, 64, SM8750_WIFI_CSUM_TCP4));
      assert(acquires == 1 && delivers == 2 && clientFlushes == 0 && held);
      batch.flush();  // before EAPOL handoff
      assert(!held && clientFlushes == 1 && releases == 1);
      batch.flush();  // idempotent when not holding
      assert(!held && clientFlushes == 1 && releases == 1);
      assert(batch.deliver(frame, 64, SM8750_WIFI_CSUM_TCP4));
      assert(acquires == 2 && delivers == 3 && held);
    }
    assert(!held && acquires == 2 && delivers == 3 && clientFlushes == 2 && releases == 2);
  }
  // Detached client: deliver returns false -> releases lock without flushing empty queue.
  {
    bool held = false;
    unsigned clientFlushes = 0, releases = 0;
    {
      NetRxBatch batch(
          [&] { held = true; return true; },
          [&](const uint8_t *, uint32_t, uint32_t) { return false; },
          [&](bool hadFrames) {
            if (hadFrames) ++clientFlushes;
            held = false;
            ++releases;
          });
      assert(!batch.deliver(frame, 64, 0));
    }
    assert(!held && clientFlushes == 0 && releases == 1);
  }
}

void wakeAndClose()
{
  Queue test;
  std::mutex lock;
  std::condition_variable cv;
  bool waiting = false, open = true, complete = false;
  std::thread worker([&] {
    std::unique_lock guard(lock);
    waiting = true;
    cv.notify_all();
    while (netShouldWait(test.q, false))
      assert(cv.wait_for(guard, std::chrono::seconds(2)) != std::cv_status::timeout);
    assert(test.q.stalled);
    netQueueClear(test.q);
    open = false;
    complete = true;
    cv.notify_all();
  });
  {
    std::unique_lock guard(lock);
    assert(cv.wait_for(guard, std::chrono::seconds(2), [&] { return waiting; }));
    for (unsigned i = 0; i < netDataCapacity(test.q); ++i) {
      assert(test.offer(i) == NetOffer::queued);
      if (netQueueWake(test.q, waiting)) cv.notify_one();
    }
    assert(test.offer(7) == NetOffer::retry);
    assert(cv.wait_for(guard, std::chrono::seconds(2), [&] { return complete; }));
    assert(test.offer(8, true, open) == NetOffer::down);
    assert(!netQueueResume(test.q) && netQueueCount(test.q) == 0 && test.q.dropped == 6);
    assert(test.offer(9) == NetOffer::queued && netQueuePeek(test.q)->bytes[0] == 9);
    // The producer finished before the worker tested its sleep predicate.
    assert(!netQueueWake(test.q, false) && !netShouldWait(test.q, false));
  }
  worker.join();
}

}

int main()
{
  pressure();
  rxBatching();
  wakeAndClose();
}
