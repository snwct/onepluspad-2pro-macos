// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU exit-latency QoS hold while GPU submissions are in flight.
// SM8750 PSCI idle states in sm8750.dtsi (sm8750_pm.c) have exit latencies
// ret = 129 us and cl5 = 1983 us. Holding 500 us blocks cluster power-down (cl5)
// while still allowing per-CPU ret and WFI, preventing +1.7..3.4 ms wake stalls on
// synchronous GPU fence waits, then releases after an idle linger matching UfsCpuQos.h
// so idle power is unchanged.
//
// Port (all methods called in thread context, never from primary IRQ):
//   uint64_t now();
//   uint64_t ticks(uint32_t us);
//   int hold(uint32_t limitUs);     // < 0 if unavailable
//   void release(int handle);
//   bool busy();                    // true while submitted != retired across GPU rings
//   void arm(uint64_t delayTicks);  // one-shot timer calling gpuCpuQosTimer
//   void cancel();                  // cancel armed timer (quiesce / suspend)
//   void lock();
//   void unlock();
#pragma once
#include <stdint.h>

namespace sm8750gpu {

// Below SM8750 cl5 exit latency (1983 us in sm8750.dtsi; sm8750_pm.c) while allowing ret (129 us) and wfi.
static constexpr uint32_t kGpuCpuQosLimitUs = 500u;
// Idle linger matching UfsCpuQos.h (kUfsCpuQosLingerUs = 10000 us) before releasing the hold.
static constexpr uint32_t kGpuCpuQosLingerUs = 10000u;

struct GpuCpuQos {
  uint32_t limitUs = kGpuCpuQosLimitUs;
  uint32_t lingerUs = kGpuCpuQosLingerUs;
  uint64_t submitGen = 0;
  uint64_t lastActivity = 0;
  uint64_t lastIdle = 0;
  int handle = -1;
  bool armed = false;
  bool quiesced = false;
  uint64_t holds = 0;
  uint64_t releases = 0;
  uint64_t heldTicks = 0;
  uint64_t since = 0;
};

template <class Port>
static inline uint64_t gpuCpuQosTakeLocked(Port &port, GpuCpuQos &q, uint64_t now)
{
  if (__atomic_load_n(&q.quiesced, __ATOMIC_RELAXED) ||
      __atomic_load_n(&q.handle, __ATOMIC_RELAXED) >= 0 || !q.limitUs) {
    return 0;
  }
  const int h = port.hold(q.limitUs);
  if (h < 0) return 0;
  __atomic_store_n(&q.handle, h, __ATOMIC_SEQ_CST);
  ++q.holds;
  q.since = now;
  __atomic_store_n(&q.lastIdle, now, __ATOMIC_RELAXED);
  if (!__atomic_load_n(&q.armed, __ATOMIC_RELAXED)) {
    __atomic_store_n(&q.armed, true, __ATOMIC_SEQ_CST);
    return port.ticks(q.lingerUs);
  }
  return 0;
}

template <class Port>
static inline void gpuCpuQosGiveLocked(Port &port, GpuCpuQos &q, int h, uint64_t now)
{
  port.release(h);
  ++q.releases;
  if (now > q.since) q.heldTicks += now - q.since;
}

// Submission placed on a GPU ring (thread context). Fast path: atomic gen bump + handle load.
template <class Port>
static inline void gpuCpuQosSubmit(Port &port, GpuCpuQos &q)
{
  const uint64_t now = port.now();
  __atomic_store_n(&q.lastActivity, now, __ATOMIC_RELEASE);
  __atomic_add_fetch(&q.submitGen, 1u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&q.handle, __ATOMIC_SEQ_CST) >= 0 ||
      !__atomic_load_n(&q.limitUs, __ATOMIC_RELAXED) ||
      __atomic_load_n(&q.quiesced, __ATOMIC_ACQUIRE)) {
    return;
  }
  port.lock();
  const uint64_t armDelay = gpuCpuQosTakeLocked(port, q, now);
  port.unlock();
  if (armDelay) port.arm(armDelay);
}

// Fence retirement callback (thread context). Stamps idle time when all rings have drained.
template <class Port>
static inline void gpuCpuQosRetired(Port &port, GpuCpuQos &q)
{
  if (port.busy()) return;
  __atomic_store_n(&q.lastIdle, port.now(), __ATOMIC_RELEASE);
  if (__atomic_load_n(&q.handle, __ATOMIC_ACQUIRE) < 0 ||
      __atomic_load_n(&q.armed, __ATOMIC_ACQUIRE)) {
    return;
  }
  uint64_t armDelay = 0;
  port.lock();
  if (__atomic_load_n(&q.handle, __ATOMIC_RELAXED) >= 0 &&
      !__atomic_load_n(&q.armed, __ATOMIC_RELAXED) &&
      !__atomic_load_n(&q.quiesced, __ATOMIC_RELAXED)) {
    __atomic_store_n(&q.armed, true, __ATOMIC_SEQ_CST);
    armDelay = port.ticks(q.lingerUs);
  }
  port.unlock();
  if (armDelay) port.arm(armDelay);
}

// One-shot linger timer: keeps the hold while GPU work is still in flight; releases once
// idle for lingerUs, guarded by Dekker ordering against gpuCpuQosSubmit's lockless fast path.
template <class Port>
static inline void gpuCpuQosTimer(Port &port, GpuCpuQos &q)
{
  uint64_t rearmDelay = 0;
  port.lock();
  __atomic_store_n(&q.armed, false, __ATOMIC_SEQ_CST);
  const int h = __atomic_load_n(&q.handle, __ATOMIC_RELAXED);
  if (h >= 0) {
    const uint64_t now = port.now();
    const uint64_t linger = port.ticks(q.lingerUs);
    if (__atomic_load_n(&q.quiesced, __ATOMIC_RELAXED)) {
      __atomic_store_n(&q.handle, -1, __ATOMIC_SEQ_CST);
      gpuCpuQosGiveLocked(port, q, h, now);
    } else {
      const uint64_t gen = __atomic_load_n(&q.submitGen, __ATOMIC_SEQ_CST);
      if (port.busy()) {
        __atomic_store_n(&q.lastIdle, now, __ATOMIC_RELAXED);
        rearmDelay = linger;
        __atomic_store_n(&q.armed, true, __ATOMIC_SEQ_CST);
      } else {
        const uint64_t idle = __atomic_load_n(&q.lastIdle, __ATOMIC_ACQUIRE);
        const uint64_t act = __atomic_load_n(&q.lastActivity, __ATOMIC_ACQUIRE);
        const uint64_t ref = idle >= act ? idle : act;
        if (now >= ref && now - ref >= linger) {
          __atomic_store_n(&q.handle, -1, __ATOMIC_SEQ_CST);
          if (__atomic_load_n(&q.submitGen, __ATOMIC_SEQ_CST) != gen || port.busy()) {
            __atomic_store_n(&q.handle, h, __ATOMIC_SEQ_CST);
            __atomic_store_n(&q.lastIdle, now, __ATOMIC_RELAXED);
            rearmDelay = linger;
            __atomic_store_n(&q.armed, true, __ATOMIC_SEQ_CST);
          } else {
            gpuCpuQosGiveLocked(port, q, h, now);
          }
        } else {
          rearmDelay = (ref > now) ? linger : (ref + linger - now);
          __atomic_store_n(&q.armed, true, __ATOMIC_SEQ_CST);
        }
      }
    }
  }
  port.unlock();
  if (rearmDelay) port.arm(rearmDelay);
}

// Release immediately and suppress new holds across GPU slumber, loss, or system sleep.
template <class Port>
static inline void gpuCpuQosQuiesce(Port &port, GpuCpuQos &q)
{
  port.lock();
  __atomic_store_n(&q.quiesced, true, __ATOMIC_SEQ_CST);
  __atomic_store_n(&q.armed, false, __ATOMIC_SEQ_CST);
  const int h = __atomic_load_n(&q.handle, __ATOMIC_RELAXED);
  if (h >= 0) {
    __atomic_store_n(&q.handle, -1, __ATOMIC_SEQ_CST);
    gpuCpuQosGiveLocked(port, q, h, port.now());
  }
  port.unlock();
  port.cancel();
}

// Re-enable holds after wake or recovery; re-acquire immediately if work is already in flight.
template <class Port>
static inline void gpuCpuQosResume(Port &port, GpuCpuQos &q)
{
  uint64_t armDelay = 0;
  port.lock();
  __atomic_store_n(&q.quiesced, false, __ATOMIC_SEQ_CST);
  if (port.busy()) armDelay = gpuCpuQosTakeLocked(port, q, port.now());
  port.unlock();
  if (armDelay) port.arm(armDelay);
}

}  // namespace sm8750gpu
