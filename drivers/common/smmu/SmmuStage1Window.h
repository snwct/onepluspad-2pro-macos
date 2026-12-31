// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable ARM SMMUv2 multi-stream 32-bit coherent stage-1 window (VMSAv8-64, 4 KiB granule).
// Shared by SM8750 DSP clients (Sm8750Sensors compute-cb@3 and Sm8750Cdsp compute-cb@2) that map
// normal XNU DRAM above 4 GiB into a contiguous 32-bit IOVA window without touching PIL carveouts.
// Register definitions and coherent attributes follow ARM IHI 0062, Linux io-pgtable-arm.c,
// drivers/soc/wifi/Sm8750Wifi/WifiSmmuWindow.h, and drivers/soc/audio/StreamMap.h.
#pragma once
#include <stdint.h>
#include <string.h>
#include "SmmuAsid.h"

namespace sm8750smmu {
namespace stage1 {

constexpr uint32_t kPage = 4096u;
constexpr uint32_t kL3Entries = 512u;
constexpr uint32_t kL2BlockBytes = kL3Entries * kPage;   // 2 MiB per L3 table
constexpr uint32_t kMaxL3Tables = kL3Entries;           // one 4 KiB L2 table
constexpr unsigned kMaxStreams = 5u;  // sm8750.dtsi: compute-cb@3 has four exact SIDs, CDSP compute-cb@2 has five

// Apps SMMU global and stage-1 context bank register offsets (ARM IHI 0062).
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
// T0SZ=32 (32-bit input space, level-1 walk), WB-RWA + ISH walks, 4 KiB granule, EPD1=1.
constexpr uint32_t kTcrCoherent = 32u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
// MAIR0 idx0=NC (0x44), idx1=WB-RWA (0xff), idx2=Device-nGnRE (0x04), idx3=INC-OWBRWA (0xf4).
constexpr uint32_t kMair0Coherent = 0xf404ff44u;
constexpr unsigned kPaBits[6] = {32u, 36u, 40u, 42u, 44u, 48u};

constexpr uint64_t kOutMask = 0x0000fffffffff000ull;
constexpr uint64_t kDescTable = 3ull;
// VMSAv8-64 L3 page descriptor: AF | SH=ISH | AP[1]=RW | AttrIndx=1 (WB-RWA) | UXN | PXN | Page(3).
constexpr uint64_t kDescPageCoherent =
    (1ull << 10) | (3ull << 8) | (1ull << 6) | (1ull << 2) | (1ull << 54) | (1ull << 53) | 3ull;

inline uint32_t tcr2For(unsigned pasize) { return (pasize & 7u) | (7u << 15); }
inline uint32_t ttbrHi(uint64_t pa, unsigned bank) { return uint32_t(pa >> 32) | ((bank & 0xffu) << 16); }
inline unsigned paBitsFor(unsigned pasize) { return pasize > 5u ? 48u : kPaBits[pasize]; }

struct WindowConfig {
    uint32_t iovaBase = 0x40000000u;   // 2 MiB aligned, inside one 1 GiB L1 entry
    uint32_t l3Tables = 4u;            // 1..kMaxL3Tables (each covers 2 MiB)

    constexpr uint32_t tablePages() const { return 2u + l3Tables; }
    constexpr uint32_t tableBytes() const { return tablePages() * kPage; }
    constexpr uint32_t totalPages() const { return l3Tables * kL3Entries; }
    constexpr uint32_t windowBytes() const { return totalPages() * kPage; }
    constexpr bool valid() const {
        return l3Tables >= 1u && l3Tables <= kMaxL3Tables && (iovaBase & (kL2BlockBytes - 1u)) == 0u &&
               uint64_t(iovaBase) + uint64_t(windowBytes()) <= 0x100000000ull &&
               (iovaBase >> 30) == ((iovaBase + windowBytes() - 1u) >> 30);
    }
};

struct DynamicWindowConfig {
    uint32_t iovaBase = 0x40000000u;   // 2 MiB aligned, inside one 1 GiB L1 entry
    uint32_t l3Tables = 128u;          // 1..kMaxL3Tables (each covers 2 MiB; 128 => 256 MiB)

    constexpr uint32_t rootTablePages() const { return 2u; }
    constexpr uint32_t rootTableBytes() const { return 2u * kPage; }
    constexpr WindowConfig geometry() const { return {iovaBase, l3Tables}; }
    constexpr uint32_t totalPages() const { return geometry().totalPages(); }
    constexpr uint32_t windowBytes() const { return geometry().windowBytes(); }
    constexpr bool valid() const { return geometry().valid(); }
};

struct Match {
    unsigned slot = 0;
    uint32_t oldSmr = 0, oldS2cr = 0, desired = 0;
};

struct Plan {
    unsigned groups = 0, banks = 0, pages = 0, bank = ~0u, cb = 0, pasize = 0;
    unsigned matchCount = 0;
    Match matches[kMaxStreams]{};
    const char *error = nullptr;
};

struct Fault {
    uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, gfsr = 0, gfsynr0 = 0;
};

inline bool initPageTables(const WindowConfig &cfg, uint64_t *tables, uint64_t tablePa, unsigned pasize = 1u)
{
    if (!cfg.valid() || !tables || !tablePa || (tablePa & (kPage - 1u))) return false;
    const unsigned bits = paBitsFor(pasize);
    if (((tablePa + uint64_t(cfg.tableBytes()) - 1u) >> bits) != 0u) return false;
    memset(tables, 0, cfg.tableBytes());
    uint64_t *l1 = tables;
    uint64_t *l2 = tables + 512u;
    const uint32_t l2Base = (cfg.iovaBase >> 21) & 511u;
    l1[cfg.iovaBase >> 30] = ((tablePa + kPage) & kOutMask) | kDescTable;
    for (uint32_t i = 0; i < cfg.l3Tables; ++i)
        l2[l2Base + i] = ((tablePa + uint64_t(2u + i) * kPage) & kOutMask) | kDescTable;
    return true;
}

inline bool mapPage(const WindowConfig &cfg, uint64_t *tables, uint32_t pageIndex, uint64_t physAddr, unsigned pasize = 1u)
{
    if (!cfg.valid() || !tables || pageIndex >= cfg.totalPages()) return false;
    const unsigned bits = paBitsFor(pasize);
    if (!physAddr || (physAddr & (kPage - 1u)) || (((physAddr + kPage - 1u) >> bits) != 0u)) return false;
    uint64_t *l3 = tables + 1024u;
    l3[pageIndex] = (physAddr & kOutMask) | kDescPageCoherent;
    return true;
}

inline bool mapPages(const WindowConfig &cfg, uint64_t *tables, uint32_t firstPage, const uint64_t *physAddrs,
                     uint32_t pageCount, unsigned pasize = 1u)
{
    if (!cfg.valid() || !tables || !physAddrs || !pageCount || firstPage >= cfg.totalPages() ||
        pageCount > cfg.totalPages() - firstPage)
        return false;
    const unsigned bits = paBitsFor(pasize);
    for (uint32_t i = 0; i < pageCount; ++i) {
        const uint64_t pa = physAddrs[i];
        if (!pa || (pa & (kPage - 1u)) || (((pa + kPage - 1u) >> bits) != 0u)) return false;
    }
    uint64_t *l3 = tables + 1024u;
    for (uint32_t i = 0; i < pageCount; ++i) l3[firstPage + i] = (physAddrs[i] & kOutMask) | kDescPageCoherent;
    return true;
}

inline void unmapPages(const WindowConfig &cfg, uint64_t *tables, uint32_t firstPage, uint32_t pageCount)
{
    if (!cfg.valid() || !tables || firstPage >= cfg.totalPages()) return;
    if (pageCount > cfg.totalPages() - firstPage) pageCount = cfg.totalPages() - firstPage;
    uint64_t *l3 = tables + 1024u;
    for (uint32_t i = 0; i < pageCount; ++i) l3[firstPage + i] = 0;
}

inline uint64_t walk(const WindowConfig &cfg, const uint64_t *tables, uint64_t tablePa, uint32_t iova)
{
    if (!cfg.valid() || !tables) return 0;
    auto readPage = [&](uint64_t pa) -> const uint64_t * {
        if (pa < tablePa || pa >= tablePa + cfg.tableBytes() || ((pa - tablePa) & (kPage - 1u))) return nullptr;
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
    return (d3 & kOutMask) | (iova & (kPage - 1u));
}

// On-demand L3 page table helpers (rootTables holds only 2 contiguous pages: L1 + L2).
inline bool initDynamicRootTables(const DynamicWindowConfig &cfg, uint64_t *rootTables, uint64_t rootPa,
                                  unsigned pasize = 1u)
{
    if (!cfg.valid() || !rootTables || !rootPa || (rootPa & (kPage - 1u))) return false;
    const unsigned bits = paBitsFor(pasize);
    if (((rootPa + uint64_t(cfg.rootTableBytes()) - 1u) >> bits) != 0u) return false;
    memset(rootTables, 0, cfg.rootTableBytes());
    rootTables[cfg.iovaBase >> 30] = ((rootPa + kPage) & kOutMask) | kDescTable;
    return true;
}

inline bool installDynamicL3(const DynamicWindowConfig &cfg, uint64_t *rootTables, uint32_t l3Index, uint64_t l3Pa,
                             unsigned pasize = 1u)
{
    if (!cfg.valid() || !rootTables || l3Index >= cfg.l3Tables || !l3Pa || (l3Pa & (kPage - 1u))) return false;
    const unsigned bits = paBitsFor(pasize);
    if (((l3Pa + kPage - 1u) >> bits) != 0u) return false;
    uint64_t *l2 = rootTables + 512u;
    const uint32_t l2Base = (cfg.iovaBase >> 21) & 511u;
    l2[l2Base + l3Index] = (l3Pa & kOutMask) | kDescTable;
    return true;
}

inline void clearDynamicL3(const DynamicWindowConfig &cfg, uint64_t *rootTables, uint32_t l3Index)
{
    if (!cfg.valid() || !rootTables || l3Index >= cfg.l3Tables) return;
    uint64_t *l2 = rootTables + 512u;
    const uint32_t l2Base = (cfg.iovaBase >> 21) & 511u;
    l2[l2Base + l3Index] = 0;
}

inline bool mapDynamicPage(uint64_t *l3Table, uint32_t entryIndex, uint64_t physAddr, unsigned pasize = 1u)
{
    if (!l3Table || entryIndex >= kL3Entries) return false;
    const unsigned bits = paBitsFor(pasize);
    if (!physAddr || (physAddr & (kPage - 1u)) || (((physAddr + kPage - 1u) >> bits) != 0u)) return false;
    l3Table[entryIndex] = (physAddr & kOutMask) | kDescPageCoherent;
    return true;
}

inline void unmapDynamicPage(uint64_t *l3Table, uint32_t entryIndex)
{
    if (!l3Table || entryIndex >= kL3Entries) return;
    l3Table[entryIndex] = 0;
}

inline uint64_t walkDynamic(const DynamicWindowConfig &cfg, const uint64_t *rootTables, uint64_t rootPa,
                            const uint64_t *const *l3Vas, const uint64_t *l3Pas, uint32_t iova)
{
    if (!cfg.valid() || !rootTables || !l3Vas || !l3Pas) return 0;
    const uint64_t d1 = rootTables[(iova >> 30) & 3u];
    if ((d1 & 3u) != kDescTable || (d1 & kOutMask) != (rootPa + kPage)) return 0;
    const uint64_t *l2 = rootTables + 512u;
    const uint32_t l2Idx = (iova >> 21) & 511u;
    const uint32_t l2Base = (cfg.iovaBase >> 21) & 511u;
    if (l2Idx < l2Base || l2Idx >= l2Base + cfg.l3Tables) return 0;
    const uint64_t d2 = l2[l2Idx];
    if ((d2 & 3u) != kDescTable) return 0;
    const uint32_t slot = l2Idx - l2Base;
    if (!l3Vas[slot] || (d2 & kOutMask) != l3Pas[slot]) return 0;
    const uint64_t d3 = l3Vas[slot][(iova >> 12) & 511u];
    if ((d3 & 3u) != 3u) return 0;
    return (d3 & kOutMask) | (iova & (kPage - 1u));
}

template <class Read>
inline Plan plan(const uint16_t *streams, unsigned streamCount, uint64_t windowBytes, Read rd)
{
    Plan p;
    if (!streams || !streamCount || streamCount > kMaxStreams) {
        p.error = "invalid stream list";
        return p;
    }
    for (unsigned i = 0; i < streamCount; ++i) {
        if (streams[i] & 0x8000u) { p.error = "stream id exceeds 15 bits"; return p; }
        for (unsigned j = i + 1; j < streamCount; ++j) {
            if (streams[i] == streams[j]) { p.error = "duplicate stream id"; return p; }
        }
    }
    const uint32_t scr0 = rd(kScr0), id0 = rd(kIdr0), id1 = rd(kIdr1), id2 = rd(kIdr2);
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k) || (scr0 & kScr0ExidEnable)) {
        p.error = "unsupported S1/4K/EXID SMMU";
        return p;
    }
    p.groups = id0 & 255u;
    if (p.groups > 128u) p.groups = 128u;   // Qualcomm SMMU-500: groups >= 128 are non-architectural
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
    bool covered[kMaxStreams] = {};
    unsigned freeSlots[kMaxStreams] = {}, nFree = 0;
    for (unsigned i = 0; i < p.groups; ++i) {
        const uint32_t smr = rd(smrOffset(i)), s2cr = rd(s2crOffset(i));
        if (!(smr & 0x80000000u)) {
            if (nFree < streamCount) freeSlots[nFree++] = i;
            continue;
        }
        const unsigned type = (s2cr >> 16) & 3u, assigned = s2cr & 255u, mask = (smr >> 16) & 0x7fffu;
        if (type == 0u && assigned < p.banks) used[assigned] = true;
        unsigned hit = 0;
        for (unsigned j = 0; j < streamCount; ++j) {
            if (((streams[j] ^ smr) & 0x7fffu & ~mask) != 0u) continue;
            if (covered[j]) { p.error = "duplicate SMR coverage"; return p; }
            covered[j] = true;
            ++hit;
        }
        if (!hit) continue;
        const unsigned bits = unsigned(__builtin_popcount(mask));
        if (bits >= 15u || hit != (1u << bits) || p.matchCount >= kMaxStreams ||
            (type == 0u && (assigned >= p.banks || (rd((p.pages + assigned) * kPage + kCbSctlr) & kSctlrM)))) {
            p.error = "stream shares an active or foreign SMR";
            return p;
        }
        p.matches[p.matchCount++] = {i, smr, s2cr, smr};
    }
    for (unsigned i = 0; i < streamCount; ++i) {
        if (covered[i]) continue;
        if (!nFree) { p.error = "no free SMMU SMR slot"; return p; }
        const unsigned slot = freeSlots[--nFree];
        p.matches[p.matchCount++] = {slot, rd(smrOffset(slot)), rd(s2crOffset(slot)), 0x80000000u | streams[i]};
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
inline bool syncGlobalTlb(Read rd, Write wr, Expired expired)
{
    wr(kTlbiAllNsNh, 0xffffffffu);
    wr(kTlbGSync, 0xffffffffu);
    while (rd(kTlbGStatus) & 1u)
        if (expired()) return false;
    return true;
}

// Restore `written` SMR/S2CR slots and disable the context bank. Safe only while the client DMA is idle/stopped.
// Follows SmmuIdentity.h / VideoSmmu.h legal-release rules for Qualcomm trapped Apps SMMU MMIO:
// never write an unsupported/out-of-range as-found S2CR word (e.g. reset 0x0300006e with CBNDX >= banks)
// or probe FAULT/BYPASS on an unused slot; invalidate SMR first and retain the last legal S2CR.
template <class Read, class Write, class Expired>
inline bool rollback(const Plan &p, unsigned written, Read rd, Write wr, Expired expired)
{
    if (p.error || p.bank == ~0u) return true;
    bool ok = true;
    if (written > p.matchCount) written = p.matchCount;
    for (unsigned i = written; i > 0u; --i) {
        const Match &m = p.matches[i - 1u];
        wr(smrOffset(m.slot), 0u);
        if ((rd(smrOffset(m.slot)) & 0x80000000u) != 0u) {
            ok = false;
            continue;
        }
        if (m.oldSmr & 0x80000000u) {
            const unsigned oldBank = m.oldS2cr & 0xffu;
            const bool legalS2cr = !(m.oldS2cr & 0x30000u) && oldBank < p.banks && oldBank != p.bank &&
                                   ((rd(cbarOffset(oldBank)) >> 16) & 3u) == 1u &&
                                   (rd(cba2rOffset(oldBank)) & 1u) != 0u;
            if (legalS2cr) {
                wr(s2crOffset(m.slot), m.oldS2cr);
                if (rd(s2crOffset(m.slot)) != m.oldS2cr) { ok = false; continue; }
                wr(smrOffset(m.slot), m.oldSmr);
                if (rd(smrOffset(m.slot)) != m.oldSmr) ok = false;
            }
        }
        // For unused slots (oldSmr invalid) or non-restorable S2CR, leave SMR invalid and retain the last legal S2CR.
    }
    if (written && !syncGlobalTlb(rd, wr, expired)) ok = false;
    for (unsigned g = 0; g < p.groups; ++g) {
        const uint32_t smr = rd(smrOffset(g));
        if ((smr & 0x80000000u) && (rd(s2crOffset(g)) & 0x300ffu) == p.bank) return false;
    }
    wr(p.cb + kCbSctlr, 0u);
    if (rd(p.cb + kCbSctlr) & kSctlrM) ok = false;
    if (!syncContextTlb(p, rd, wr, expired)) ok = false;
    return ok;
}

template <class Read, class Write, class Expired>
inline bool teardown(const Plan &p, Read rd, Write wr, Expired expired)
{
    return rollback(p, p.matchCount, rd, wr, expired);
}

template <class Read, class Write, class Expired>
inline const char *apply(const Plan &p, uint64_t tablePa, uint32_t tableBytes, Read rd, Write wr, Expired expired,
                         bool *rolledBackOut = nullptr)
{
    if (rolledBackOut) *rolledBackOut = true;
    if (p.error) return p.error;
    if (!tablePa || !tableBytes || (tablePa & (kPage - 1u)) || (tableBytes & (kPage - 1u)) ||
        ((tablePa + uint64_t(tableBytes) - 1u) >> paBitsFor(p.pasize)))
        return "page tables invalid or outside OAS";
    const uint32_t cb = p.cb;
    wr(cb + kCbSctlr, 0u);
    if (rd(cb + kCbSctlr) & kSctlrM) return "context bank would not disable";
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
    if (!syncContextTlb(p, rd, wr, expired)) {
        const bool rb = rollback(p, 0u, rd, wr, expired);
        if (rolledBackOut) *rolledBackOut = rb;
        return "context TLB sync timeout";
    }
    const uint32_t fsr = rd(cb + kCbFsr) & kFsrFaults;
    if (fsr) wr(cb + kCbFsr, fsr);
    wr(cb + kCbSctlr, kSctlrWindow);
    if ((rd(cb + kCbSctlr) & kSctlrRequired) != kSctlrRequired || rd(cba2rOffset(p.bank)) != 1u ||
        rd(cbarOffset(p.bank)) != kCbarStage1 || rd(cb + kCbTtbr0Lo) != uint32_t(tablePa) ||
        rd(cb + kCbTtbr0Hi) != ttbrHi(tablePa, p.bank) || rd(cb + kCbTcr) != kTcrCoherent ||
        (rd(cb + kCbTcr2) & 0x3801fu) != tcr2For(p.pasize) ||  // SmmuIdentity.h kTcr2Fields
        rd(cb + kCbMair0) != kMair0Coherent) {
        const bool rb = rollback(p, 0u, rd, wr, expired);
        if (rolledBackOut) *rolledBackOut = rb;
        return "context bank readback";
    }
    unsigned written = 0u;
    for (unsigned i = 0; i < p.matchCount; ++i) {
        const Match &m = p.matches[i];
        if (rd(smrOffset(m.slot)) != m.oldSmr || rd(s2crOffset(m.slot)) != m.oldS2cr) {
            const bool rb = rollback(p, written, rd, wr, expired);
            if (rolledBackOut) *rolledBackOut = rb;
            return "SMR changed before bind";
        }
        ++written;
        wr(s2crOffset(m.slot), p.bank);
        const bool routed = (rd(s2crOffset(m.slot)) & 0x300ffu) == p.bank;
        if (routed && m.oldSmr != m.desired) wr(smrOffset(m.slot), m.desired);
        if (!routed || rd(smrOffset(m.slot)) != m.desired) {
            const bool rb = rollback(p, written, rd, wr, expired);
            if (rolledBackOut) *rolledBackOut = rb;
            return "SMR/S2CR readback";
        }
    }
    if (!syncGlobalTlb(rd, wr, expired)) {
        const bool rb = rollback(p, written, rd, wr, expired);
        if (rolledBackOut) *rolledBackOut = rb;
        return "global TLB sync timeout";
    }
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

// First-fit contiguous 4 KiB IOVA allocator with 1 unmapped guard page after every allocation.
template <uint32_t TotalPages>
struct IovaPool {
    static_assert(TotalPages >= 2u && (TotalPages % 32u) == 0u, "TotalPages must be a positive multiple of 32");
    uint32_t bits[TotalPages / 32u]{};

    void reset() { memset(bits, 0, sizeof(bits)); }
    bool used(uint32_t page) const { return page < TotalPages && ((bits[page / 32u] >> (page % 32u)) & 1u) != 0u; }
    void set(uint32_t page, bool on) {
        if (page >= TotalPages) return;
        if (on) bits[page / 32u] |= 1u << (page % 32u);
        else bits[page / 32u] &= ~(1u << (page % 32u));
    }

    bool allocAligned(uint32_t pageCount, uint32_t alignPages, uint32_t *firstPageOut,
                      uint32_t startSearch = 0u, uint32_t endLimit = TotalPages) {
        if (!pageCount || !firstPageOut || pageCount >= TotalPages || endLimit > TotalPages ||
            startSearch >= endLimit || pageCount + 1u > endLimit - startSearch)
            return false;
        if (!alignPages || (alignPages & (alignPages - 1u)) != 0u) return false;
        const uint32_t need = pageCount + 1u;   // +1 unmapped trailing guard page
        const uint32_t start = (startSearch + alignPages - 1u) & ~(alignPages - 1u);
        if (start > endLimit || endLimit - start < need) return false;
        for (uint32_t first = start; first <= endLimit - need; first += alignPages) {
            bool freeRun = true;
            for (uint32_t j = 0; j < need; ++j) {
                if (used(first + j)) {
                    // Advance past the occupied page to the next aligned boundary.
                    const uint32_t next = ((first + j + 1u) + alignPages - 1u) & ~(alignPages - 1u);
                    if (next > endLimit || next < alignPages) return false;
                    first = next - alignPages;
                    freeRun = false;
                    break;
                }
            }
            if (freeRun) {
                for (uint32_t j = 0; j < need; ++j) set(first + j, true);
                *firstPageOut = first;
                return true;
            }
        }
        return false;
    }

    bool alloc(uint32_t pageCount, uint32_t *firstPageOut,
               uint32_t startSearch = 0u, uint32_t endLimit = TotalPages) {
        return allocAligned(pageCount, 1u, firstPageOut, startSearch, endLimit);
    }

    bool release(uint32_t firstPage, uint32_t pageCount) {
        if (!pageCount || firstPage >= TotalPages || pageCount + 1u > TotalPages - firstPage) return false;
        const uint32_t span = pageCount + 1u;
        for (uint32_t j = 0; j < span; ++j)
            if (!used(firstPage + j)) return false;
        for (uint32_t j = 0; j < span; ++j) set(firstPage + j, false);
        return true;
    }
};

}  // namespace stage1
}  // namespace sm8750smmu
