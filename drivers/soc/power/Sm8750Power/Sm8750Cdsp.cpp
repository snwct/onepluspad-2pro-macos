// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 CDSP on-demand lifecycle, GLINK transport, APPS SMMU stage-1 DMA engine,
// per-call invoke buffers, sleep/wake handling, and crash recovery.
// Hardware facts follow linux-sm8750's sm8750.dtsi, drivers/remoteproc/qcom_q6v5_pas.c,
// drivers/remoteproc/qcom_q6v5.c, drivers/soc/qcom/smp2p.c, drivers/rpmsg/qcom_glink_smem.c,
// drivers/interconnect/qcom/sm8750.c, and drivers/misc/fastrpc.c.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <string.h>
#include <stdarg.h>
#include <LogLine.h>
#include <SmmuStage1Window.h>
#include <Sm8750SmmuLock.h>
#include "Sm8750Cdsp.h"
#include "Sm8750CdspWire.h"
#include "Sm8750CdspInvoke.h"
#include "Sm8750Adsp.h"
#include "Sm8750DspMemory.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include <CmdDbCopy.h>
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#define SM8750_SCM_LOCK_KERNEL 1
#include "Sm8750ScmLock.h"
#include <Sm8750RpmhVote.h>

extern "C" {
boolean_t pmap_valid_address(uint64_t addr);
kern_return_t sm8750_rpmh_proxy_arc(uint32_t voter, uint32_t addr, uint32_t level);
}

namespace {
// Hardware facts from linux-sm8750 (sm8750.dtsi, qcom-ipcc.h, qcom_q6v5_pas.c):
// - SMEM 0x81d00000 + 0x200000 with TCSR hwlock 3 (0x1f40000 + 3 * 0x1000 = 0x1f43000)
// - smp2p-cdsp: SMEM items 94 (in), 432 (out), remote_pid 5, IPCC_CLIENT_CDSP = 6
// - remoteproc@32300000: PAS 18 (cdsp.mdt), DTB PAS 0x25 (cdsp_dtb.mdt), crash SMEM 601
// - memory-region: cdsp@9d200000 (25 MiB, exclusive), q6-cdsp-dtb@9eb00000 (512 KiB), global-sync@82600000 (1 MiB)
// - interconnects: nsp_noc MASTER_CDSP_PROC -> mc_virt SLAVE_EBI1 (BCM CO0 enable_mask BIT(0))
// - proxy power domains: cx.lvl, mxc.lvl, nsp.lvl; AOSS QMP load_state "cdsp"
// - compute-cb@2: reg = <2>, dma-coherent, iommus = <0x1962 0>, <0x0c02 0x20>, <0x0c42 0>, <0x19c2 0>
constexpr uint64_t kSmem = 0x81d00000ull, kSmemSize = 0x200000ull;
constexpr uint64_t kMutex = 0x1f43000ull, kIpcc = 0x406000ull, kAoss = 0xc300000ull;
constexpr uint64_t kCdspBase = SM8750_CDSP_CARVEOUT_BASE, kCdspSize = SM8750_CDSP_CARVEOUT_BYTES;
constexpr uint64_t kDtbBase = 0x9eb00000ull, kDtbSize = 0x80000ull;
constexpr uint64_t kGlobalSyncBase = 0x82600000ull, kGlobalSyncSize = 0x100000ull;
constexpr uint32_t kPasCdsp = 18u, kPasDtb = 0x25u, kRemotePid = 5u;
constexpr uint16_t kItemIn = 94u, kItemOut = 432u, kItemCrash = 601u;
constexpr uint16_t kGlinkDesc = 478u, kGlinkTx = 479u, kGlinkRx = 480u;
constexpr uint32_t kGlinkFifo = 0x4000u;
constexpr uint32_t kIpccSend = 0x0cu, kIpccRecvEnable = 0x14u, kIpccRecvDisable = 0x18u;
constexpr uint32_t kClientCdsp = 6u, kSignalGlink = 0u, kSignalSmp2p = 2u;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2, kStopAck = 1u << 3;
constexpr uint32_t kEvGlink = 1u, kEvSmp2p = 2u, kEvSend = 4u, kEvStop = 8u;
constexpr uint32_t kQueue = 16u, kMessage = 4096u;
constexpr uint32_t kSmmu = 0x15000000u, kSmmuBytes = 0x100000u;
constexpr uint32_t kBcmCo0On = 0x60000001u, kBcmCo0Off = 0x40000000u;

constexpr uint16_t kCdspStreams[] = {0x1962u, 0x0c02u, 0x0c22u, 0x0c42u, 0x19c2u};
constexpr unsigned kCdspStreamCount = sizeof(kCdspStreams) / sizeof(kCdspStreams[0]);
constexpr sm8750smmu::stage1::DynamicWindowConfig kCdspWindow{0x40000000u, 128u};   // 256 MiB on-demand L3 IOVA window
static_assert(kCdspWindow.valid() && kCdspWindow.totalPages() == 65536u, "CDSP stage-1 window geometry");

constexpr uint32_t kMaxDmaBufs = 64u;
constexpr uint32_t kMaxDmaAllocBytes = 64u << 20;
constexpr uint32_t kMaxFreedL3Batch = 40u;   // a 64 MiB buffer spans at most 33 2-MiB L3 tables
constexpr uint32_t kMaxInvokePktBytes = 64u << 10;
// Top 2 MiB (one L3 table, 512 pages) of the 256 MiB window is reserved exclusively for
// FastRPC invoke packet buffers so they never share IOVAs with user DMA buffers (preventing
// stale Hexagon L2 lines on IOVA reuse) and enabling O(1) persistent 4 KiB packet caching.
constexpr uint32_t kPktPoolStartPage = kCdspWindow.totalPages() - sm8750smmu::stage1::kL3Entries;
constexpr uint32_t kMaxSessions = 8u;
// Linux drivers/misc/fastrpc.c fastrpc_internal_invoke wait timeout (10 * HZ).
constexpr uint64_t kInvokeTimeoutNs = 10000000000ull;
// Bound the best-effort stop request to the same half second as session release during sleep.
// Linux waits 5 s. Only PAS shutdown, never this timeout, permits reclaiming DMA.
constexpr uint32_t kStopAckMs = 500u;
// Linux drivers/remoteproc/qcom_q6v5_pas.c ready SMP2P and GLINK channel bring-up wait (5 s).
constexpr uint32_t kBringUpMs = 5000u;
// Share the one-second synchronous PM budget (Sm8750PowerContract.h) between session release and stop-ack.
constexpr uint64_t kSuspendReleaseNs = 500000000ull;

constexpr uint32_t ipccId(uint32_t client, uint32_t signal) { return (client << 16) | signal; }

struct Message { uint32_t length; uint8_t data[kMessage]; };
struct Window { IOMemoryMap *map = nullptr; volatile uint8_t *va = nullptr; };

// Static hardware mappings (initialized lazily on first on-demand start).
Window gSmemW, gMutexW, gIpccW, gAossW;
IOMemoryMap *gSmmuMap;
uintptr_t gSmmuVa;

// Locks (strict acquisition order: gLifeLock -> gSessionLock -> gDmaLock -> gInvokeLock -> gTxLock -> Sm8750AppsSmmuGuard).
volatile uint32_t gLocksInit;
IOLock *gLifeLock;
IOLock *gSessionLock;
IOLock *gDmaLock;
IOLock *gInvokeLock;
IOLock *gTxLock;
IOLock *gScmLock;
IOLock *gPowerLock;
thread_call_t gCrashCall;

// Lifecycle state protected by gLifeLock (counters also readable atomically for status).
bool gHardwareMapped;
bool gStopFailed;  // Protected by gLifeLock. Unconfirmed PAS shutdown must retain DMA until reboot.
bool gPartReady;
bool gSmp2pReady;
bool gGlobalSyncAssigned;
bool gSuspended;
volatile uint32_t gRunning;
volatile uint32_t gFaulted;
volatile uint32_t gGeneration;
volatile uint32_t gActiveClients;
volatile uint32_t gStartCount;
volatile uint32_t gStopCount;
volatile int32_t gStage, gError;
volatile uint32_t gReadyMs, gCdspKib, gFatalCount;
uint64_t gCdspSpan;
char gText[96] = "off (on-demand idle)";

// Active run state (valid while gRunning or inside bringUpLocked/shutdownHardwareLocked).
sm8750smmu::stage1::Plan gSmmuPlan;
bool gSmmuReady;
IOBufferMemoryDescriptor *gPtBuf;
uint64_t *gPtVa;
uint64_t gPtPa;
struct L3TableSlot {
    IOBufferMemoryDescriptor *desc = nullptr;
    uint64_t *va = nullptr;
    uint64_t pa = 0;
    uint32_t mappedPages = 0;
};
L3TableSlot gL3Tables[kCdspWindow.l3Tables];
sm8750smmu::stage1::IovaPool<kCdspWindow.totalPages()> gIovaPool;

struct DmaBuf {
    bool inUse = false;
    bool deferredFree = false;
    uint32_t id = 0;
    uint32_t sessionId = 0;
    uint32_t generation = 0;
    uint32_t firstPage = 0;
    uint32_t pageCount = 0;
    uint32_t bytes = 0;
    uint32_t busy = 0;
    IOBufferMemoryDescriptor *desc = nullptr;
    uint8_t *va = nullptr;
};
DmaBuf gDmaBufs[kMaxDmaBufs];
uint32_t gNextDmaId;
uint32_t gDmaCount;
uint32_t gDmaCursor;

struct CachedPkt {
    IOBufferMemoryDescriptor *desc = nullptr;
    uint8_t *va = nullptr;
    uint32_t firstPage = 0;
};
CachedPkt gPktCache[sm8750cdsp::invoke::kMaxSlots];
uint32_t gPktCacheCount;
// Under gDmaLock, the first failed invalidation blocks further mappings until stop.
// Thus we can retire at most one descriptor per L3, data slot and packet page.
sm8750cdsp::invoke::Retired<IOBufferMemoryDescriptor,
    kCdspWindow.l3Tables + kMaxDmaBufs + sm8750smmu::stage1::kL3Entries> gRetired;

struct Session {
    bool inUse = false;
    bool attached = false;
    bool stale = false;
    bool releasing = false;
    uint32_t id = 0;
    uint32_t clientId = 0;
    uint32_t pd = 0;
    uint32_t generation = 0;
};
Session gSessions[kMaxSessions];
uint32_t gNextSessionId;
uint32_t gSessionCount;

sm8750cdsp::invoke::Table gInvokeTable;
uint32_t gInvokeEvent; // gInvokeLock
uint32_t gCallers; // gInvokeLock, includes packet construction and caller-side reclamation

struct LifeGuard {
    LifeGuard() { IOLockLock(gLifeLock); }
    ~LifeGuard() { IOLockUnlock(gLifeLock); }
};

// Count callers even before they own a slot. Shutdown closes admission, wakes
// waiters and lets every caller leave before detaching any page tables.
struct InvokeGuard {
    bool admitted;
    InvokeGuard() {
        IOLockLock(gInvokeLock);
        admitted = __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE);
        if (admitted) ++gCallers;
        IOLockUnlock(gInvokeLock);
    }
    ~InvokeGuard() {
        if (!admitted) return;
        IOLockLock(gInvokeLock);
        if (!--gCallers) IOLockWakeup(gInvokeLock, &gCallers, false);
        IOLockUnlock(gInvokeLock);
    }
};
// Only the worker dereferences the GLINK channel. Publish scalar status to other threads.
uint32_t gChannelOnline, gLinkVersion, gRxCount, gTxCount;
bool linkUp() { return __atomic_load_n(&gChannelOnline, __ATOMIC_ACQUIRE) != 0u; }

QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
QcomGlink gGlink;
QcomQmp gQmp;
QcomGlinkChannel *gChannel;
uint8_t *gIntentStorage;
Message gTxRing[kQueue];
Message gWorkerTx;
sm8750cdsp::invoke::Resources gDrainedScratch[sm8750cdsp::invoke::kMaxSlots];
uint32_t gTxHead, gTxTail;
bool gGlinkStarted, gHandedOver, gSawRestart;
bool gCo0Voted, gArcsVoted, gQmpOn;
uint32_t gCo0Addr, gArcAddrs[3];
int gStopEntry = -1;
volatile uint32_t gPending, gSlave;
volatile uint32_t gWorkerStop, gWorkerExited;

SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagCdsp, "Sm8750Cdsp");
Sm8750Scm gScm;

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) { va_list ap; va_start(ap, fmt); erhai_log::vlogf("Sm8750Cdsp: ", fmt, ap); va_end(ap); }
void wr(const Window &w, uint64_t at, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory"); }
uint32_t rd(const Window &w, uint64_t at) { return *reinterpret_cast<volatile uint32_t *>(w.va + at); }
uint32_t smmuRead(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off); }
void smmuWrite(uint32_t off, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off) = value; __asm__ volatile("dsb sy" ::: "memory"); }

void cleanToPoc(const void *start, size_t length) {
    if (!start || !length) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    if (w.va) return true;
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void wakeWorker(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup_prim((event_t)(uintptr_t)&gPending, FALSE, THREAD_AWAKENED);
}
void wakeInvokeWaiters() {
    IOLockLock(gInvokeLock);
    ++gInvokeEvent;
    IOLockWakeup(gInvokeLock, &gInvokeEvent, false);
    IOLockUnlock(gInvokeLock);
}

void shutdownHardwareLocked(const char *reason, bool skipStopAck);

void crashTeardownCallback(void *, void *) {
    if (!gLifeLock) return;
    IOLockLock(gLifeLock);
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) && __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE))
        shutdownHardwareLocked("fatal", true);
    IOLockUnlock(gLifeLock);
}

bool ensureLocks() {
    if (__atomic_load_n(&gLocksInit, __ATOMIC_ACQUIRE) == 2u) return true;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gLocksInit, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        gLifeLock = IOLockAlloc();
        gSessionLock = IOLockAlloc();
        gDmaLock = IOLockAlloc();
        gInvokeLock = IOLockAlloc();
        gTxLock = IOLockAlloc();
        gScmLock = IOLockAlloc();
        gPowerLock = IOLockAlloc();
        gCrashCall = thread_call_allocate(crashTeardownCallback, nullptr);
        const bool ok = gLifeLock && gSessionLock && gDmaLock && gInvokeLock && gTxLock && gScmLock && gPowerLock && gCrashCall;
        if (!ok) {
            if (gCrashCall) { thread_call_free(gCrashCall); gCrashCall = nullptr; }
            IOLock **locks[] = {&gLifeLock, &gSessionLock, &gDmaLock, &gInvokeLock, &gTxLock, &gScmLock, &gPowerLock};
            for (auto lock : locks) {
                if (*lock) IOLockFree(*lock);
                *lock = nullptr;
            }
        }
        __atomic_store_n(&gLocksInit, ok ? 2u : 0u, __ATOMIC_RELEASE);
        thread_wakeup_prim((event_t)(uintptr_t)&gLocksInit, FALSE, THREAD_AWAKENED);
        return ok;
    }
    // Pair the first opener's publication with a recheck after arming the wait.
    while (__atomic_load_n(&gLocksInit, __ATOMIC_ACQUIRE) == 1u) {
        assert_wait((event_t)(uintptr_t)&gLocksInit, THREAD_UNINT);
        if (__atomic_load_n(&gLocksInit, __ATOMIC_ACQUIRE) == 1u) thread_block(THREAD_CONTINUE_NULL);
        else clear_wait(current_thread(), THREAD_AWAKENED);
    }
    return __atomic_load_n(&gLocksInit, __ATOMIC_ACQUIRE) == 2u;
}

void freeDescriptorList(IOBufferMemoryDescriptor *const *list, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (list[i]) {
            list[i]->complete();
            list[i]->release();
        }
    }
}

void unmapDynamicRangeLocked(uint32_t firstPage, uint32_t pageCount,
                             IOBufferMemoryDescriptor **freedL3Out, uint32_t *freedL3Count, uint32_t freedL3Cap) {
    using namespace sm8750smmu::stage1;
    if (!gPtVa || !pageCount || firstPage >= kCdspWindow.totalPages()) return;
    if (pageCount > kCdspWindow.totalPages() - firstPage) pageCount = kCdspWindow.totalPages() - firstPage;
    const uint32_t l2Base = (kCdspWindow.iovaBase >> 21) & 511u;
    uint32_t p = firstPage;
    const uint32_t end = firstPage + pageCount;
    bool l2Dirty = false;
    uint32_t l2DirtyFirst = kCdspWindow.l3Tables, l2DirtyLast = 0u;
    while (p < end) {
        const uint32_t t = p / kL3Entries;
        const uint32_t startIdx = p % kL3Entries;
        const uint32_t chunkEnd = (t + 1u) * kL3Entries < end ? (t + 1u) * kL3Entries : end;
        const uint32_t n = chunkEnd - p;
        L3TableSlot &slot = gL3Tables[t];
        if (slot.va) {
            for (uint32_t j = 0; j < n; ++j) {
                if (slot.va[startIdx + j] != 0ull) {
                    unmapDynamicPage(slot.va, startIdx + j);
                    if (slot.mappedPages) --slot.mappedPages;
                }
            }
            cleanToPoc(slot.va + startIdx, size_t(n) * sizeof(uint64_t));
            if (slot.mappedPages == 0u && freedL3Out && freedL3Count && *freedL3Count < freedL3Cap) {
                clearDynamicL3(kCdspWindow, gPtVa, t);
                l2Dirty = true;
                if (t < l2DirtyFirst) l2DirtyFirst = t;
                if (t > l2DirtyLast) l2DirtyLast = t;
                freedL3Out[(*freedL3Count)++] = slot.desc;
                slot = {};
            }
        }
        p = chunkEnd;
    }
    if (l2Dirty)
        cleanToPoc(gPtVa + 512u + l2Base + l2DirtyFirst, size_t(l2DirtyLast - l2DirtyFirst + 1u) * sizeof(uint64_t));
}

bool mapDescriptorToL3Locked(IOBufferMemoryDescriptor *desc, uint32_t firstPage, uint32_t pageCount,
                             unsigned pasize) {
    using namespace sm8750smmu::stage1;
    if (!desc || !gPtVa || !pageCount || firstPage >= kCdspWindow.totalPages() ||
        pageCount > kCdspWindow.totalPages() - firstPage)
        return false;
    const uint32_t l2Base = (kCdspWindow.iovaBase >> 21) & 511u;
    uint32_t mapped = 0u;
    IOByteCount off = 0;
    const IOByteCount total = IOByteCount(pageCount) * kPage;
    bool ok = true;
    while (ok && off < total && mapped < pageCount) {
        IOByteCount segLen = 0;
        const uint64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & (kPage - 1u)) || segLen < kPage) {
            ok = false;
            break;
        }
        const uint64_t rem = total - off;
        if (segLen > rem) segLen = rem;
        const uint32_t segPages = uint32_t(segLen / kPage);
        for (uint32_t i = 0; i < segPages && mapped < pageCount; ++i) {
            const uint32_t page = firstPage + mapped;
            const uint32_t t = page / kL3Entries;
            const uint32_t idx = page % kL3Entries;
            L3TableSlot &slot = gL3Tables[t];
            if (!slot.va) {
                IOBufferMemoryDescriptor *l3Desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
                    kPage, 0x0000000ffffff000ull);
                if (!l3Desc || l3Desc->prepare() != kIOReturnSuccess) {
                    if (l3Desc) l3Desc->release();
                    ok = false;
                    break;
                }
                IOByteCount l3Len = 0;
                const uint64_t l3Pa = l3Desc->getPhysicalSegment(0, &l3Len, kIOMemoryMapperNone);
                uint64_t *l3Va = static_cast<uint64_t *>(l3Desc->getBytesNoCopy());
                if (!l3Va || !l3Pa || l3Len < kPage || !installDynamicL3(kCdspWindow, gPtVa, t, l3Pa, pasize)) {
                    l3Desc->complete();
                    l3Desc->release();
                    ok = false;
                    break;
                }
                memset(l3Va, 0, kPage);
                cleanToPoc(l3Va, kPage);
                cleanToPoc(gPtVa + 512u + l2Base + t, sizeof(uint64_t));
                slot.desc = l3Desc;
                slot.va = l3Va;
                slot.pa = l3Pa;
                slot.mappedPages = 0u;
            }
            if (!mapDynamicPage(slot.va, idx, pa + uint64_t(i) * kPage, pasize)) {
                ok = false;
                break;
            }
            ++slot.mappedPages;
            ++mapped;
        }
        off += IOByteCount(segPages) * kPage;
    }
    if (!ok || mapped != pageCount) {
        // Leave any newly allocated empty L3 tables attached for teardown (no TLB sync needed on failure path).
        unmapDynamicRangeLocked(firstPage, mapped, nullptr, nullptr, 0u);
        return false;
    }
    uint32_t p = firstPage;
    const uint32_t end = firstPage + pageCount;
    while (p < end) {
        const uint32_t t = p / kL3Entries;
        const uint32_t startIdx = p % kL3Entries;
        const uint32_t chunkEnd = (t + 1u) * kL3Entries < end ? (t + 1u) * kL3Entries : end;
        if (gL3Tables[t].va) cleanToPoc(gL3Tables[t].va + startIdx, size_t(chunkEnd - p) * sizeof(uint64_t));
        p = chunkEnd;
    }
    return true;
}

bool syncSmmuTlb() {
    if (!gSmmuReady || !gSmmuVa) return false;
    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) return false;
    // ARM SMMUv2 TLB sync timeout (100 ms, matching drivers/soc/audio/PcmDma.cpp).
    const uint64_t deadline = sm8750_adsp_now_ms() + 100u;
    return sm8750smmu::stage1::syncContextTlb(gSmmuPlan, smmuRead, smmuWrite,
                                              [deadline] { return sm8750_adsp_now_ms() >= deadline; });
}

void logSmmuFault(const char *why) {
    if (!gSmmuReady || !gSmmuVa) return;
    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) return;
    const sm8750smmu::stage1::Fault f = sm8750smmu::stage1::readFault(gSmmuPlan, smmuRead);
    if (!(f.fsr & sm8750smmu::stage1::kFsrFaults) && !f.gfsr) return;
    say("smmu fault (%s): bank=%u fsr=%#x far=%#x%08x fsynr0=%#x gfsr=%#x gfsynr0=%#x",
        why, gSmmuPlan.bank, f.fsr, f.farHi, f.farLo, f.fsynr0, f.gfsr, f.gfsynr0);
    if (f.fsr & sm8750smmu::stage1::kFsrFaults)
        smmuWrite(gSmmuPlan.cb + sm8750smmu::stage1::kCbFsr, f.fsr & sm8750smmu::stage1::kFsrFaults);
}

bool prepareSmmuLocked() {
    using namespace sm8750smmu::stage1;
    if (!gSmmuVa) {
        IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
        gSmmuMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (m) m->release();
        if (!gSmmuMap) { strlcpy(gText, "CDSP SMMU map failed", sizeof gText); return false; }
        gSmmuVa = uintptr_t(gSmmuMap->getVirtualAddress());
    }
    const uint32_t tableBytes = kCdspWindow.rootTableBytes();
    gPtBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        tableBytes, 0x0000000ffffff000ull);
    if (!gPtBuf || gPtBuf->prepare() != kIOReturnSuccess) {
        if (gPtBuf) { gPtBuf->release(); gPtBuf = nullptr; }
        strlcpy(gText, "CDSP SMMU page table alloc failed", sizeof gText);
        return false;
    }
    IOByteCount ptLen = 0;
    gPtPa = gPtBuf->getPhysicalSegment(0, &ptLen, kIOMemoryMapperNone);
    gPtVa = static_cast<uint64_t *>(gPtBuf->getBytesNoCopy());
    if (!gPtVa || !gPtPa || ptLen < tableBytes || !initDynamicRootTables(kCdspWindow, gPtVa, gPtPa, 1u)) {
        gPtBuf->complete(); gPtBuf->release(); gPtBuf = nullptr; gPtVa = nullptr; gPtPa = 0;
        strlcpy(gText, "CDSP SMMU page table init failed", sizeof gText);
        return false;
    }
    cleanToPoc(gPtVa, tableBytes);
    memset(gL3Tables, 0, sizeof gL3Tables);
    gIovaPool.reset();

    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) {
        gPtBuf->complete(); gPtBuf->release(); gPtBuf = nullptr; gPtVa = nullptr; gPtPa = 0;
        strlcpy(gText, "CDSP SMMU lock timeout", sizeof gText);
        return false;
    }
    gSmmuPlan = plan(kCdspStreams, kCdspStreamCount, kSmmuBytes, smmuRead);
    if (gSmmuPlan.error) {
        snprintf(gText, sizeof gText, "CDSP SMMU plan: %s", gSmmuPlan.error);
        gPtBuf->complete(); gPtBuf->release(); gPtBuf = nullptr; gPtVa = nullptr; gPtPa = 0;
        return false;
    }
    // ARM SMMUv2 TLB sync timeout (100 ms, matching drivers/soc/audio/PcmDma.cpp).
    const uint64_t deadline = sm8750_adsp_now_ms() + 100u;
    bool rolledBack = true;
    const char *err = apply(gSmmuPlan, gPtPa, tableBytes, smmuRead, smmuWrite,
                            [deadline] { return sm8750_adsp_now_ms() >= deadline; }, &rolledBack);
    if (err) {
        snprintf(gText, sizeof gText, "CDSP SMMU apply: %s", err);
        if (rolledBack) { gPtBuf->complete(); gPtBuf->release(); gPtBuf = nullptr; gPtVa = nullptr; gPtPa = 0; }
        return false;
    }
    gSmmuReady = true;
    say("smmu: stage-1 bank=%u matches=%u iova=%#x+%#x pt_pa=%#llx",
        gSmmuPlan.bank, gSmmuPlan.matchCount, kCdspWindow.iovaBase, kCdspWindow.windowBytes(),
        (unsigned long long)gPtPa);
    return true;
}

void teardownSmmuLocked() {
    bool ok = true;
    if (gSmmuReady && gSmmuVa) {
        Sm8750AppsSmmuGuard guard(0x43445350u);
        if (guard.held) {
            // ARM SMMUv2 TLB sync timeout (100 ms, matching drivers/soc/audio/PcmDma.cpp).
            const uint64_t deadline = sm8750_adsp_now_ms() + 100u;
            ok = sm8750smmu::stage1::teardown(gSmmuPlan, smmuRead, smmuWrite,
                                              [deadline] { return sm8750_adsp_now_ms() >= deadline; });
        } else {
            ok = false;
        }
        gSmmuReady = false;
        gSmmuPlan = {};
    }
    if (ok) {
        for (uint32_t t = 0; t < kCdspWindow.l3Tables; ++t) {
            if (gL3Tables[t].desc) {
                gL3Tables[t].desc->complete();
                gL3Tables[t].desc->release();
            }
            gL3Tables[t] = {};
        }
        if (gPtBuf) {
            gPtBuf->complete();
            gPtBuf->release();
            gPtBuf = nullptr;
            gPtVa = nullptr;
            gPtPa = 0;
        }
    } else {
        say("smmu: teardown incomplete, keeping page tables pinned");
    }
    gIovaPool.reset();
}

// ---- SMEM, SMP2P, SCM, PAS, RPMh/QMP ----
bool lockSmem() {
    for (unsigned i = 0; i < 1000u; ++i) {
        wr(gMutexW, 0, 1u);
        if (rd(gMutexW, 0) == 1u) return true;
        // Same TCSR mutex as Sm8750Adsp.cpp:377-383 (qcom_smem_alloc under hwlock 3).
        IODelay(10);
    }
    return false;
}
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    wr(gMutexW, 0, 0u);
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *item(uint16_t id, uint32_t *size = nullptr) {
    uint32_t at = 0, bytes = 0;
    if (!gPartReady || qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}
void readCrashReason(char *out, size_t capacity) {
    out[0] = 0;
    if (!gSmem.base) return;
    QcomSmemPartition global = {};
    uint32_t at = 0, size = 0;
    bool found = !qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) &&
                 !qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) && size;
    if (!found && gPartReady)
        found = !qcom_smem_find(&gSmem, &gPart, kItemCrash, &at, &size) && size;
    if (!found) return;
    size_t n = 0;
    for (; n < capacity - 1 && n < size; ++n) {
        const char c = (char)gSmemW.va[at + n];
        if (!c) break;
        out[n] = c >= 32 && c < 127 ? c : '.';
    }
    out[n] = 0;
}

uint64_t nowUs(void *) { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000u; }
// Source: drivers/common/scm/Sm8750Scm.h Sm8750ScmOps::sleep_us (microseconds).
void sleepUs(void *, uint32_t us) { if (us >= 1000u) IOSleep(us / 1000u); else IODelay(us); }
void scmLock(void *) { IOLockLock(gScmLock); sm8750_scm_kernel_take(&gScmShared); }
void scmUnlock(void *) { sm8750_scm_kernel_give(&gScmShared); IOLockUnlock(gScmLock); }
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs, scmLock, scmUnlock, nullptr, nullptr};

template <typename F> bool secureCall(const char *what, F fn) {
    Sm8750SmcResult result = {};
    const uint64_t t0 = nowUs(nullptr);
    const Sm8750ScmStatus status = fn(&result);
    const uint64_t us = nowUs(nullptr) - t0;
    say("smc: %s: %s (status=%d x0=%lld x1=%#llx calls=%u intr=%u wq=%u busy=%u us=%llu)",
        what, status == Sm8750ScmOk ? "ok" : "FAILED", (int)status,
        (long long)result.x0, (unsigned long long)result.x1,
        result.calls, result.interrupted, result.waitq, result.busy, (unsigned long long)us);
    if (status != Sm8750ScmOk) {
        gError = -5;
        snprintf(gText, sizeof gText, "%s st=%d x0=%lld x1=%#llx", what, (int)status,
                 (long long)result.x0, (unsigned long long)result.x1);
        return false;
    }
    return true;
}

bool shutdownPas(uint32_t pas) {
    char what[32];
    snprintf(what, sizeof what, "PAS %u shutdown", pas);
    return secureCall(what, [&](Sm8750SmcResult *r) { return Sm8750ScmPasShutdown(&gScm, pas, r); });
}

bool assignGlobalSyncOnce() {
    if (gGlobalSyncAssigned) return true;
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        4096u, 0xfffffffffffff000ull);
    if (!buf || buf->prepare() != kIOReturnSuccess) {
        if (buf) buf->release();
        strlcpy(gText, "CDSP assign_mem buffer alloc failed", sizeof gText);
        return false;
    }
    uint8_t *va = static_cast<uint8_t *>(buf->getBytesNoCopy());
    const uint64_t phys = buf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!phys || (phys & 0xfffu)) {
        buf->complete(); buf->release();
        strlcpy(gText, "CDSP assign_mem bad phys", sizeof gText);
        return false;
    }
    uint64_t regArgs[4] = {};
    sm8750cdsp::buildAssignMemSharedPage(va, phys, kGlobalSyncBase, kGlobalSyncSize, sm8750cdsp::kVmidCdsp, regArgs);
    cleanToPoc(va, 4096u);
    const bool ok = secureCall("MP assign global_sync", [&](Sm8750SmcResult *r) {
        return Sm8750ScmCallExt(&gScm, SM8750_SCM_MP_ASSIGN, sm8750cdsp::kMpAssignArginfo, regArgs, 1, r);
    });
    buf->complete();
    buf->release();
    if (ok) gGlobalSyncAssigned = true;
    return ok;
}

struct Image { void *file = nullptr; uint64_t size = 0; QcomMdtImage mdt{}; IOBufferMemoryDescriptor *meta = nullptr; };
// Owned exclusively by bringUpLocked() under gLifeLock (QcomMdtImage exceeds the 2 KiB kernel stack budget).
Image gDtbImg, gCdspImg;
void releaseImage(Image &i) {
    if (i.file) sm8750_fw_close(i.file);
    if (i.meta) { i.meta->complete(); i.meta->release(); }
    i = {};
}
bool openImage(Image &i, const char *path) {
    if (sm8750_fw_open(path, &i.file, &i.size)) return false;
    return qcom_mdt_parse(&i.mdt, i.size, sm8750_fw_read, i.file) == 0;
}
bool metadata(Image &i, uint64_t *phys) {
    const uint64_t bytes = qcom_mdt_metadata_size(&i.mdt);
    i.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        bytes, 0xfffffffffffff000ull);
    if (!i.meta || i.meta->prepare() != kIOReturnSuccess) return false;
    uint8_t *va = static_cast<uint8_t *>(i.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&i.mdt, sm8750_fw_read, i.file, va, bytes)) return false;
    cleanToPoc(va, bytes);
    *phys = i.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    return *phys && !(*phys & 0xfffu);
}
void copyOut(volatile uint8_t *to, const uint8_t *from, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) { *to++ = *from++; --n; }
    for (; n >= 8u; n -= 8u, to += 8, from += 8) {
        uint64_t v;
        memcpy(&v, from, 8);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}
void zeroOut(volatile uint8_t *to, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) { *to++ = 0; --n; }
    for (; n >= 8u; n -= 8u, to += 8) *reinterpret_cast<volatile uint64_t *>(to) = 0;
    while (n--) *to++ = 0;
}
bool loadSegments(Image &i, uint64_t base, uint64_t size) {
    const uint64_t span = i.mdt.relocatable ? qcom_mdt_span(&i.mdt) : size;
    if (span < size) size = span;
    for (uint64_t off = 0; off < size; off += 4096u) {
        if (pmap_valid_address(base + off)) {
            snprintf(gText, sizeof gText, "CDSP carveout overlaps XNU RAM %#llx", (unsigned long long)(base + off));
            return false;
        }
    }
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    if (!map) return false;
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(256u * 1024u));
    bool ok = bounce != nullptr;
    unsigned written = 0;
    for (unsigned n = 0; ok && n < i.mdt.count; ++n) {
        const QcomMdtSegment &s = i.mdt.segment[n];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&i.mdt, n, base, size, &at)) { ok = false; break; }
        for (uint64_t done = 0; ok && done < s.file_size;) {
            const uint32_t part = uint32_t((s.file_size - done) < 256u * 1024u ? s.file_size - done : 256u * 1024u);
            if (sm8750_fw_read(i.file, s.file_offset + done, bounce, part)) { ok = false; break; }
            copyOut(va + at + done, bounce, part);
            done += part;
        }
        if (ok && s.memory_size > s.file_size) zeroOut(va + at + s.file_size, s.memory_size - s.file_size);
        ++written;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, 256u * 1024u);
    map->release();
    say("carveout %#llx + %#llx: %u segments written (%s)", (unsigned long long)base, (unsigned long long)size,
        written, ok ? "ok" : "FAILED");
    return ok;
}
bool startImage(Image &i, const char *name, uint32_t pas, uint64_t base, uint64_t size) {
    const uint64_t span = qcom_mdt_span(&i.mdt);
    if (span > size) {
        snprintf(gText, sizeof gText, "%s span %#llx > %#llx", name, (unsigned long long)span, (unsigned long long)size);
        return false;
    }
    uint64_t phys = 0;
    if (!metadata(i, &phys)) {
        snprintf(gText, sizeof gText, "%s metadata failed", name);
        return false;
    }
    sm8750_scm_kernel_take(&gScmShared);
    bool ok = secureCall("PAS init_image", [&](Sm8750SmcResult *r) { return Sm8750ScmPasInitImage(&gScm, pas, phys, r); });
    if (ok && i.mdt.relocatable)
        ok = secureCall("PAS mem_setup", [&](Sm8750SmcResult *r) { return Sm8750ScmPasMemSetup(&gScm, pas, base, span, r); });
    if (ok)
        ok = loadSegments(i, base, size);
    if (ok)
        ok = secureCall("PAS auth_and_reset", [&](Sm8750SmcResult *r) { return Sm8750ScmPasAuthAndReset(&gScm, pas, r); });
    sm8750_scm_kernel_give(&gScmShared);
    if (ok) say("started %s PAS %u", name, pas);
    return ok;
}

void kickGlink(void *) { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(kClientCdsp, kSignalGlink)); }
void kickAop(void *) { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(0u, 0u)); }
void kickSmp2p() { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(kClientCdsp, kSignalSmp2p)); }
uint8_t *allocIntent(uint32_t size) { return static_cast<uint8_t *>(IOMallocData(size)); }
void freeIntent(uint8_t *data, uint32_t size) { IOFreeData(data, size); }

void enableDoorbells() {
    wr(gIpccW, kIpccRecvEnable, ipccId(0u, 0u));
    wr(gIpccW, kIpccRecvEnable, ipccId(kClientCdsp, kSignalSmp2p));
    wr(gIpccW, kIpccRecvEnable, ipccId(kClientCdsp, kSignalGlink));
}
void disableDoorbells() {
    if (!gIpccW.va) return;
    wr(gIpccW, kIpccRecvDisable, ipccId(kClientCdsp, kSignalGlink));
    wr(gIpccW, kIpccRecvDisable, ipccId(kClientCdsp, kSignalSmp2p));
}

bool qmpStepUntil(int wanted, uint32_t timeoutMs) {
    const uint64_t deadline = sm8750_adsp_now_ms() + timeoutMs;
    while (sm8750_adsp_now_ms() < deadline) {
        const int state = qcom_qmp_step(&gQmp);
        if (state == wanted) return true;
        if (state < 0) return false;
        // ADSP owns AOP doorbells. Yield one IOSleep tick between QcomQmp.c state checks.
        IOSleep(1);
    }
    return false;
}
void sendLoadStateOff() {
    if (!gQmpOn || !gPowerLock || !gAossW.va) return;
    IOLockLock(gPowerLock);
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400, kickAop, nullptr);
    // Same 1 s QMP phase budget as Sm8750Adsp.cpp.
    if (qmpStepUntil(QcomQmpOpen, 1000u) &&
        qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: cdsp, val: off}") == QcomQmpSending)
        (void)qmpStepUntil(QcomQmpOpen, 1000u);
    gQmpOn = false;
    IOLockUnlock(gPowerLock);
}
void releaseProxyPower(const char *why) {
    if (gArcsVoted) {
        for (unsigned i = 0; i < 3u; ++i) {
            if (gArcAddrs[i]) {
                const kern_return_t kr = sm8750_rpmh_proxy_arc(kPasCdsp, gArcAddrs[i], 0u);
                say("rpmh: release proxy arc[%u] %#x (%s) kr=%d", i, gArcAddrs[i], why, kr);
                gArcAddrs[i] = 0u;
            }
        }
        gArcsVoted = false;
    }
    if (gCo0Voted && gCo0Addr) {
        const sm8750_rpmh_cmd cmd = {gCo0Addr, kBcmCo0Off, 1u};
        const int kr = sm8750_rpmh_write_batch(0u, &cmd, 1u);
        say("rpmh: release BCM CO0 %#x (%s) kr=%d", gCo0Addr, why, kr);
        gCo0Voted = false;
    }
}
bool preparePower() {
    uint8_t *db = sm8750CmdDbCopy();
    if (!db) {
        strlcpy(gText, "CDSP cmd-db read failed", sizeof gText);
        return false;
    }
    Sm8750CmdDbBcm co0 = {};
    if (sm8750_cmd_db_bcm(db, "CO0", &co0)) {
        sm8750CmdDbFree(db);
        strlcpy(gText, "CDSP cmd-db CO0 missing", sizeof gText);
        return false;
    }
    gCo0Addr = co0.addr;
    const sm8750_rpmh_cmd co0Cmd = {gCo0Addr, kBcmCo0On, 1u};
    const int co0Kr = sm8750_rpmh_write_batch(0u, &co0Cmd, 1u);
    if (co0Kr != KERN_SUCCESS) {
        sm8750CmdDbFree(db);
        snprintf(gText, sizeof gText, "CDSP BCM CO0 vote failed kr=%d", co0Kr);
        return false;
    }
    gCo0Voted = true;

    IOLockLock(gPowerLock);
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400, kickAop, nullptr);
    // Same 1 s QMP phase budget as Sm8750Adsp.cpp.
    if (!qmpStepUntil(QcomQmpOpen, 1000u) ||
        qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: cdsp, val: on}") != QcomQmpSending ||
        !qmpStepUntil(QcomQmpOpen, 1000u)) {
        qcom_qmp_abandon(&gQmp);
        IOLockUnlock(gPowerLock);
        sm8750CmdDbFree(db);
        strlcpy(gText, "CDSP AOSS load_state on failed", sizeof gText);
        return false;
    }
    gQmpOn = true;
    IOLockUnlock(gPowerLock);

    const char *const names[3] = {"cx.lvl", "mxc.lvl", "nsp.lvl"};
    for (unsigned i = 0; i < 3u; ++i) {
        Sm8750CmdDbArc resource = {};
        if (sm8750_cmd_db_arc(db, names[i], &resource)) {
            sm8750CmdDbFree(db);
            snprintf(gText, sizeof gText, "CDSP cmd-db missing: %s", names[i]);
            return false;
        }
        const kern_return_t kr = sm8750_rpmh_proxy_arc(kPasCdsp, resource.addr, resource.count - 1u);
        if (kr != kIOReturnSuccess) {
            sm8750CmdDbFree(db);
            snprintf(gText, sizeof gText, "CDSP proxy vote failed: %s kr=%d", names[i], kr);
            return false;
        }
        gArcAddrs[i] = resource.addr;
        gArcsVoted = true;
    }
    sm8750CmdDbFree(db);
    return true;
}

// ---- DMA buffer & per-call invoke buffer lifecycle ----
DmaBuf *findDmaLocked(uint32_t sessionId, uint32_t bufId) {
    if (!bufId) return nullptr;
    for (uint32_t i = 0; i < kMaxDmaBufs; ++i) {
        if (gDmaBufs[i].inUse && gDmaBufs[i].id == bufId && (!sessionId || gDmaBufs[i].sessionId == sessionId))
            return &gDmaBufs[i];
    }
    return nullptr;
}

Session *findSessionLocked(uint32_t sessionId) {
    if (!sessionId) return nullptr;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (gSessions[i].inUse && gSessions[i].id == sessionId) return &gSessions[i];
    }
    return nullptr;
}

void markAllSessionsStale() {
    if (!gSessionLock) return;
    IOLockLock(gSessionLock);
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (gSessions[i].inUse) {
            gSessions[i].stale = true;
            gSessions[i].attached = false;
        }
    }
    IOLockUnlock(gSessionLock);
}

// Reclaims a per-call invoke buffer and unpins its referenced DMA buffers.
// When smmuActive == true, unmaps L3 PTEs + syncs SMMU TLB before releasing pages.
// When smmuActive == false (called strictly after TZ PAS shutdown), frees pages directly.
void reclaimInvokeResources(const sm8750cdsp::invoke::Resources &res, bool smmuActive) {
    auto *pktDesc = static_cast<IOBufferMemoryDescriptor *>(res.pktDesc);
    IOBufferMemoryDescriptor *deferredToFree[sm8750cdsp::kMaxArgs]{};
    uint32_t deferredCount = 0u;
    IOBufferMemoryDescriptor *freedL3[kMaxFreedL3Batch]{};
    uint32_t freedL3Count = 0u;
    bool pktCanFree = true;

    IOLockLock(gDmaLock);
    if (pktDesc && res.pktPageCount) {
        if (smmuActive && gSmmuReady && gPtVa && res.pktPageCount == 1u &&
            res.pktFirstPage >= kPktPoolStartPage && gPktCacheCount < sm8750cdsp::invoke::kMaxSlots) {
            gPktCache[gPktCacheCount++] = {pktDesc, res.pktVa, res.pktFirstPage};
            pktDesc = nullptr;
        } else if (smmuActive && gSmmuReady && gPtVa) {
            const uint32_t before = freedL3Count;
            unmapDynamicRangeLocked(res.pktFirstPage, res.pktPageCount, freedL3, &freedL3Count, kMaxFreedL3Batch);
            if (syncSmmuTlb()) {
                gIovaPool.release(res.pktFirstPage, res.pktPageCount);
            } else {
                pktCanFree = false;
                gRetired.hold(pktDesc, freedL3 + before, freedL3Count - before);
                freedL3Count = before;
            }
        }
    }
    for (uint32_t i = 0; i < res.pinnedCount; ++i) {
        DmaBuf *b = findDmaLocked(0u, res.pinnedDmaIds[i]);
        if (!b) continue;
        if (b->busy) --b->busy;
        if (b->busy == 0u && b->deferredFree) {
            const uint32_t fp = b->firstPage, pc = b->pageCount;
            IOBufferMemoryDescriptor *d = b->desc;
            bool ok = true;
            if (smmuActive && gSmmuReady && gPtVa) {
                const uint32_t before = freedL3Count;
                unmapDynamicRangeLocked(fp, pc, freedL3, &freedL3Count, kMaxFreedL3Batch);
                ok = syncSmmuTlb();
                if (ok) gIovaPool.release(fp, pc);
                else {
                    gRetired.hold(d, freedL3 + before, freedL3Count - before);
                    freedL3Count = before;
                }
            }
            *b = {};
            if (gDmaCount) --gDmaCount;
            if (ok && d && deferredCount < sm8750cdsp::kMaxArgs) deferredToFree[deferredCount++] = d;
        }
    }
    IOLockUnlock(gDmaLock);

    if (pktCanFree && pktDesc) {
        pktDesc->complete();
        pktDesc->release();
    }
    freeDescriptorList(deferredToFree, deferredCount);
    freeDescriptorList(freedL3, freedL3Count);
}

void freeAllDmaAfterStopLocked() {
    IOBufferMemoryDescriptor *toFree[kMaxDmaBufs + sm8750cdsp::invoke::kMaxSlots]{};
    uint32_t count = 0u;
    IOLockLock(gDmaLock);
    for (uint32_t i = 0; i < kMaxDmaBufs; ++i) {
        if (gDmaBufs[i].inUse) {
            if (gDmaBufs[i].desc) toFree[count++] = gDmaBufs[i].desc;
            gDmaBufs[i] = {};
        }
    }
    gDmaCount = 0u;
    gDmaCursor = 0u;
    for (uint32_t i = 0; i < gPktCacheCount; ++i) {
        if (gPktCache[i].desc) toFree[count++] = gPktCache[i].desc;
        gPktCache[i] = {};
    }
    gPktCacheCount = 0u;
    IOLockUnlock(gDmaLock);
    // No worker or caller can use these descriptors after the PAS stop and drain.
    gRetired.afterStop([](IOBufferMemoryDescriptor *d) { d->complete(); d->release(); });
    for (uint32_t i = 0; i < count; ++i) {
        toFree[i]->complete();
        toFree[i]->release();
    }
}

// ---- GLINK callbacks and worker thread ----
int queueGlinkTx(const void *data, uint32_t length) {
    if (!data || !length || length > kMessage || !__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) return -ENODEV;
    IOLockLock(gTxLock);
    if (gTxHead - gTxTail >= kQueue) { IOLockUnlock(gTxLock); return -EAGAIN; }
    Message &m = gTxRing[gTxHead % kQueue];
    m.length = length;
    memcpy(m.data, data, length);
    ++gTxHead;
    IOLockUnlock(gTxLock);
    wakeWorker(kEvSend);
    return 0;
}

void glinkChannelState(void *, QcomGlinkChannel *, int up) {
    say("glink channel %s %s", SM8750_CDSP_CHANNEL_NAME, up ? "up" : "down");
    __atomic_store_n(&gChannelOnline, up ? 1u : 0u, __ATOMIC_RELEASE);
    thread_wakeup_prim((event_t)(uintptr_t)&gChannelOnline, FALSE, THREAD_AWAKENED);
    if (up) wakeWorker(kEvGlink);
}

void glinkChannelReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    uint64_t ctx = 0;
    int32_t value = 0;
    if (!sm8750cdsp::response(data, length, &ctx, &value)) {
        say("fastrpc: short rx len=%u", length);
        return;
    }
    if (ctx == sm8750cdsp::kPdNotifyCtx) {
        say("fastrpc: PD notify sentinel retval=%#x", (unsigned)value);
        return;
    }
    const uint32_t activeGen = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    sm8750cdsp::invoke::Resources orphanRes{};
    IOLockLock(gInvokeLock);
    const auto outcome = gInvokeTable.onResponse(ctx, activeGen, value, &orphanRes);
    IOLockUnlock(gInvokeLock);
    if (outcome == sm8750cdsp::invoke::ResponseOutcome::WokeCaller) {
        wakeInvokeWaiters();
    } else if (outcome == sm8750cdsp::invoke::ResponseOutcome::ReclaimOrphan) {
        say("fastrpc: reclaimed late response ctx=%#llx retval=%#x", (unsigned long long)ctx, (unsigned)value);
        reclaimInvokeResources(orphanRes, true);
    } else {
        say("fastrpc: ignored stale/stray response ctx=%#llx gen=%u", (unsigned long long)ctx, activeGen);
    }
}

bool serviceSmp2pStep(uint32_t *valueOut, uint32_t *changedOut, bool *restartToggledOut) {
    if (restartToggledOut) *restartToggledOut = false;
    if (!gP2p.in) {
        volatile uint8_t *in = item(kItemIn);
        if (!in) return false;
        gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        say("smp2p: inbound item %u appeared", kItemIn);
    }
    const uint8_t prevAck = gP2p.ssr_acked;
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    if (gP2p.ssr_acked != prevAck) {
        gSawRestart = true;
        if (restartToggledOut) *restartToggledOut = true;
    }
    if (qcom_smp2p_find_in(&gP2p, "slave-kernel") >= 0 && (value & kReady) == 0u) gSawRestart = true;
    if (value != gSlave) say("smp2p: slave-kernel %#x -> %#x (restarted=%u)", gSlave, value, gSawRestart ? 1u : 0u);
    __atomic_store_n(&gSlave, value, __ATOMIC_RELEASE);
    if (valueOut) *valueOut = value;
    if (changedOut) *changedOut = changed;

    if (gSawRestart && ((changed & value & kFatal) || (value & kFatal && !__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)))) {
        __atomic_fetch_add(&gFatalCount, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gFaulted, 1u, __ATOMIC_RELEASE);
        thread_wakeup_prim((event_t)(uintptr_t)&gChannelOnline, FALSE, THREAD_AWAKENED);
        char crash[80];
        readCrashReason(crash, sizeof crash);
        say("smp2p: FATAL (crash=\"%s\")", crash);
        wakeInvokeWaiters();
        if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) && gCrashCall) thread_call_enter(gCrashCall);
    }
    if (gSawRestart && (value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        say("smp2p: handover received, releasing proxy votes");
        releaseProxyPower("handover");
    }
    return true;
}

void pollGlink() {
    if (!gGlinkStarted) return;
    qcom_glink_poll(&gGlink);
    if (gGlink.rx.head && gGlink.rx.tail && *gGlink.rx.head != *gGlink.rx.tail) wakeWorker(kEvGlink);
}

void cdspWorkerThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "sm8750-cdsp");
    while (!__atomic_load_n(&gWorkerStop, __ATOMIC_ACQUIRE)) {
        const uint32_t bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
        if ((bits & kEvSmp2p) || !gHandedOver) (void)serviceSmp2pStep(nullptr, nullptr, nullptr);
        if (__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) break;
        if ((bits & (kEvGlink | kEvSend)) || !gGlink.version_agreed) pollGlink();
        if (gGlinkStarted && gGlink.rx.data == nullptr) {
            uint32_t rxSize = 0;
            volatile uint8_t *rx = item(kGlinkRx, &rxSize);
            if (rx) {
                qcom_glink_set_rx(&gGlink, rx, rxSize);
                say("GLINK rx FIFO present (%u bytes)", rxSize);
                pollGlink();
            }
        }
        if (!gChannel && gIntentStorage) {
            static const QcomGlinkClient kGlinkClient = {glinkChannelState, glinkChannelReceive};
            gChannel = qcom_glink_channel(&gGlink, SM8750_CDSP_CHANNEL_NAME, kMessage, 8u,
                                          gIntentStorage, &kGlinkClient, nullptr, 1);
            pollGlink();
        }
        if (gChannel && gChannel->up) {
            for (;;) {
                bool have = false;
                IOLockLock(gTxLock);
                if (gTxTail != gTxHead) {
                    gWorkerTx = gTxRing[gTxTail % kQueue];
                    have = true;
                }
                IOLockUnlock(gTxLock);
                if (!have) break;
                const int rc = qcom_glink_send(&gGlink, gChannel, gWorkerTx.data, gWorkerTx.length);
                if (rc != QcomGlinkOk) break;
                IOLockLock(gTxLock);
                if (gTxTail != gTxHead) ++gTxTail;
                IOLockUnlock(gTxLock);
            }
        }
        if (__atomic_load_n(&gWorkerStop, __ATOMIC_ACQUIRE) || __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) break;
        __atomic_store_n(&gLinkVersion, gGlink.version_agreed, __ATOMIC_RELEASE);
        __atomic_store_n(&gRxCount, gGlink.rx_messages, __ATOMIC_RELEASE);
        __atomic_store_n(&gTxCount, gGlink.tx_messages, __ATOMIC_RELEASE);
        // Only an IPCC interrupt, queued send or stop needs to wake this worker.
        assert_wait((event_t)(uintptr_t)&gPending, THREAD_UNINT);
        if (__atomic_load_n(&gPending, __ATOMIC_ACQUIRE) || __atomic_load_n(&gWorkerStop, __ATOMIC_ACQUIRE)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
    __atomic_store_n(&gWorkerExited, 1u, __ATOMIC_RELEASE);
    thread_wakeup_prim((event_t)(uintptr_t)&gWorkerExited, FALSE, THREAD_AWAKENED);
    // XNU kernel_thread_start continuations must terminate explicitly and never return.
    thread_terminate(current_thread());
}

void freeGlinkDynamicIntentsLocked() {
    for (unsigned c = 0; c < QCOM_GLINK_MAX_CHANNELS; ++c) {
        QcomGlinkChannel &ch = gGlink.channel[c];
        if (!ch.used) continue;
        for (unsigned j = ch.fixed_intent_count; j < ch.intent_count && j < QCOM_GLINK_MAX_LOCAL_INTENTS; ++j) {
            if (ch.local[j].data) {
                freeIntent(ch.local[j].data, ch.local[j].size);
                ch.local[j].data = nullptr;
            }
        }
    }
}

void stopWorkerLocked() {
    if (__atomic_load_n(&gWorkerExited, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gWorkerStop, 1u, __ATOMIC_RELEASE);
    wakeWorker(kEvStop);
    const uint64_t startMs = sm8750_adsp_now_ms();
    // Bounded join of cdspWorkerThread (2 s max, worker wakes immediately on kEvStop).
    while (!__atomic_load_n(&gWorkerExited, __ATOMIC_ACQUIRE) && sm8750_adsp_now_ms() - startMs < 2000u) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(20u, kMillisecondScale, &deadline);
        assert_wait_deadline((event_t)(uintptr_t)&gWorkerExited, THREAD_UNINT, deadline);
        if (__atomic_load_n(&gWorkerExited, __ATOMIC_ACQUIRE)) clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
    }
}

// Before worker startup and after its exit this thread owns the SMP2P item.
// Consume an already pending doorbell or sleep until the IRQ or absolute limit.
void waitSmp2p(uint64_t deadline) {
    assert_wait_deadline((event_t)(uintptr_t)&gPending, THREAD_UNINT, deadline);
    if (__atomic_fetch_and(&gPending, ~kEvSmp2p, __ATOMIC_ACQ_REL) & kEvSmp2p)
        clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}

void requestSmp2pStopLocked() {
    if (!gSmp2pReady || gStopEntry < 0 || !gP2p.out) return;
    if (qcom_smp2p_update(&gP2p, gStopEntry, 1u, 1u)) kickSmp2p();
    const uint64_t startMs = sm8750_adsp_now_ms();
    bool acked = false;
    uint64_t deadline = 0;
    clock_interval_to_deadline(kStopAckMs, kMillisecondScale, &deadline);
    while (sm8750_adsp_now_ms() - startMs < kStopAckMs) {
        uint32_t val = 0, chg = 0;
        if (serviceSmp2pStep(&val, &chg, nullptr) && (chg & val & kStopAck)) {
            acked = true;
            break;
        }
        waitSmp2p(deadline);
    }
    if (qcom_smp2p_update(&gP2p, gStopEntry, 1u, 0u)) kickSmp2p();
    say("smp2p: stop-ack %s (%llu ms)", acked ? "received" : "timeout",
        (unsigned long long)(sm8750_adsp_now_ms() - startMs));
}

void shutdownHardwareLocked(const char *reason, bool skipStopAck) {
    say("shutdown begin (%s, skipStopAck=%u)", reason, skipStopAck ? 1u : 0u);
    __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gGeneration, 1u, __ATOMIC_ACQ_REL);
    wakeInvokeWaiters();
    markAllSessionsStale();

    IOLockLock(gInvokeLock);
    while (gCallers) IOLockSleep(gInvokeLock, &gCallers, THREAD_UNINT);
    IOLockUnlock(gInvokeLock);

    stopWorkerLocked();
    if (!__atomic_load_n(&gWorkerExited, __ATOMIC_ACQUIRE)) {
        gStopFailed = true;
        gError = -ETIMEDOUT;
        strlcpy(gText, "worker did not stop, DMA retained", sizeof gText);
        return;
    }

    if (!skipStopAck) requestSmp2pStopLocked();

    // PAS shutdown confirms CDSP execution and DMA have completely halted (qcom_q6v5_pas.c adsp_stop).
    if (!shutdownPas(kPasCdsp) || !shutdownPas(kPasDtb)) {
        gStopFailed = true;
        __atomic_store_n(&gFaulted, 1u, __ATOMIC_RELEASE);
        return;
    }
    releaseProxyPower(reason);
    sendLoadStateOff();
    disableDoorbells();

    // Reset our owned GLINK SMEM FIFO indices (tx_head, rx_tail) while CDSP is stopped so a subsequent
    // bring-up never lets CDSP parse stale TX bytes before our GLINK probe runs (qcom_glink_smem.c).
    if (volatile uint8_t *desc = item(kGlinkDesc)) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
        d[1] = 0u;   // tx_head
        d[2] = 0u;   // rx_tail
        __asm__ volatile("dsb sy" ::: "memory");
    }

    // Safe to reclaim all orphaned/leftover invoke buffers and user DMA buffers now that CDSP is stopped.
    IOLockLock(gInvokeLock);
    const uint32_t nDrained = gInvokeTable.drainAllOnStop(gDrainedScratch);
    IOLockUnlock(gInvokeLock);
    for (uint32_t i = 0; i < nDrained; ++i) reclaimInvokeResources(gDrainedScratch[i], false);
    freeAllDmaAfterStopLocked();

    teardownSmmuLocked();

    if (gGlinkStarted) {
        freeGlinkDynamicIntentsLocked();
        memset(&gGlink, 0, sizeof gGlink);
        gGlinkStarted = false;
    }
    gChannel = nullptr;
    __atomic_store_n(&gChannelOnline, 0u, __ATOMIC_RELEASE);
    if (gIntentStorage) {
        IOFreeData(gIntentStorage, size_t(kMessage) * 8u);
        gIntentStorage = nullptr;
    }
    IOLockLock(gTxLock);
    gTxHead = gTxTail = 0u;
    IOLockUnlock(gTxLock);

    gStage = 0;
    __atomic_fetch_add(&gStopCount, 1u, __ATOMIC_RELAXED);
    snprintf(gText, sizeof gText, "off (%s)", reason);
    say("shutdown complete (%s, drained_invokes=%u)", reason, nDrained);
}

bool bringUpLocked() {
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) return true;
    if (gStopFailed || gPtBuf) return false;

    if (!sm8750_adsp_ipcc_ready()) {
        gError = -ENODEV;
        strlcpy(gText, "CDSP start failed: IPCC not ready", sizeof gText);
        return false;
    }

    __atomic_store_n(&gFaulted, 0u, __ATOMIC_RELEASE);
    gError = 0;
    gStage = 1;
    gHandedOver = false;
    gSawRestart = (__atomic_load_n(&gStartCount, __ATOMIC_RELAXED) == 0u);
    __atomic_store_n(&gWorkerStop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWorkerExited, 1u, __ATOMIC_RELEASE);
    say("on-demand bring-up begin (start #%u)", __atomic_load_n(&gStartCount, __ATOMIC_RELAXED) + 1u);

    if (!__atomic_load_n(&gHardwareMapped, __ATOMIC_ACQUIRE)) {
        Sm8750ScmInit(&gScm, &gScmOps);
        // Use the shared transaction bound from Sm8750ScmLock.h.
        gScm.budget_us = Sm8750ScmLockDefaultBoundMs * 1000u;
        if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutexW, kMutex, 0x1000u) ||
            !mapWindow(gIpccW, kIpcc, 0x1000u) || !mapWindow(gAossW, kAoss, 0x1000u)) {
            gError = -1;
            strlcpy(gText, "CDSP window mapping failed", sizeof gText);
            return false;
        }
        gSmem = {gSmemW.va, uint32_t(kSmemSize)};
        if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
            gError = -2;
            strlcpy(gText, "CDSP SMEM partition missing", sizeof gText);
            return false;
        }
        gPartReady = true;
        __atomic_store_n(&gHardwareMapped, true, __ATOMIC_RELEASE);
    }

    if (!prepareSmmuLocked()) {
        gError = -8;
        return false;
    }

    if (!gSmp2pReady) {
        if (allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES)) {
            gError = -3;
            strlcpy(gText, "CDSP SMP2P allocation failed", sizeof gText);
            teardownSmmuLocked();
            return false;
        }
        qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut)), 0, kRemotePid);
        gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
        gSmp2pReady = true;
    } else if (gStopEntry >= 0) {
        (void)qcom_smp2p_update(&gP2p, gStopEntry, 1u, 0u);
    }

    enableDoorbells();
    kickSmp2p();

    if (!assignGlobalSyncOnce()) {
        gError = -10;
        disableDoorbells();
        teardownSmmuLocked();
        return false;
    }
    if (!preparePower()) {
        gError = -9;
        releaseProxyPower("preparePower failed");
        sendLoadStateOff();
        disableDoorbells();
        teardownSmmuLocked();
        return false;
    }

    // Clear our owned GLINK FIFO indices before booting CDSP in case SMEM item 478 persisted across restarts.
    if (volatile uint8_t *existingDesc = item(kGlinkDesc)) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(existingDesc);
        d[1] = 0u;   // tx_head
        d[2] = 0u;   // rx_tail
        __asm__ volatile("dsb sy" ::: "memory");
    }

    releaseImage(gDtbImg);
    releaseImage(gCdspImg);
    if (!openImage(gDtbImg, "modem:cdsp_dtb") || !openImage(gCdspImg, "modem:cdsp")) {
        gError = -4;
        strlcpy(gText, "CDSP firmware not found", sizeof gText);
        releaseImage(gDtbImg); releaseImage(gCdspImg);
        releaseProxyPower("firmware missing");
        sendLoadStateOff();
        disableDoorbells();
        teardownSmmuLocked();
        return false;
    }
    gCdspKib = uint32_t(gCdspImg.size >> 10);
    gCdspSpan = qcom_mdt_span(&gCdspImg.mdt);
    const bool dtbOk = startImage(gDtbImg, "CDSP-DTB", kPasDtb, kDtbBase, kDtbSize);
    const bool cdspOk = dtbOk && startImage(gCdspImg, "CDSP", kPasCdsp, kCdspBase, kCdspSize);
    releaseImage(gDtbImg); releaseImage(gCdspImg);
    if (!cdspOk) {
        gError = -5;
        if (!gText[0]) strlcpy(gText, "CDSP PAS start failed", sizeof gText);
        if (dtbOk && !shutdownPas(kPasDtb)) { gStopFailed = true; return false; }
        releaseProxyPower("PAS start failed");
        sendLoadStateOff();
        disableDoorbells();
        teardownSmmuLocked();
        return false;
    }

    // Source: drivers/remoteproc/qcom_q6v5_pas.c ready SMP2P wait (kBringUpMs = 5 s).
    const uint64_t beginMs = sm8750_adsp_now_ms();
    bool readySeen = false;
    uint64_t readyDeadline = 0;
    clock_interval_to_deadline(kBringUpMs, kMillisecondScale, &readyDeadline);
    while (sm8750_adsp_now_ms() - beginMs < kBringUpMs) {
        uint32_t val = 0, chg = 0;
        bool restarted = false;
        if (serviceSmp2pStep(&val, &chg, &restarted)) {
            if (gSawRestart && (val & kFatal)) break;
            if (gSawRestart && (val & kReady)) { readySeen = true; break; }
        }
        waitSmp2p(readyDeadline);
    }
    gReadyMs = uint32_t(sm8750_adsp_now_ms() - beginMs);
    if (!readySeen || __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) {
        char crash[64];
        readCrashReason(crash, sizeof crash);
        gError = -6;
        snprintf(gText, sizeof gText, "no ready (slave=%#x restarted=%u crash=%s)",
                 gSlave, gSawRestart ? 1u : 0u, crash[0] ? crash : "none");
        say("FAILED: %s", gText);
        if (!shutdownPas(kPasCdsp) || !shutdownPas(kPasDtb)) {
            gStopFailed = true;
            return false;
        }
        releaseProxyPower("ready timeout");
        sendLoadStateOff();
        disableDoorbells();
        teardownSmmuLocked();
        return false;
    }

    gStage = 2;
    int glinkAlloc = allocItem(kGlinkDesc, 32u);
    if (!glinkAlloc) glinkAlloc = allocItem(kGlinkTx, kGlinkFifo);
    uint32_t txSize = 0;
    volatile uint8_t *desc = !glinkAlloc ? item(kGlinkDesc) : nullptr;
    volatile uint8_t *tx = !glinkAlloc ? item(kGlinkTx, &txSize) : nullptr;
    gIntentStorage = static_cast<uint8_t *>(IOMallocData(size_t(kMessage) * 8u));
    if (!desc || !tx || !gIntentStorage) {
        gError = -7;
        strlcpy(gText, "CDSP GLINK init failed", sizeof gText);
        shutdownHardwareLocked("glink init failed", false);
        return false;
    }

    // Mirror Linux drivers/rpmsg/qcom_glink_smem.c:342-343: reset owned FIFO indices before probe.
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    d[1] = 0u;   // tx_head
    d[2] = 0u;   // rx_tail
    __asm__ volatile("dsb sy" ::: "memory");
    qcom_glink_init(&gGlink, {&d[1], &d[0], tx, txSize}, {&d[3], &d[2], nullptr, 0}, kickGlink, nullptr);
    gGlink.intent_alloc = allocIntent;
    gGlink.intent_free = freeIntent;
    gGlinkStarted = true;
    gChannel = nullptr;
    __atomic_store_n(&gChannelOnline, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPending, kEvGlink | kEvSmp2p, __ATOMIC_RELEASE);
    __atomic_store_n(&gWorkerStop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWorkerExited, 0u, __ATOMIC_RELEASE);

    thread_t worker = nullptr;
    if (kernel_thread_start(cdspWorkerThread, nullptr, &worker) != KERN_SUCCESS) {
        __atomic_store_n(&gWorkerExited, 1u, __ATOMIC_RELEASE);
        gError = -7;
        strlcpy(gText, "CDSP worker thread failed", sizeof gText);
        shutdownHardwareLocked("worker thread failed", false);
        return false;
    }
    thread_deallocate(worker);

    // Bound the GLINK handshake by the same bring-up budget as SMP2P ready.
    uint64_t channelDeadline = 0;
    clock_interval_to_deadline(kBringUpMs, kMillisecondScale, &channelDeadline);
    while (mach_absolute_time() < channelDeadline) {
        if (linkUp()) break;
        if (__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) break;
        assert_wait_deadline((event_t)(uintptr_t)&gChannelOnline, THREAD_UNINT, channelDeadline);
        if (linkUp() || __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else
            thread_block(THREAD_CONTINUE_NULL);
    }
    if (!linkUp() || __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) {
        gError = -11;
        strlcpy(gText, "CDSP GLINK channel open timeout", sizeof gText);
        shutdownHardwareLocked("glink channel timeout", __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) != 0);
        return false;
    }

    __atomic_fetch_add(&gGeneration, 1u, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&gStartCount, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gRunning, 1u, __ATOMIC_RELEASE);
    gStage = 3;
    snprintf(gText, sizeof gText, "ready %ums bank=%u gen=%u",
             gReadyMs, gSmmuPlan.bank, __atomic_load_n(&gGeneration, __ATOMIC_RELAXED));
    say("CDSP ready in %u ms (bank=%u gen=%u starts=%u)",
        gReadyMs, gSmmuPlan.bank, __atomic_load_n(&gGeneration, __ATOMIC_RELAXED),
        __atomic_load_n(&gStartCount, __ATOMIC_RELAXED));
    return true;
}

uint32_t currentThreadFastRpcTid() {
    const uintptr_t p = reinterpret_cast<uintptr_t>(current_thread());
    const uint32_t h = uint32_t((p >> 4) ^ (p >> 20)) & 0x3fffffffu;
    return h ? (h + 1000u) : 1001u;
}

bool sessionReleasingOrStale(uint32_t sessionId, uint32_t expectedGen) {
    if (!sessionId || !gSessionLock) return false;
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(sessionId);
    const bool stop = !s || s->stale || s->releasing || s->generation != expectedGen;
    IOLockUnlock(gSessionLock);
    return stop;
}

// ---- Core FastRPC invocation with per-call SMMU-mapped packet buffer ----
int invokeRaw(bool kernel, uint32_t sessionId, uint32_t clientId, uint32_t pd, uint32_t handle, uint32_t sc,
              const sm8750cdsp::WireArg *args, uint32_t argCount,
              const uint32_t *pinnedDmaIds, uint32_t pinnedCount,
              uint8_t *const *inlineOuts, uint64_t timeoutNs, int32_t *remoteRetval) {
    using namespace sm8750smmu::stage1;
    InvokeGuard caller;
    if (!caller.admitted) return -ENODEV;
    // Take ownership of caller-pinned DMA IDs immediately so every error exit unpins them.
    sm8750cdsp::invoke::Resources res{};
    res.sessionId = sessionId;
    res.pinnedCount = pinnedCount <= sm8750cdsp::kMaxArgs ? pinnedCount : sm8750cdsp::kMaxArgs;
    for (uint32_t i = 0; i < res.pinnedCount; ++i) res.pinnedDmaIds[i] = pinnedDmaIds[i];

    auto failBeforeSlot = [&](int rc) {
        if (res.pktDesc || res.pinnedCount) reclaimInvokeResources(res, true);
        return rc;
    };

    if (!remoteRetval) return failBeforeSlot(-EINVAL);
    const uint32_t generation = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    IOLockLock(gSessionLock);
    Session *session = findSessionLocked(sessionId);
    const bool current = session && !session->stale && session->generation == generation;
    IOLockUnlock(gSessionLock);
    if (!current) return failBeforeSlot(-ECONNRESET);
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) || !linkUp() || !gSmmuReady)
        return failBeforeSlot(-ENODEV);
    if (__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) return failBeforeSlot(-EIO);

    const uint32_t myGen = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    const uint32_t pktBytes = sm8750cdsp::estimatePacketBytes(sc, args, argCount);
    if (!pktBytes || pktBytes > kMaxInvokePktBytes) return failBeforeSlot(-EINVAL);
    const uint32_t pktPages = pktBytes / kPage;

    IOBufferMemoryDescriptor *pktDesc = nullptr;
    uint8_t *pktVa = nullptr;
    uint32_t pktFirstPage = 0u;
    if (pktPages == 1u) {
        IOLockLock(gDmaLock);
        if (!gRetired.count && gSmmuReady && gPktCacheCount > 0u) {
            const CachedPkt cp = gPktCache[--gPktCacheCount];
            gPktCache[gPktCacheCount] = {};
            pktDesc = cp.desc;
            pktVa = cp.va;
            pktFirstPage = cp.firstPage;
        }
        IOLockUnlock(gDmaLock);
    }

    if (!pktDesc) {
        pktDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut), pktBytes, 0x0000000ffffff000ull);
        if (!pktDesc || pktDesc->prepare() != kIOReturnSuccess) {
            if (pktDesc) pktDesc->release();
            return failBeforeSlot(-ENOMEM);
        }
        pktVa = static_cast<uint8_t *>(pktDesc->getBytesNoCopy());
        if (!pktVa) {
            pktDesc->complete();
            pktDesc->release();
            return failBeforeSlot(-ENOMEM);
        }

        bool gotIova = false, mapped = false, canFreePkt = true;
        IOBufferMemoryDescriptor *freedL3[4]{};
        uint32_t freedL3Count = 0u;
        IOLockLock(gDmaLock);
        gotIova = !gRetired.count && gSmmuReady && gIovaPool.alloc(pktPages, &pktFirstPage, kPktPoolStartPage, kCdspWindow.totalPages());
        if (gotIova) {
            mapped = mapDescriptorToL3Locked(pktDesc, pktFirstPage, pktPages, gSmmuPlan.pasize) && syncSmmuTlb();
            if (!mapped) {
                unmapDynamicRangeLocked(pktFirstPage, pktPages, freedL3, &freedL3Count, 4u);
                if (syncSmmuTlb()) {
                    gIovaPool.release(pktFirstPage, pktPages);
                } else {
                    canFreePkt = false;
                    gRetired.hold(pktDesc, freedL3, freedL3Count);
                    freedL3Count = 0u;
                }
            }
        }
        IOLockUnlock(gDmaLock);
        freeDescriptorList(freedL3, freedL3Count);
        if (!mapped) {
            if (canFreePkt) { pktDesc->complete(); pktDesc->release(); }
            return failBeforeSlot(-ENOMEM);
        }
    }

    res.pktDesc = pktDesc;
    res.pktVa = pktVa;
    res.pktFirstPage = pktFirstPage;
    res.pktPageCount = pktPages;
    res.pktBytes = pktBytes;

    uint32_t slotIdx = 0u;
    uint64_t ctx = 0u;
    IOLockLock(gInvokeLock);
    const bool gotSlot = __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) &&
                         __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) == myGen &&
                         gInvokeTable.allocate(myGen, pd, res, &slotIdx, &ctx);
    IOLockUnlock(gInvokeLock);
    if (!gotSlot) return failBeforeSlot(-EBUSY);

    const uint32_t pktIova = kCdspWindow.iovaBase + pktFirstPage * kPage;
    const uint32_t msgClientId = kernel ? 0u : clientId;
    const uint32_t tid = kernel ? (clientId ? clientId : 1u) : currentThreadFastRpcTid();
    uint8_t msg[sm8750cdsp::kMessageBytes] = {};
    uint32_t inlineOffsets[sm8750cdsp::kMaxArgs] = {};
    uint32_t msgSize = 0u;
    if (!sm8750cdsp::buildInvoke(pktVa, pktBytes, pktIova, msgClientId, tid, ctx, handle, sc,
                                 args, argCount, msg, inlineOffsets, &msgSize)) {
        sm8750cdsp::invoke::Resources undo{};
        IOLockLock(gInvokeLock);
        const bool reclaimed = gInvokeTable.abortUnsent(slotIdx, myGen, &undo);
        IOLockUnlock(gInvokeLock);
        if (reclaimed) reclaimInvokeResources(undo, true);
        return -EINVAL;
    }
    cleanToPoc(pktVa, msgSize);

    if (queueGlinkTx(msg, sizeof msg)) {
        sm8750cdsp::invoke::Resources undo{};
        IOLockLock(gInvokeLock);
        const bool reclaimed = gInvokeTable.abortUnsent(slotIdx, myGen, &undo);
        IOLockUnlock(gInvokeLock);
        if (reclaimed) reclaimInvokeResources(undo, true);
        return -EIO;
    }

    uint64_t deadline = 0;
    clock_interval_to_deadline(uint32_t(timeoutNs / 1000000ull), kMillisecondScale, &deadline);
    const wait_interrupt_t waitMode = kernel ? THREAD_UNINT : THREAD_ABORTSAFE;
    bool interrupted = false;
    for (;;) {
        IOLockLock(gInvokeLock);
        const uint32_t observed = gInvokeEvent;
        IOLockUnlock(gInvokeLock);
        // Never acquire the session lock while armed on a wait queue. The sequence
        // catches a session release between this check and the atomic sleep.
        if (!kernel && sessionReleasingOrStale(sessionId, myGen)) break;
        IOLockLock(gInvokeLock);
        if (gInvokeTable.isCompleted(slotIdx, myGen) ||
            !__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) != myGen ||
            __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) || mach_absolute_time() >= deadline) {
            IOLockUnlock(gInvokeLock);
            break;
        }
        const int wr = observed == gInvokeEvent
            ? IOLockSleepDeadline(gInvokeLock, &gInvokeEvent, deadline, waitMode) : THREAD_AWAKENED;
        IOLockUnlock(gInvokeLock);
        if (wr == THREAD_TIMED_OUT) break;
        if (wr == THREAD_INTERRUPTED) {
            interrupted = true;
            break;
        }
    }

    int32_t rval = -1;
    bool completed = false;
    sm8750cdsp::invoke::Resources ownRes{};
    IOLockLock(gInvokeLock);
    const bool callerReclaims = gInvokeTable.finishOrOrphan(slotIdx, myGen, false, &rval, &completed, &ownRes);
    IOLockUnlock(gInvokeLock);

    if (completed) {
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t inBufs = sm8750cdsp::inBufsOf(sc);
        const uint32_t nbufs = sm8750cdsp::nBufsOf(sc);
        if (inlineOuts) {
            for (uint32_t i = inBufs; i < nbufs; ++i) {
                if (!args[i].isDma && args[i].length && inlineOuts[i])
                    memcpy(inlineOuts[i], ownRes.pktVa + inlineOffsets[i], args[i].length);
            }
        }
        *remoteRetval = rval;
        if (rval != 0) logSmmuFault("fastrpc nonzero retval");
        if (callerReclaims) reclaimInvokeResources(ownRes, true);
        return 0;
    }

    const int rc = interrupted
                       ? -EINTR
                       : (!kernel && sessionReleasingOrStale(sessionId, myGen))
                             ? -ECONNRESET
                             : (__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) ||
                                !__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) ||
                                __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) != myGen)
                                   ? -EIO
                                   : -ETIMEDOUT;
    say("fastrpc: invoke rc=%d handle=%u sc=%#x ctx=%#llx pd=%u (orphaned=%u)",
        rc, handle, sc, (unsigned long long)ctx, pd, callerReclaims ? 0u : 1u);
    logSmmuFault("fastrpc timeout/io");
    if (callerReclaims) reclaimInvokeResources(ownRes, true);
    return rc;
}

int freeDmaInternal(uint32_t sessionId, uint32_t bufId, bool allowDefer);

int releaseSessionInternal(uint32_t sessionId, uint64_t timeoutNs, int32_t *remoteRetval) {
    if (!gSessionLock) return -ENODEV;
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(sessionId);
    if (!s) { IOLockUnlock(gSessionLock); return -ENOENT; }
    const bool attached = s->attached && !s->stale && s->generation == __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    const uint32_t clientId = s->clientId, pd = s->pd;
    s->attached = false;
    IOLockUnlock(gSessionLock);

    int rc = 0;
    int32_t rval = 0;
    if (attached && __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) && linkUp() &&
        !__atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE)) {
        sm8750cdsp::WireArg arg;
        arg.inData = reinterpret_cast<const uint8_t *>(&clientId);
        arg.length = sizeof clientId;
        const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitRelease, 1u, 0u);
        rc = invokeRaw(true, sessionId, clientId, pd, sm8750cdsp::kHandleInit, sc, &arg, 1u,
                       nullptr, 0u, nullptr, timeoutNs, &rval);
    }
    IOLockLock(gSessionLock);
    if (Session *cur = findSessionLocked(sessionId)) cur->releasing = true;
    IOLockUnlock(gSessionLock);
    wakeInvokeWaiters();
    if (remoteRetval) *remoteRetval = rval;
    return rc;
}

int freeDmaInternal(uint32_t sessionId, uint32_t bufId, bool allowDefer) {
    if (!gDmaLock || !bufId) return -EINVAL;
    IOBufferMemoryDescriptor *freedL3[kMaxFreedL3Batch]{};
    uint32_t freedL3Count = 0u;
    IOLockLock(gDmaLock);
    DmaBuf *b = findDmaLocked(sessionId, bufId);
    if (!b) { IOLockUnlock(gDmaLock); return -ENOENT; }
    if (b->busy) {
        if (allowDefer) {
            b->deferredFree = true;
            b->sessionId = 0u;
            IOLockUnlock(gDmaLock);
            return 0;
        }
        IOLockUnlock(gDmaLock);
        return -EBUSY;
    }
    const uint32_t firstPage = b->firstPage, pages = b->pageCount;
    IOBufferMemoryDescriptor *desc = b->desc;
    *b = {};
    if (gDmaCount) --gDmaCount;
    bool synced = true;
    if (gSmmuReady && gPtVa) {
        unmapDynamicRangeLocked(firstPage, pages, freedL3, &freedL3Count, kMaxFreedL3Batch);
        synced = syncSmmuTlb();
        if (synced) gIovaPool.release(firstPage, pages);
        else {
            gRetired.hold(desc, freedL3, freedL3Count);
            freedL3Count = 0u;
        }
    }
    IOLockUnlock(gDmaLock);
    if (synced && desc) { desc->complete(); desc->release(); }
    freeDescriptorList(freedL3, freedL3Count);
    return synced ? 0 : -EIO;
}

}  // namespace

extern "C" void sm8750_cdsp_ipcc_irq(uint32_t id) {
    if (!__atomic_load_n(&gHardwareMapped, __ATOMIC_ACQUIRE)) return;
    if (id == ipccId(kClientCdsp, kSignalSmp2p)) wakeWorker(kEvSmp2p);
    else if (id == ipccId(kClientCdsp, kSignalGlink)) wakeWorker(kEvGlink);
}

extern "C" int sm8750_cdsp_acquire(void) {
    if (!ensureLocks()) return -ENOMEM;
    IOLockLock(gLifeLock);
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLifeLock);
        return -EAGAIN;
    }
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) && __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE))
        shutdownHardwareLocked("fatal", true);
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        if (!bringUpLocked()) {
            const int rc = gError ? -EIO : -ENODEV;
            IOLockUnlock(gLifeLock);
            return rc;
        }
    }
    __atomic_fetch_add(&gActiveClients, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(gLifeLock);
    return 0;
}

extern "C" void sm8750_cdsp_release(void) {
    if (!ensureLocks()) return;
    IOLockLock(gLifeLock);
    uint32_t cur = __atomic_load_n(&gActiveClients, __ATOMIC_ACQUIRE);
    if (cur > 0u) {
        --cur;
        __atomic_store_n(&gActiveClients, cur, __ATOMIC_RELEASE);
    }
    if (cur == 0u && __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        const bool faulted = __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) != 0u;
        shutdownHardwareLocked(faulted ? "fatal" : "idle", faulted);
    }
    IOLockUnlock(gLifeLock);
}

extern "C" int sm8750_cdsp_suspend(void) {
    if (!ensureLocks()) return -ENOMEM;
    // Never queue a sleep behind a firmware boot or a 10 s RPC. The caller
    // cancels this sleep if we cannot take ownership of the transition.
    if (!IOLockTryLock(gLifeLock)) return -EBUSY;
    __atomic_store_n(&gSuspended, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        const bool faulted = __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) != 0u;
        if (!faulted) {
            uint32_t ids[kMaxSessions]{};
            uint32_t count = 0u;
            IOLockLock(gSessionLock);
            for (uint32_t i = 0; i < kMaxSessions; ++i)
                if (gSessions[i].inUse && gSessions[i].attached) ids[count++] = gSessions[i].id;
            IOLockUnlock(gSessionLock);
            for (uint32_t i = 0; i < count; ++i) {
                int32_t ignored = 0;
                (void)releaseSessionInternal(ids[i], kSuspendReleaseNs / count, &ignored);
            }
        }
        shutdownHardwareLocked("suspend", faulted);
    }
    const int rc = gStopFailed ? -EIO : 0;
    IOLockUnlock(gLifeLock);
    return rc;
}

extern "C" void sm8750_cdsp_resume(void) {
    __atomic_store_n(&gSuspended, false, __ATOMIC_RELEASE);
}

extern "C" int sm8750_cdsp_recover(void) {
    if (!ensureLocks()) return -ENOMEM;
    IOLockLock(gLifeLock);
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) || __atomic_load_n(&gActiveClients, __ATOMIC_ACQUIRE) != 1u) {
        IOLockUnlock(gLifeLock);
        return -EBUSY;
    }
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        const bool faulted = __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE) != 0u;
        shutdownHardwareLocked(faulted ? "fatal-recovery" : "recovery", faulted);
    }
    if (gStopFailed || gPtBuf) {
        IOLockUnlock(gLifeLock);
        return -EIO;
    }
    __atomic_store_n(&gFaulted, 0u, __ATOMIC_RELEASE);
    gError = 0;
    int rc = 0;
    if (!bringUpLocked()) rc = -EIO;
    IOLockUnlock(gLifeLock);
    return rc;
}

extern "C" int sm8750_cdsp_session_open(uint32_t *session_id) {
    if (!session_id || !ensureLocks()) return -EINVAL;
    LifeGuard life;
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) return -ENODEV;
    IOLockLock(gSessionLock);
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!gSessions[i].inUse) {
            if (!++gNextSessionId) gNextSessionId = 1u;
            gSessions[i] = {};
            gSessions[i].inUse = true;
            gSessions[i].id = gNextSessionId;
            gSessions[i].clientId = i + 1u;
            gSessions[i].generation = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
            ++gSessionCount;
            *session_id = gSessions[i].id;
            IOLockUnlock(gSessionLock);
            return 0;
        }
    }
    IOLockUnlock(gSessionLock);
    return -EBUSY;
}

extern "C" int sm8750_cdsp_dma_alloc(uint32_t session_id, uint32_t bytes, Sm8750CdspDmaAllocResp *resp) {
    using namespace sm8750smmu::stage1;
    if (!resp || !bytes || bytes > kMaxDmaAllocBytes || !ensureLocks()) return -EINVAL;
    LifeGuard life;
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) || !gSmmuReady) return -ENODEV;

    const uint32_t curGen = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    const bool validSess = s && !s->stale && s->generation == curGen;
    IOLockUnlock(gSessionLock);
    if (!validSess) return s ? -ECONNRESET : -ENOENT;

    const uint32_t size = sm8750cdsp::alignUp(bytes, kPage);
    const uint32_t pages = size / kPage;
    const uint32_t alignPages = size >= (1u << 20) ? 256u : 1u;
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut), size, 0x0000000ffffff000ull);
    if (!desc || desc->prepare() != kIOReturnSuccess) {
        if (desc) desc->release();
        return -ENOMEM;
    }
    uint8_t *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (!va) { desc->complete(); desc->release(); return -ENOMEM; }
    memset(va, 0, size);
    cleanToPoc(va, size);

    IOLockLock(gDmaLock);
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) || !gSmmuReady ||
        __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) != curGen) {
        IOLockUnlock(gDmaLock);
        desc->complete(); desc->release();
        return -ECONNRESET;
    }
    DmaBuf *slot = nullptr;
    for (uint32_t i = 0; i < kMaxDmaBufs; ++i) {
        if (!gDmaBufs[i].inUse) { slot = &gDmaBufs[i]; break; }
    }
    uint32_t firstPage = 0u;
    bool gotIova = false;
    if (slot && !gRetired.count) {
        gotIova = gIovaPool.allocAligned(pages, alignPages, &firstPage, gDmaCursor, kPktPoolStartPage);
        if (!gotIova && gDmaCursor > 0u)
            gotIova = gIovaPool.allocAligned(pages, alignPages, &firstPage, 0u, kPktPoolStartPage);
    }
    if (!slot || !gotIova) {
        IOLockUnlock(gDmaLock);
        desc->complete(); desc->release();
        return -ENOMEM;
    }
    const uint32_t nextCur = firstPage + pages + 1u;
    gDmaCursor = (nextCur < kPktPoolStartPage) ? nextCur : 0u;
    if (!mapDescriptorToL3Locked(desc, firstPage, pages, gSmmuPlan.pasize) || !syncSmmuTlb()) {
        unmapDynamicRangeLocked(firstPage, pages, nullptr, nullptr, 0u);
        const bool synced = syncSmmuTlb();
        if (synced) gIovaPool.release(firstPage, pages);
        else gRetired.hold(desc, nullptr, 0);
        IOLockUnlock(gDmaLock);
        if (synced) { desc->complete(); desc->release(); }
        return -EIO;
    }
    if (!++gNextDmaId) gNextDmaId = 1u;
    *slot = {};
    slot->inUse = true;
    slot->id = gNextDmaId;
    slot->sessionId = session_id;
    slot->generation = curGen;
    slot->firstPage = firstPage;
    slot->pageCount = pages;
    slot->bytes = size;
    slot->desc = desc;
    slot->va = va;
    ++gDmaCount;
    const uint32_t iova = kCdspWindow.iovaBase + firstPage * kPage;
    resp->buf_id = slot->id;
    resp->size = size;
    resp->iova = iova;
    resp->bus_addr = sm8750cdsp::bus(iova);
    IOLockUnlock(gDmaLock);
    return 0;
}

extern "C" int sm8750_cdsp_dma_free(uint32_t session_id, uint32_t buf_id) {
    LifeGuard life;
    if (gStopFailed) return -EIO;
    return freeDmaInternal(session_id, buf_id, false);
}

extern "C" void *sm8750_cdsp_dma_retain_descriptor(uint32_t session_id, uint32_t buf_id) {
    if (!gDmaLock || !buf_id) return nullptr;
    IOLockLock(gDmaLock);
    DmaBuf *b = findDmaLocked(session_id, buf_id);
    IOBufferMemoryDescriptor *desc = (b && b->desc) ? b->desc : nullptr;
    if (desc) desc->retain();
    IOLockUnlock(gDmaLock);
    return desc;
}

extern "C" int sm8750_cdsp_session_release(uint32_t session_id, int32_t *remote_retval) {
    LifeGuard life;
    return releaseSessionInternal(session_id, kInvokeTimeoutNs, remote_retval);
}

extern "C" void sm8750_cdsp_session_close(uint32_t session_id) {
    if (!session_id || !gSessionLock) return;
    LifeGuard life;
    int32_t ignored = 0;
    (void)releaseSessionInternal(session_id, kInvokeTimeoutNs, &ignored);
    if (gDmaLock && !gStopFailed) {
        uint32_t ids[kMaxDmaBufs]{};
        uint32_t count = 0u;
        IOLockLock(gDmaLock);
        for (uint32_t i = 0; i < kMaxDmaBufs; ++i)
            if (gDmaBufs[i].inUse && gDmaBufs[i].sessionId == session_id) ids[count++] = gDmaBufs[i].id;
        IOLockUnlock(gDmaLock);
        for (uint32_t i = 0; i < count; ++i) (void)freeDmaInternal(session_id, ids[i], true);
    }
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (s) {
        *s = {};
        if (gSessionCount) --gSessionCount;
    }
    IOLockUnlock(gSessionLock);
}

extern "C" int sm8750_cdsp_session_init(uint32_t session_id, Sm8750CdspSessionInitResp *resp) {
    if (!resp || !gSessionLock) return -EINVAL;
    LifeGuard life;
    *resp = {};
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) return -ENODEV;
    const uint32_t curGen = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s) { IOLockUnlock(gSessionLock); return -ENOENT; }
    if (s->stale || s->generation != curGen) { IOLockUnlock(gSessionLock); return -ECONNRESET; }
    if (s->attached) { IOLockUnlock(gSessionLock); return -EBUSY; }
    s->releasing = false;
    const uint32_t clientId = s->clientId;
    IOLockUnlock(gSessionLock);

    sm8750cdsp::WireArg arg;
    arg.inData = reinterpret_cast<const uint8_t *>(&clientId);
    arg.length = sizeof clientId;
    const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitAttach, 1u, 0u);
    int32_t rval = -1;
    const int rc = invokeRaw(true, session_id, clientId, sm8750cdsp::kPdRoot, sm8750cdsp::kHandleInit,
                             sc, &arg, 1u, nullptr, 0u, nullptr, kInvokeTimeoutNs, &rval);
    resp->remote_retval = rval;
    resp->client_id = clientId;
    if (rc == 0 && rval == 0) {
        IOLockLock(gSessionLock);
        if (Session *cur = findSessionLocked(session_id)) {
            cur->attached = true;
            cur->pd = sm8750cdsp::kPdRoot;
        }
        IOLockUnlock(gSessionLock);
    }
    return rc;
}

extern "C" int sm8750_cdsp_session_invoke(uint32_t session_id, const Sm8750CdspInvokeReq *req, Sm8750CdspInvokeResp *resp) {
    if (!req || !resp || !gSessionLock || !gDmaLock) return -EINVAL;
    InvokeGuard owner;
    if (!owner.admitted) return -ENODEV;
    *resp = {};
    const uint32_t gen = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s || !s->attached || s->stale || s->generation != gen) {
        IOLockUnlock(gSessionLock);
        return -ENOTCONN;
    }
    const uint32_t clientId = s->clientId;
    IOLockUnlock(gSessionLock);

    // Keep the DSP_UTILITIES count in the kernel packet. Only the result is in user DMA.
    constexpr uint32_t page = sm8750cdsp::kPageBytes;
    constexpr uint32_t count = SM8750_CDSP_MAX_DSP_ATTRS - 1u;
    IOLockLock(gDmaLock);
    DmaBuf *b = findDmaLocked(session_id, req->buf_id);
    if (!b || b->generation != gen || b->busy || b->bytes < page + count * sizeof(uint32_t)) {
        IOLockUnlock(gDmaLock);
        return -EINVAL;
    }
    ++b->busy;
    const uint32_t iova = kCdspWindow.iovaBase + b->firstPage * page;
    cleanToPoc(b->va, page + count * sizeof(uint32_t));
    IOLockUnlock(gDmaLock);
    sm8750cdsp::WireArg args[2];
    args[0].inData = reinterpret_cast<const uint8_t *>(&count);
    args[1].isDma = true;
    args[1].dmaIova = iova;
    args[0].length = sizeof count;
    args[1].dmaOffset = page;
    args[1].length = count * sizeof(uint32_t);
    const uint32_t sc = sm8750cdsp::makeScalars(0u, 0u, 1u, 1u);
    return invokeRaw(false, session_id, clientId, sm8750cdsp::kPdRoot, sm8750cdsp::kHandleDspUtilities,
                     sc, args, 2u, &req->buf_id, 1u, nullptr, kInvokeTimeoutNs, &resp->remote_retval);
}

extern "C" int sm8750_cdsp_get_dsp_info(Sm8750CdspDspInfo *out) {
    if (!out) return -EINVAL;
    *out = {};
    int rc = sm8750_cdsp_acquire();
    if (rc) return rc;
    uint32_t sid = 0u;
    rc = sm8750_cdsp_session_open(&sid);
    if (rc) { sm8750_cdsp_release(); return rc; }

    Sm8750CdspSessionInitResp initResp = {};
    rc = sm8750_cdsp_session_init(sid, &initResp);
    if (rc || initResp.remote_retval) {
        out->remote_retval = initResp.remote_retval;
        sm8750_cdsp_session_close(sid);
        sm8750_cdsp_release();
        return rc;
    }

    const uint32_t capLen = SM8750_CDSP_MAX_DSP_ATTRS - 1u;
    sm8750cdsp::WireArg args[2];
    args[0].inData = reinterpret_cast<const uint8_t *>(&capLen);
    args[0].length = sizeof capLen;
    args[1].length = capLen * sizeof(uint32_t);
    uint8_t *outs[2] = {nullptr, reinterpret_cast<uint8_t *>(&out->attrs[1])};
    const uint32_t sc = sm8750cdsp::makeScalars(0u, 0u, 1u, 1u);
    int32_t rval = -1;
    rc = invokeRaw(true, sid, initResp.client_id, sm8750cdsp::kPdRoot, sm8750cdsp::kHandleDspUtilities,
                   sc, args, 2u, nullptr, 0u, outs, kInvokeTimeoutNs, &rval);
    out->remote_retval = rval;
    out->count = (rc == 0 && rval == 0) ? SM8750_CDSP_MAX_DSP_ATTRS : 0u;
    sm8750_cdsp_session_close(sid);
    sm8750_cdsp_release();
    return rc;
}

extern "C" int sm8750_cdsp_invoke_attach(int32_t *remote_retval) {
    if (!remote_retval) return -EINVAL;
    int rc = sm8750_cdsp_acquire();
    if (rc) return rc;
    uint32_t sid = 0u;
    rc = sm8750_cdsp_session_open(&sid);
    if (rc) { sm8750_cdsp_release(); return rc; }
    Sm8750CdspSessionInitResp resp = {};
    rc = sm8750_cdsp_session_init(sid, &resp);
    *remote_retval = resp.remote_retval;
    sm8750_cdsp_session_close(sid);
    sm8750_cdsp_release();
    return rc;
}

extern "C" void sm8750_cdsp_status(Sm8750CdspStatus *out) {
    if (!out) return;
    *out = {};
    out->version = SM8750_CDSP_STATUS_VERSION;
    if (!ensureLocks()) { out->error = -ENOMEM; return; }
    LifeGuard life;
    out->stage = gStage;
    out->error = gError;
    out->running = __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE);
    out->suspended = __atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ? 1u : 0u;
    out->faulted = __atomic_load_n(&gFaulted, __ATOMIC_ACQUIRE);
    out->generation = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    out->start_count = __atomic_load_n(&gStartCount, __ATOMIC_RELAXED);
    out->stop_count = __atomic_load_n(&gStopCount, __ATOMIC_RELAXED);
    out->active_clients = __atomic_load_n(&gActiveClients, __ATOMIC_RELAXED);
    out->slave_bits = __atomic_load_n(&gSlave, __ATOMIC_ACQUIRE);
    out->glink_up = out->running && linkUp();
    out->glink_version = out->running ? __atomic_load_n(&gLinkVersion, __ATOMIC_ACQUIRE) : 0u;
    out->rx_messages = out->running ? __atomic_load_n(&gRxCount, __ATOMIC_ACQUIRE) : 0u;
    out->tx_messages = out->running ? __atomic_load_n(&gTxCount, __ATOMIC_ACQUIRE) : 0u;
    out->ready_ms = gReadyMs;
    out->cdsp_kib = gCdspKib;
    out->fatal_count = __atomic_load_n(&gFatalCount, __ATOMIC_RELAXED);
    out->smmu_bank = gSmmuReady ? gSmmuPlan.bank : 0u;
    out->iova_base = gSmmuReady ? kCdspWindow.iovaBase : 0u;
    out->iova_bytes = gSmmuReady ? kCdspWindow.windowBytes() : 0u;
    IOLockLock(gSessionLock);
    out->active_sessions = gSessionCount;
    IOLockUnlock(gSessionLock);
    IOLockLock(gDmaLock);
    out->dma_buffers = gDmaCount;
    out->pending_descriptors = gRetired.count;
    IOLockUnlock(gDmaLock);
    IOLockLock(gInvokeLock);
    out->inflight_invokes = gInvokeTable.inflight;
    out->orphaned_invokes = gInvokeTable.orphaned;
    out->late_responses = gInvokeTable.lateResponses;
    IOLockUnlock(gInvokeLock);
    out->cdsp_span = gCdspSpan;
    strlcpy(out->text, gText, sizeof out->text);
}
