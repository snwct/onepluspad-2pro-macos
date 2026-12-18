// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for SmmuTakeover.h and SmmuAsid.h shared active-S1 ASID checks:
//   1. Cross-bank ASID conflict rejection via SmmuAsid::smmuAsidInUse (TTBR0_HI and TTBR1_HI)
//   2. Fallback to a lower context bank when top bank's ASID is held by another active S1 bank
//   3. Inactive banks (SCTLR.M=0) and stage-2 banks (CBAR.TYPE=0) do not cause false ASID conflicts
//   4. Stream reuse falls back to a lower exclusive bank when the reused bank's ASID collides
//   5. 8-bit ASID encoding in TTBR0_HI (cb + 0x24) and TTBR1_HI (cb + 0x2c)
#include "SmmuTakeover.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>

namespace {

struct SmmuModel {
  // SM8750 apps SMMU geometry (matching smmu_identity_host.cpp): 127 groups, 83 banks, 128 global pages, 36-bit IAS/OAS/UBS.
  static constexpr unsigned kPages = 128;
  static constexpr unsigned kBanks = 83;
  static constexpr unsigned kTopBank = kBanks - 1;  // 82
  std::map<uint32_t, uint32_t> reg;

  SmmuModel ()
  {
    reg[0x20] = 0x4c017e7fU;  // IDR0: S1TS=1, NUMSMRG=127
    reg[0x24] = 0x60000053U;  // IDR1: PAGESIZE=4K, NUMPAGENDXB=6 (128 pages), NUMCB=83
    reg[0x28] = 0x5111U;      // IDR2: PTFSv8_4KB=1, IAS=36, OAS=36, UBS=36
  }

  static constexpr uint32_t cb (unsigned bank) { return (kPages + bank) * 4096U; }

  auto rd () const
  {
    return [this] (unsigned offset) -> uint32_t {
      auto it = reg.find (offset);
      return it != reg.end () ? it->second : 0U;
    };
  }

  void setActiveS1Bank (unsigned bank, uint32_t ttbr0Hi, uint32_t ttbr1Hi)
  {
    reg[0x1000U + 4U * bank] = (1U << 16) | (0xfU << 12) | (3U << 8);
    reg[0x1800U + 4U * bank] = 1U;
    reg[cb (bank) + 0x24U] = ttbr0Hi;
    reg[cb (bank) + 0x2cU] = ttbr1Hi;
    reg[cb (bank)] = 0x27U;  // SCTLR.M = 1
  }
};

void testTtbrAsidEncoding ()
{
  static_assert (ufsSmmuAsid (82) == 82U, "bank 82 ASID");
  static_assert (ufsSmmuAsid (0x152U) == 0x52U, "8-bit ASID mask");
  static_assert (ufsSmmuTtbr0Hi (0x8e0efb000ULL, 81) == 0x00510008U, "36-bit PA + bank 81 ASID");
  static_assert (ufsSmmuTtbr1Hi (81) == 0x00510000U, "TTBR1_HI bank 81 ASID");
  static_assert (ufsSmmuTtbr0Hi (0x0000abcd12345000ULL, 82) == 0x0052abcdU, "48-bit PA + bank 82 ASID");
  static_assert (ufsSmmuTtbr1Hi (82) == 0x00520000U, "TTBR1_HI bank 82 ASID");

  // Confirm top 16 bits above 48-bit PA cannot bleed into ASID bits [31:16].
  assert (ufsSmmuTtbr0Hi (0xffff000800000000ULL, 7) == 0x00070008U);
  assert (ufsSmmuTtbr1Hi (0) == 0U);
}

void testAsidInUseHelper ()
{
  SmmuModel m;
  assert (!sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 82, 82, m.rd ()));

  // Active S1 bank holding ASID 82 in TTBR0_HI triggers conflict.
  m.setActiveS1Bank (7, (82U << 16) | 8U, 0U);
  assert (sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 82, 82, m.rd ()));
  assert (!sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 82, 81, m.rd ()));
  // skipBank ignores self.
  assert (!sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 7, 82, m.rd ()));

  // Disabled bank (SCTLR.M = 0) does not hold the ASID.
  m.reg[SmmuModel::cb (7)] = 0U;
  assert (!sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 82, 82, m.rd ()));

  // Active stage-2 bank (CBAR.TYPE = 0) does not share stage-1 ASID space.
  m.reg[SmmuModel::cb (7)] = 0x27U;
  m.reg[0x1000U + 4U * 7U] = 0U;
  assert (!sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 82, 82, m.rd ()));

  // Active S1 bank holding ASID 80 in TTBR1_HI triggers conflict.
  m.setActiveS1Bank (9, 9U << 16, 80U << 16);
  assert (sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, 80, 80, m.rd ()));
}

void testPlanRejectsAndFallsBackOnAsidConflict ()
{
  const uint64_t dma = 0x880000000ULL;
  const uint64_t bytes = 0x100000ULL;

  // Baseline: top bank (82) is selected when free and ASID 82 is unused.
  {
    SmmuModel m;
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (!p.error && p.bank == SmmuModel::kTopBank);
  }

  // Active S1 bank 7 holds ASID 82 in TTBR0_HI: bank 82 rejected, planUfsSmmu falls back to bank 81.
  {
    SmmuModel m;
    m.setActiveS1Bank (7, (82U << 16) | 8U, 0U);
    UfsSmmuPlan top = planUfsSmmuBank (kUfsStream, dma, bytes, m.rd (), 0);
    assert (top.error && std::strcmp (top.error, "ASID held by active S1 bank") == 0);
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (!p.error && p.bank == SmmuModel::kTopBank - 1U);
  }

  // Active S1 bank 10 holds ASID 82 in TTBR1_HI and bank 11 holds ASID 81 in TTBR0_HI -> falls back to bank 80.
  {
    SmmuModel m;
    m.setActiveS1Bank (10, 10U << 16, 82U << 16);
    m.setActiveS1Bank (11, (81U << 16) | 8U, 11U << 16);
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (!p.error && p.bank == SmmuModel::kTopBank - 2U);
  }

  // Existing UFS stream already routed to top bank 82 (released to bypass by UEFI),
  // but another active S1 bank now holds ASID 82 -> transfers UFS stream to bank 81 (reuse = false).
  {
    SmmuModel m;
    m.reg[0x800U + 4U * 4U] = 0x80000000U | kUfsStream;
    m.reg[0xc00U + 4U * 4U] = SmmuModel::kTopBank;
    m.reg[0x1000U + 4U * SmmuModel::kTopBank] = 0x10000U;
    m.reg[0x1800U + 4U * SmmuModel::kTopBank] = 1U;
    m.setActiveS1Bank (5, (SmmuModel::kTopBank << 16) | 8U, 0U);
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (!p.error && !p.reuse && p.slot == 4U && p.bank == SmmuModel::kTopBank - 1U);
  }

  // All 8 attempted candidate banks have conflicting ASIDs -> fails with ASID error.
  {
    SmmuModel m;
    for (unsigned i = 0; i < 8; ++i) {
      const unsigned candidate = SmmuModel::kTopBank - i;
      m.setActiveS1Bank (i, (candidate << 16) | 8U, 0U);
    }
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (p.error && std::strcmp (p.error, "ASID held by active S1 bank") == 0);
  }

  // No free stream-match group is reported before ASID checks (non-retryable).
  {
    SmmuModel m;
    for (unsigned i = 0; i < 127; ++i) {
      m.reg[0x800U + 4U * i] = 0x80000000U | (0x100U + i);
      m.reg[0xc00U + 4U * i] = 0U;
    }
    m.setActiveS1Bank (5, (SmmuModel::kTopBank << 16) | 8U, 0U);
    UfsSmmuPlan p = planUfsSmmu (kUfsStream, dma, bytes, m.rd ());
    assert (p.error && std::strcmp (p.error, "no free stream-match group") == 0);
  }
}

}  // namespace

int main ()
{
  testTtbrAsidEncoding ();
  testAsidInUseHelper ();
  testPlanRejectsAndFallsBackOnAsidConflict ();
  std::printf ("ufs-smmu-takeover: all tests passed\n");
  return 0;
}
