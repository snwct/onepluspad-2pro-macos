// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan test for Sm8750GpuCpuQos.h: single-slot cpuidle latency hold while GPU
// submissions are in flight, busy-frame protection across linger ticks, idle release,
// quiesce/resume across slumber/suspend, error-handle safety, and concurrent submit/timer race.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -I.. test_gpu_cpu_qos.cpp -o /tmp/test_gpu_cpu_qos && /tmp/test_gpu_cpu_qos
#include "Sm8750GpuCpuQos.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

using namespace sm8750gpu;

namespace {

unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

struct FakePort {
  std::atomic<uint64_t> nowUs{1000};
  std::atomic<bool> gpuBusy{false};
  bool failHold = false;
  int nextHandle = 3;
  int activeHandle = -1;
  uint32_t lastLimit = 0;
  uint64_t lastDelayUs = 0;
  unsigned holdCalls = 0;
  unsigned releaseCalls = 0;
  unsigned armCalls = 0;
  unsigned cancelCalls = 0;
  unsigned lockCalls = 0;
  std::mutex mu;

  uint64_t now() const { return nowUs.load(std::memory_order_relaxed); }
  uint64_t ticks(uint32_t us) const { return us; }
  bool busy() const { return gpuBusy.load(std::memory_order_seq_cst); }
  int hold(uint32_t limitUs)
  {
    ++holdCalls;
    lastLimit = limitUs;
    if (failHold) return -1;
    CHECK(activeHandle < 0);  // must never consume > 1 latency slot
    activeHandle = nextHandle++;
    return activeHandle;
  }
  void release(int h)
  {
    ++releaseCalls;
    CHECK(h >= 0 && h == activeHandle);
    activeHandle = -1;
  }
  void arm(uint64_t delayTicks)
  {
    ++armCalls;
    lastDelayUs = delayTicks;
  }
  void cancel() { ++cancelCalls; }
  void lock()
  {
    mu.lock();
    ++lockCalls;
  }
  void unlock() { mu.unlock(); }
};

void testLifecycle()
{
  FakePort port;
  GpuCpuQos q;

  // 1. First submit acquires 500 us hold and arms 10 ms linger timer.
  port.gpuBusy.store(true);
  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 1 && port.lastLimit == kGpuCpuQosLimitUs && port.activeHandle >= 0);
  CHECK(port.armCalls == 1 && port.lastDelayUs == kGpuCpuQosLingerUs);

  // 2. Second submit takes lockless fast path (no lock, no second slot).
  const unsigned locksAfterFirst = port.lockCalls;
  port.nowUs += 500;
  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 1 && port.lockCalls == locksAfterFirst && port.activeHandle >= 0);

  // 3. Long-running frame: timer fires while GPU is still busy -> keeps hold, re-arms full linger.
  port.nowUs += kGpuCpuQosLingerUs;
  gpuCpuQosTimer(port, q);
  CHECK(port.releaseCalls == 0 && port.activeHandle >= 0);
  CHECK(port.armCalls == 2 && port.lastDelayUs == kGpuCpuQosLingerUs);

  // 4. Retire callback while still busy is a no-op; once drained, stamps lastIdle without locking.
  const unsigned locksBeforeRetire = port.lockCalls;
  gpuCpuQosRetired(port, q);
  port.nowUs += 2000;
  port.gpuBusy.store(false);
  gpuCpuQosRetired(port, q);
  CHECK(port.lockCalls == locksBeforeRetire && port.activeHandle >= 0);

  // 5. Early timer tick (only 3 ms idle since retire) re-arms remaining 7 ms window.
  port.nowUs += 3000;
  gpuCpuQosTimer(port, q);
  CHECK(port.releaseCalls == 0 && port.activeHandle >= 0);
  CHECK(port.armCalls == 3 && port.lastDelayUs == kGpuCpuQosLingerUs - 3000);

  // 6. Full linger elapsed while idle -> releases hold cleanly and accounts heldTicks.
  port.nowUs += kGpuCpuQosLingerUs;
  gpuCpuQosTimer(port, q);
  CHECK(port.releaseCalls == 1 && port.activeHandle < 0 && q.holds == 1 && q.releases == 1 && q.heldTicks > 0);
}

void testPolledNoRetireAndQuiesce()
{
  FakePort port;
  GpuCpuQos q;

  // Polled-mode / fast job that finishes without gpuCpuQosRetired: timer armed at submit still releases.
  port.gpuBusy.store(false);
  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 1 && port.armCalls == 1 && port.activeHandle >= 0);
  port.nowUs += kGpuCpuQosLingerUs;
  gpuCpuQosTimer(port, q);
  CHECK(port.releaseCalls == 1 && port.activeHandle < 0);

  // Quiesce releases immediately, cancels timer, suppresses new submits until resume.
  port.gpuBusy.store(true);
  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 2 && port.activeHandle >= 0);
  gpuCpuQosQuiesce(port, q);
  CHECK(port.releaseCalls == 2 && port.activeHandle < 0 && port.cancelCalls == 1);

  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 2 && port.activeHandle < 0);

  // Resume with work already pending re-acquires immediately.
  gpuCpuQosResume(port, q);
  CHECK(port.holdCalls == 3 && port.activeHandle >= 0);

  // Clean quiesce at end leaves zero leak.
  port.gpuBusy.store(false);
  gpuCpuQosQuiesce(port, q);
  CHECK(port.releaseCalls == 3 && port.activeHandle < 0 && q.holds == q.releases);
}

void testHoldUnavailable()
{
  FakePort port;
  port.failHold = true;
  GpuCpuQos q;

  port.gpuBusy.store(true);
  gpuCpuQosSubmit(port, q);
  CHECK(port.holdCalls == 1 && port.activeHandle < 0 && q.holds == 0 && port.armCalls == 0);
  port.gpuBusy.store(false);
  gpuCpuQosRetired(port, q);
  gpuCpuQosTimer(port, q);
  gpuCpuQosQuiesce(port, q);
  CHECK(port.releaseCalls == 0 && q.releases == 0);
}

void testConcurrentSubmitTimerRace()
{
  FakePort port;
  GpuCpuQos q;
  q.lingerUs = 1u;

  std::atomic<bool> stop{false};
  std::thread timerThread([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      port.nowUs.fetch_add(2, std::memory_order_relaxed);
      gpuCpuQosTimer(port, q);
    }
  });

  for (unsigned i = 0; i < 4000; ++i) {
    port.gpuBusy.store(true, std::memory_order_seq_cst);
    gpuCpuQosSubmit(port, q);
    // While busy and after submit returns, the hold MUST be active (Dekker guarantee).
    CHECK(__atomic_load_n(&q.handle, __ATOMIC_SEQ_CST) >= 0);
    port.gpuBusy.store(false, std::memory_order_seq_cst);
    gpuCpuQosRetired(port, q);
  }

  stop.store(true, std::memory_order_relaxed);
  timerThread.join();

  // Final idle timer tick drains any remaining hold cleanly.
  port.gpuBusy.store(false, std::memory_order_seq_cst);
  port.nowUs.fetch_add(100, std::memory_order_relaxed);
  gpuCpuQosTimer(port, q);
  CHECK(port.activeHandle < 0 && q.holds == q.releases && q.holds >= 1);
}

}  // namespace

int main()
{
  testLifecycle();
  testPolledNoRetireAndQuiesce();
  testHoldUnavailable();
  testConcurrentSubmitTimerRace();
  std::printf("PASS: GPU cpuidle QoS: lifecycle, busy protection, polled release, quiesce/resume, unavailable hold, Dekker race (%u checks)\n",
              checks);
  return 0;
}
