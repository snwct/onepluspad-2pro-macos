// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable adaptive idle poll backoff and STA power-save gating for Sm8750Wifi
// (zero IOKit dependencies; host tests: drivers/soc/wifi/tests/idle_poll_host.cpp).
#pragma once
#include <stdint.h>

namespace sm8750wifi {

// Active WBM/RX poll period from Sm8750Wifi.cpp (Wi-Fi pin 3365412e).
constexpr uint32_t kWifiPollActiveMs = 2u;
// Tier 1 (deliberate deviation from Sm8750Wifi.cpp fixed 2 ms): after 50 ms quiet, step to
// 10 ms (> Cluster 0 cl5 9.144 ms min residency in osfmk/arm64/sm8750_pm_policy.h:23).
constexpr uint32_t kWifiPollTier1QuietMs = 50u;
constexpr uint32_t kWifiPollTier1Ms = 10u;
// Tier 2 (Sm8750Wifi.cpp 20 ms between-join idle cadence; sm8750_pm_policy.h:23 cl5):
// after 250 ms quiet, relax to 20 ms (hard ceiling when 802.11 STA Power Save is inactive).
constexpr uint32_t kWifiPollTier2QuietMs = 250u;
constexpr uint32_t kWifiPollTier2Ms = 20u;
// Tier 3 (IEEE 802.11 §11.2.1 100 TU = 102.4 ms beacon; Linux ath12k/mac.c dynamic PS):
// after 1000 ms quiet with STA Power Save active on firmware, relax to 40 ms (< half beacon).
constexpr uint32_t kWifiPollTier3QuietMs = 1000u;
constexpr uint32_t kWifiPollTier3Ms = 40u;

// Sentinel meaning no caller/AWDL timer deadline constrains sleepMs() (WifiIdlePoll.h).
constexpr uint32_t kWifiNoDeadlineMs = 0xffffffffu;

// Linux mac80211 / ath12k (drivers/net/wireless/ath/ath12k/mac.c) disables STA
// power save while a concurrent multi-channel VDEV (AWDL vdev 1) is active so
// MCC time-slicing does not conflict with vdev 0 dozing between beacons.
inline bool wifiEffectiveStaPs(bool userWantedPs, bool awdlActive)
{
  return userWantedPs && !awdlActive;
}

// Track monotonic RX/TX/control activity and compute the adaptive waitForTx()
// sleep period, clamped to any earlier scheduled timer deadline.
struct WifiIdlePoll {
  uint64_t lastActiveMs = 0;
  uint64_t lastActivitySeq = 0;
  bool initialized = false;

  void reset(uint64_t nowMs = 0)
  {
    lastActiveMs = nowMs;
    lastActivitySeq = 0;
    initialized = false;
  }

  void noteActive(uint64_t nowMs)
  {
    initialized = true;
    lastActiveMs = nowMs;
  }

  // Record a turn's monotonic activity sequence (RX/TX/non-stats WMI/HTT).
  // Returns true if activity occurred since the previous observation.
  bool observe(uint64_t nowMs, uint64_t activitySeq, bool forceActive)
  {
    if (!initialized) {
      initialized = true;
      lastActivitySeq = activitySeq;
      lastActiveMs = nowMs;
      return true;
    }
    const bool changed = activitySeq != lastActivitySeq;
    lastActivitySeq = activitySeq;
    if (changed || forceActive) {
      lastActiveMs = nowMs;
      return true;
    }
    return false;
  }

  // Compute waitForTx() sleep duration in milliseconds.
  // - activeWork refreshes lastActiveMs and returns kWifiPollActiveMs (2 ms).
  // - Otherwise selects the backoff tier from quiet duration (nowMs - lastActiveMs),
  //   capping at 20 ms when !staPsActive and extending to 40 ms only when staPsActive.
  // - Clamps to nextDeadlineMs when a scheduled timer expires sooner (0 = already
  //   due -> kWifiPollActiveMs so retry runs promptly without spinning).
  uint32_t sleepMs(uint64_t nowMs, bool activeWork, uint32_t nextDeadlineMs = kWifiNoDeadlineMs,
                   bool staPsActive = false)
  {
    if (!initialized) {
      initialized = true;
      lastActiveMs = nowMs;
    }
    if (activeWork) {
      lastActiveMs = nowMs;
      return kWifiPollActiveMs;
    }
    const uint64_t quietMs = nowMs >= lastActiveMs ? (nowMs - lastActiveMs) : 0u;
    uint32_t period = kWifiPollActiveMs;
    if (staPsActive && quietMs >= kWifiPollTier3QuietMs) period = kWifiPollTier3Ms;
    else if (quietMs >= kWifiPollTier2QuietMs) period = kWifiPollTier2Ms;
    else if (quietMs >= kWifiPollTier1QuietMs) period = kWifiPollTier1Ms;

    if (nextDeadlineMs != kWifiNoDeadlineMs) {
      if (nextDeadlineMs == 0u) return kWifiPollActiveMs;
      if (nextDeadlineMs < period) period = nextDeadlineMs;
    }
    return period ? period : 1u;
  }
};

}  // namespace sm8750wifi
