/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable per-call FastRPC invoke buffer and context lifetime table (modeled on Linux
 * drivers/misc/fastrpc.c fastrpc_invoke_ctx). Every invoke owns its own SMMU-mapped packet
 * buffer and pins its referenced DMA buffer IDs. If an invoke times out, its slot transitions
 * to Orphaned rather than freeing or reusing its buffer; the buffer and DMA pins are reclaimed
 * only when the matching late response arrives or after TZ PAS shutdown confirms CDSP stopped. */
#pragma once
#include <stdint.h>
#include <string.h>
#include "Sm8750CdspWire.h"

namespace sm8750cdsp {
namespace invoke {

constexpr uint32_t kMaxSlots = 16u;

// A failed invalidation leaves both packet/data and detached page tables
// reachable by the device. Its owner stops admitting mappings until PAS stop.
template <class Descriptor, uint32_t Capacity> struct Retired {
    Descriptor *items[Capacity]{};
    uint32_t count = 0;

    void hold(Descriptor *data, Descriptor *const *tables, uint32_t n) {
        if (count >= Capacity || n >= Capacity - count) __builtin_trap();
        items[count++] = data;
        for (uint32_t i = 0; i < n; ++i) items[count++] = tables[i];
    }

    template <class Release> void afterStop(Release release) {
        while (count) {
            release(items[--count]);
            items[count] = nullptr;
        }
    }
};

enum class SlotState : uint8_t {
    Free = 0,
    InFlight = 1,
    Completed = 2,
    Orphaned = 3,
};

struct Resources {
    void *pktDesc = nullptr;
    uint8_t *pktVa = nullptr;
    uint32_t pktFirstPage = 0u;
    uint32_t pktPageCount = 0u;
    uint32_t pktBytes = 0u;
    uint32_t sessionId = 0u;
    uint32_t pinnedCount = 0u;
    uint32_t pinnedDmaIds[kMaxArgs]{};
};

struct Slot {
    SlotState state = SlotState::Free;
    uint64_t ctx = 0u;
    uint32_t generation = 0u;
    int32_t retval = -1;
    Resources res{};
};

enum class ResponseOutcome : uint8_t {
    Ignored = 0,
    WokeCaller = 1,
    ReclaimOrphan = 2,
};

struct Table {
    Slot slots[kMaxSlots]{};
    uint32_t seq = 0u;
    uint32_t inflight = 0u;
    uint32_t orphaned = 0u;
    uint32_t lateResponses = 0u;

    /* Allocates a Free slot and assigns a unique (seq, slot+1, pd) context ID. */
    bool allocate(uint32_t generation, uint32_t pd, const Resources &res, uint32_t *slotOut, uint64_t *ctxOut) {
        if (!slotOut || !ctxOut) return false;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (slots[i].state == SlotState::Free) {
                if (!++seq) seq = 1u;
                const uint64_t ctx = makeCtx(seq, i + 1u, pd);
                slots[i] = {};
                slots[i].state = SlotState::InFlight;
                slots[i].ctx = ctx;
                slots[i].generation = generation;
                slots[i].retval = -1;
                slots[i].res = res;
                ++inflight;
                *slotOut = i;
                *ctxOut = ctx;
                return true;
            }
        }
        return false;
    }

    /* Processes a DSP response. Only matches exact (slot, ctx, generation). */
    ResponseOutcome onResponse(uint64_t ctx, uint32_t activeGeneration, int32_t retval, Resources *reclaimOut) {
        const uint32_t encoded = slotOfCtx(ctx);
        if (!encoded || encoded > kMaxSlots) return ResponseOutcome::Ignored;
        Slot &s = slots[encoded - 1u];
        if (s.ctx != ctx || s.generation != activeGeneration) return ResponseOutcome::Ignored;
        if (s.state == SlotState::InFlight) {
            s.retval = retval;
            s.state = SlotState::Completed;
            return ResponseOutcome::WokeCaller;
        }
        if (s.state == SlotState::Orphaned) {
            if (reclaimOut) *reclaimOut = s.res;
            s = {};
            if (orphaned) --orphaned;
            ++lateResponses;
            return ResponseOutcome::ReclaimOrphan;
        }
        return ResponseOutcome::Ignored;
    }

    /* Called by the caller when waiting finishes, times out, or is aborted by shutdown/fatal.
     * Verifies expectedGeneration so a slot already drained by CDSP stop is never double-freed.
     * Returns true iff caller now owns reclaimOut (either Completed or aborted with dspStopped).
     * Returns false when transitioned to Orphaned (or already reclaimed on stop). */
    bool finishOrOrphan(uint32_t slotIndex, uint32_t expectedGeneration, bool dspStopped,
                        int32_t *retvalOut, bool *completedOut, Resources *reclaimOut) {
        if (completedOut) *completedOut = false;
        if (slotIndex >= kMaxSlots) return false;
        Slot &s = slots[slotIndex];
        if (s.state == SlotState::Free || s.generation != expectedGeneration) return false;
        if (s.state == SlotState::Completed) {
            if (retvalOut) *retvalOut = s.retval;
            if (completedOut) *completedOut = true;
            if (reclaimOut) *reclaimOut = s.res;
            s = {};
            if (inflight) --inflight;
            return true;
        }
        if (s.state == SlotState::InFlight) {
            if (inflight) --inflight;
            if (dspStopped) {
                if (reclaimOut) *reclaimOut = s.res;
                s = {};
                return true;
            }
            s.state = SlotState::Orphaned;
            ++orphaned;
            return false;
        }
        return false;
    }

    /* Called ONLY after send itself failed before the DSP ever saw the message. */
    bool abortUnsent(uint32_t slotIndex, uint32_t expectedGeneration, Resources *reclaimOut) {
        if (slotIndex >= kMaxSlots) return false;
        Slot &s = slots[slotIndex];
        if (s.state != SlotState::InFlight || s.generation != expectedGeneration) return false;
        if (reclaimOut) *reclaimOut = s.res;
        s = {};
        if (inflight) --inflight;
        return true;
    }

    /* Called ONLY after TZ PAS shutdown confirms the CDSP is completely stopped.
     * Reclaims every Orphaned or remaining InFlight/Completed slot so no buffer leaks. */
    uint32_t drainAllOnStop(Resources out[kMaxSlots]) {
        uint32_t count = 0u;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (slots[i].state != SlotState::Free) {
                if (out) out[count] = slots[i].res;
                ++count;
                slots[i] = {};
            }
        }
        inflight = 0u;
        orphaned = 0u;
        return count;
    }

    bool isCompleted(uint32_t slotIndex, uint32_t expectedGeneration, int32_t *retvalOut = nullptr) const {
        if (slotIndex >= kMaxSlots || slots[slotIndex].generation != expectedGeneration ||
            slots[slotIndex].state != SlotState::Completed)
            return false;
        if (retvalOut) *retvalOut = slots[slotIndex].retval;
        return true;
    }
};

}  // namespace invoke
}  // namespace sm8750cdsp
