// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for UfsCoherency.h (fail-closed read-only DMA coherency
// self-test) and SmmuTakeover.h (Stage-1 8-bit ASID encoding and cross-bank
// ASID collision rejection).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "SmmuTakeover.h"
#include "UfsCoherency.h"

namespace {

#define CHECK(expr)                                                               \
  do {                                                                            \
    if (!(expr)) {                                                                \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);             \
      return 1;                                                                   \
    }                                                                             \
  } while (0)

struct FakeDiskPort {
  uint8_t lba[2][ufs_coherency::kBlockBytes]{};
  enum class Mode {
    Coherent,
    CpuToUfsStaleCdb,
    UfsToCpuStaleData,
    PartialCacheLineStale,
    Pass2StaleCdb,
    Pass2TransferFail,
    FailRef0,
    FailRef1,
  };
  Mode mode = Mode::Coherent;
  unsigned refReads = 0;
  unsigned unsyncedReads = 0;
  uint64_t seenDram[2]{};
  uint64_t seenCache[2]{};

  void fillDistinct()
  {
    for (size_t i = 0; i < ufs_coherency::kBlockBytes; ++i) {
      lba[0][i] = static_cast<uint8_t>((i * 13u + 7u) & 0xffu);
      lba[1][i] = static_cast<uint8_t>((i * 29u + 101u) & 0xffu);
    }
    // Realistic MBR / GPT signatures.
    lba[0][510] = 0x55;
    lba[0][511] = 0xaa;
    memcpy(lba[1], "EFI PART", 8);
  }

  bool readRef(uint64_t blk, uint8_t *dst4k)
  {
    ++refReads;
    if (blk == 0 && mode == Mode::FailRef0) return false;
    if (blk == 1 && mode == Mode::FailRef1) return false;
    if (blk > 1) return false;
    memcpy(dst4k, lba[blk], ufs_coherency::kBlockBytes);
    return true;
  }

  bool readUnsynced(uint64_t dramLba, uint64_t cacheLba, const uint8_t *poison4k, uint8_t *out4k)
  {
    const unsigned idx = unsyncedReads++;
    if (idx < 2) {
      seenDram[idx] = dramLba;
      seenCache[idx] = cacheLba;
    }
    if (dramLba > 1 || cacheLba > 1) return false;
    switch (mode) {
      case Mode::Coherent:
        memcpy(out4k, lba[cacheLba], ufs_coherency::kBlockBytes);
        return true;
      case Mode::CpuToUfsStaleCdb:
        memcpy(out4k, lba[dramLba], ufs_coherency::kBlockBytes);
        return true;
      case Mode::UfsToCpuStaleData:
        memcpy(out4k, poison4k, ufs_coherency::kBlockBytes);
        return true;
      case Mode::PartialCacheLineStale:
        memcpy(out4k, lba[cacheLba], ufs_coherency::kBlockBytes);
        // Simulate 1 of 64 cache lines failing to snoop (retained poison byte).
        out4k[63 * 64 + 17] = poison4k[63 * 64 + 17];
        return true;
      case Mode::Pass2StaleCdb:
        memcpy(out4k, lba[idx == 0 ? cacheLba : dramLba], ufs_coherency::kBlockBytes);
        return true;
      case Mode::Pass2TransferFail:
        if (idx == 1) return false;
        memcpy(out4k, lba[cacheLba], ufs_coherency::kBlockBytes);
        return true;
      case Mode::FailRef0:
      case Mode::FailRef1:
        return false;
    }
    return false;
  }
};

struct FakeSmmu {
  static constexpr unsigned kPages = 32;
  static constexpr unsigned kBanks = 128;
  std::unordered_map<unsigned, uint32_t> regs;

  FakeSmmu()
  {
    regs[0x20] = (1u << 30) | 128u;   // S1TS, 128 stream match groups
    regs[0x24] = (4u << 28) | kBanks; // 32 global pages, 128 context banks
    regs[0x28] = (1u << 12) | 0x222u; // 4K granule, 40-bit IAS/OAS/UBS
  }

  unsigned cbOff(unsigned bank) const { return (kPages + bank) * 4096u; }

  void setBank(unsigned bank, uint32_t sctlr, uint32_t cbar, uint32_t tcr2, uint32_t ttbr0Hi, uint32_t ttbr1Hi)
  {
    const unsigned cb = cbOff(bank);
    regs[cb] = sctlr;
    regs[0x1000u + 4u * bank] = cbar;
    regs[cb + 0x10u] = tcr2;
    regs[cb + 0x24u] = ttbr0Hi;
    regs[cb + 0x2cu] = ttbr1Hi;
  }

  uint32_t read(unsigned off) const
  {
    const auto it = regs.find(off);
    return it == regs.end() ? 0u : it->second;
  }
};

int testSmmuAsidEncodingAndCollision()
{
  // SM8750 Apps SMMU has ASIDPNE=0 and TCR2.AS=0 (8-bit ASID):
  // TTBR0_HI[23:16] and TTBR1_HI[23:16] carry 8-bit ASID = bank, bits [31:24] stay 0,
  // and TTBR0_HI[15:0] preserves BADDR[47:32].
  const uint64_t pa = (0x0008ULL << 32) | 0xc806a000ULL;
  const uint32_t ttbr0Hi = ufsSmmuTtbr0Hi(pa, 127);
  const uint32_t ttbr1Hi = ufsSmmuTtbr1Hi(127);
  CHECK((ttbr0Hi >> 16) == 127u);
  CHECK((ttbr0Hi >> 24) == 0u);
  CHECK((ttbr0Hi & 0xffffu) == 0x0008u);
  CHECK((ttbr1Hi >> 16) == 127u);
  CHECK((ttbr1Hi & 0xffffu) == 0u);

  // Upper bits above 8-bit ASID are masked off to match TCR2.AS=0.
  CHECK(ufsSmmuTtbr0Hi(pa, 0x17fu) == ttbr0Hi);
  CHECK(ufsSmmuTtbr1Hi(0x17fu) == ttbr1Hi);

  // Distinct non-zero banks never collide on ASID 0 or with each other.
  CHECK(ufsSmmuTtbr0Hi(0x80000000ULL, 1) == (1u << 16));
  CHECK(ufsSmmuTtbr0Hi(0x80000000ULL, 1) != ufsSmmuTtbr0Hi(0x80000000ULL, 2));
  CHECK((ufsSmmuTtbr0Hi(0x0000ffffffff0000ULL, 42) >> 16) == 42u);
  CHECK((ufsSmmuTtbr0Hi(0x0000ffffffff0000ULL, 42) & 0xffffu) == 0xffffu);

  // 1. Clean SMMU selects top bank 127.
  {
    FakeSmmu smmu;
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error == nullptr && plan.bank == 127u);
    CHECK((ufsSmmuTtbr0Hi(pa, plan.bank) >> 16) == plan.bank);
    CHECK((ufsSmmuTtbr1Hi(plan.bank) >> 16) == plan.bank);
  }

  // 2. Active Stage-1 bank holding ASID 127 in TTBR0_HI rejects bank 127 and falls back to 126.
  {
    FakeSmmu smmu;
    smmu.setBank(5, 0x67u, 0x10000u, 0u, 127u << 16, 0u);
    const UfsSmmuPlan direct = planUfsSmmuBank(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                               [&](unsigned off) { return smmu.read(off); }, 0);
    CHECK(direct.error != nullptr && strcmp(direct.error, "reserved context bank ASID already used") == 0);
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error == nullptr && plan.bank == 126u);
  }

  // 3. Active Stage-1 bank holding ASID 126 in TTBR1_HI is also skipped (falls back to 125).
  {
    FakeSmmu smmu;
    smmu.setBank(5, 0x67u, 0x10000u, 0u, 127u << 16, 0u);
    smmu.setBank(6, 0x67u, 0x10000u, 0u, 6u << 16, 126u << 16);
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error == nullptr && plan.bank == 125u);
  }

  // 4. 8-bit ASID bank (TCR2.AS=0) with upper byte set in TTBR0_HI[31:24] still collides on low 8 bits.
  {
    FakeSmmu smmu;
    smmu.setBank(5, 0x67u, 0x10000u, 0u, (0xab00u | 127u) << 16, 0u);
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error == nullptr && plan.bank == 126u);
  }

  // 5. 16-bit ASID bank (TCR2.AS=1): 0x017f does not collide with 8-bit 0x007f, while 0x007f does.
  {
    FakeSmmu smmu;
    smmu.setBank(5, 0x67u, 0x10000u, 1u << 4, 0x017fu << 16, 0u);
    const UfsSmmuPlan noCollide = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                              [&](unsigned off) { return smmu.read(off); });
    CHECK(noCollide.error == nullptr && noCollide.bank == 127u);

    smmu.setBank(5, 0x67u, 0x10000u, 1u << 4, 0x007fu << 16, 0u);
    const UfsSmmuPlan collides = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                             [&](unsigned off) { return smmu.read(off); });
    CHECK(collides.error == nullptr && collides.bank == 126u);
  }

  // 6. Stage-2 bank (CBAR[17:16]==0) or disabled Stage-1 bank (SCTLR.M==0) does not cause false collision.
  {
    FakeSmmu smmu;
    smmu.setBank(5, 0x67u, 0x00000u, 0u, 127u << 16, 127u << 16); // Stage-2 active
    smmu.setBank(6, 0x00u, 0x10000u, 0u, 127u << 16, 127u << 16); // Stage-1 disabled
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error == nullptr && plan.bank == 127u);
  }

  // 7. All 8 top banks colliding on ASID fails closed with ASID error.
  {
    FakeSmmu smmu;
    for (unsigned i = 0; i < 8; ++i) {
      smmu.setBank(10u + i, 0x67u, 0x10000u, 0u, (127u - i) << 16, 0u);
    }
    const UfsSmmuPlan plan = planUfsSmmu(0x0100u, 0x90000000ULL, 0x01000000ULL,
                                         [&](unsigned off) { return smmu.read(off); });
    CHECK(plan.error != nullptr && strcmp(plan.error, "reserved context bank ASID already used") == 0);
  }

  return 0;
}

int testCoherencyProbe()
{
  std::vector<uint8_t> scratch(ufs_coherency::kScratchBytes, 0);
  ufs_coherency::Result res{};

  // 1. Coherent hardware: both passes match bit-for-bit.
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::Coherent;
    CHECK(ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(res.coherent && strcmp(res.reason, "verified") == 0);
    CHECK(port.refReads == 2 && port.unsyncedReads == 2);
    CHECK(port.seenDram[0] == 0 && port.seenCache[0] == 1);
    CHECK(port.seenDram[1] == 1 && port.seenCache[1] == 0);
  }

  // 2. Non-coherent CPU->UFS (controller reads stale DRAM CDB for dramLba).
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::CpuToUfsStaleCdb;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "pass1 cpu-to-ufs stale cdb") == 0);
    CHECK(port.unsyncedReads == 1);
  }

  // 3. Non-coherent UFS->CPU (CPU still sees poisoned dirty cache lines).
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::UfsToCpuStaleData;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "pass1 ufs-to-cpu stale data") == 0);
    CHECK(port.unsyncedReads == 1);
  }

  // 4. Single stale cache line among 64 lines -> fail-closed.
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::PartialCacheLineStale;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "pass1 mismatch") == 0);
  }

  // 5. Pass 1 succeeds, pass 2 fails CPU->UFS -> fail-closed.
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::Pass2StaleCdb;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "pass2 cpu-to-ufs stale cdb") == 0);
    CHECK(port.unsyncedReads == 2);
  }

  // 6. Pass 1 succeeds, pass 2 fails response validation -> fail-closed.
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::Pass2TransferFail;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "pass2 transfer failed") == 0);
  }

  // 7. Identical LBA 0 and LBA 1 -> refuse without running unsynced passes.
  {
    FakeDiskPort port;
    memset(port.lba[0], 0x42, ufs_coherency::kBlockBytes);
    memset(port.lba[1], 0x42, ufs_coherency::kBlockBytes);
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "lba0 and lba1 identical") == 0);
    CHECK(port.unsyncedReads == 0);
  }

  // 8. Reference read failures -> refuse fail-closed.
  {
    FakeDiskPort port;
    port.fillDistinct();
    port.mode = FakeDiskPort::Mode::FailRef0;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "lba0 reference read failed") == 0);
    CHECK(port.unsyncedReads == 0);

    port.mode = FakeDiskPort::Mode::FailRef1;
    CHECK(!ufs_coherency::probe(port, scratch.data(), &res));
    CHECK(!res.coherent && strcmp(res.reason, "lba1 reference read failed") == 0);
    CHECK(port.unsyncedReads == 0);
  }

  // 9. Null scratch buffer -> refuse fail-closed.
  {
    FakeDiskPort port;
    port.fillDistinct();
    CHECK(!ufs_coherency::probe(port, nullptr, &res));
    CHECK(!res.coherent && strcmp(res.reason, "no scratch buffer") == 0);
  }

  return 0;
}

}  // namespace

int main()
{
  if (testSmmuAsidEncodingAndCollision() != 0) return 1;
  if (testCoherencyProbe() != 0) return 1;
  printf("ufs coherency & smmu: ok\n");
  return 0;
}
