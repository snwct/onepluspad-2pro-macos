/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable SM8750 CDSP FastRPC wire framing and QCOM_SCM_MP_ASSIGN builder.
 * Wire layout follows Linux drivers/misc/fastrpc.c (sm8750 default_soc_data:
 * sid_pos = 32, dma_addr_bits_cdsp = 32). */
#pragma once
#include <stdint.h>
#include <string.h>

namespace sm8750cdsp {

constexpr uint32_t kMessageBytes = 40u;
constexpr uint32_t kMetadataAlign = 128u;       /* FASTRPC_ALIGN */
constexpr uint32_t kPageBytes = 4096u;
constexpr uint32_t kContextBank = 2u;           /* compute-cb@2 reg = <2> */
constexpr uint32_t kMaxArgs = 16u;
constexpr uint32_t kMaxFdList = 16u;
constexpr uint32_t kMaxCrcList = 64u;

/* Protection domain IDs (Linux fastrpc.c ROOT_PD / USER_PD / SENSORS_PD). */
constexpr uint32_t kPdRoot = 0u;
constexpr uint32_t kPdUser = 1u;

/* Fixed FastRPC handles and init remote method IDs. */
constexpr uint32_t kHandleInit = 1u;
constexpr uint32_t kHandleDspUtilities = 2u;
constexpr uint32_t kRmidInitAttach = 0u;
constexpr uint32_t kRmidInitRelease = 1u;
constexpr uint64_t kPdNotifyCtx = 0xabcdabcdull;

inline uint64_t bus(uint64_t iova) { return (uint64_t(kContextBank) << 32) | (iova & 0xffffffffull); }
inline void put32(uint8_t *p, uint32_t value) { memcpy(p, &value, sizeof value); }
inline void put64(uint8_t *p, uint64_t value) { memcpy(p, &value, sizeof value); }
inline uint32_t get32(const uint8_t *p) { uint32_t value; memcpy(&value, p, sizeof value); return value; }
inline uint64_t get64(const uint8_t *p) { uint64_t value; memcpy(&value, p, sizeof value); return value; }

inline uint32_t alignUp(uint32_t value, uint32_t align) { return (value + align - 1u) & ~(align - 1u); }

constexpr uint32_t makeScalars(uint32_t attr, uint32_t method, uint32_t inBufs, uint32_t outBufs,
                               uint32_t inHandles = 0u, uint32_t outHandles = 0u)
{
    return ((attr & 0x7u) << 29) | ((method & 0x1fu) << 24) | ((inBufs & 0xffu) << 16) |
           ((outBufs & 0xffu) << 8) | ((inHandles & 0xfu) << 4) | (outHandles & 0xfu);
}

constexpr uint32_t inBufsOf(uint32_t sc) { return (sc >> 16) & 0xffu; }
constexpr uint32_t outBufsOf(uint32_t sc) { return (sc >> 8) & 0xffu; }
constexpr uint32_t inHandlesOf(uint32_t sc) { return (sc >> 4) & 0xfu; }
constexpr uint32_t outHandlesOf(uint32_t sc) { return sc & 0xfu; }
constexpr uint32_t nBufsOf(uint32_t sc) { return inBufsOf(sc) + outBufsOf(sc); }
constexpr uint32_t nScalarsOf(uint32_t sc) { return nBufsOf(sc) + inHandlesOf(sc) + outHandlesOf(sc); }

constexpr uint64_t makeCtx(uint32_t seq, uint32_t slot, uint32_t pd)
{
    return (uint64_t(seq) << 16) | (uint64_t(slot & 0xffu) << 8) | uint64_t(pd & 0xfu);
}
constexpr uint32_t slotOfCtx(uint64_t ctx) { return uint32_t((ctx >> 8) & 0xffu); }

struct WireArg {
    const uint8_t *inData = nullptr;
    uint32_t length = 0;
    uint32_t dmaIova = 0;
    uint32_t dmaOffset = 0;
    int32_t dmaFd = -1;
    bool isDma = false;
};

/* Computes the exact page-rounded packet buffer size needed for an invoke call. */
inline uint32_t estimatePacketBytes(uint32_t sc, const WireArg *args, uint32_t argCount)
{
    const uint32_t nbufs = nBufsOf(sc);
    const uint32_t nscalars = nScalarsOf(sc);
    if (nscalars != argCount || nscalars > kMaxArgs || (nscalars && !args)) return 0u;
    const uint32_t metalen = 40u * nscalars + 8u * kMaxFdList + 4u * kMaxCrcList + 4u;
    uint32_t cursor = alignUp(metalen, kMetadataAlign);
    for (uint32_t i = 0; i < nbufs; ++i) {
        if (!args[i].isDma && args[i].length) {
            cursor = alignUp(cursor, kMetadataAlign);
            if (args[i].length > (1u << 20) || cursor > (1u << 20) - args[i].length) return 0u;
            cursor += args[i].length;
        }
    }
    return alignUp(cursor, kPageBytes);
}

/* Builds a complete Linux-exact FastRPC metadata+inline-args packet inside
 * [pktBuf, pktBuf + pktCap) mapped at pktIova, and emits the 40-byte GLINK
 * fastrpc_msg. Returns false on overflow or invalid argument count. */
inline bool buildInvoke(uint8_t *pktBuf, uint32_t pktCap, uint32_t pktIova,
                        uint32_t msgClientId, uint32_t tid, uint64_t ctx,
                        uint32_t handle, uint32_t sc,
                        const WireArg *args, uint32_t argCount,
                        uint8_t msgOut[kMessageBytes],
                        uint32_t inlineOffsets[kMaxArgs],
                        uint32_t *msgSizeOut)
{
    const uint32_t inBufs = inBufsOf(sc);
    const uint32_t nbufs = nBufsOf(sc);
    const uint32_t nscalars = nScalarsOf(sc);
    if (!pktBuf || !msgOut || !msgSizeOut || (pktIova & (kPageBytes - 1)) || nscalars != argCount || nscalars > kMaxArgs)
        return false;
    if (nscalars && !args) return false;

    const uint32_t listOff = 16u * nscalars;
    const uint32_t pagesOff = listOff + 8u * nscalars;
    const uint32_t metalen = pagesOff + 16u * nscalars + 8u * kMaxFdList + 4u * kMaxCrcList + 4u;
    uint32_t cursor = alignUp(metalen, kMetadataAlign);
    if (cursor > pktCap) return false;
    memset(pktBuf, 0, cursor);
    if (inlineOffsets) memset(inlineOffsets, 0, sizeof(uint32_t) * kMaxArgs);

    for (uint32_t i = 0; i < nbufs; ++i) {
        put32(pktBuf + listOff + 8u * i + 4u, i);
        const uint32_t len = args[i].length;
        if (!len) continue;
        put32(pktBuf + listOff + 8u * i, 1u);
        if (args[i].isDma) {
            const uint64_t addr = uint64_t(args[i].dmaIova) + args[i].dmaOffset;
            const uint64_t first = addr & ~uint64_t(kPageBytes - 1);
            const uint64_t last = (addr + len - 1u) & ~uint64_t(kPageBytes - 1);
            put64(pktBuf + 16u * i, addr);
            put64(pktBuf + 16u * i + 8u, len);
            put64(pktBuf + pagesOff + 16u * i, bus(first));
            put64(pktBuf + pagesOff + 16u * i + 8u, last - first + kPageBytes);
        } else {
            cursor = alignUp(cursor, kMetadataAlign);
            if (len > pktCap || cursor > pktCap - len) return false;
            if (inlineOffsets) inlineOffsets[i] = cursor;
            if (i < inBufs) {
                if (!args[i].inData) return false;
                memcpy(pktBuf + cursor, args[i].inData, len);
            } else {
                memset(pktBuf + cursor, 0, len);
            }
            const uint64_t addr = uint64_t(pktIova) + cursor;
            const uint64_t first = addr & ~uint64_t(kPageBytes - 1);
            const uint64_t last = (addr + len - 1u) & ~uint64_t(kPageBytes - 1);
            put64(pktBuf + 16u * i, addr);
            put64(pktBuf + 16u * i + 8u, len);
            put64(pktBuf + pagesOff + 16u * i, bus(first));
            put64(pktBuf + pagesOff + 16u * i + 8u, last - first + kPageBytes);
            cursor += len;
        }
    }
    for (uint32_t i = nbufs; i < nscalars; ++i) {
        const uint32_t len = args[i].length;
        put32(pktBuf + listOff + 8u * i, len ? 1u : 0u);
        put32(pktBuf + listOff + 8u * i + 4u, i);
        put32(pktBuf + 16u * i, uint32_t(args[i].dmaFd));
        put32(pktBuf + 16u * i + 4u, args[i].dmaOffset);
        put32(pktBuf + 16u * i + 8u, len);
        put32(pktBuf + 16u * i + 12u, 0u);
        if (args[i].isDma && len) {
            const uint64_t first = uint64_t(args[i].dmaIova) & ~uint64_t(kPageBytes - 1);
            const uint64_t last = (uint64_t(args[i].dmaIova) + len - 1u) & ~uint64_t(kPageBytes - 1);
            put64(pktBuf + pagesOff + 16u * i, bus(first));
            put64(pktBuf + pagesOff + 16u * i + 8u, last - first + kPageBytes);
        }
    }

    const uint32_t msgSize = alignUp(cursor, kPageBytes);
    if (msgSize > pktCap) return false;
    memset(msgOut, 0, kMessageBytes);
    put32(msgOut + 0u, msgClientId);
    put32(msgOut + 4u, tid);
    put64(msgOut + 8u, ctx);
    put32(msgOut + 16u, handle);
    put32(msgOut + 20u, sc);
    put64(msgOut + 24u, bus(pktIova));
    put64(msgOut + 32u, msgSize);
    *msgSizeOut = msgSize;
    return true;
}

inline bool response(const uint8_t *message, uint32_t length, uint64_t *context, int32_t *retval)
{
    if (!message || length < 12u || !context || !retval) return false;
    *context = get64(message);
    *retval = static_cast<int32_t>(get32(message + 8u));
    return true;
}

/* QCOM_SCM_MP_ASSIGN shared memory page builder (global_sync_mem -> HLOS + CDSP). */
constexpr uint32_t kVmidHlos = 3u;
constexpr uint32_t kVmidCdsp = 0x1eu;
constexpr uint32_t kPermRw = 6u;
constexpr uint32_t kMpAssignArginfo = 0x1117u; /* QCOM_SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) */
constexpr uint32_t kAssignSrcOffset = 0x00u;
constexpr uint32_t kAssignMemOffset = 0x40u;
constexpr uint32_t kAssignDestOffset = 0x80u;
constexpr uint32_t kAssignExtOffset = 0x100u;
constexpr uint32_t kAssignMemBytes = 16u;
constexpr uint32_t kAssignSrcBytes = 4u;
constexpr uint32_t kAssignDestBytes = 48u;

inline void buildAssignMemSharedPage(uint8_t *page, uint64_t pagePhysical, uint64_t regionBase, uint64_t regionBytes,
                                     uint32_t remoteVmid, uint64_t regArgs[4])
{
    memset(page, 0, kPageBytes);
    put32(page + kAssignSrcOffset, kVmidHlos);
    put64(page + kAssignMemOffset, regionBase);
    put64(page + kAssignMemOffset + 8u, regionBytes);
    put32(page + kAssignDestOffset, kVmidHlos);
    put32(page + kAssignDestOffset + 4u, kPermRw);
    put32(page + kAssignDestOffset + 24u, remoteVmid);
    put32(page + kAssignDestOffset + 28u, kPermRw);
    put64(page + kAssignExtOffset, kAssignSrcBytes);
    put64(page + kAssignExtOffset + 8u, pagePhysical + kAssignDestOffset);
    put64(page + kAssignExtOffset + 16u, kAssignDestBytes);
    put64(page + kAssignExtOffset + 24u, 0u);
    regArgs[0] = pagePhysical + kAssignMemOffset;
    regArgs[1] = kAssignMemBytes;
    regArgs[2] = pagePhysical + kAssignSrcOffset;
    regArgs[3] = pagePhysical + kAssignExtOffset;
}

}  // namespace sm8750cdsp
