// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Wifi level 8, the data path: the rings the host programs itself and the frames that go through them — a portable piece
// the owner steps from the ladder's thread (host tests: tests/dp_host.cpp, against a model of the chip's rings). New code for
// this repository; the registers, ring identifiers, descriptor layouts and bit positions are WifiHw.h's (§13.6), facts of the
// Ubuntu tree of docs/drivers/wifi.md §3 for WCN7860 (QCC2072's HAL), read for those facts only — no code, comment or table of
// it is here.
//
// The rings (all in the 32-bit window; each the copy engine's register layout, programmed through the chip window):
//   transmit      TCL data ring 1 (host -> TCL), its completions on WBM2SW0: a frame of en0 (802.3) goes out as one
//                 descriptor naming a transmit buffer of ours; its completion gives the buffer back
//   receive       REO2SW1: every received MSDU of our peer, reordered (the hash steering of the reorder unit all to this ring);
//                 REO2SW0: the reorder unit's exceptions (counted and passed over); WBM2SW3, the receive error ring: receive
//                 buffers the hardware released (given back); the WBM idle link ring and its link descriptors (the lists the
//                 receive DMA and the reorder unit build); SW2WBM0 returns owned link descriptors from REO2SW0 to the idle list.
//                 WBM2SW1 is left alone: this chip's own host never programs it (the
//                 buffers' manager "software ring 1" names them as the host's, the releases come on ring 3), and a ring the
//                 firmware may own is not ours to reprogram.
//   refill        the data interface's refill ring (WifiHtt.h): every receive buffer that comes back is posted again, so the
//                 radio never runs dry (before level 8 the 511 buffers were handed out once)
// Received frames are 802.3 (the device's receive decapsulation is Ethernet since level 7's parameters): the frame starts at
// the receive descriptor's end plus its L3 padding. An EAPOL frame (type 0x888e) goes to the owner's 802.1X path, every other
// frame to en0. Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include "Sm8750WifiNet.h"
#include "WifiCe.h"
#include "WifiHtt.h"
#include "WifiHw.h"
#include "WifiMhi.h"

namespace sm8750wifi {

// WCN7860 data-path ring sizes from Linux ath12k (erhai-v1.0.2, ATH12K_QMI_MEMORY_MODE_DEFAULT per wifi7/pci.c:168):
// DP_TCL_DATA_RING_SIZE=512 (dp.h:205, dp.c:464), DP_REO_DST_RING_SIZE=2048 (dp.h:209, dp_rx.c:314),
// DP_REO_EXCEPTION_RING_SIZE=128 (dp.h:211, dp.c:498), WBM2SW3 rx_release_ring_size=16384 (core.c:56, dp.c:489-491),
// WBM idle link=32768 (dp.c:709-734, dp.h:188-194, hal.h:45-48: 2730+227+4681+10922=18560 rounded up to power of 2;
// direct ring since 32768*8=256 KiB < 2 MiB threshold at dp.c:788-793). TX copies frames into DMA-window buffers rather than
// Linux's 32768-entry pool (core.c:51,54, dp.c:473), sized to firmware MSDU descriptors kWmiCfgNumMsduDesc=0x400 (wifi7/wmi.c:92).
constexpr uint32_t kDpTclEntries = 512, kDpTxCompEntries = kWmiCfgNumMsduDesc, kDpReoEntries = 2048, kDpReoExcEntries = 128,
                   kDpRelEntries = 16384, kDpIdleEntries = 32768;
static_assert(SM8750_WIFI_NET_QUEUE_SLOTS == kDpTclEntries, "software TX queue tracks TCL ring depth");
constexpr uint32_t kDpTxBuffers = kDpTxCompEntries - 1, kDpTxBufferBytes = 2048;
// Linux ath12k/dp.h:204 DP_WBM_RELEASE_RING_SIZE = 64.
constexpr uint32_t kDpLinkReturnEntries = 64;
// Linux ath12k/pci.c netif_napi_add (NAPI_POLL_WEIGHT=64) and wifi7/dp_rx.c:785.
constexpr uint32_t kDpRxBudget = 64;
constexpr uint32_t kDpReoErrQueueAddrZero = 0;   // the reorder unit's error 0: no queue descriptor for the frame's TID
constexpr uint32_t kDpLinkDescBytes = 128;
// An MSDU link descriptor (the exception ring's entries name these): a 4-byte header, the next descriptor's address info (8),
// a word, the PN (16), then six MSDU details of 16 bytes each, each starting with its buffer's address info (cookie in 31:12 of
// its second word). 32 + 6 * 16 = 128 (layout facts as ath12k's hal_rx_msdu_link; no code taken).
constexpr uint32_t kDpLinkMsduAt = 32, kDpLinkMsduBytes = 16, kDpMsdusPerLink = 6;
static_assert(kDpLinkMsduAt + kDpMsdusPerLink * kDpLinkMsduBytes == kDpLinkDescBytes, "MSDU link descriptor layout");
constexpr uint32_t kDpFrameMax = 1600;   // an 802.3 frame of en0 (1514 and a VLAN tag, rounded)

// sm8750-wifi-l8=N, level 8's switches (each the A/B of a default): bit 0 the receive buffers return to software ring 1 (the
// refill ring's manager; off: the firmware's own, as levels 6 and 7 have it), bit 1 the receive ring selection sent for both
// radio buffer rings, bit 2 the data path's rings programmed at all (off: level 8 does nothing), bit 3 EAPOL frames
// also to en0 (by default only to the 802.1X port), bit 4 the transmit side (off: nothing is sent, the receive side runs).
// Bit 5: the rings programmed at level 6's start, before the copy engine (off: at level 7's start). Boot 10c's reset at that
// placement was the ladder's stack overflowing (10d's mailbox), not the rings.
constexpr uint32_t kL8RbmSw1 = 1u << 0, kL8RxSelection = 1u << 1, kL8Rings = 1u << 2, kL8EapolToEn0 = 1u << 3, kL8Tx = 1u << 4,
                   kL8AtLevel6 = 1u << 5;
// Since boots 10f-a/b (2026-11-14): software ring 1 for the buffers, confirmed on the tablet (with the firmware's manager the
// firmware asserts as the first data frames come; 10f-b), and the rings at level 6's start so that a buffer released during
// the scan finds its ring: 0x37.
constexpr uint32_t kL8Default = kL8RbmSw1 | kL8RxSelection | kL8Rings | kL8Tx | kL8AtLevel6;

struct DpTxBuf {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t length = 0;
  uint16_t nextFree = 0;
  bool busy = false;
};

// One released receive buffer as the release ring and the buffer itself describe it (boot 10f-c: 1891 releases after the
// keys, no frame delivered): the release's source and its push reason and error code, the descriptor's error bits, and two
// protocol facts of the frame (group addressed or not, its Ethernet type). Nothing private: no address, no payload.
struct DpRelRecord {
  uint32_t source = 0, rxdmaPush = 0, rxdmaError = 0, reoPush = 0, reoError = 0, info13 = 0, length = 0, etherType = 0;
  bool groupAddressed = false, descRead = false;
};
constexpr unsigned kDpRelRecords = 16;

struct DpStats {
  // receive
  uint32_t rxEntries = 0, rxFrames = 0, rxEapol = 0, rxBytes = 0, rxNotDone = 0, rxBadCookie = 0, rxErrors = 0, rxNullData = 0,
           rxMulti = 0, rxNotEthernet = 0, rxTooLong = 0, rxLinkDesc = 0, rxRecycled = 0, rxRecycleFull = 0;
  uint32_t excEntries = 0, relEntries = 0, relRecycled = 0, relOther = 0, relDelivered = 0;
  uint32_t excLinks = 0, excBufRecycled = 0, excBufOther = 0, excLinkForeign = 0;   // the exception ring's buffers taken back
  uint32_t excLinksReturned = 0, excLinkReturnFull = 0;                             // SW2WBM0 link descriptor returns
  uint32_t relBySource[8] = {}, relRxdmaError[32] = {}, relReoError[32] = {}, relGroup = 0, relUnicast = 0;
  DpRelRecord rel[kDpRelRecords];   // the first kDpRelRecords releases
  uint32_t relRecorded = 0;
  uint32_t lastEapolLength = 0, lastDecap = 0, lastErrors = 0, lastPushReason = 0, lastErrorCode = 0;
  // transmit
  uint32_t txFrames = 0, txBytes = 0, txNoBuffer = 0, txRingFull = 0, txTooLong = 0, txNotReady = 0, txCompletions = 0,
           txAcked = 0, txNotAcked = 0, txFwReleased = 0, txOtherRelease = 0, txBadCookie = 0, txEapol = 0;
  uint32_t lastTxReason = 0, lastTxSource = 0;
};

struct Dp {
  CeRing tcl, txComp, reo, reoExc, rel3, idle, linkReturn;
  uint8_t *linkVa = nullptr;
  uint64_t linkBus = 0;
  uint32_t linkDescs = 0;
  DpTxBuf tx[kDpTxBuffers];
  static_assert(kDpTxBuffers <= UINT16_MAX);
  uint32_t freeTx = 0;             // index of first free TX cookie, kDpTxBuffers ends the list
  HttRx *rx = nullptr;             // the refill ring the receive buffers go back into
  bool planned = false, programmed = false, txReady = false, rxInContinuation = false, rxAmsduActive = false;
  uint32_t vdevId = 0, pdevId = 0, bank = 0, tclMetadata = 0, searchIndex = 0, cacheSet = 0, tid = 0;
  uint32_t writes = 0;
  uint32_t reoCookieCfg = 0, wbmCookieConvert = 0;   // read back at programming, for the log (WifiHw.h)
  uint32_t probeGen = 0, probeIdleMisc = 0;          // block 0's two reads
  uint32_t blocksDone = 0;                           // how many of dpProgramBlocks' blocks ran
  DpStats st;
};

namespace dpdetail {

inline void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
inline uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
inline uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }

inline void write(Dp &dp, const ChipIo &io, uint32_t address, uint32_t value)
{
  ++dp.writes;
  io.write(io.ctx, address, value);
}

inline bool plan(CeRing &r, Arena &arena, uint32_t entries, uint32_t words, uint32_t r0, uint32_t r2, uint32_t ringId,
                 uint8_t *pointers, uint64_t pointersBus, uint32_t &index)
{
  uint64_t bus = 0;
  uint8_t *va = arenaAlloc(arena, entries * words * 4, &bus);
  if (!va) return false;
  r.va = va;
  r.bus = bus;
  r.entries = entries;
  r.words = words;
  r.r0 = r0;
  r.r2 = r2;
  r.ringId = ringId;
  r.ours = r.taken = 0;
  r.theirs = reinterpret_cast<volatile uint32_t *>(pointers + 4 * index);
  r.theirsBus = pointersBus + 4 * index;
  ++index;
  return true;
}

// One ring's registers: the copy engine's sequence (WifiCe.h programRing), with the idle link ring's two differences — no ring
// identifier check (misc bit 0) and no tail pointer address (the WBM keeps its own).
inline void program(Dp &dp, const ChipIo &io, CeRing &r, bool hostProduces, bool idleLink = false)
{
  const uint32_t sizeWords = r.entries * r.words;
  r.ours = r.taken = 0;
  if (r.theirs) *r.theirs = 0;
  write(dp, io, r.r0, uint32_t(r.bus & kRingAddrLowMask));
  write(dp, io, r.r0 + kRingBaseMsb,
        uint32_t((r.bus >> kRingAddrHiShift) & kRingBaseMsbAddrHi) | (sizeWords & kRingBaseMsbSizeMask) << kRingBaseMsbSizeShift);
  write(dp, io, r.r0 + kRingId, (r.words & kRingIdEntrySizeMask) | (hostProduces ? 0u : (r.ringId & 0xffu) << kRingIdRingIdShift));
  if (hostProduces) {
    write(dp, io, r.r0 + kSrcRingConsumerInt0, 0);
    write(dp, io, r.r0 + kSrcRingConsumerInt1, 0);
    if (!idleLink) {
      write(dp, io, r.r0 + kSrcRingTpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
      write(dp, io, r.r0 + kSrcRingTpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
    }
  } else {
    write(dp, io, r.r0 + kDstRingProducerInt, 0);
    write(dp, io, r.r0 + kDstRingHpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
    write(dp, io, r.r0 + kDstRingHpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
  }
  write(dp, io, r.r2, 0);
  write(dp, io, r.r2 + 4, 0);
  write(dp, io, r.r0 + kRingMisc,
        kRingMiscEnable | (hostProduces ? kRingMiscLoopCountDisable : 0u) | (idleLink ? kRingMiscNoRingId : 0u));
}

inline uint32_t slotOf(const CeRing &r, uint32_t pointer)
{
  const uint32_t size = r.entries * r.words;
  return size ? (pointer % size) / r.words : 0;
}

inline uint32_t load(const volatile uint32_t *at)
{
  if (!at) return 0;
  const uint32_t v = *at;
  dmaRmb();
  return v;
}

// Linux ath12k/hal.c ath12k_hal_srng_access_end: mb() completes DMA reads before releasing destination slots via MMIO.
inline void publishTail(Dp &dp, const ChipIo &io, CeRing &r)
{
  mb();
  write(dp, io, r.r2 + 4, r.ours * r.words);
}

inline uint32_t pending(const CeRing &r)
{
  const uint32_t head = slotOf(r, load(r.theirs));
  return head >= r.ours ? head - r.ours : r.entries - r.ours + head;
}

// The cookie of a buffer address info (bits 31:12 of its second word), its manager (11:8), and its address.
inline uint32_t cookieOf(const uint8_t *e) { return get32(e + 4) >> 12; }
inline uint32_t rbmOf(const uint8_t *e) { return (get32(e + 4) >> 8) & 0xfu; }
inline uint64_t addrOf(const uint8_t *e) { return uint64_t(get32(e)) | uint64_t(get32(e + 4) & 0xffu) << 32; }

inline bool isOwnedLinkDesc(const Dp &dp, const uint8_t *e)
{
  if (!(get32(e + 28) & kDpReoBufTypeLinkDesc) || !dp.linkVa) return false;
  const uint32_t index = cookieOf(e);
  return index < dp.linkDescs && rbmOf(e) == kDpRbmIdleDescDev0 &&
         addrOf(e) == dp.linkBus + uint64_t(index) * kDpLinkDescBytes;
}

inline bool linkReturnFull(const Dp &dp)
{
  const CeRing &release = dp.linkReturn;
  return (release.ours + 1) % release.entries == slotOf(release, load(release.theirs));
}

inline bool reoExcPending(const Dp &dp)
{
  if (!pending(dp.reoExc)) return false;
  if (!linkReturnFull(dp)) return true;
  const uint8_t *e = dp.reoExc.va + dp.reoExc.ours * dp.reoExc.words * 4;
  return !isOwnedLinkDesc(dp, e);
}

}  // namespace dpdetail

// Every ring, the link descriptors and the transmit buffers out of the window. False when it has no room.
inline bool dpPlan(Dp &dp, Arena &arena, HttRx *rx)
{
  using namespace dpdetail;
  renew(dp);
  dp.rx = rx;
  uint64_t pointersBus = 0;
  uint8_t *pointers = arenaAlloc(arena, 4 * 8, &pointersBus);
  if (!pointers) return false;
  uint32_t index = 0;
  if (!plan(dp.tcl, arena, kDpTclEntries, kDpTclEntryWords, kDpTcl1R0, kDpTcl1R2, 0, pointers, pointersBus, index) ||
      !plan(dp.txComp, arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0, kDpWbm2Sw0R2, kDpRingIdWbm2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.reo, arena, kDpReoEntries, kDpReoEntryWords, kDpReo2Sw1R0, kDpReo2Sw1R2, kDpRingIdReo2Sw1, pointers, pointersBus,
            index) ||
      !plan(dp.reoExc, arena, kDpReoExcEntries, kDpReoEntryWords, kDpReo2Sw0R0, kDpReo2Sw0R2, kDpRingIdReo2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.rel3, arena, kDpRelEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 3 * kDpWbm2SwR0Stride,
            kDpWbm2Sw0R2 + 3 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 3, pointers, pointersBus, index) ||
      !plan(dp.idle, arena, kDpIdleEntries, kDpIdleEntryWords, kDpIdleLinkR0, kDpIdleLinkR2, 0, pointers, pointersBus, index) ||
      !plan(dp.linkReturn, arena, kDpLinkReturnEntries, kDpWbmEntryWords, kDpSw2Wbm0R0, kDpSw2Wbm0R2, 0, pointers,
            pointersBus, index))
    return false;
  dp.linkDescs = kDpIdleEntries - 1;
  dp.linkVa = arenaAlloc(arena, dp.linkDescs * kDpLinkDescBytes, &dp.linkBus);   // 128-byte aligned (the arena's rule)
  if (!dp.linkVa) return false;
  for (uint32_t i = 0; i < kDpTxBuffers; ++i) {
    DpTxBuf &b = dp.tx[i];
    b.nextFree = uint16_t(i + 1);
    b.va = arenaAlloc(arena, kDpTxBufferBytes, &b.bus);
    if (!b.va) return false;
  }
  dp.freeTx = 0;
  dp.planned = true;
  return true;
}

// The register blocks dpProgram writes, in order (boot 10c, 2026-11-14, reset the tablet right after the firmware's mode with
// these programmed at level 6's start and no line of it printed: each block is now named, with its addresses, before its first
// access, and the owner may stop after any of them). Block 0 only reads.
enum DpBlock : uint32_t {
  kDpBlockProbe = 0,    // reads: the reorder unit's general enable, the idle link ring's misc
  kDpBlockTcl = 1,      // TCL data ring 1
  kDpBlockTxComp = 2,   // WBM2SW0, its completions
  kDpBlockReo = 3,      // REO2SW1
  kDpBlockReoExc = 4,   // REO2SW0
  kDpBlockRel = 5,      // WBM2SW3
  kDpBlockIdle = 6,     // the WBM idle link ring and the SW2WBM0 link-descriptor return ring
  kDpBlockReoSetup = 7, // the reorder unit's set-up and the cookie conversion's enables (read)
  kDpBlocks = 8
};

inline const char *dpBlockName(uint32_t block)
{
  switch (block) {
  case kDpBlockProbe: return "two reads of the data path's units (REO1_GEN_ENABLE, the WBM idle link ring's misc)";
  case kDpBlockTcl: return "TCL data ring 1 (transmit)";
  case kDpBlockTxComp: return "WBM2SW0 (transmit completions)";
  case kDpBlockReo: return "REO2SW1 (received MSDUs)";
  case kDpBlockReoExc: return "REO2SW0 (the reorder unit's exceptions)";
  case kDpBlockRel: return "WBM2SW3 (the receive error release ring)";
  case kDpBlockIdle: return "the WBM idle link and SW2WBM0 return rings";
  case kDpBlockReoSetup: return "the reorder unit's set-up (general enable, misc, aging, the hash's destinations; the cookie enables read)";
  default: return "?";
  }
}

// A block's addresses: its R0 range and its R2 pair, or for the set-up blocks the lowest and highest register they touch.
struct DpBlockRange {
  uint32_t first = 0, last = 0, r2 = 0;
};
inline DpBlockRange dpBlockRange(const Dp &dp, uint32_t block)
{
  auto ring = [](const CeRing &r, bool hostProduces) {
    DpBlockRange g;
    g.first = r.r0;
    g.last = r.r0 + (hostProduces ? kSrcRingConsumerInt1 : kDstRingProducerInt);
    g.r2 = r.r2;
    return g;
  };
  switch (block) {
  case kDpBlockProbe: return DpBlockRange{kDpReoGenEnable, kDpIdleLinkR0 + kRingMisc, 0};
  case kDpBlockTcl: return ring(dp.tcl, true);
  case kDpBlockTxComp: return ring(dp.txComp, false);
  case kDpBlockReo: return ring(dp.reo, false);
  case kDpBlockReoExc: return ring(dp.reoExc, false);
  case kDpBlockRel: return ring(dp.rel3, false);
  case kDpBlockIdle: return ring(dp.idle, true);
  case kDpBlockReoSetup: return DpBlockRange{kDpReoGenEnable, kDpReoMiscCtrl, 0};
  default: return DpBlockRange{};
  }
}

// The rings' registers, the idle link ring filled with every link descriptor, and the reorder unit's set-up, block by block.
// `trace(ctx, block)` runs before each block's first access (the owner logs it and lets the console take the line); blocks
// above `lastBlock` are left out, and then the data path is not "programmed" (nothing polls a half-made set of rings).
template <class Trace>
inline void dpProgramBlocks(Dp &dp, const ChipIo &io, uint32_t lastBlock, Trace trace)
{
  using namespace dpdetail;
  if (!dp.planned) return;
  dp.rxInContinuation = false;
  dp.rxAmsduActive = false;
  for (uint32_t block = 0; block < kDpBlocks; ++block) {
    if (block > lastBlock) return;
    trace(block);
    switch (block) {
    case kDpBlockProbe:
      dp.probeGen = io.read(io.ctx, kDpReoGenEnable);
      dp.probeIdleMisc = io.read(io.ctx, kDpIdleLinkR0 + kRingMisc);
      break;
    case kDpBlockTcl: program(dp, io, dp.tcl, true); break;
    case kDpBlockTxComp: program(dp, io, dp.txComp, false); break;
    case kDpBlockReo: program(dp, io, dp.reo, false); break;
    case kDpBlockReoExc: program(dp, io, dp.reoExc, false); break;
    case kDpBlockRel: program(dp, io, dp.rel3, false); break;
    case kDpBlockIdle: {
      program(dp, io, dp.idle, true, true);
      // each link descriptor one entry of the idle ring (its address, manager "WBM idle descriptor list", cookie = its index)
      for (uint32_t i = 0; i < dp.linkDescs; ++i) {
        uint8_t *e = dp.idle.va + i * dp.idle.words * 4;
        const uint64_t bus = dp.linkBus + uint64_t(i) * kDpLinkDescBytes;
        put32(e, uint32_t(bus & 0xffffffffu));
        put32(e + 4, uint32_t((bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | (i & 0xfffffu) << 12);
      }
      dp.idle.ours = dp.linkDescs;
      dmaWmb();
      write(dp, io, dp.idle.r2, dp.idle.ours * dp.idle.words);
      program(dp, io, dp.linkReturn, true);
      break;
    }
    case kDpBlockReoSetup: {
      // aging on, fragments and BARs to the exception ring, the aging thresholds, every hash entry to REO2SW1
      const uint32_t gen = io.read(io.ctx, kDpReoGenEnable);
      write(dp, io, kDpReoGenEnable, gen | kDpReoGenAgingList | kDpReoGenAgingFlush);
      const uint32_t misc = io.read(io.ctx, kDpReoMiscCtrl) & ~(kDpReoMiscFragMask | kDpReoMiscBarMask);
      write(dp, io, kDpReoMiscCtrl, misc | kDpRingIdReo2Sw0 << 17 | kDpRingIdReo2Sw0 << 21);
      write(dp, io, kDpReoAgingIx0 + 0, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 4, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 8, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 12, kDpReoAgingVoUs);
      write(dp, io, kDpReoDestIx2, kDpReoHashAllSw1);
      write(dp, io, kDpReoDestIx3, kDpReoHashAllSw1);
      dp.reoCookieCfg = io.read(io.ctx, kDpReoSwCookieCfg1);
      dp.wbmCookieConvert = io.read(io.ctx, kDpWbmCookieConvert);
      break;
    }
    default: break;
    }
    dp.blocksDone = block + 1;
  }
  dp.programmed = true;
}

inline void dpProgram(Dp &dp, const ChipIo &io)
{
  dpProgramBlocks(dp, io, kDpBlocks - 1, [](uint32_t) {});
}

// True when the hardware would rewrite the entries' cookies (something else set conversion up): the log says so.
inline bool dpCookieConversionOn(const Dp &dp)
{
  return (dp.reoCookieCfg & kDpReoCookieEnables) || (dp.wbmCookieConvert & kDpWbmCookieEnables);
}

// The transmit side for a joined station: the bank's configuration (bank 0), the TCL metadata naming the device and its radio,
// and the access point's search index (the peer map's hardware peer and hash, which only the second and third peer-map forms
// carry; the first gives none, and then they are 0, as this chip's host leaves them).
inline void dpTxSetup(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, uint32_t searchIndex, uint32_t cacheSet)
{
  using namespace dpdetail;
  dp.vdevId = vdevId;
  dp.pdevId = pdevId;
  dp.bank = 0;
  dp.tclMetadata = kDpTclMetaVdevType | (vdevId & 0xffu) << kDpTclMetaVdevShift | (pdevId & 0x3u) << kDpTclMetaPdevShift;
  dp.searchIndex = searchIndex & 0xfffffu;
  dp.cacheSet = cacheSet & 0xfu;
  write(dp, io, kDpTclBankConfig + 4 * dp.bank, kDpBankStation);
  dp.txReady = dp.programmed;
}

// The same from the access point's peer map (null: no map, index 0).
inline void dpTxSetupPeer(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, const HttPeerMap *peer)
{
  const bool search = peer && peer->hasSearch;
  dpTxSetup(dp, io, vdevId, pdevId, search ? peer->hwPeerId : 0, search ? peer->astHash : 0);
}

inline void dpTxStop(Dp &dp)
{
  dp.txReady = false;
  dp.rxInContinuation = false;
  dp.rxAmsduActive = false;
}

// The receive DMA's ring selection for radio buffer ring `radio` (0, 1): what this chip's host sends for each of them — data
// frames (unicast, multicast, null data) and BARs to the host, the descriptor's TLVs (MPDU start, MSDU end, the packet) at the
// offsets QCC2072's descriptor has them. Returns its length.
inline uint32_t httBuildRxSelection(uint8_t *at, uint32_t capacity, uint32_t radio)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionWords * 4;
  if (!at || capacity < bytes) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid |
                    kHttRxSelRxMon);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  put32(at + 4 * 5, kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull);
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, (kRxDescBytes & 0xffffu) | (kRxDescPktHdr & 0xffffu) << 16);
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  return bytes;
}

// Reap WBM2SW0 transmit completions and push freed cookies onto dp.freeTx,
// matching ath12k/dp_tx.c ath12k_dp_tx_release_txbuf().
inline uint32_t dpReapTx(Dp &dp, const ChipIo &io)
{
  using namespace dpdetail;
  uint32_t seen = 0;
  CeRing &r = dp.txComp;
  const uint32_t head = slotOf(r, load(r.theirs));
  bool moved = false;
  while (r.ours != head) {
    const uint8_t *e = r.va + r.ours * r.words * 4;
    const uint32_t cookie = cookieOf(e), info0 = get32(e + 8);
    const uint32_t source = info0 & kDpRelSrcMask, reason = (info0 >> kDpTqmReasonShift) & kDpTqmReasonMask;
    ++dp.st.txCompletions;
    dp.st.lastTxSource = source;
    dp.st.lastTxReason = reason;
    if (source == kDpRelSrcTqm) {
      if (reason == 0) ++dp.st.txAcked;
      else ++dp.st.txNotAcked;
    } else if (source == kDpRelSrcFw) {
      ++dp.st.txFwReleased;
    } else {
      ++dp.st.txOtherRelease;
    }
    if (cookie < kDpTxBuffers && dp.tx[cookie].busy && addrOf(e) == dp.tx[cookie].bus) {
      dp.tx[cookie].busy = false;
      dp.tx[cookie].nextFree = uint16_t(dp.freeTx);
      dp.freeTx = cookie;
    } else ++dp.st.txBadCookie;
    r.ours = (r.ours + 1) % r.entries;
    moved = true;
    ++seen;
  }
  if (moved) publishTail(dp, io, r);
  return seen;
}

// Translate SM8750_WIFI_CSUM_* transmit offload requests into TCL descriptor info2 enable bits.
inline uint32_t dpTclCksumBits(uint32_t flags)
{
  uint32_t bits = 0;
  if (flags & SM8750_WIFI_CSUM_IP4) bits |= kDpTclCksumIp4;
  if (flags & SM8750_WIFI_CSUM_TCP4) bits |= kDpTclCksumTcp4;
  if (flags & SM8750_WIFI_CSUM_UDP4) bits |= kDpTclCksumUdp4;
  if (flags & SM8750_WIFI_CSUM_TCP6) bits |= kDpTclCksumTcp6;
  if (flags & SM8750_WIFI_CSUM_UDP6) bits |= kDpTclCksumUdp6;
  return bits;
}

// Translate QCC2072 msdu_end info11/info13 into verified SM8750_WIFI_CSUM_* bits.
// Linux ath12k/wifi7/dp_rx.c:329-334 clears checksum offload when either IP or L4 checksum fails;
// fragmented packets and packets with IP extension headers also fall back to software verification.
inline uint32_t dpRxCksumValid(uint32_t info11, uint32_t info13)
{
  if ((info11 & (kRxDescIpFrag | kRxDescIpExtnHdrValid)) || !(info11 & kRxDescIpFixedHdrValid)) return 0;
  if (info13 & (kRxDescIpCksumFail | kRxDescTcpUdpCksumFail)) return 0;
  const bool v4 = (info11 & kRxDescIpv4) != 0;
  const bool v6 = (info11 & kRxDescIpv6) != 0;
  if (v4 == v6) return 0;
  uint32_t valid = v4 ? SM8750_WIFI_CSUM_IP4 : 0u;
  const bool tcp = (info11 & kRxDescTcp) != 0;
  const bool udp = (info11 & kRxDescUdp) != 0;
  if (tcp != udp && (info11 & kRxDescTcpUdpHdrValid)) {
    if (v4 && tcp) valid |= SM8750_WIFI_CSUM_TCP4;
    else if (v4 && udp) valid |= SM8750_WIFI_CSUM_UDP4;
    else if (v6 && tcp) valid |= SM8750_WIFI_CSUM_TCP6;
    else if (v6 && udp) valid |= SM8750_WIFI_CSUM_UDP6;
  }
  return valid;
}

// Stage one 802.3 frame into a TX buffer and the TCL ring in memory without MMIO.
// Caller must reap completions beforehand if dp.freeTx == kDpTxBuffers and call dpFlushTx() after a non-empty batch.
inline bool dpStageTx(Dp &dp, const uint8_t *frame, uint32_t length, uint32_t csumFlags = 0)
{
  using namespace dpdetail;
  if (!dp.txReady) {
    ++dp.st.txNotReady;
    return false;
  }
  if (!frame || length < 14 || length > kDpTxBufferBytes) {
    ++dp.st.txTooLong;
    return false;
  }
  const uint32_t buffer = dp.freeTx;
  if (buffer == kDpTxBuffers) {
    ++dp.st.txNoBuffer;
    return false;
  }
  CeRing &r = dp.tcl;
  const uint32_t theirs = slotOf(r, load(r.theirs));
  if ((r.ours + 1) % r.entries == theirs) {
    ++dp.st.txRingFull;
    return false;
  }
  DpTxBuf &b = dp.tx[buffer];
  dp.freeTx = b.nextFree;
  __builtin_memcpy(b.va, frame, length);
  b.length = length;
  b.busy = true;
  uint8_t *e = r.va + r.ours * r.words * 4;
  put32(e + 0, uint32_t(b.bus & 0xffffffffu));
  put32(e + 4, uint32_t((b.bus >> 32) & 0xffu) | kDpRbmSw0 << 8 | (uint32_t(buffer) & 0xfffffu) << 12);
  put32(e + 8, (dp.bank & 0x3fu) << kDpTclBankShift);                          // a buffer, bank 0
  put32(e + 12, (dp.tclMetadata & 0xffffu) << kDpTclCmdNumShift);
  put32(e + 16, (length & 0xffffu) | dpTclCksumBits(csumFlags));               // no offset, not to the firmware
  put32(e + 20, kDpTclTidOverwrite | (dp.tid & 0xfu) << kDpTclTidShift | (dp.vdevId & 0xffu) << kDpTclVdevShift);
  put32(e + 24, dp.searchIndex | dp.cacheSet << kDpTclCacheSetShift);
  put32(e + 28, 0);
  r.ours = (r.ours + 1) % r.entries;
  ++dp.st.txFrames;
  dp.st.txBytes += length;
  if (frame[12] == 0x88 && frame[13] == 0x8e) ++dp.st.txEapol;
  return true;
}

// Publish all staged TCL descriptors to hardware with one DMA barrier and doorbell write.
inline void dpFlushTx(Dp &dp, const ChipIo &io)
{
  using namespace dpdetail;
  CeRing &r = dp.tcl;
  dmaWmb();
  write(dp, io, r.r2, r.ours * r.words);
}

// What a received frame is to the owner: 0 an 802.3 frame for en0, 1 an EAPOL frame (for the 802.1X path).
enum DpRxKind : uint32_t { kDpRxEthernet = 0, kDpRxEapol = 1 };

namespace dpdetail {
// RFC 1042 LLC/SNAP header (aa:aa:03:00:00:00) appearing as the first A-MSDU subframe's Ethernet DA indicates
// a forged QoS A-MSDU Present bit on a non-A-MSDU frame (CVE-2020-24588; net/wireless/util.c:936-943, ath10k/htt_rx.c:2270-2278).
inline bool isRfc1042Da(const uint8_t *frame)
{
  return frame[0] == 0xaa && frame[1] == 0xaa && frame[2] == 0x03 && frame[3] == 0x00 && frame[4] == 0x00 && frame[5] == 0x00;
}

// One received MSDU out of its buffer: the descriptor's checks (done, no error, not null data, Ethernet II, a length that
// fits), then deliver(kind, frame, length, csumValid). `first`/`last` are the MSDU's place in its MPDU; WCN7860 decapsulates
// each single-buffer A-MSDU subframe into its own 802.3 buffer. `allowAmsdu` is true on REO2SW1 and false on WBM2SW3; EAPOL,
// group-addressed frames, and RFC 1042 first-subframe DAs inside an A-MSDU (including 1-subframe A-MSDUs marked by
// RX_MPDU_START_INFO6_AMSDU_PRESENT, CVE-2020-24588) are always rejected. Returns true when the frame was delivered.
// Deliver receives csumValid (SM8750_WIFI_CSUM_* verified by hardware; 0 for EAPOL).
template <class Deliver>
inline bool deliverBuffer(Dp &dp, const uint8_t *va, bool first, bool last, bool allowAmsdu, Deliver &deliver)
{
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t info5 = get16(va + kRxDescInfo5), info7 = get16(va + kRxDescInfo7), info11 = get32(va + kRxDescInfo11);
  const uint32_t mpduInfo6 = get32(va + kRxDescMpduInfo6);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;
  const bool amsdu = !first || !last || ((mpduInfo6 & kRxDescMpduAmsduPresent) != 0);
  dp.st.lastDecap = decap;
  if (!(info14 & kRxDescMsduDone)) {
    ++dp.st.rxNotDone;
  } else if ((info13 & kRxDescErrors) || (info7 & kRxDescAmsduParserErr)) {
    ++dp.st.rxErrors;
    dp.st.lastErrors = (info13 & kRxDescErrors) | ((info7 & kRxDescAmsduParserErr) ? kRxDescAmsduErr : 0u);
  } else if (info13 & kRxDescNullData) {
    ++dp.st.rxNullData;
  } else if (amsdu && !allowAmsdu) {
    ++dp.st.rxMulti;
  } else if (decap != kRxDecapEthernet) {
    ++dp.st.rxNotEthernet;
  } else if (length < 14 || kRxDescBytes + pad + length > kRxBufferBytes) {
    ++dp.st.rxTooLong;
  } else {
    const uint8_t *frame = va + kRxDescBytes + pad;
    const bool eapol = frame[12] == 0x88 && frame[13] == 0x8e;
    const bool group = (info13 & kRxDescMcbc) != 0 || (frame[0] & 1) != 0;
    if (amsdu && ((first && isRfc1042Da(frame)) || eapol || group)) {
      ++dp.st.rxMulti;
      return false;
    }
    ++dp.st.rxFrames;
    dp.st.rxBytes += length;
    if (eapol) {
      ++dp.st.rxEapol;
      dp.st.lastEapolLength = length;
    }
    const uint32_t csumValid = eapol ? 0u : dpRxCksumValid(info11, info13);
    deliver(eapol ? kDpRxEapol : kDpRxEthernet, frame, length, csumValid);
    return true;
  }
  return false;
}
}  // namespace dpdetail

// Recheck hardware ring heads and deferred refill credit before sleeping,
// matching ath12k/pci.c ath12k_pci_ext_grp_napi_poll (work_done < budget).
inline bool dpTrafficPending(const Dp &dp)
{
  if (!dp.programmed) return false;
  return dpdetail::pending(dp.reo) || dpdetail::pending(dp.txComp) || dpdetail::reoExcPending(dp) ||
         dpdetail::pending(dp.rel3) || (dp.rx && dp.rx->returnCount && httRefillFree(*dp.rx));
}

// One turn: the transmit completions, the received MSDUs (each delivered and its buffer posted again), the release rings'
// buffers posted again, the exception ring passed over. `deliver(kind, frame, length, csumValid)` gets each frame; the frame
// lives in the receive buffer only until deliver returns. Returns how many entries were seen.
template <class Deliver>
inline uint32_t dpPoll(Dp &dp, const ChipIo &io, Deliver deliver)
{
  using namespace dpdetail;
  uint32_t seen = 0;
  if (!dp.programmed) return 0;
  // ---- transmit completions
  seen += dpReapTx(dp, io);
  // ---- received MSDUs
  {
    CeRing &r = dp.reo;
    const uint32_t available = pending(r);
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    bool moved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.rxEntries;
      const uint32_t info0 = get32(e + 28), msdu = get32(e + 16);
      if (info0 & kDpReoBufTypeLinkDesc) {   // a link descriptor on the data ring: not ours to read at this level
        dp.rxAmsduActive = false;
        ++dp.st.rxLinkDesc;
        continue;
      }
      // Track multi-buffer MSDU continuation chains (ath12k/wifi7/dp_rx.c:778-783) and per-MPDU A-MSDU allow-list state
      // (CVE-2020-24588): non-first subframes are delivered only while every prior subframe of the same MPDU passed cleanly
      // on REO2SW1, preventing forged subframe-2 delivery after subframe 1 fails or is diverted to another ring.
      const bool cont = (msdu & kDpMsduContinuation) != 0;
      const bool first = (msdu & kDpMsduFirst) != 0;
      const bool last = (msdu & kDpMsduLast) != 0;
      const bool wasInCont = dp.rxInContinuation;
      const bool inCont = wasInCont || cont;
      dp.rxInContinuation = cont;
      if (first && !wasInCont) dp.rxAmsduActive = false;
      const uint32_t cookie = cookieOf(e);
      HttRx *rx = dp.rx;
      if (!rx || cookie + 1 >= kRxRefillEntries || addrOf(e) != rx->refillBus[cookie]) {
        dp.rxAmsduActive = false;
        ++dp.st.rxBadCookie;
        continue;
      }
      if (inCont || (!first && !dp.rxAmsduActive)) {
        dp.rxAmsduActive = false;
        ++dp.st.rxMulti;
      } else {
        const uint8_t *va = rx->refillVa[cookie];
        const bool delivered = va && deliverBuffer(dp, va, first, last, true, deliver);
        dp.rxAmsduActive = delivered && !last;
      }
      // Retain completed buffers until all synchronous deliver callbacks finish; flush once at end of poll.
      if (httRefillReturn(*rx, cookie, rx->refillBus[cookie])) ++dp.st.rxRecycled;
    }
    if (moved) publishTail(dp, io, r);
  }
  // ---- the reorder unit's exceptions (2026-11-20, WIFI-RX-STALL.md): the frames are dropped, their receive buffers are not.
  // An entry names an MSDU link descriptor (one of ours: its cookie is its index in the bank, its address that slot's, its
  // manager kDpRbmIdleDescDev0) whose MSDU details carry the receive buffers, or, with buffer type MSDU, one receive buffer
  // itself. Every such buffer goes back into the refill ring, and each owned link descriptor is returned to WBM's idle list via
  // SW2WBM0 (ath12k wifi7/dp_rx.c:117-146, wifi7/hal_rx.c:535-546). If SW2WBM0 is full, leave the entry at r.ours so a later
  // poll recycles its buffers and returns its descriptor once.
  {
    CeRing &r = dp.reoExc;
    CeRing &release = dp.linkReturn;
    const uint32_t available = pending(r);
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    const uint32_t releaseTail = slotOf(release, load(release.theirs));
    const uint32_t releaseStart = release.ours;
    bool moved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t info0 = get32(e + 28);
      const bool isLink = (info0 & kDpReoBufTypeLinkDesc) != 0;
      const bool owned = isOwnedLinkDesc(dp, e);
      const uint32_t nextRelease = (release.ours + 1) % release.entries;
      if (owned && nextRelease == releaseTail) {
        ++dp.st.excLinkReturnFull;
        break;
      }
      dp.st.lastPushReason = (info0 >> kDpReoPushShift) & 0x3u;
      dp.st.lastErrorCode = (info0 >> kDpReoErrShift) & 0x1fu;
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.excEntries;
      HttRx *rx = dp.rx;
      auto takeBack = [&](const uint8_t *info) {
        const uint64_t bus = addrOf(info);
        const uint32_t cookie = cookieOf(info);
        if (rx && httRefillReturn(*rx, cookie, bus))
          ++dp.st.excBufRecycled;
        else if (bus)
          ++dp.st.excBufOther;
      };
      if (!isLink) {
        takeBack(e);
        continue;
      }
      if (!owned) {
        ++dp.st.excLinkForeign;
        continue;
      }
      ++dp.st.excLinks;
      const uint32_t index = cookieOf(e);
      const uint8_t *link = dp.linkVa + uint64_t(index) * kDpLinkDescBytes;
      for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
        const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
        if (!addrOf(info)) break;
        takeBack(info);
      }
      uint8_t *cmd = release.va + release.ours * release.words * 4;
      put32(cmd + 0, get32(e + 0));
      put32(cmd + 4, get32(e + 4));
      put32(cmd + 8, kDpRelSrcSw | (kDpRelBmActPutInIdle << kDpRelBmActShift) |
                         (kDpRelDescTypeMsduLink << kDpRelDescTypeShift));
      for (uint32_t w = 3; w < release.words; ++w) put32(cmd + w * 4, 0);
      release.ours = nextRelease;
      ++dp.st.excLinksReturned;
    }
    if (release.ours != releaseStart) {
      // Complete DMA reads of dp.linkVa and stores to release.va before releasing ownership via UMAC MMIO
      // (Linux ath12k/hal.c ath12k_hal_srng_access_end).
      mb();
      write(dp, io, release.r2, release.ours * release.words);
    }
    if (moved) publishTail(dp, io, r);
  }
  // ---- released receive buffers (ring 3, this chip's host's receive error ring)
  {
    CeRing &r = dp.rel3;
    const uint32_t available = pending(r);
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    bool moved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t cookie = cookieOf(e);
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.relEntries;
      HttRx *rx = dp.rx;
      const bool ours = rx && cookie + 1 < kRxRefillEntries && addrOf(e) == rx->refillBus[cookie];
      // why it was released: info0 (word 2) the source (2:0), the receive DMA's push reason (18:17) and error (23:19), the
      // reorder unit's push reason (25:24) and error (30:26)
      const uint32_t info0 = get32(e + 8);
      DpRelRecord rec;
      rec.source = info0 & kDpRelSrcMask;
      rec.rxdmaPush = (info0 >> 17) & 0x3u;
      rec.rxdmaError = (info0 >> 19) & 0x1fu;
      rec.reoPush = (info0 >> 24) & 0x3u;
      rec.reoError = (info0 >> 26) & 0x1fu;
      ++dp.st.relBySource[rec.source];
      if (rec.source == kDpRelSrcRxdma) ++dp.st.relRxdmaError[rec.rxdmaError];
      if (rec.source == kDpRelSrcReo) ++dp.st.relReoError[rec.reoError];
      if (ours && rx->refillVa[cookie]) {
        const uint8_t *va = rx->refillVa[cookie];
        rec.descRead = true;
        rec.info13 = get32(va + kRxDescInfo13);
        rec.length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
        const uint32_t pad = (get16(va + kRxDescInfo5) >> kRxDescL3PadShift) & kRxDescL3PadMask;
        const uint8_t *frame = va + kRxDescBytes + pad;
        if (rec.length >= 14 && kRxDescBytes + pad + 14 <= kRxBufferBytes) {
          rec.groupAddressed = (frame[0] & 1) != 0;
          rec.etherType = uint32_t(frame[12]) << 8 | frame[13];
        }
        if (rec.groupAddressed || (rec.info13 & kRxDescMcbc)) ++dp.st.relGroup;
        else ++dp.st.relUnicast;
      }
      if (dp.st.relRecorded < kDpRelRecords) dp.st.rel[dp.st.relRecorded++] = rec;
      // The reorder unit releases a frame for which it has no queue (push reason 0, error 0: the queue descriptor's address is
      // zero) — this chip's group-addressed frames when they are not routed to the non-QoS queue (boot 10g: every ARP and
      // IPv4 broadcast of the access point came this way, decrypted, with no error bit). This chip's host passes such a frame
      // up after the same checks as any other; so does this one.
      if (ours && rec.source == kDpRelSrcReo && rec.reoPush == 0 && rec.reoError == kDpReoErrQueueAddrZero && rx->refillVa[cookie]) {
        const uint8_t *va = rx->refillVa[cookie];
        const uint32_t info5 = get16(va + kRxDescInfo5);
        if (deliverBuffer(dp, va, (info5 & kRxDescFirstMsdu) != 0, (info5 & kRxDescLastMsdu) != 0, false, deliver))
          ++dp.st.relDelivered;
      }
      if (ours && httRefillReturn(*rx, cookie, rx->refillBus[cookie]))
        ++dp.st.relRecycled;
      else
        ++dp.st.relOther;
    }
    if (moved) publishTail(dp, io, r);
  }
  if (dp.rx && dp.rx->returnCount) {
    bool deferred = false;
    httRefillFlush(*dp.rx, &deferred);
    if (deferred) ++dp.st.rxRecycleFull;
  }
  return seen;
}

}  // namespace sm8750wifi
