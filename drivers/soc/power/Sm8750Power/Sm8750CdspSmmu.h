/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable APPS SMMU stage-1 context bank planner, 4 KiB VMSAv8-64 page table
 * builder, and IOVA bitmap allocator for SM8750 CDSP compute-cb@2.
 * Hardware facts: sm8750.dtsi remoteproc@32300000/glink-edge/fastrpc/compute-cb@2
 * (reg = <2>, dma-coherent, stream IDs 0x1962, 0x0c02/mask 0x20, 0x0c42, 0x19c2).
 * Follows the apps SMMU stage-1 conventions verified by VideoSmmu.h,
 * WifiSmmuWindow.h, and ErhaiAudio/PcmDma.cpp. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <SmmuAsid.h>

namespace sm8750cdsp {
namespace smmu {

constexpr uint32_t kPage = 4096u;
constexpr uint32_t kIovaBase = 0x40000000u;     /* L1 index 1 in 32-bit input space */
constexpr uint32_t kL3Tables = 16u;             /* 16 * 2 MiB = 32 MiB contiguous IOVA window */
constexpr uint32_t kTotalPages = kL3Tables * 512u;
constexpr uint32_t kWindowBytes = kTotalPages * kPage;
constexpr uint32_t kTablePages = 2u + kL3Tables; /* 1 L1 + 1 L2 + 16 L3 = 18 pages (72 KiB) */
constexpr uint32_t kTableBytes = kTablePages * kPage;

/* compute-cb@2: 0x1962 (mask 0), 0x0c02 (mask 0x20 -> 0x0c02, 0x0c22), 0x0c42, 0x19c2. */
constexpr uint16_t kStreams[] = {0x1962u, 0x0c02u, 0x0c22u, 0x0c42u, 0x19c2u};
constexpr unsigned kStreamCount = sizeof(kStreams) / sizeof(kStreams[0]);

/* Apps SMMU global and stage-1 context bank registers (ARM SMMUv2). */
constexpr uint32_t kScr0 = 0x000u, kIdr0 = 0x020u, kIdr1 = 0x024u, kIdr2 = 0x028u;
constexpr uint32_t kGfsr = 0x048u, kGfsynr0 = 0x050u;
constexpr uint32_t kTlbiAllNsNh = 0x068u, kTlbGSync = 0x070u, kTlbGStatus = 0x074u;
constexpr uint32_t smrOffset(unsigned n) { return 0x800u + 4u * n; }
constexpr uint32_t s2crOffset(unsigned n) { return 0xc00u + 4u * n; }
constexpr uint32_t cbarOffset(unsigned n) { return 0x1000u + 4u * n; }
constexpr uint32_t cba2rOffset(unsigned n) { return 0x1800u + 4u * n; }

constexpr uint32_t kCbSctlr = 0x000u, kCbTcr2 = 0x010u, kCbTtbr0Lo = 0x020u, kCbTtbr0Hi = 0x024u;
constexpr uint32_t kCbTtbr1Lo = 0x028u, kCbTtbr1Hi = 0x02cu, kCbTcr = 0x030u, kCbContextIdr = 0x034u;
constexpr uint32_t kCbMair0 = 0x038u, kCbMair1 = 0x03cu, kCbFsr = 0x058u, kCbFarLo = 0x060u;
constexpr uint32_t kCbFarHi = 0x064u, kCbFsynr0 = 0x068u;
constexpr uint32_t kCbTlbiAll = 0x618u, kCbTlbSync = 0x7f0u, kCbTlbStatus = 0x7f4u;

constexpr uint32_t kIdr0S1ts = 1u << 30, kIdr2Ptfs4k = 1u << 12, kScr0ExidEnable = 1u << 3;
constexpr uint32_t kSctlrM = 1u << 0;
constexpr uint32_t kSctlrWindow = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);
constexpr uint32_t kSctlrRequired = kSctlrWindow & ~(1u << 12);
constexpr uint32_t kCbarStage1 = (1u << 16) | (0xfu << 12) | (3u << 8);
constexpr uint32_t kFsrFaults = 0xc00001feu;
/* Coherent WB-RWA inner-shareable walks and leaves (compute-cb@2 is dma-coherent). */
constexpr uint32_t kTcrCoherent = 32u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
constexpr uint32_t kMair0Coherent = 0xf404ff44u;
constexpr unsigned kPaBits[6] = {32u, 36u, 40u, 42u, 44u, 48u};

constexpr uint64_t kOutMask = 0x0000fffffffff000ull;
constexpr uint64_t kDescTable = 3ull;
constexpr uint64_t kDescPageCoherent =
    (1ull << 10) | (3ull << 8) | (1ull << 6) | (1ull << 2) | (1ull << 54) | (1ull << 53) | 3ull;

inline uint32_t tcr2For(unsigned pasize) { return (pasize & 7u) | (7u << 15); }
inline uint32_t ttbrHi(uint64_t pa, unsigned bank) { return uint32_t(pa >> 32) | ((bank & 0xffu) << 16); }

struct Match {
    unsigned slot = 0;
    uint32_t oldSmr = 0, oldS2cr = 0, desired = 0;
};

struct Plan {
    unsigned groups = 0, banks = 0, pages = 0, bank = ~0u, cb = 0, pasize = 0;
    unsigned matchCount = 0;
    Match matches[kStreamCount]{};
    const char *error = nullptr;
};

struct Fault {
    uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, gfsr = 0, gfsynr0 = 0;
};

inline bool initPageTables(uint64_t *tables, uint64_t tablePa)
{
    if (!tables || !tablePa || (tablePa & (kPage - 1)) || ((tablePa + kTableBytes - 1) >> 36)) return false;
    memset(tables, 0, kTableBytes);
    uint64_t *l1 = tables;
    uint64_t *l2 = tables + 512;
    l1[kIovaBase >> 30] = ((tablePa + kPage) & kOutMask) | kDescTable;
    for (uint32_t i = 0; i < kL3Tables; ++i)
        l2[i] = ((tablePa + uint64_t(2u + i) * kPage) & kOutMask) | kDescTable;
    return true;
}

inline bool mapPages(uint64_t *tables, uint32_t firstPage, const uint64_t *physAddrs, uint32_t pageCount, unsigned pasize = 1u)
{
    if (!tables || !physAddrs || !pageCount || firstPage >= kTotalPages || pageCount > kTotalPages - firstPage) return false;
    const unsigned bits = pasize > 5u ? 48u : kPaBits[pasize];
    uint64_t *l3 = tables + 1024;
    for (uint32_t i = 0; i < pageCount; ++i) {
        const uint64_t pa = physAddrs[i];
        if (!pa || (pa & (kPage - 1)) || ((pa + kPage - 1) >> bits)) return false;
    }
    for (uint32_t i = 0; i < pageCount; ++i) l3[firstPage + i] = (physAddrs[i] & kOutMask) | kDescPageCoherent;
    return true;
}

inline void unmapPages(uint64_t *tables, uint32_t firstPage, uint32_t pageCount)
{
    if (!tables || firstPage >= kTotalPages) return;
    if (pageCount > kTotalPages - firstPage) pageCount = kTotalPages - firstPage;
    uint64_t *l3 = tables + 1024;
    for (uint32_t i = 0; i < pageCount; ++i) l3[firstPage + i] = 0;
}

inline uint64_t walk(const uint64_t *tables, uint64_t tablePa, uint32_t iova)
{
    if (!tables) return 0;
    auto readPage = [&](uint64_t pa) -> const uint64_t * {
        if (pa < tablePa || pa >= tablePa + kTableBytes || ((pa - tablePa) & (kPage - 1))) return nullptr;
        return tables + ((pa - tablePa) / sizeof(uint64_t));
    };
    const uint64_t d1 = tables[(iova >> 30) & 3u];
    if ((d1 & 3u) != kDescTable) return 0;
    const uint64_t *l2 = readPage(d1 & kOutMask);
    if (!l2) return 0;
    const uint64_t d2 = l2[(iova >> 21) & 511u];
    if ((d2 & 3u) != kDescTable) return 0;
    const uint64_t *l3 = readPage(d2 & kOutMask);
    if (!l3) return 0;
    const uint64_t d3 = l3[(iova >> 12) & 511u];
    if ((d3 & 3u) != 3u) return 0;
    return (d3 & kOutMask) | (iova & (kPage - 1));
}

template <class Read>
inline Plan plan(uint64_t windowBytes, Read rd)
{
    Plan p;
    const uint32_t scr0 = rd(kScr0), id0 = rd(kIdr0), id1 = rd(kIdr1), id2 = rd(kIdr2);
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k) || (scr0 & kScr0ExidEnable)) {
        p.error = "unsupported S1/4K/EXID SMMU";
        return p;
    }
    p.groups = id0 & 255u;
    if (p.groups > 128u) p.groups = 128u;
    p.banks = id1 & 255u;
    p.pages = 1u << (((id1 >> 28) & 7u) + 1u);
    const unsigned oas = (id2 >> 4) & 0xfu;
    if ((id1 >> 31) || !p.groups || p.banks < 2u || p.banks > 128u || p.pages > 128u ||
        uint64_t(p.pages + p.banks) * kPage > windowBytes || !oas) {
        p.error = "unsupported SMMU geometry or OAS";
        return p;
    }
    p.pasize = oas > 5u ? 5u : oas;
    bool used[128] = {};
    bool covered[kStreamCount] = {};
    unsigned freeSlots[kStreamCount] = {}, nFree = 0;
    for (unsigned i = 0; i < p.groups; ++i) {
        const uint32_t smr = rd(smrOffset(i)), s2cr = rd(s2crOffset(i));
        if (!(smr & 0x80000000u)) {
            if (nFree < kStreamCount) freeSlots[nFree++] = i;
            continue;
        }
        const unsigned type = (s2cr >> 16) & 3u, assigned = s2cr & 255u, mask = (smr >> 16) & 0x7fffu;
        if (type == 0u && assigned < p.banks) used[assigned] = true;
        unsigned hit = 0;
        for (unsigned j = 0; j < kStreamCount; ++j) {
            if (((kStreams[j] ^ smr) & 0x7fffu & ~mask) != 0u) continue;
            if (covered[j]) { p.error = "duplicate CDSP SMR coverage"; return p; }
            covered[j] = true;
            ++hit;
        }
        if (!hit) continue;
        if (hit != (1u << __builtin_popcount(mask)) || p.matchCount >= kStreamCount ||
            (type == 0u && (assigned >= p.banks || (rd((p.pages + assigned) * kPage + kCbSctlr) & kSctlrM)))) {
            p.error = "CDSP stream shares an active or foreign SMR";
            return p;
        }
        p.matches[p.matchCount++] = {i, smr, s2cr, smr};
    }
    for (unsigned i = 0; i < kStreamCount; ++i) {
        if (covered[i]) continue;
        if (!nFree) { p.error = "no free SMMU SMR slot"; return p; }
        const unsigned slot = freeSlots[--nFree];
        p.matches[p.matchCount++] = {slot, rd(smrOffset(slot)), rd(s2crOffset(slot)), 0x80000000u | kStreams[i]};
    }
    const unsigned firstS1 = (id1 >> 16) & 255u;
    for (unsigned b = p.banks; b-- > firstS1;) {
        if (b == 0u || used[b]) continue;
        if (rd((p.pages + b) * kPage + kCbSctlr) & kSctlrM) continue;
        if (sm8750smmu::smmuAsidInUse(p.pages, p.banks, b, b, rd)) continue;
        p.bank = b;
        p.cb = (p.pages + b) * kPage;
        return p;
    }
    p.error = "no free S1 context bank with unique ASID";
    return p;
}

template <class Read, class Write, class Expired>
inline bool syncContextTlb(const Plan &p, Read rd, Write wr, Expired expired)
{
    if (p.error || p.bank == ~0u) return false;
    wr(p.cb + kCbTlbiAll, 0xffffffffu);
    wr(p.cb + kCbTlbSync, 0xffffffffu);
    while (rd(p.cb + kCbTlbStatus) & 1u)
        if (expired()) return false;
    return true;
}

template <class Read, class Write, class Expired>
inline const char *apply(const Plan &p, uint64_t tablePa, Read rd, Write wr, Expired expired)
{
    if (p.error) return p.error;
    if (!tablePa || (tablePa & (kPage - 1)) || ((tablePa + kTableBytes - 1) >> kPaBits[p.pasize]))
        return "CDSP page tables invalid or outside OAS";
    const uint32_t cb = p.cb;
    wr(cb + kCbSctlr, 0u);
    if (rd(cb + kCbSctlr) & kSctlrM) return "CDSP bank would not disable";
    wr(cba2rOffset(p.bank), 1u);
    wr(cbarOffset(p.bank), kCbarStage1);
    wr(cb + kCbTcr2, tcr2For(p.pasize));
    wr(cb + kCbTcr, kTcrCoherent);
    wr(cb + kCbTtbr0Lo, uint32_t(tablePa));
    wr(cb + kCbTtbr0Hi, ttbrHi(tablePa, p.bank));
    wr(cb + kCbTtbr1Lo, 0u);
    wr(cb + kCbTtbr1Hi, (p.bank & 0xffu) << 16);
    wr(cb + kCbContextIdr, 0u);
    wr(cb + kCbMair0, kMair0Coherent);
    wr(cb + kCbMair1, 0u);
    if (!syncContextTlb(p, rd, wr, expired)) return "CDSP context TLB sync timeout";
    const uint32_t fsr = rd(cb + kCbFsr) & kFsrFaults;
    if (fsr) wr(cb + kCbFsr, fsr);
    wr(cb + kCbSctlr, kSctlrWindow);
    if ((rd(cb + kCbSctlr) & kSctlrRequired) != kSctlrRequired || rd(cba2rOffset(p.bank)) != 1u ||
        rd(cbarOffset(p.bank)) != kCbarStage1 || rd(cb + kCbTtbr0Lo) != uint32_t(tablePa) ||
        rd(cb + kCbTtbr0Hi) != ttbrHi(tablePa, p.bank) || rd(cb + kCbTcr) != kTcrCoherent ||
        rd(cb + kCbMair0) != kMair0Coherent)
        return "CDSP context bank readback";
    for (unsigned i = 0; i < p.matchCount; ++i) {
        const Match &m = p.matches[i];
        if (rd(smrOffset(m.slot)) != m.oldSmr || rd(s2crOffset(m.slot)) != m.oldS2cr)
            return "CDSP SMR changed before bind";
        wr(s2crOffset(m.slot), p.bank);
        if (m.oldSmr != m.desired) wr(smrOffset(m.slot), m.desired);
        if ((rd(s2crOffset(m.slot)) & 0x300ffu) != p.bank || rd(smrOffset(m.slot)) != m.desired)
            return "CDSP SMR/S2CR readback";
    }
    wr(kTlbiAllNsNh, 0xffffffffu);
    wr(kTlbGSync, 0xffffffffu);
    while (rd(kTlbGStatus) & 1u)
        if (expired()) return "CDSP global TLB sync timeout";
    return nullptr;
}

template <class Read>
inline Fault readFault(const Plan &p, Read rd)
{
    Fault f;
    if (p.error || p.bank == ~0u) return f;
    f.fsr = rd(p.cb + kCbFsr);
    f.farLo = rd(p.cb + kCbFarLo);
    f.farHi = rd(p.cb + kCbFarHi);
    f.fsynr0 = rd(p.cb + kCbFsynr0);
    f.gfsr = rd(kGfsr);
    f.gfsynr0 = rd(kGfsynr0);
    return f;
}

/* First-fit contiguous 4 KiB IOVA allocator with 1 unmapped guard page after every run. */
struct IovaPool {
    uint32_t bits[kTotalPages / 32u]{};

    bool used(uint32_t page) const { return page < kTotalPages && ((bits[page / 32u] >> (page % 32u)) & 1u) != 0u; }
    void set(uint32_t page, bool on) {
        if (page >= kTotalPages) return;
        if (on) bits[page / 32u] |= 1u << (page % 32u);
        else bits[page / 32u] &= ~(1u << (page % 32u));
    }

    bool alloc(uint32_t pageCount, uint32_t *firstPageOut, uint32_t startSearch = 0u) {
        if (!pageCount || !firstPageOut || pageCount >= kTotalPages) return false;
        const uint32_t need = pageCount + 1u; /* +1 unmapped trailing guard page */
        uint32_t run = 0;
        for (uint32_t i = startSearch; i < kTotalPages; ++i) {
            if (!used(i)) {
                if (++run == need) {
                    const uint32_t first = i + 1u - need;
                    for (uint32_t j = 0; j < need; ++j) set(first + j, true);
                    *firstPageOut = first;
                    return true;
                }
            } else {
                run = 0;
            }
        }
        return false;
    }

    bool release(uint32_t firstPage, uint32_t pageCount) {
        if (!pageCount || firstPage >= kTotalPages || pageCount + 1u > kTotalPages - firstPage) return false;
        const uint32_t span = pageCount + 1u;
        for (uint32_t j = 0; j < span; ++j)
            if (!used(firstPage + j)) return false;
        for (uint32_t j = 0; j < span; ++j) set(firstPage + j, false);
        return true;
    }
};

} // namespace smmu
} // namespace sm8750cdsp
