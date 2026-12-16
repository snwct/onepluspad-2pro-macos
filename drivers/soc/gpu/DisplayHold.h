// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

enum : uint32_t {
  kDisplayHoldMaxRings = 4,
  kDisplayHoldCapacityPerClient = 32,
  kDisplayHoldMaxSlots = 64,
  kDisplayHoldMaxProcesses = 64,
  kDisplayHoldEndedHistory = 64,
  kDisplayHoldOpTakeOrEnd = 0,
  kDisplayHoldOpAbandon = 1,
  kDisplayHoldOpNoteSync = 2,
};

struct NativeAdrenoAbiDisplayHold {
  uint64_t ticket;
  uint32_t op;
  uint32_t reserved;
};
static_assert(sizeof(NativeAdrenoAbiDisplayHold) == 16, "display hold wire input");

struct NativeAdrenoAbiDisplayHoldReply {
  uint64_t ticket;
};
static_assert(sizeof(NativeAdrenoAbiDisplayHoldReply) == 8, "display hold wire reply");

struct DisplayHoldFence {
  uint32_t ring;
  uint64_t seqno;
};

struct DisplayHoldSnapshot {
  uint64_t watermark;
  uint32_t activeCount;
  uint32_t fenceCount;
  DisplayHoldFence fences[kDisplayHoldMaxRings];
};

struct DisplayHoldWaitResult {
  uint64_t watermark;
  uint32_t fenceCount;
  DisplayHoldFence fences[kDisplayHoldMaxRings];
  bool timedOut;
};

inline bool displayHoldUidEligible(uint32_t uid)
{
  return uid == 0 || uid == 88;
}

inline bool displayHoldFenceNewer(uint64_t a, uint64_t b)
{
  if (a <= 0xffffffffull && b <= 0xffffffffull)
    return static_cast<int32_t>(static_cast<uint32_t>(a) - static_cast<uint32_t>(b)) > 0;
  return static_cast<int64_t>(a - b) > 0;
}

struct DisplayHoldTracker {
  struct Slot {
    uint64_t ticket;
    const void *owner;
    int32_t pid;
  };
  struct ProcEntry {
    int32_t pid;
    uint64_t lastTouch;
    uint64_t ringSeqno[kDisplayHoldMaxRings];
    bool hasRing[kDisplayHoldMaxRings];
  };
  struct EndedEntry {
    uint64_t ticket;
    uint32_t fenceCount;
    DisplayHoldFence fences[kDisplayHoldMaxRings];
  };

  uint64_t nextTicket = 1;
  uint64_t touchSeq = 0;
  Slot slots[kDisplayHoldMaxSlots]{};
  uint32_t slotCount = 0;
  uint32_t activeSlotsAtomic = 0;
  ProcEntry procs[kDisplayHoldMaxProcesses]{};
  uint32_t procCount = 0;
  EndedEntry ended[kDisplayHoldEndedHistory]{};
  uint32_t endedCursor = 0;

  bool hasActiveHolds() const
  {
    return __atomic_load_n(&activeSlotsAtomic, __ATOMIC_ACQUIRE) != 0;
  }

  void noteSubmit(int32_t pid, uint32_t ring, uint64_t seqno)
  {
    if (!seqno || ring >= kDisplayHoldMaxRings) return;
    ProcEntry *entry = findOrCreateProc(pid);
    if (!entry->hasRing[ring] || displayHoldFenceNewer(seqno, entry->ringSeqno[ring])) {
      entry->ringSeqno[ring] = seqno;
      entry->hasRing[ring] = true;
    }
    entry->lastTouch = ++touchSeq;
  }

  uint64_t take(const void *owner, int32_t pid)
  {
    if (!owner || slotCount >= kDisplayHoldMaxSlots) return 0;
    uint32_t owned = 0;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].owner == owner) ++owned;
    if (owned >= kDisplayHoldCapacityPerClient) return 0;
    uint64_t ticket = nextTicket++;
    if (!ticket) ticket = nextTicket++;
    slots[slotCount++] = Slot{ticket, owner, pid};
    __atomic_store_n(&activeSlotsAtomic, slotCount, __ATOMIC_RELEASE);
    return ticket;
  }

  bool end(const void *owner, int32_t pid, uint64_t ticket, uint64_t *firstSeqnoOut = nullptr)
  {
    if (!ticket || !removeSlot(owner, ticket)) return false;
    EndedEntry rec{};
    rec.ticket = ticket;
    if (const ProcEntry *p = findProc(pid)) {
      for (uint32_t r = 0; r < kDisplayHoldMaxRings; ++r) {
        if (p->hasRing[r] && p->ringSeqno[r]) {
          rec.fences[rec.fenceCount++] = DisplayHoldFence{r, p->ringSeqno[r]};
        }
      }
    }
    if (firstSeqnoOut) *firstSeqnoOut = rec.fenceCount ? rec.fences[0].seqno : 0;
    if (rec.fenceCount) {
      ended[endedCursor] = rec;
      endedCursor = (endedCursor + 1) % kDisplayHoldEndedHistory;
    }
    return true;
  }

  bool abandon(const void *owner, uint64_t ticket)
  {
    return ticket && removeSlot(owner, ticket);
  }

  uint32_t releaseOwner(const void *owner)
  {
    if (!owner) return 0;
    uint32_t removed = 0;
    uint32_t i = 0;
    while (i < slotCount) {
      if (slots[i].owner == owner) {
        slots[i] = slots[--slotCount];
        slots[slotCount] = Slot{};
        ++removed;
      } else {
        ++i;
      }
    }
    if (removed) __atomic_store_n(&activeSlotsAtomic, slotCount, __ATOMIC_RELEASE);
    return removed;
  }

  bool drained(uint64_t targetWatermark) const
  {
    if (!targetWatermark) return true;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].ticket <= targetWatermark) return false;
    return true;
  }

  void collectFences(uint64_t targetWatermark, DisplayHoldFence *out, uint32_t *outCount) const
  {
    *outCount = 0;
    if (!targetWatermark) return;
    bool has[kDisplayHoldMaxRings]{};
    uint64_t maxSeq[kDisplayHoldMaxRings]{};
    for (uint32_t i = 0; i < kDisplayHoldEndedHistory; ++i) {
      const EndedEntry &e = ended[i];
      if (!e.ticket || e.ticket > targetWatermark) continue;
      for (uint32_t j = 0; j < e.fenceCount; ++j) {
        const uint32_t r = e.fences[j].ring;
        const uint64_t s = e.fences[j].seqno;
        if (r >= kDisplayHoldMaxRings || !s) continue;
        if (!has[r] || displayHoldFenceNewer(s, maxSeq[r])) {
          has[r] = true;
          maxSeq[r] = s;
        }
      }
    }
    for (uint32_t r = 0; r < kDisplayHoldMaxRings; ++r) {
      if (has[r]) out[(*outCount)++] = DisplayHoldFence{r, maxSeq[r]};
    }
  }

  DisplayHoldSnapshot snapshot() const
  {
    DisplayHoldSnapshot s{};
    uint64_t wm = 0;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].ticket > wm) wm = slots[i].ticket;
    s.watermark = wm;
    s.activeCount = slotCount;
    if (wm) collectFences(wm, s.fences, &s.fenceCount);
    return s;
  }

private:
  bool removeSlot(const void *owner, uint64_t ticket)
  {
    for (uint32_t i = 0; i < slotCount; ++i) {
      if (slots[i].ticket == ticket && (!owner || slots[i].owner == owner)) {
        slots[i] = slots[--slotCount];
        slots[slotCount] = Slot{};
        __atomic_store_n(&activeSlotsAtomic, slotCount, __ATOMIC_RELEASE);
        return true;
      }
    }
    return false;
  }

  const ProcEntry *findProc(int32_t pid) const
  {
    for (uint32_t i = 0; i < procCount; ++i)
      if (procs[i].pid == pid) return &procs[i];
    return nullptr;
  }

  ProcEntry *findOrCreateProc(int32_t pid)
  {
    for (uint32_t i = 0; i < procCount; ++i)
      if (procs[i].pid == pid) return &procs[i];
    if (procCount < kDisplayHoldMaxProcesses) {
      procs[procCount] = ProcEntry{};
      procs[procCount].pid = pid;
      return &procs[procCount++];
    }
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < procCount; ++i)
      if (procs[i].lastTouch < procs[oldest].lastTouch) oldest = i;
    procs[oldest] = ProcEntry{};
    procs[oldest].pid = pid;
    return &procs[oldest];
  }
};
