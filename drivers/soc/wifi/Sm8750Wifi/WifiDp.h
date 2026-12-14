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
constexpr uint32_t kDpTxBuffers = kDpTxCompEntries - 1, kDpTxBufferBytes = 2048;
// SW2WBM0 link-descriptor return ring (256 entries, 8 KiB; 4x Linux ath12k/dp.h DP_WBM_RELEASE_RING_SIZE=64).
// Cap single-chain return at kDpLinkReturnEntries - 1 (255 links = up to 1530 MSDUs) so any valid 802.11ax
// A-MPDU/A-MSDU chain fits atomically in SW2WBM0 without abandoning tail descriptors.
constexpr uint32_t kDpLinkReturnEntries = 256, kDpMaxLinkChain = kDpLinkReturnEntries - 1u;
// Linux ath12k/pci.c netif_napi_add (NAPI_POLL_WEIGHT=64) and wifi7/dp_rx.c:785.
constexpr uint32_t kDpRxBudget = 64;
constexpr uint32_t kDpReoErrQueueAddrZero = 0;   // the reorder unit's error 0: no queue descriptor for the frame's TID
constexpr uint32_t kDpLinkDescBytes = 128;
// An MSDU link descriptor (the exception ring's and RXDMA error ring's entries name these): a 4-byte header, the next
// descriptor's address info at +4 (8 bytes), a word, the PN (16), then six MSDU details of 16 bytes each (+0..7 buffer
// address info, +8..11 rx_msdu_desc.info0, +12..15 ext). 32 + 6 * 16 = 128 (ath12k hal_rx_msdu_link; no code taken).
constexpr uint32_t kDpLinkNextAt = 4, kDpLinkMsduAt = 32, kDpLinkMsduBytes = 16, kDpLinkMsduInfoAt = 8,
                   kDpMsdusPerLink = 6;
static_assert(kDpLinkMsduAt + kDpMsdusPerLink * kDpLinkMsduBytes == kDpLinkDescBytes, "MSDU link descriptor layout");
constexpr uint32_t kDpFrameMax = 1600;   // an 802.3 frame of en0 (1514 and a VLAN tag, rounded)
// Bounded multi-buffer RX continuation reassembly (802.11n/ac/ax A-MSDU up to 7935 B across up to 5 RX buffers).
constexpr uint32_t kDpReasmBytes = 8192, kDpReasmMaxBufs = 5;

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
  uint16_t tagPeerId = 0xffffu;
  uint8_t tagVdevId = 0xffu;
  bool busy = false;
};

struct DpTxSpec {
  uint32_t vdevId = 0;
  uint32_t bank = 0;
  uint32_t tclMetadata = 0;
  uint32_t searchIndex = 0;
  uint32_t cacheSet = 0;
  uint32_t tid = 0;
  uint16_t tagPeerId = 0xffffu;
  bool idxLookupOverride = false;
  bool countEapol = true;
};

struct DpRxMeta {
  uint16_t peerId = 0xffffu;
  uint16_t fctrl = 0;
  uint32_t peerMeta = 0;
  uint32_t decap = 0;
  uint8_t tid = 0;
  bool first = false;
  bool last = false;
  bool toDs = false;
  bool fromDs = false;
  bool encrypted = false;
  bool mcbc = false;
  bool addrValid = false;
  bool fromErrDst = false;
  uint8_t addr1[6] = {};
  uint8_t addr2[6] = {};
  uint8_t addr3[6] = {};
  uint64_t ppduTs = 0;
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
  uint32_t errDstEntries = 0, errDstLinks = 0, errDstBufRecycled = 0, errDstDelivered = 0, errDstForeign = 0;
  uint32_t errDstCoalesced = 0, errDstCoalesceDrop = 0;
  uint32_t lastErrDstPush = 0, lastErrDstCode = 0, lastErrDstDecap = 0, lastErrDstInfo13 = 0, lastErrDstLen = 0,
           lastErrDstFc = 0;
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
  bool planned = false, programmed = false, txReady = false;
  uint32_t vdevId = 0, pdevId = 0, bank = 0, tclMetadata = 0, searchIndex = 0, cacheSet = 0, tid = 0;
  uint32_t vdevTxInFlight[kWmiCfgNumVdevs] = {};
  uint32_t writes = 0;
  uint32_t reoCookieCfg = 0, wbmCookieConvert = 0;   // read back at programming, for the log (WifiHw.h)
  uint32_t probeGen = 0, probeIdleMisc = 0;          // block 0's two reads
  uint32_t blocksDone = 0;                           // how many of dpProgramBlocks' blocks ran
  uint8_t errDstReasm[kDpReasmBytes] = {};           // scratch buffer for kHttErrDst multi-buffer continuation MSDUs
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

inline bool isOwnedLinkAddr(const Dp &dp, const uint8_t *bufAddr)
{
  if (!dp.linkVa || !bufAddr) return false;
  const uint32_t index = cookieOf(bufAddr);
  return index < dp.linkDescs && rbmOf(bufAddr) == kDpRbmIdleDescDev0 &&
         addrOf(bufAddr) == dp.linkBus + uint64_t(index) * kDpLinkDescBytes;
}

inline bool isOwnedLinkDesc(const Dp &dp, const uint8_t *e)
{
  return (get32(e + 28) & kDpReoBufTypeLinkDesc) != 0 && isOwnedLinkAddr(dp, e);
}

inline uint32_t countOwnedLinkChain(const Dp &dp, const uint8_t *firstBufAddr)
{
  auto nextOf = [&](const uint8_t *p) -> const uint8_t * {
    if (!p || !isOwnedLinkAddr(dp, p)) return nullptr;
    return dp.linkVa + uint64_t(cookieOf(p)) * kDpLinkDescBytes + kDpLinkNextAt;
  };
  const uint8_t *slow = firstBufAddr;
  const uint8_t *fast = nextOf(firstBufAddr);
  uint32_t count = 0;
  while (count < kDpMaxLinkChain && slow && isOwnedLinkAddr(dp, slow)) {
    ++count;
    slow = nextOf(slow);
    if (fast) fast = nextOf(fast);
    if (fast) fast = nextOf(fast);
    if (slow && fast && isOwnedLinkAddr(dp, slow) && isOwnedLinkAddr(dp, fast) && cookieOf(slow) == cookieOf(fast))
      break;
  }
  return count;
}

inline uint32_t linkReturnFree(const Dp &dp)
{
  const CeRing &release = dp.linkReturn;
  if (!release.entries) return 0;
  const uint32_t tail = slotOf(release, load(release.theirs));
  const uint32_t used = (release.ours + release.entries - tail) % release.entries;
  return release.entries - 1u - used;
}

inline void pushLinkReturn(CeRing &release, uint32_t lo, uint32_t hi)
{
  uint8_t *cmd = release.va + release.ours * release.words * 4;
  put32(cmd + 0, lo);
  put32(cmd + 4, hi);
  put32(cmd + 8, kDpRelSrcSw | (kDpRelBmActPutInIdle << kDpRelBmActShift) |
                     (kDpRelDescTypeMsduLink << kDpRelDescTypeShift));
  for (uint32_t w = 3; w < release.words; ++w) put32(cmd + w * 4, 0);
  release.ours = (release.ours + 1) % release.entries;
}

inline bool reoExcPending(const Dp &dp)
{
  if (!pending(dp.reoExc)) return false;
  const uint8_t *e = dp.reoExc.va + dp.reoExc.ours * dp.reoExc.words * 4;
  if (!(get32(e + 28) & kDpReoBufTypeLinkDesc)) return true;
  const uint32_t need = countOwnedLinkChain(dp, e);
  return need == 0 || linkReturnFree(dp) >= need;
}

inline bool errDstPending(const Dp &dp)
{
  if (!dp.rx || !dp.rx->errDstOwnedByDp) return false;
  const HttRing &errors = dp.rx->ring[kHttErrDst];
  if (!errors.announced) return false;
  if (httdetail::slotOf(errors, httdetail::load(errors.head)) == errors.ours) return false;
  const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
  const uint32_t need = countOwnedLinkChain(dp, e);
  return need == 0 || linkReturnFree(dp) >= need;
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
  kDpBlockIdle = 6,     // the WBM idle link ring (kDpIdleEntries - 1 entries) and SW2WBM0 return ring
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
  if (dp.rx) dp.rx->errDstOwnedByDp = true;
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

// Configure one TCL transmit bank register (0..kDpTclBankCount-1).
inline bool dpConfigureBank(Dp &dp, const ChipIo &io, uint32_t bank, uint32_t config)
{
  using namespace dpdetail;
  if (!dp.programmed || bank >= kDpTclBankCount) return false;
  write(dp, io, kDpTclBankConfig + 4 * bank, config);
  return true;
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

inline void dpTxStop(Dp &dp) { dp.txReady = false; }

// The receive DMA's ring selection for radio buffer ring `radio` (0, 1): FP data frames and BARs to the host; when
// `awdlRx` is true also enables MD/MO data (ath12k dp_htt.h bits 19,20,22,23) so peer-to-peer AWDL Data frames whose
// Addr2 is outside the STA AST reach RXDMA/WBM2SW3. Returns its length.
inline uint32_t httBuildRxSelection(uint8_t *at, uint32_t capacity, uint32_t radio, bool awdlRx = false)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionWords * 4;
  if (!at || capacity < bytes) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid |
                    kHttRxSelRxMon);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  const uint32_t dataFlags = kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull | (awdlRx ? kHttRxSelDataAwdl : 0u);
  put32(at + 4 * 5, dataFlags);
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, (kRxDescBytes & 0xffffu) | (kRxDescPktHdr & 0xffffu) << 16);
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  return bytes;
}

// Reap WBM2SW0 transmit completions, update per-VDEV in-flight counts, notify onReap(vdevId, peerId, source, reason),
// and push freed cookies onto dp.freeTx, matching ath12k/dp_tx.c ath12k_dp_tx_release_txbuf().
template <class OnReap>
inline uint32_t dpReapTxEx(Dp &dp, const ChipIo &io, OnReap &&onReap)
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
      const uint8_t vdevId = dp.tx[cookie].tagVdevId;
      const uint16_t peerId = dp.tx[cookie].tagPeerId;
      if (vdevId < kWmiCfgNumVdevs && dp.vdevTxInFlight[vdevId] > 0) --dp.vdevTxInFlight[vdevId];
      dp.tx[cookie].busy = false;
      dp.tx[cookie].tagVdevId = 0xffu;
      dp.tx[cookie].tagPeerId = 0xffffu;
      dp.tx[cookie].nextFree = uint16_t(dp.freeTx);
      dp.freeTx = cookie;
      onReap(vdevId, peerId, source, reason);
    } else ++dp.st.txBadCookie;
    r.ours = (r.ours + 1) % r.entries;
    moved = true;
    ++seen;
  }
  if (moved) publishTail(dp, io, r);
  return seen;
}

inline uint32_t dpReapTx(Dp &dp, const ChipIo &io)
{
  return dpReapTxEx(dp, io, [](uint8_t, uint16_t, uint32_t, uint32_t) {});
}

// Per-VDEV / per-peer transmit descriptor submission over any configured TCL bank (0..6).
template <class OnReap>
inline bool dpSendEx(Dp &dp, const ChipIo &io, const DpTxSpec &spec, const uint8_t *frame, uint32_t length, OnReap &&onReap)
{
  using namespace dpdetail;
  if (!dp.programmed || spec.bank >= kDpTclBankCount) {
    ++dp.st.txNotReady;
    return false;
  }
  if (!frame || length < 14 || length > kDpTxBufferBytes) {
    ++dp.st.txTooLong;
    return false;
  }
  if (dp.freeTx == kDpTxBuffers) dpReapTxEx(dp, io, onReap);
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
  b.tagVdevId = spec.vdevId < kWmiCfgNumVdevs ? uint8_t(spec.vdevId) : 0xffu;
  b.tagPeerId = spec.tagPeerId;
  b.busy = true;
  if (b.tagVdevId < kWmiCfgNumVdevs) ++dp.vdevTxInFlight[b.tagVdevId];
  uint8_t *e = r.va + r.ours * r.words * 4;
  put32(e + 0, uint32_t(b.bus & 0xffffffffu));
  put32(e + 4, uint32_t((b.bus >> 32) & 0xffu) | kDpRbmSw0 << 8 | (uint32_t(buffer) & 0xfffffu) << 12);
  put32(e + 8, (spec.bank & 0x3fu) << kDpTclBankShift);
  put32(e + 12, (spec.tclMetadata & 0xffffu) << kDpTclCmdNumShift);
  put32(e + 16, length & 0xffffu);                                              // no offset, not to the firmware
  put32(e + 20, kDpTclTidOverwrite | (spec.tid & 0xfu) << kDpTclTidShift | (spec.vdevId & 0xffu) << kDpTclVdevShift);
  put32(e + 24, (spec.searchIndex & 0xfffffu) | ((spec.cacheSet & 0xfu) << kDpTclCacheSetShift) |
                    (spec.idxLookupOverride ? kDpTclIdxLookupOverride : 0u));
  put32(e + 28, 0);
  r.ours = (r.ours + 1) % r.entries;
  dmaWmb();
  write(dp, io, r.r2, r.ours * r.words);
  ++dp.st.txFrames;
  dp.st.txBytes += length;
  if (spec.countEapol && length >= 14 && frame[12] == 0x88 && frame[13] == 0x8e) ++dp.st.txEapol;
  return true;
}

inline bool dpSendEx(Dp &dp, const ChipIo &io, const DpTxSpec &spec, const uint8_t *frame, uint32_t length)
{
  return dpSendEx(dp, io, spec, frame, length, [](uint8_t, uint16_t, uint32_t, uint32_t) {});
}

// An 802.3 frame out: a transmit buffer, the descriptor, the TCL ring's head. False when the station is not up, the frame does
// not fit, every buffer is in flight or the ring is full (the caller keeps the frame for a later turn or drops it).
template <class OnReap>
inline bool dpSend(Dp &dp, const ChipIo &io, const uint8_t *frame, uint32_t length, OnReap onReap)
{
  if (!dp.txReady) {
    ++dp.st.txNotReady;
    return false;
  }
  DpTxSpec spec;
  spec.vdevId = dp.vdevId;
  spec.bank = dp.bank;
  spec.tclMetadata = dp.tclMetadata;
  spec.searchIndex = dp.searchIndex;
  spec.cacheSet = dp.cacheSet;
  spec.tid = dp.tid;
  spec.tagPeerId = 0xffffu;
  spec.idxLookupOverride = false;
  spec.countEapol = true;
  return dpSendEx(dp, io, spec, frame, length, onReap);
}

inline bool dpSend(Dp &dp, const ChipIo &io, const uint8_t *frame, uint32_t length)
{
  return dpSend(dp, io, frame, length, [](uint8_t, uint16_t, uint32_t, uint32_t) {});
}

// What a received frame is to the owner: 0 an 802.3 frame for en0, 1 an EAPOL frame (for the 802.1X path),
// 2 a non-Ethernet decapsulated frame (802.3 or Native Wi-Fi, delivered only via dpPollEx with allowNonEth = true).
enum DpRxKind : uint32_t { kDpRxEthernet = 0, kDpRxEapol = 1, kDpRxOther = 2 };

// Fail-closed isolation check for en0 RX delivery whenever MD/MO RX filters may be active or
// an MSDU arrived via kHttErrDst (HTT_RXDMA_NON_MONITOR_DEST). Rejects unvalidated headers,
// non-FromDS/ToDS frames, Monitor-Other frames addressed to other stations, wrong BSSID, and
// unencrypted non-EAPOL frames on RSN (WPA2/WPA3) associations.
inline bool dpAllowEn0Frame(DpRxKind kind, const DpRxMeta &meta, bool staLive, bool staRsn, const uint8_t bssid[6],
                            const uint8_t selfMac[6], bool strictFilter)
{
  if (kind == kDpRxOther) return false;
  if (!strictFilter) return true;
  if (!staLive || !meta.addrValid || !meta.fromDs || meta.toDs) return false;
  for (unsigned i = 0; i < 6u; ++i)
    if (meta.addr2[i] != bssid[i]) return false;
  bool dstUs = (meta.addr1[0] & 0x01u) != 0u;
  if (!dstUs) {
    dstUs = true;
    for (unsigned i = 0; i < 6u; ++i)
      if (meta.addr1[i] != selfMac[i]) {
        dstUs = false;
        break;
      }
  }
  if (!dstUs) return false;
  if (staRsn && kind != kDpRxEapol && !meta.encrypted) return false;
  return true;
}

namespace dpdetail {
inline void extractRxMeta(DpRxMeta &meta, const uint8_t *mpduVa, const uint8_t *endVa, bool first, bool last,
                          uint32_t decap, uint32_t info5, uint32_t info13)
{
  const uint32_t mpduInfo2 = get32(mpduVa + kRxDescMpduInfo2);
  const uint32_t mpduInfo4 = get32(mpduVa + kRxDescMpduInfo4);
  meta.peerId = get16(mpduVa + kRxDescPeerId);
  meta.peerMeta = get32(endVa + kRxDescPeerMeta);
  meta.decap = decap;
  meta.tid = uint8_t((mpduInfo2 >> kRxDescTidShift) & kRxDescTidMask);
  meta.first = first;
  meta.last = last;
  meta.toDs = ((info5 & kRxDescInfo5ToDs) != 0) || ((mpduInfo4 & kRxMpduToDs) != 0);
  meta.fromDs = ((info5 & kRxDescInfo5FromDs) != 0) || ((mpduInfo4 & kRxMpduFromDs) != 0);
  meta.encrypted = (mpduInfo4 & kRxMpduEncrypted) != 0;
  meta.mcbc = (info13 & kRxDescMcbc) != 0;
  meta.addrValid = (mpduInfo4 & kRxMpduCoreAddrValid) == kRxMpduCoreAddrValid;
  meta.fctrl = get16(mpduVa + kRxDescMpduFctrl);
  for (unsigned i = 0; i < 6; ++i) {
    meta.addr1[i] = mpduVa[kRxDescMpduAddr1 + i];
    meta.addr2[i] = mpduVa[kRxDescMpduAddr2 + i];
    meta.addr3[i] = mpduVa[kRxDescMpduAddr3 + i];
  }
  meta.ppduTs = uint64_t(get32(endVa + kRxDescPpduTsLo)) | (uint64_t(get32(endVa + kRxDescPpduTsHi)) << 32);
}

// One received MSDU out of its buffer: validates descriptor health, rejects multi-buffer scatter-gather (`continuation`)
// while permitting single-buffer A-MSDU subframes (`!first || !last`), and invokes deliver(kind, meta, frame, length).
// When `awdlRelOnly` is true (WBM2SW3 RXDMA non-flush release candidate), physical/length/A-MSDU errors remain rejected
// (only DECRYPT/TKIP_MIC bits are relaxed for unencrypted AWDL peer frames) and frames are always delivered as
// kDpRxOther so en0 never consumes them.
template <class DeliverEx>
inline bool deliverBufferEx(Dp &dp, const uint8_t *va, bool first, bool last, bool continuation, bool allowNonEth,
                            DeliverEx &deliver, bool awdlRelOnly = false, bool fromErrDst = false)
{
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t info5 = get16(va + kRxDescInfo5), info11 = get32(va + kRxDescInfo11);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;
  // Keep FCS (31), MPDU_LEN (27), MSDU_LEN (17), OVERFLOW (16), AMSDU_ERR (12); relax only DECRYPT (29) / TKIP_MIC (28).
  constexpr uint32_t kRxDescAwdlRejectErrors =
      kRxDescErrors & ~((1u << 29) | (1u << 28));
  const uint32_t errMask = awdlRelOnly ? kRxDescAwdlRejectErrors : kRxDescErrors;
  if (!awdlRelOnly) dp.st.lastDecap = decap;
  const bool decapOk = awdlRelOnly
                           ? (decap == kRxDecapRaw || decap == kRxDecapNativeWifi || decap == kRxDecap8023 ||
                              decap == kRxDecapEthernet)
                           : (decap == kRxDecapEthernet ||
                              (allowNonEth && (decap == kRxDecapRaw || decap == kRxDecap8023 ||
                                               decap == kRxDecapNativeWifi)));
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  if (!(info14 & kRxDescMsduDone)) {
    if (!awdlRelOnly) ++dp.st.rxNotDone;
  } else if (info13 & errMask) {
    if (!awdlRelOnly) {
      ++dp.st.rxErrors;
      dp.st.lastErrors = info13 & kRxDescErrors;
    }
  } else if (info13 & kRxDescNullData) {
    if (!awdlRelOnly) ++dp.st.rxNullData;
  } else if (continuation) {
    if (!awdlRelOnly) ++dp.st.rxMulti;   // multi-buffer scatter-gather MSDU (>1656 B payload)
  } else if (!decapOk) {
    if (!awdlRelOnly) ++dp.st.rxNotEthernet;
  } else if (length < minLen || kRxDescBytes + pad + length > kRxBufferBytes) {
    if (!awdlRelOnly) ++dp.st.rxTooLong;
  } else {
    const uint8_t *frame = va + kRxDescBytes + pad;
    DpRxMeta meta;
    extractRxMeta(meta, va, va, first, last, decap, info5, info13);
    meta.fromErrDst = fromErrDst;
    DpRxKind kind = kDpRxOther;
    if (!awdlRelOnly && decap == kRxDecapEthernet) {
      const bool eapol = frame[12] == 0x88 && frame[13] == 0x8e;
      kind = eapol ? kDpRxEapol : kDpRxEthernet;
      if (eapol) {
        ++dp.st.rxEapol;
        dp.st.lastEapolLength = length;
      }
    }
    if (!awdlRelOnly) {
      ++dp.st.rxFrames;
      dp.st.rxBytes += length;
    }
    deliver(kind, meta, frame, length);
    return true;
  }
  return false;
}

// Coalesce a multi-buffer kDpMsduContinuation sequence from kHttErrDst into dp.errDstReasm and deliver
// strictly as kDpRxOther (awdlRelOnly, never en0). Per QCC2072 / ath12k hal_rx_desc layout:
// - Buffer 0 `vas[0]` carries mpdu_start and payload at `vas[0] + kRxDescBytes + l3_pad`.
// - Buffers 1..count-1 start at `vas[i] + kRxDescBytes`; the final buffer `vas[count - 1]` carries
//   finalized msdu_end (msdu_done, total msdu_len, l3_pad, decap, info13, peerMeta, ppduTs).
template <class DeliverEx>
inline bool deliverCoalescedEx(Dp &dp, const uint8_t *const *vas, uint32_t count, bool first, bool last,
                               DeliverEx &deliver)
{
  if (!vas || count < 2u || count > kDpReasmMaxBufs) return false;
  const uint8_t *lastVa = vas[count - 1u];
  if (!lastVa) return false;
  const uint32_t info14 = get32(lastVa + kRxDescInfo14), info13 = get32(lastVa + kRxDescInfo13);
  const uint32_t info5 = get16(lastVa + kRxDescInfo5), info11 = get32(lastVa + kRxDescInfo11);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t totalLen = get32(lastVa + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;
  constexpr uint32_t kRxDescAwdlRejectErrors = kRxDescErrors & ~((1u << 29) | (1u << 28));
  const bool decapOk =
      (decap == kRxDecapRaw || decap == kRxDecapNativeWifi || decap == kRxDecap8023 || decap == kRxDecapEthernet);
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  if (!(info14 & kRxDescMsduDone) || (info13 & kRxDescAwdlRejectErrors) || (info13 & kRxDescNullData) || !decapOk)
    return false;
  if (totalLen < minLen || totalLen > kDpReasmBytes || kRxDescBytes + pad >= kRxBufferBytes) return false;

  const uint32_t firstCap = kRxBufferBytes - kRxDescBytes - pad;
  const uint32_t contCap = kRxBufferBytes - kRxDescBytes;
  uint32_t rem = totalLen;
  uint32_t outOff = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (!vas[i]) return false;
    const uint32_t hdrOff = (i == 0u) ? (kRxDescBytes + pad) : kRxDescBytes;
    const uint32_t cap = (i == 0u) ? firstCap : contCap;
    uint32_t take = 0;
    if (i + 1u < count) {
      if (rem <= cap) return false;  // continuation buffer must be full with bytes remaining
      take = cap;
    } else {
      if (rem == 0u || rem > cap) return false;
      take = rem;
    }
    __builtin_memcpy(dp.errDstReasm + outOff, vas[i] + hdrOff, take);
    outOff += take;
    rem -= take;
  }
  if (rem != 0u || outOff != totalLen) return false;

  DpRxMeta meta;
  extractRxMeta(meta, vas[0], lastVa, first, last, decap, info5, info13);
  meta.fromErrDst = true;
  deliver(kDpRxOther, meta, dp.errDstReasm, totalLen);
  return true;
}
}  // namespace dpdetail

// Recheck hardware ring heads and deferred refill credit before sleeping,
// matching ath12k/pci.c ath12k_pci_ext_grp_napi_poll (work_done < budget).
inline bool dpTrafficPending(const Dp &dp)
{
  if (!dp.programmed) return false;
  return dpdetail::pending(dp.reo) || dpdetail::pending(dp.txComp) || dpdetail::reoExcPending(dp) ||
         dpdetail::errDstPending(dp) || dpdetail::pending(dp.rel3) ||
         (dp.rx && dp.rx->returnCount && httRefillFree(*dp.rx));
}

// Role-aware poll: passes full QCC2072 hardware metadata (`DpRxMeta`) to `deliverEx(kind, meta, frame, length)` and
// TX completions to `onReap(vdevId, peerId, source, reason)`.
template <class DeliverEx, class OnReap>
inline uint32_t dpPollEx(Dp &dp, const ChipIo &io, DeliverEx deliverEx, OnReap onReap, bool allowNonEth = true)
{
  using namespace dpdetail;
  uint32_t seen = 0;
  if (!dp.programmed) return 0;
  // ---- transmit completions
  seen += dpReapTxEx(dp, io, onReap);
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
        ++dp.st.rxLinkDesc;
        continue;
      }
      const uint32_t cookie = cookieOf(e);
      HttRx *rx = dp.rx;
      if (!rx || cookie + 1 >= kRxRefillEntries || addrOf(e) != rx->refillBus[cookie]) {
        ++dp.st.rxBadCookie;
        continue;
      }
      const uint8_t *va = rx->refillVa[cookie];
      if (va)
        deliverBufferEx(dp, va, (msdu & kDpMsduFirst) != 0, (msdu & kDpMsduLast) != 0,
                        (msdu & kDpMsduContinuation) != 0, allowNonEth, deliverEx);
      // Retain completed buffers until all synchronous deliver callbacks finish; flush once at end of poll.
      if (httRefillReturn(*rx, cookie, rx->refillBus[cookie])) ++dp.st.rxRecycled;
    }
    if (moved) publishTail(dp, io, r);
  }
  // ---- the reorder unit's exceptions (REO2SW0): recycle MSDU buffers and return owned link descriptor chains via SW2WBM0
  // (ath12k wifi7/dp_rx.c:117-146, wifi7/hal_rx.c:535-546). If SW2WBM0 lacks free slots for the chain, leave the entry at r.ours.
  {
    CeRing &r = dp.reoExc;
    CeRing &release = dp.linkReturn;
    const uint32_t available = pending(r);
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    uint32_t releaseFree = linkReturnFree(dp);
    const uint32_t releaseStart = release.ours;
    bool moved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t info0 = get32(e + 28);
      const bool isLink = (info0 & kDpReoBufTypeLinkDesc) != 0;
      const uint32_t ownedChain = isLink ? countOwnedLinkChain(dp, e) : 0u;
      if (ownedChain > releaseFree) {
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
      if (!ownedChain) {
        ++dp.st.excLinkForeign;
        continue;
      }
      uint32_t curLo = get32(e + 0), curHi = get32(e + 4);
      for (uint32_t hop = 0; hop < ownedChain; ++hop) {
        const uint32_t index = curHi >> 12;
        const uint8_t *link = dp.linkVa + uint64_t(index) * kDpLinkDescBytes;
        const uint32_t nextLo = get32(link + kDpLinkNextAt + 0);
        const uint32_t nextHi = get32(link + kDpLinkNextAt + 4);
        ++dp.st.excLinks;
        for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
          const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
          if (!addrOf(info)) continue;
          takeBack(info);
        }
        pushLinkReturn(release, curLo, curHi);
        --releaseFree;
        ++dp.st.excLinksReturned;
        curLo = nextLo;
        curHi = nextHi;
      }
    }
    if (release.ours != releaseStart) {
      // Complete DMA reads of dp.linkVa and stores to release.va before releasing ownership via UMAC MMIO
      // (Linux ath12k/hal.c ath12k_hal_srng_access_end).
      mb();
      write(dp, io, release.r2, release.ours * release.words);
    }
    if (moved) publishTail(dp, io, r);
  }
  // ---- RXDMA non-monitor destination ring (HTT_RXDMA_NON_MONITOR_DEST, hal_reo_entrance_ring):
  // Non-AST peer-to-peer AWDL Data frames (enabled via MD/MO RX selection) arrive here as MSDU link descriptor chains
  // (or direct MSDU buffers). Always recycle MSDU buffers and return owned link descriptors via SW2WBM0; when
  // allowNonEth is active and push/error is non-fatal, deliver candidate buffers strictly as kDpRxOther.
  if (dp.rx && dp.rx->errDstOwnedByDp && dp.rx->ring[kHttErrDst].announced) {
    HttRx *rx = dp.rx;
    HttRing &errors = rx->ring[kHttErrDst];
    CeRing &release = dp.linkReturn;
    const uint32_t head = httdetail::slotOf(errors, httdetail::load(errors.head));
    const uint32_t available = (head + errors.entries - errors.ours) % errors.entries;
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    uint32_t releaseFree = linkReturnFree(dp);
    const uint32_t releaseStart = release.ours;
    bool moved = false;
    auto maybeDeliver = [&](const uint8_t *va, uint32_t rxdmaPush, uint32_t rxdmaErr, bool fatalErr, bool isFirst,
                            bool isLast, bool cont) {
      if (fatalErr || !va) return;
      const uint32_t info5 = get16(va + kRxDescInfo5);
      const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
      const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
      const uint32_t decap = (get32(va + kRxDescInfo11) >> kRxDescDecapShift) & kRxDescDecapMask;
      // When MD/MO data filters are enabled for AWDL, WCN7860 RXDMA can route clean hardware-decrypted
      // Ethernet MSDUs for en0 here with push=ROUTING_INSTRUCTION and err=0. Tag them fromErrDst=true so
      // the caller enforces fail-closed AP/DA/FromDS/crypto checks via dpAllowEn0Frame(); keep every
      // non-Ethernet or error-flagged candidate strictly awdlRelOnly (kDpRxOther, never delivered to en0).
      const bool cleanEth = (rxdmaPush == kDpEntrPushRouting && rxdmaErr == 0u && decap == kRxDecapEthernet);
      if (!allowNonEth && !cleanEth) return;
      dp.st.lastErrDstPush = rxdmaPush;
      dp.st.lastErrDstCode = rxdmaErr;
      dp.st.lastErrDstDecap = decap;
      dp.st.lastErrDstInfo13 = get32(va + kRxDescInfo13);
      dp.st.lastErrDstLen = length;
      dp.st.lastErrDstFc = (length >= 2u && kRxDescBytes + pad + 2u <= kRxBufferBytes)
                               ? get16(va + kRxDescBytes + pad)
                               : get16(va + kRxDescMpduFctrl);
      if (deliverBufferEx(dp, va, isFirst, isLast, cont, allowNonEth, deliverEx, !cleanEth, true))
        ++dp.st.errDstDelivered;
    };
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
      const uint32_t ownedChain = countOwnedLinkChain(dp, e);
      if (ownedChain > releaseFree) {
        ++dp.st.excLinkReturnFull;
        break;
      }
      const uint32_t info1 = get32(e + kDpEntrInfo1At);
      const uint32_t rxdmaPush = info1 & kDpEntrRxdmaPushMask;
      const uint32_t rxdmaErr = (info1 >> kDpEntrRxdmaErrShift) & kDpEntrRxdmaErrMask;
      const bool fatalErr = (rxdmaPush > kDpEntrPushRouting) ||
                            (rxdmaPush == kDpEntrPushErrDetected && ((1u << rxdmaErr) & kDpRxdmaFatalErrMask) != 0);
      errors.ours = (errors.ours + 1) % errors.entries;
      moved = true;
      ++seen;
      ++rx->errorsSeen;
      ++dp.st.errDstEntries;
      if (ownedChain) {
        uint32_t curLo = get32(e + 0), curHi = get32(e + 4);
        const uint8_t *contVas[kDpReasmMaxBufs] = {};
        uint32_t contCount = 0;
        bool contFirst = false;
        bool contPoisoned = false;
        for (uint32_t hop = 0; hop < ownedChain; ++hop) {
          const uint32_t index = curHi >> 12;
          const uint8_t *link = dp.linkVa + uint64_t(index) * kDpLinkDescBytes;
          const uint32_t nextLo = get32(link + kDpLinkNextAt + 0);
          const uint32_t nextHi = get32(link + kDpLinkNextAt + 4);
          ++dp.st.errDstLinks;
          for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
            const uint8_t *det = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
            const uint64_t bus = addrOf(det);
            if (!bus) continue;
            const uint32_t cookie = cookieOf(det);
            const uint32_t msduInfo0 = get32(det + kDpLinkMsduInfoAt);
            const bool ours = cookie + 1 < kRxRefillEntries && bus == rx->refillBus[cookie];
            const bool cont = (msduInfo0 & kDpMsduContinuation) != 0;
            if (ours && rx->refillVa[cookie]) {
              const uint8_t *va = rx->refillVa[cookie];
              const uint32_t info5 = get16(va + kRxDescInfo5);
              const bool isFirst = ((info5 & kRxDescFirstMsdu) != 0) || ((msduInfo0 & kDpMsduFirst) != 0);
              const bool isLast = ((info5 & kRxDescLastMsdu) != 0) || ((msduInfo0 & kDpMsduLast) != 0);
              if (cont) {
                if (contCount == 0u) contFirst = isFirst;
                if (!contPoisoned && contCount + 1u < kDpReasmMaxBufs) {
                  contVas[contCount++] = va;
                } else {
                  contPoisoned = true;
                }
              } else if (contCount > 0u || contPoisoned) {
                if (!contPoisoned && allowNonEth && !fatalErr && contCount < kDpReasmMaxBufs) {
                  contVas[contCount++] = va;
                  if (deliverCoalescedEx(dp, contVas, contCount, contFirst, isLast, deliverEx)) {
                    ++dp.st.errDstCoalesced;
                    dp.st.errDstDelivered += contCount;
                  } else {
                    ++dp.st.errDstCoalesceDrop;
                  }
                } else if (allowNonEth) {
                  ++dp.st.errDstCoalesceDrop;
                }
                contCount = 0u;
                contFirst = false;
                contPoisoned = false;
              } else {
                maybeDeliver(va, rxdmaPush, rxdmaErr, fatalErr, isFirst, isLast, false);
              }
            } else if (cont) {
              contPoisoned = true;
            } else if (contCount > 0u || contPoisoned) {
              if (allowNonEth) ++dp.st.errDstCoalesceDrop;
              contCount = 0u;
              contFirst = false;
              contPoisoned = false;
            }
            if (httRefillReturn(*rx, cookie, bus))
              ++dp.st.errDstBufRecycled;
            else
              ++dp.st.excBufOther;
          }
          pushLinkReturn(release, curLo, curHi);
          --releaseFree;
          ++dp.st.excLinksReturned;
          curLo = nextLo;
          curHi = nextHi;
        }
        if ((contCount > 0u || contPoisoned) && allowNonEth) ++dp.st.errDstCoalesceDrop;
      } else {
        const uint64_t bus = addrOf(e);
        const uint32_t cookie = cookieOf(e);
        if (cookie + 1 < kRxRefillEntries && bus == rx->refillBus[cookie]) {
          if (rx->refillVa[cookie]) {
            const uint8_t *va = rx->refillVa[cookie];
            const uint32_t info5 = get16(va + kRxDescInfo5);
            const bool isFirst = (info5 & kRxDescFirstMsdu) != 0;
            const bool isLast = (info5 & kRxDescLastMsdu) != 0;
            maybeDeliver(va, rxdmaPush, rxdmaErr, fatalErr, isFirst, isLast, !isFirst && !isLast);
          }
          if (httRefillReturn(*rx, cookie, bus)) ++dp.st.errDstBufRecycled;
        } else if (bus) {
          ++dp.st.errDstForeign;
        }
      }
    }
    if (release.ours != releaseStart) {
      mb();
      write(dp, io, release.r2, release.ours * release.words);
    }
    if (moved) {
      dmaMb();
      httdetail::store(errors.tail, errors.ours * errors.entryWords);
    }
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
        if (deliverBufferEx(dp, va, (info5 & kRxDescFirstMsdu) != 0, (info5 & kRxDescLastMsdu) != 0, false, allowNonEth,
                            deliverEx))
          ++dp.st.relDelivered;
      } else if (ours && allowNonEth && rec.source == kDpRelSrcRxdma && rec.rxdmaPush <= 1u && rx->refillVa[cookie]) {
        // On a STA-type AWDL VDEV, incoming peer-to-peer AWDL Data frames (Addr2 = peer Mac != BSSID)
        // are released by RXDMA with push_reason 0 (ERR_DETECTED) or 1 (ROUTING_INSTRUCTION), never 2 (RX_FLUSH).
        // Pass only single-buffer, non-corrupt candidates as kDpRxOther so en0 stays isolated.
        const uint8_t *va = rx->refillVa[cookie];
        const uint32_t info5 = get16(va + kRxDescInfo5);
        const bool isFirst = (info5 & kRxDescFirstMsdu) != 0;
        const bool isLast = (info5 & kRxDescLastMsdu) != 0;
        const bool cont = !isFirst && !isLast;
        (void)deliverBufferEx(dp, va, isFirst, isLast, cont, true, deliverEx, true);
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

// One turn: the transmit completions, the received MSDUs (each delivered and its buffer posted again), the release rings'
// buffers posted again, the exception ring passed over. `deliver(kind, frame, length)` gets each frame; the frame lives in the
// receive buffer only until deliver returns. Returns how many entries were seen.
template <class Deliver>
inline uint32_t dpPoll(Dp &dp, const ChipIo &io, Deliver deliver)
{
  return dpPollEx(
      dp, io,
      [&](DpRxKind kind, const DpRxMeta &, const uint8_t *frame, uint32_t length) { deliver(kind, frame, length); },
      [](uint8_t, uint16_t, uint32_t, uint32_t) {}, false);
}

}  // namespace sm8750wifi
