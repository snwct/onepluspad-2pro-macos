// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot-time, read-only hardware DMA coherency self-test for SM8750 UFS.
//
// SM8750's UFS host controller is marked dma-coherent in Linux sm8750.dtsi and
// maps DRAM through Stage-1 WB-RWA Inner Shareable descriptors. Before eliding
// software cache maintenance (dc cvac/civac/ivac), prove both snooping
// directions live against LUN 0 LBA 0 and LBA 1 without ever writing storage:
//
//   1. Read LBA 0 and LBA 1 with full software cache maintenance into ref0/ref1.
//      Require ref0 != ref1 (e.g. Protective MBR vs GPT header on a GPT disk).
//   2. Pass 1 (dramLba=0, cacheLba=1): clean a valid READ(10) LBA 0 UCD and
//      data buffer to DRAM, then dirty CPU cache ONLY (no dc cvac/civac) with
//      LBA 1 in the CDB, 0x5a response poison, and (ref1 ^ 0xa5) data poison.
//      Submit with dmb oshst only, await completion with dmb oshld only (no
//      dc ivac), and require exact response + byte-for-byte match against ref1.
//      - Matching ref1 (not ref0) proves CPU->UFS snooping of the dirty CDB.
//      - Overwriting all 64 dirty cache lines of (ref1 ^ 0xa5) proves UFS->CPU
//        snooping of the 4 KiB read buffer and UCD response UPIU without ivac.
//   3. Pass 2 (dramLba=1, cacheLba=0, poison = ref0 ^ 0x5a): confirms symmetry
//      and rules out any coincidental match against stale DRAM contents.
//
// Fail-closed: any read mismatch, identical reference blocks, or setup/response
// failure leaves coherent=false and keeps full software cache maintenance.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace ufs_coherency {

constexpr size_t kBlockBytes = 4096;
constexpr size_t kScratchBytes = 4 * kBlockBytes;

struct Result {
  bool coherent = false;
  const char *reason = "not probed";
};

template <class Port>
bool probe(Port &port, uint8_t *scratch, Result *out)
{
  Result res{};
  if (!scratch) {
    res.reason = "no scratch buffer";
    if (out) *out = res;
    return false;
  }
  uint8_t *const ref0 = scratch;
  uint8_t *const ref1 = scratch + kBlockBytes;
  uint8_t *const poison = scratch + 2 * kBlockBytes;
  uint8_t *const got = scratch + 3 * kBlockBytes;

  if (!port.readRef(0, ref0)) {
    res.reason = "lba0 reference read failed";
    if (out) *out = res;
    return false;
  }
  if (!port.readRef(1, ref1)) {
    res.reason = "lba1 reference read failed";
    if (out) *out = res;
    return false;
  }
  if (memcmp(ref0, ref1, kBlockBytes) == 0) {
    res.reason = "lba0 and lba1 identical";
    if (out) *out = res;
    return false;
  }

  // Pass 1: DRAM holds LBA 0 CDB, CPU cache holds LBA 1 CDB + poisoned data.
  for (size_t i = 0; i < kBlockBytes; ++i) poison[i] = static_cast<uint8_t>(ref1[i] ^ 0xa5u);
  if (!port.readUnsynced(0, 1, poison, got)) {
    res.reason = "pass1 transfer failed";
    if (out) *out = res;
    return false;
  }
  if (memcmp(got, ref1, kBlockBytes) != 0) {
    res.reason = (memcmp(got, ref0, kBlockBytes) == 0) ? "pass1 cpu-to-ufs stale cdb"
               : (memcmp(got, poison, kBlockBytes) == 0) ? "pass1 ufs-to-cpu stale data"
                                                         : "pass1 mismatch";
    if (out) *out = res;
    return false;
  }

  // Pass 2: symmetric check (DRAM holds LBA 1 CDB, CPU cache holds LBA 0 CDB).
  for (size_t i = 0; i < kBlockBytes; ++i) poison[i] = static_cast<uint8_t>(ref0[i] ^ 0x5au);
  if (!port.readUnsynced(1, 0, poison, got)) {
    res.reason = "pass2 transfer failed";
    if (out) *out = res;
    return false;
  }
  if (memcmp(got, ref0, kBlockBytes) != 0) {
    res.reason = (memcmp(got, ref1, kBlockBytes) == 0) ? "pass2 cpu-to-ufs stale cdb"
               : (memcmp(got, poison, kBlockBytes) == 0) ? "pass2 ufs-to-cpu stale data"
                                                         : "pass2 mismatch";
    if (out) *out = res;
    return false;
  }

  res.coherent = true;
  res.reason = "verified";
  if (out) *out = res;
  return true;
}

}  // namespace ufs_coherency
