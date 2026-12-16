// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU exit-latency QoS hold while UFS commands are in flight.
// Mirrors Linux ufs-qcom's dev_pm_qos vote: keeps CPUs in WFI while I/O is active so
// interrupt-driven completions do not pay deep idle exit latencies (ret 129 us, cl5 1983 us),
// then releases the hold after a short idle linger so idle power is preserved.
//
// Port:
//   uint64_t now();
//   uint64_t ticks(uint32_t us);
//   int hold(uint32_t limitUs);     // < 0 if unavailable
//   void release(int handle);
//   bool wanted();                  // true while interrupt-mode commands are active
//   void arm(uint64_t delayTicks);  // one-shot timer calling ufsCpuQosTimer
//   void cancel();                  // cancel armed timer (quiesce / suspend)
//   void lock();
//   void unlock();
#pragma once
#include <stdint.h>

// SM8750 idle-state exit latencies (osfmk/arm64/sm8750_pm_policy.h:23, sm8750.dtsi):
// ret = 129 us (E) / 130 us (P), cl5 = 1983 us (9.144 ms min residency).
static constexpr uint32_t kUfsCpuQosLimitUs = 44U;         // < ret 129 us -> WFI only during I/O bursts
static constexpr uint32_t kUfsCpuQosSingleLimitUs = 200U;  // > ret 129/130 us, < cl5 1983 us -> allows ret for isolated QD=1 I/O
// 2 ms idle linger (sm8750_pm_policy.h:23 cl5 9.144 ms min residency; cut from 10 ms to preserve ret/cl5 residency).
static constexpr uint32_t kUfsCpuQosLingerUs = 2000U;
static constexpr uint32_t kUfsCpuQosUnheld = UINT32_MAX;

struct UfsCpuQos {
  uint32_t limitUs = kUfsCpuQosLimitUs;
  uint32_t singleLimitUs = kUfsCpuQosSingleLimitUs;
  uint32_t lingerUs = kUfsCpuQosLingerUs;
  uint32_t inflight = 0;
  uint32_t activeLimitUs = kUfsCpuQosUnheld;
  uint64_t lastIdle = 0;
  int handle = -1;
  bool armed = false;
  bool quiesced = false;
  uint64_t holds = 0;
  uint64_t releases = 0;
  uint64_t heldTicks = 0;
  uint64_t since = 0;
};

static inline uint32_t ufsCpuQosTargetLimit (const UfsCpuQos &q, bool burst)
{
  if (!q.limitUs) return 0;
  if (burst || !q.singleLimitUs || q.singleLimitUs <= q.limitUs) return q.limitUs;
  return q.singleLimitUs;
}

template <class Port>
static inline void ufsCpuQosGiveLocked (Port &port, UfsCpuQos &q)
{
  const int h = __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST);
  if (h < 0) return;
  // Clear handle BEFORE resetting activeLimitUs to kUfsCpuQosUnheld (UINT32_MAX) so lockless
  // ufsCpuQosBegin() can never observe a spurious activeLimitUs <= burstLim while unheld.
  __atomic_store_n (&q.handle, -1, __ATOMIC_SEQ_CST);
  __atomic_store_n (&q.activeLimitUs, kUfsCpuQosUnheld, __ATOMIC_RELEASE);
  port.release (h);
  ++q.releases;
  const uint64_t t = port.now ();
  if (t > q.since) q.heldTicks += t - q.since;
}

template <class Port>
static inline void ufsCpuQosTakeLocked (Port &port, UfsCpuQos &q, bool burst = false)
{
  const uint32_t want = ufsCpuQosTargetLimit (q, burst);
  if (q.quiesced || !want || !port.wanted ()) return;
  const int curH = __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST);
  if (curH >= 0 && q.activeLimitUs <= want) return;
  // Acquire the tighter hold BEFORE releasing the superseded looser hold: eliminates any unheld
  // gap during 200 us -> 44 us tightening and keeps the existing hold intact if port.hold() fails.
  const int h = port.hold (want);
  if (h < 0) return;
  __atomic_store_n (&q.activeLimitUs, want, __ATOMIC_RELEASE);
  __atomic_store_n (&q.handle, h, __ATOMIC_SEQ_CST);
  ++q.holds;
  const uint64_t now = port.now ();
  if (curH >= 0) {
    port.release (curH);
    ++q.releases;
    if (now > q.since) q.heldTicks += now - q.since;
  }
  q.since = now;
}

// Command entered flight (thread context). Fast path once tightened: atomic add + two loads.
template <class Port>
static inline void ufsCpuQosBegin (Port &port, UfsCpuQos &q)
{
  const uint32_t in = __atomic_add_fetch (&q.inflight, 1U, __ATOMIC_SEQ_CST);
  const uint32_t burstLim = __atomic_load_n (&q.limitUs, __ATOMIC_RELAXED);
  if (!burstLim) return;
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 &&
      __atomic_load_n (&q.activeLimitUs, __ATOMIC_ACQUIRE) <= burstLim) return;
  port.lock ();
  const uint32_t liveIn = __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST);
  if (liveIn > 0) {
    const bool burst = (in >= 2U) || (liveIn >= 2U) || (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0);
    ufsCpuQosTakeLocked (port, q, burst);
  }
  port.unlock ();
}

// Command left flight (thread context). Last one arms the one-shot linger timer.
template <class Port>
static inline void ufsCpuQosEnd (Port &port, UfsCpuQos &q)
{
  if (__atomic_sub_fetch (&q.inflight, 1U, __ATOMIC_SEQ_CST)) return;
  __atomic_store_n (&q.lastIdle, port.now (), __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) < 0) return;
  if (!__atomic_exchange_n (&q.armed, true, __ATOMIC_SEQ_CST)) port.arm (port.ticks (q.lingerUs));
}

// One-shot linger timer: release once idle for lingerUs, else re-arm for remaining window.
template <class Port>
static inline void ufsCpuQosTimer (Port &port, UfsCpuQos &q)
{
  uint64_t rearmDelay = 0;
  port.lock ();
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  const uint64_t now = port.now (), linger = port.ticks (q.lingerUs);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 && !__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) {
    const uint64_t idle = __atomic_load_n (&q.lastIdle, __ATOMIC_SEQ_CST);
    if (now >= idle && now - idle >= linger) {
      ufsCpuQosGiveLocked (port, q);
      const uint32_t liveIn = __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST);
      if (!q.quiesced && liveIn) ufsCpuQosTakeLocked (port, q, liveIn >= 2U);
    } else {
      rearmDelay = (idle > now) ? linger : (idle + linger - now);
      __atomic_store_n (&q.armed, true, __ATOMIC_SEQ_CST);
    }
  }
  port.unlock ();
  if (rearmDelay) port.arm (rearmDelay);
}

// Release immediately and suppress new holds during system sleep.
template <class Port>
static inline void ufsCpuQosQuiesce (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = true;
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  ufsCpuQosGiveLocked (port, q);
  port.unlock ();
  port.cancel ();
}

// Allow holds again after resume.
template <class Port>
static inline void ufsCpuQosResume (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = false;
  const uint32_t liveIn = __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST);
  if (liveIn) ufsCpuQosTakeLocked (port, q, liveIn >= 2U);
  port.unlock ();
}
