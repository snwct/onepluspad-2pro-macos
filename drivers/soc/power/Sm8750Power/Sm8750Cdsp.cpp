// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 CDSP lifecycle, GLINK transport, APPS SMMU stage-1 DMA engine, and
// FastRPC session/invoke bridge. Hardware facts follow linux-sm8750's
// sm8750.dtsi, qcom_q6v5_pas.c, qcom_q6v5.c, icc/sm8750.c, and fastrpc.c.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <string.h>
#include <stdarg.h>
#include <LogLine.h>
#include "Sm8750Cdsp.h"
#include "Sm8750CdspSmmu.h"
#include "Sm8750CdspWire.h"
#include "Sm8750Adsp.h"
#include "Sm8750DspMemory.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#define SM8750_SCM_LOCK_KERNEL 1
#include "Sm8750ScmLock.h"
#include "Sm8750SmmuLock.h"

struct Message { uint32_t length; uint8_t data[4096]; };
struct Sm8750CdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intentSize, intentCount;
    int initiator;
    Sm8750CdspClient client{};
    void *context = nullptr;
    QcomGlinkChannel *glink = nullptr;
    uint8_t *storage = nullptr;
    Message tx[8]{};
    uint32_t head = 0, tail = 0;
};

extern "C" {
boolean_t pmap_valid_address(uint64_t addr);
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
kern_return_t sm8750_rpmh_proxy_arc(uint32_t addr, uint32_t level);
}

namespace {
// Hardware facts from linux-sm8750 (sm8750.dtsi, qcom-ipcc.h, qcom_q6v5_pas.c):
// - SMEM 0x81d00000 + 0x200000 with TCSR hwlock 3 (0x1f40000 + 3 * 0x1000 = 0x1f43000)
// - smp2p-cdsp: SMEM items 94 (in), 432 (out), remote_pid 5, IPCC_CLIENT_CDSP = 6
// - remoteproc@32300000: PAS 18 (cdsp.mdt), DTB PAS 0x25 (cdsp_dtb.mdt), crash SMEM 601
// - memory-region: cdsp@9d200000 (25 MiB), q6-cdsp-dtb@9eb00000 (512 KiB), global-sync@82600000 (1 MiB)
// - interconnects: nsp_noc MASTER_CDSP_PROC -> mc_virt SLAVE_EBI1 (BCM CO0 enable_mask BIT(0))
// - proxy power domains: cx.lvl, mxc.lvl, nsp.lvl; AOSS QMP load_state "cdsp"
constexpr uint64_t kSmem = 0x81d00000ull, kSmemSize = 0x200000ull;
constexpr uint64_t kMutex = 0x1f43000ull, kIpcc = 0x406000ull, kAoss = 0xc300000ull;
constexpr uint64_t kCmdDb = 0x81c60000ull, kCmdDbSize = 0x20000ull;
constexpr uint64_t kCdspBase = SM8750_DSP_MEMORY_BASE, kCdspSize = SM8750_DSP_MEMORY_BYTES;
constexpr uint64_t kDtbBase = 0x9eb00000ull, kDtbSize = 0x80000ull;
constexpr uint64_t kGlobalSyncBase = 0x82600000ull, kGlobalSyncSize = 0x100000ull;
constexpr uint32_t kPasCdsp = 18u, kPasDtb = 0x25u, kRemotePid = 5u;
constexpr uint16_t kItemIn = 94u, kItemOut = 432u, kItemCrash = 601u;
constexpr uint16_t kGlinkDesc = 478u, kGlinkTx = 479u, kGlinkRx = 480u;
constexpr uint32_t kGlinkFifo = 0x4000u;
constexpr uint32_t kIpccSend = 0x0cu, kIpccRecvEnable = 0x14u;
constexpr uint32_t kClientCdsp = 6u, kSignalGlink = 0u, kSignalSmp2p = 2u;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvGlink = 1u, kEvSmp2p = 2u, kEvSend = 4u;
constexpr uint32_t kQueue = 8u, kMessage = 4096u;
constexpr uint32_t kSmmu = 0x15000000u, kSmmuBytes = 0x100000u;
constexpr uint32_t kBcmCo0On = 0x60000001u, kBcmCo0Off = 0x40000000u;

/* CDSP SMMU stage-1 DMA layout:
 * - Pages [0..64) (256 KiB at IOVA 0x40000000): dedicated kernel FastRPC invoke packet buffer.
 * - Page 64: unmapped guard page.
 * - Pages [65..8192) (~31.7 MiB): dynamic user/session DMA buffers with 1 trailing guard page each. */
constexpr uint32_t kInvokePages = 64u;
constexpr uint32_t kInvokeBytes = kInvokePages * sm8750cdsp::smmu::kPage;
constexpr uint32_t kDynFirstPage = kInvokePages + 1u;
constexpr uint32_t kMaxDmaBufs = 32u;
constexpr uint32_t kMaxDmaAllocBytes = 16u << 20;
constexpr uint32_t kMaxSessions = 8u;
constexpr uint64_t kInvokeTimeoutNs = 10000000000ull; /* Linux fastrpc.c: 10 * HZ */

constexpr uint32_t ipccId(uint32_t client, uint32_t signal) { return client << 16 | signal; }

struct Window { IOMemoryMap *map = nullptr; volatile uint8_t *va = nullptr; };
Window gSmemW, gMutexW, gIpccW, gAossW;

/* APPS SMMU stage-1 context bank state. */
IOMemoryMap *gSmmuMap;
uintptr_t gSmmuVa;
sm8750cdsp::smmu::Plan gSmmuPlan;
bool gSmmuReady;
IOBufferMemoryDescriptor *gPtBuf;
uint64_t *gPtVa;
uint64_t gPtPa;
IOBufferMemoryDescriptor *gInvokeBuf;
uint8_t *gInvokeVa;
sm8750cdsp::smmu::IovaPool gIovaPool;

struct DmaBuf {
    bool inUse = false;
    uint32_t id = 0;
    uint32_t sessionId = 0;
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

struct Session {
    bool inUse = false;
    uint32_t id = 0;
    uint32_t clientId = 0;
    uint32_t pd = 0;
    bool attached = false;
    uint32_t imemBufId = 0;
};
Session gSessions[kMaxSessions];
uint32_t gNextSessionId;
uint32_t gSessionCount;

QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
QcomGlink gGlink;
QcomQmp gQmp;
QcomGlinkChannel *gChannel;
bool gPartReady, gStarted, gGlinkStarted, gDoorbells, gHandedOver;
bool gCo0Voted, gArcsVoted, gQmpOn;
uint32_t gCo0Addr, gArcAddrs[3];
uint64_t gCdspSpan;
int gStopEntry = -1;
volatile uint32_t gPending, gSlave, gCdspIrqs;
volatile uint32_t gRpcResponses;
volatile uint64_t gRpcResponseCtx;
volatile int32_t gRpcResponseValue;
uint32_t gRpcSequence;
thread_t gThread;
IOLock *gLock;
IOLock *gRpcLock;
IOLock *gDmaLock;
IOLock *gSessionLock;
SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagCdsp, "Sm8750Cdsp");
Sm8750Scm gScm;
IOLock *gScmLock;
IOLock *gPowerLock;
volatile int32_t gStage, gError;
volatile uint32_t gReadyMs, gCdspKib, gFatalCount;
char gText[96];

Sm8750CdspChannel gClient;

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) { va_list ap; va_start(ap, fmt); erhai_log::vlogf("Sm8750Cdsp: ", fmt, ap); va_end(ap); }
void wr(const Window &w, uint64_t at, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory"); }
uint32_t rd(const Window &w, uint64_t at) { return *reinterpret_cast<volatile uint32_t *>(w.va + at); }
void cleanToPoc(const void *start, size_t length) {
    if (!start || !length) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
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
void unmapWindow(Window &w) { if (w.map) w.map->release(); w = {}; }
uint32_t smmuRead(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off); }
void smmuWrite(uint32_t off, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off) = value; __asm__ volatile("dsb sy" ::: "memory"); }

bool mapDescriptorToL3(IOBufferMemoryDescriptor *desc, uint32_t firstPage, uint32_t pageCount, unsigned pasize) {
    using namespace sm8750cdsp::smmu;
    if (!desc || !gPtVa || !pageCount || firstPage >= kTotalPages || pageCount > kTotalPages - firstPage) return false;
    uint64_t *l3 = gPtVa + 1024;
    const unsigned bits = pasize > 5u ? 48u : kPaBits[pasize];
    uint32_t mapped = 0;
    IOByteCount off = 0;
    const IOByteCount total = IOByteCount(pageCount) * kPage;
    while (off < total && mapped < pageCount) {
        IOByteCount segLen = 0;
        const uint64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & (kPage - 1)) || segLen < kPage) {
            unmapPages(gPtVa, firstPage, mapped);
            return false;
        }
        const uint64_t rem = total - off;
        if (segLen > rem) segLen = rem;
        const uint32_t segPages = uint32_t(segLen / kPage);
        for (uint32_t i = 0; i < segPages && mapped < pageCount; ++i) {
            const uint64_t p = pa + uint64_t(i) * kPage;
            if ((p + kPage - 1) >> bits) {
                unmapPages(gPtVa, firstPage, mapped);
                return false;
            }
            l3[firstPage + mapped++] = (p & kOutMask) | kDescPageCoherent;
        }
        off += IOByteCount(segPages) * kPage;
    }
    if (mapped != pageCount) {
        unmapPages(gPtVa, firstPage, mapped);
        return false;
    }
    cleanToPoc(l3 + firstPage, size_t(pageCount) * sizeof(uint64_t));
    return true;
}

bool syncSmmuTlb() {
    if (!gSmmuReady || !gSmmuVa) return false;
    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) return false;
    const uint64_t deadline = sm8750_adsp_now_ms() + 100;
    return sm8750cdsp::smmu::syncContextTlb(gSmmuPlan, smmuRead, smmuWrite,
                                            [deadline] { return sm8750_adsp_now_ms() >= deadline; });
}

void logSmmuFault(const char *why) {
    if (!gSmmuReady || !gSmmuVa) return;
    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) return;
    const sm8750cdsp::smmu::Fault f = sm8750cdsp::smmu::readFault(gSmmuPlan, smmuRead);
    say("smmu fault (%s): bank=%u fsr=%#x far=%#x%08x fsynr0=%#x gfsr=%#x gfsynr0=%#x",
        why, gSmmuPlan.bank, f.fsr, f.farHi, f.farLo, f.fsynr0, f.gfsr, f.gfsynr0);
    if (f.fsr & sm8750cdsp::smmu::kFsrFaults)
        smmuWrite(gSmmuPlan.cb + sm8750cdsp::smmu::kCbFsr, f.fsr & sm8750cdsp::smmu::kFsrFaults);
}

bool prepareSmmu() {
    using namespace sm8750cdsp::smmu;
    IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
    gSmmuMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!gSmmuMap) { strlcpy(gText, "CDSP SMMU map failed", sizeof gText); return false; }
    gSmmuVa = uintptr_t(gSmmuMap->getVirtualAddress());

    gPtBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        kTableBytes, 0x0000000ffffff000ull);
    if (!gPtBuf || gPtBuf->prepare() != kIOReturnSuccess) {
        strlcpy(gText, "CDSP SMMU page table alloc failed", sizeof gText);
        return false;
    }
    IOByteCount ptLen = 0;
    gPtPa = gPtBuf->getPhysicalSegment(0, &ptLen, kIOMemoryMapperNone);
    gPtVa = static_cast<uint64_t *>(gPtBuf->getBytesNoCopy());
    if (!gPtVa || !gPtPa || ptLen < kTableBytes || !initPageTables(gPtVa, gPtPa)) {
        strlcpy(gText, "CDSP SMMU page table init failed", sizeof gText);
        return false;
    }

    gInvokeBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut, kInvokeBytes, 0x0000000ffffff000ull);
    if (!gInvokeBuf || gInvokeBuf->prepare() != kIOReturnSuccess) {
        strlcpy(gText, "CDSP invoke DMA buffer alloc failed", sizeof gText);
        return false;
    }
    gInvokeVa = static_cast<uint8_t *>(gInvokeBuf->getBytesNoCopy());
    if (!gInvokeVa) { strlcpy(gText, "CDSP invoke DMA buffer VA missing", sizeof gText); return false; }
    memset(gInvokeVa, 0, kInvokeBytes);
    cleanToPoc(gInvokeVa, kInvokeBytes);

    uint32_t invokeFirst = 0;
    if (!gIovaPool.alloc(kInvokePages, &invokeFirst, 0u) || invokeFirst != 0u) {
        strlcpy(gText, "CDSP invoke IOVA reserve failed", sizeof gText);
        return false;
    }

    Sm8750AppsSmmuGuard guard(0x43445350u);
    if (!guard.held) { strlcpy(gText, "CDSP SMMU lock timeout", sizeof gText); return false; }
    gSmmuPlan = plan(kSmmuBytes, smmuRead);
    if (gSmmuPlan.error) {
        snprintf(gText, sizeof gText, "CDSP SMMU plan: %s", gSmmuPlan.error);
        return false;
    }
    if (!mapDescriptorToL3(gInvokeBuf, invokeFirst, kInvokePages, gSmmuPlan.pasize)) {
        strlcpy(gText, "CDSP invoke L3 map failed", sizeof gText);
        return false;
    }
    cleanToPoc(gPtVa, kTableBytes);
    const uint64_t deadline = sm8750_adsp_now_ms() + 100;
    const char *err = apply(gSmmuPlan, gPtPa, smmuRead, smmuWrite,
                            [deadline] { return sm8750_adsp_now_ms() >= deadline; });
    if (err) {
        snprintf(gText, sizeof gText, "CDSP SMMU apply: %s", err);
        return false;
    }
    gSmmuReady = true;
    say("smmu: stage-1 bank=%u matches=%u iova=%#x+%#x pt_pa=%#llx invoke_pa0=%#llx",
        gSmmuPlan.bank, gSmmuPlan.matchCount, kIovaBase, kWindowBytes,
        (unsigned long long)gPtPa, (unsigned long long)walk(gPtVa, gPtPa, kIovaBase));
    return true;
}

void wake(uint32_t bits) { __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE); thread_wakeup_prim((event_t)(uintptr_t)&gPending, FALSE, THREAD_AWAKENED); }
bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutexW, 0, 1);
        if (rd(gMutexW, 0) == 1) return true;
        // Linux reference: drivers/soc/power/Sm8750Power/Sm8750Adsp.cpp lockSmem, 10 us retry.
        IODelay(10);
    }
    return false;
}
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    wr(gMutexW, 0, 0);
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
void logPartitionItems() {
    if (!gPartReady) return;
    const uint32_t end = qcom_smem_read32(&gSmem, gPart.offset + 12);
    const uint32_t cached = qcom_smem_read32(&gSmem, gPart.offset + 16);
    uint32_t at = 32u, count = 0;
    char ids[64] = {};
    size_t pos = 0;
    while (at + 16u <= end && count < 16u) {
        const uint32_t w0 = qcom_smem_read32(&gSmem, gPart.offset + at);
        const uint32_t sz = qcom_smem_read32(&gSmem, gPart.offset + at + 4);
        const uint32_t pads = qcom_smem_read32(&gSmem, gPart.offset + at + 8);
        if ((w0 & 0xffffu) != 0xa5a5u) break;
        const uint32_t id = w0 >> 16;
        const int n = snprintf(ids + pos, sizeof ids - pos, "%s%u", count ? "," : "", id);
        if (n > 0 && pos + (size_t)n < sizeof ids) pos += (size_t)n;
        const uint32_t step = 16u + (pads >> 16) + sz;
        if (!step || at + step > end) break;
        at += step;
        ++count;
    }
    say("smem part(0,%u) off=%#x sz=%#x uncached=%#x cached=%#x items=[%s] irqs=%u",
        kRemotePid, gPart.offset, gPart.size, end, cached, ids,
        __atomic_load_n(&gCdspIrqs, __ATOMIC_RELAXED));
}

uint64_t nowUs(void *) { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000; }
// Source: drivers/common/scm/Sm8750Scm.h Sm8750ScmOps::sleep_us (microseconds).
void sleepUs(void *, uint32_t us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); }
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
void shutdownPas(uint32_t pas) {
    const uint64_t args[4] = {pas, 0, 0, 0};
    char what[32];
    snprintf(what, sizeof what, "PAS %u shutdown", pas);
    (void)secureCall(what, [&](Sm8750SmcResult *r) {
        return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r);
    });
}
bool assignGlobalSync() {
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        4096, 0xfffffffffffff000ull);
    if (!buf || buf->prepare() != kIOReturnSuccess) {
        if (buf) buf->release();
        strlcpy(gText, "CDSP assign_mem buffer alloc failed", sizeof gText);
        return false;
    }
    uint8_t *va = static_cast<uint8_t *>(buf->getBytesNoCopy());
    const uint64_t phys = buf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!phys || (phys & 0xfff)) {
        buf->release();
        strlcpy(gText, "CDSP assign_mem bad phys", sizeof gText);
        return false;
    }
    uint64_t regArgs[4] = {};
    sm8750cdsp::buildAssignMemSharedPage(va, phys, kGlobalSyncBase, kGlobalSyncSize, sm8750cdsp::kVmidCdsp, regArgs);
    cleanToPoc(va, 4096);
    const bool ok = secureCall("MP assign global_sync", [&](Sm8750SmcResult *r) {
        return Sm8750ScmCallExt(&gScm, SM8750_SCM_MP_ASSIGN, sm8750cdsp::kMpAssignArginfo, regArgs, 1, r);
    });
    buf->complete();
    buf->release();
    return ok;
}

struct Image { void *file = nullptr; uint64_t size = 0; QcomMdtImage mdt{}; IOBufferMemoryDescriptor *meta = nullptr; };
void release(Image &i) {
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
    i.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                               bytes, 0xfffffffffffff000ull);
    if (!i.meta || i.meta->prepare() != kIOReturnSuccess) return false;
    uint8_t *va = static_cast<uint8_t *>(i.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&i.mdt, sm8750_fw_read, i.file, va, bytes)) return false;
    cleanToPoc(va, bytes);
    *phys = i.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    return *phys && !(*phys & 0xfff);
}
void copyOut(volatile uint8_t *to, const uint8_t *from, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) { *to++ = *from++; --n; }
    for (; n >= 8; n -= 8, to += 8, from += 8) {
        uint64_t v;
        memcpy(&v, from, 8);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}
void zeroOut(volatile uint8_t *to, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) { *to++ = 0; --n; }
    for (; n >= 8; n -= 8, to += 8) *reinterpret_cast<volatile uint64_t *>(to) = 0;
    while (n--) *to++ = 0;
}
bool loadSegments(Image &i, uint64_t base, uint64_t size) {
    const uint64_t span = i.mdt.relocatable ? qcom_mdt_span(&i.mdt) : size;
    if (span < size) size = span;
    for (uint64_t off = 0; off < size; off += 4096) {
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
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(256 * 1024));
    bool ok = bounce != nullptr;
    unsigned written = 0;
    for (unsigned n = 0; ok && n < i.mdt.count; ++n) {
        const QcomMdtSegment &s = i.mdt.segment[n];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&i.mdt, n, base, size, &at)) { ok = false; break; }
        for (uint64_t done = 0; ok && done < s.file_size;) {
            const uint32_t part = (uint32_t)((s.file_size - done) < 256 * 1024 ? s.file_size - done : 256 * 1024);
            if (sm8750_fw_read(i.file, s.file_offset + done, bounce, part)) { ok = false; break; }
            copyOut(va + at + done, bounce, part);
            done += part;
        }
        if (ok && s.memory_size > s.file_size) zeroOut(va + at + s.file_size, s.memory_size - s.file_size);
        ++written;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, 256 * 1024);
    map->release();
    say("carveout %#llx + %#llx: %u segments written (%s)", (unsigned long long)base, (unsigned long long)size,
        written, ok ? "ok" : "FAILED");
    return ok;
}
bool startImage(Image &i, const char *name, uint32_t pas, uint64_t base, uint64_t size) {
    const uint64_t span = qcom_mdt_span(&i.mdt);
    say("image %s: pas=%u reloc=%u segs=%u min=%#llx max=%#llx span=%#llx region=%#llx+%#llx",
        name, pas, i.mdt.relocatable, i.mdt.count, (unsigned long long)i.mdt.min_address,
        (unsigned long long)i.mdt.max_address, (unsigned long long)span,
        (unsigned long long)base, (unsigned long long)size);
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

void kick(void *) { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(kClientCdsp, kSignalGlink)); }
void kickAop(void *) { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(0u, 0u)); }
void kickSmp2p() { if (gIpccW.va) wr(gIpccW, kIpccSend, ipccId(kClientCdsp, kSignalSmp2p)); }
uint8_t *allocIntent(uint32_t size) { return static_cast<uint8_t *>(IOMallocData(size)); }
void freeIntent(uint8_t *data, uint32_t size) { IOFreeData(data, size); }
void channelState(void *context, QcomGlinkChannel *, int up) {
    Sm8750CdspChannel *c = static_cast<Sm8750CdspChannel *>(context);
    say("glink channel %s %s", c->name, up ? "up" : "down");
    c->client.state(c->context, up);
}
void channelReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    Sm8750CdspChannel *c = static_cast<Sm8750CdspChannel *>(context);
    c->client.receive(c->context, data, length);
}
void rpcState(void *context, int up) { (void)context; if (up) wake(kEvGlink); }
void rpcReceive(void *context, const uint8_t *data, uint32_t length) {
    (void)context;
    uint64_t ctx = 0; int32_t value = 0;
    if (!sm8750cdsp::response(data, length, &ctx, &value)) {
        say("fastrpc: short rx len=%u", length);
        return;
    }
    if (ctx == sm8750cdsp::kPdNotifyCtx) {
        say("fastrpc: dropped PD notify sentinel retval=%#x", (unsigned)value);
        return;
    }
    __atomic_store_n(&gRpcResponseCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gRpcResponseValue, value, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gRpcResponses, 1u, __ATOMIC_RELEASE);
    thread_wakeup_prim((event_t)(uintptr_t)&gRpcResponses, FALSE, THREAD_AWAKENED);
}
void pollLink() {
    if (!gGlinkStarted) return;
    qcom_glink_poll(&gGlink);
    if (gGlink.rx.head && gGlink.rx.tail && *gGlink.rx.head != *gGlink.rx.tail) wake(kEvGlink);
}
bool qmpStepUntil(int wanted, uint32_t timeoutMs) {
    const uint64_t deadline = sm8750_adsp_now_ms() + timeoutMs;
    while (sm8750_adsp_now_ms() < deadline) {
        const int state = qcom_qmp_step(&gQmp);
        if (state == wanted) return true;
        if (state < 0) return false;
        // Source: drivers/soc/qcom/qcom_aoss.c qmp_send 1 ms polling interval.
        IOSleep(1);
    }
    return false;
}
void sendLoadStateOff() {
    if (!gQmpOn || !gPowerLock) return;
    IOLockLock(gPowerLock);
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400, kickAop, nullptr);
    if (qmpStepUntil(QcomQmpOpen, 1000) &&
        qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: cdsp, val: off}") == QcomQmpSending)
        (void)qmpStepUntil(QcomQmpOpen, 1000);
    gQmpOn = false;
    IOLockUnlock(gPowerLock);
}
void releaseProxyPower(const char *why) {
    if (gArcsVoted) {
        for (unsigned i = 0; i < 3; ++i) {
            if (gArcAddrs[i]) {
                const kern_return_t kr = sm8750_rpmh_proxy_arc(gArcAddrs[i], 0xffffffffu);
                say("rpmh: release proxy arc[%u] %#x (%s) kr=%d", i, gArcAddrs[i], why, kr);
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
void serviceSmp2p() {
    if (!gP2p.in) {
        volatile uint8_t *in = item(kItemIn);
        if (!in) return;
        gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        say("smp2p: inbound item %u appeared", kItemIn);
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    if (value != gSlave) say("smp2p: slave-kernel %#x -> %#x", gSlave, value);
    gSlave = value;
    if (changed & value & kFatal) {
        __atomic_add_fetch(&gFatalCount, 1u, __ATOMIC_RELAXED);
        char crash[80];
        readCrashReason(crash, sizeof crash);
        say("smp2p: FATAL (crash=\"%s\")", crash);
    }
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        say("smp2p: handover received, releasing proxy votes");
        releaseProxyPower("handover");
    }
}
void enableDoorbells() {
    wr(gIpccW, kIpccRecvEnable, ipccId(0u, 0u));
    wr(gIpccW, kIpccRecvEnable, ipccId(kClientCdsp, kSignalSmp2p));
    wr(gIpccW, kIpccRecvEnable, ipccId(kClientCdsp, kSignalGlink));
    gDoorbells = true;
}
bool readCmdDb(uint8_t *copy) {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize; i += 4) {
        const uint32_t w = rd(db, i);
        memcpy(copy + i, &w, 4);
    }
    unmapWindow(db);
    return true;
}
bool preparePower() {
    if (!gPowerLock) gPowerLock = IOLockAlloc();
    if (!gPowerLock) { strlcpy(gText, "CDSP power lock allocation failed", sizeof gText); return false; }

    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db || !readCmdDb(db)) {
        if (db) IOFreeData(db, kCmdDbSize);
        strlcpy(gText, "CDSP cmd-db read failed", sizeof gText);
        return false;
    }

    QcomRpmhResource co0 = {};
    if (qcom_cmd_db_find(db, kCmdDbSize, "CO0", &co0)) {
        IOFreeData(db, kCmdDbSize);
        strlcpy(gText, "CDSP cmd-db CO0 missing", sizeof gText);
        return false;
    }
    gCo0Addr = co0.address;
    const sm8750_rpmh_cmd co0Cmd = {gCo0Addr, kBcmCo0On, 1u};
    const int co0Kr = sm8750_rpmh_write_batch(0u, &co0Cmd, 1u);
    say("rpmh: BCM CO0 %#x = %#x kr=%d", gCo0Addr, kBcmCo0On, co0Kr);
    if (co0Kr != KERN_SUCCESS) {
        IOFreeData(db, kCmdDbSize);
        snprintf(gText, sizeof gText, "CDSP BCM CO0 vote failed kr=%d", co0Kr);
        return false;
    }
    gCo0Voted = true;

    IOLockLock(gPowerLock);
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400, kickAop, nullptr);
    if (!qmpStepUntil(QcomQmpOpen, 1000)) {
        IOLockUnlock(gPowerLock);
        IOFreeData(db, kCmdDbSize);
        strlcpy(gText, "CDSP AOSS QMP open failed", sizeof gText);
        return false;
    }
    if (qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: cdsp, val: on}") != QcomQmpSending ||
        !qmpStepUntil(QcomQmpOpen, 1000)) {
        qcom_qmp_abandon(&gQmp);
        IOLockUnlock(gPowerLock);
        IOFreeData(db, kCmdDbSize);
        strlcpy(gText, "CDSP AOSS load_state failed", sizeof gText);
        return false;
    }
    gQmpOn = true;
    IOLockUnlock(gPowerLock);
    say("qmp: load_state=cdsp on acked");

    const char *const names[3] = {"cx.lvl", "mxc.lvl", "nsp.lvl"};
    for (unsigned i = 0; i < 3; ++i) {
        QcomRpmhResource resource = {};
        uint32_t index = 0;
        if (qcom_cmd_db_find(db, kCmdDbSize, names[i], &resource) ||
            qcom_rpmh_level_index(&resource, 0xffffffffu, &index)) {
            IOFreeData(db, kCmdDbSize);
            snprintf(gText, sizeof gText, "CDSP cmd-db missing: %s", names[i]);
            return false;
        }
        gArcAddrs[i] = resource.address;
        const kern_return_t kr = sm8750_rpmh_proxy_arc(resource.address, index);
        say("rpmh: proxy %s addr=%#x levels=%u idx=%u top=%u kr=%d",
            names[i], resource.address, resource.level_count, index,
            resource.level_count ? resource.levels[resource.level_count - 1] : 0, kr);
        if (kr != kIOReturnSuccess) {
            IOFreeData(db, kCmdDbSize);
            snprintf(gText, sizeof gText, "CDSP proxy vote failed: %s kr=%d", names[i], kr);
            return false;
        }
        gArcsVoted = true;
    }
    IOFreeData(db, kCmdDbSize);
    return true;
}

/* ---- Core FastRPC invocation over GLINK + SMMU stage-1 ---- */
int invokeRaw(bool kernel, uint32_t clientId, uint32_t pd, uint32_t handle, uint32_t sc,
              const sm8750cdsp::WireArg *args, uint32_t argCount,
              uint8_t *const *inlineOuts, int32_t *remoteRetval) {
    if (!remoteRetval || !gStarted || !gChannel || !gChannel->up || !gSmmuReady || !gInvokeVa || !gRpcLock)
        return -ENODEV;
    if (gFatalCount) return -EIO;
    IOLockLock(gRpcLock);
    const uint32_t seq = ++gRpcSequence;
    const uint32_t slot = (seq & 0x7fu) + 1u;
    const uint64_t ctx = sm8750cdsp::makeCtx(seq, slot, pd);
    const uint32_t msgClientId = kernel ? 0u : clientId;
    const uint32_t tid = clientId ? clientId : 1u;
    uint8_t msg[sm8750cdsp::kMessageBytes] = {};
    uint32_t inlineOffsets[sm8750cdsp::kMaxArgs] = {};
    uint32_t msgSize = 0;
    if (!sm8750cdsp::buildInvoke(gInvokeVa, kInvokeBytes, sm8750cdsp::smmu::kIovaBase,
                                 msgClientId, tid, ctx, handle, sc, args, argCount,
                                 msg, inlineOffsets, &msgSize)) {
        IOLockUnlock(gRpcLock);
        return -EINVAL;
    }
    cleanToPoc(gInvokeVa, msgSize);
    uint32_t seen = __atomic_load_n(&gRpcResponses, __ATOMIC_ACQUIRE);
    if (sm8750_cdsp_send(&gClient, msg, sizeof msg)) {
        IOLockUnlock(gRpcLock);
        return -EIO;
    }
    const uint64_t begin = mach_absolute_time();
    int rc = -ETIMEDOUT;
    int32_t rval = -1;
    for (;;) {
        const uint32_t cur = __atomic_load_n(&gRpcResponses, __ATOMIC_ACQUIRE);
        if (cur != seen) {
            seen = cur;
            const uint64_t rctx = __atomic_load_n(&gRpcResponseCtx, __ATOMIC_ACQUIRE);
            if (rctx == ctx) {
                rval = __atomic_load_n(&gRpcResponseValue, __ATOMIC_ACQUIRE);
                rc = 0;
                break;
            }
            say("fastrpc: stray response ctx=%#llx expected=%#llx", (unsigned long long)rctx, (unsigned long long)ctx);
        }
        if (gFatalCount) { rc = -EIO; break; }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns);
        if (ns >= kInvokeTimeoutNs) break;
        uint32_t waitMs = uint32_t((kInvokeTimeoutNs - ns) / 1000000ull);
        if (waitMs > 50u) waitMs = 50u;
        if (!waitMs) waitMs = 1u;
        uint64_t deadline;
        clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
        assert_wait_deadline((event_t)(uintptr_t)&gRpcResponses, THREAD_UNINT, deadline);
        thread_block(THREAD_CONTINUE_NULL);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (rc == 0) {
        const uint32_t inBufs = sm8750cdsp::inBufsOf(sc);
        const uint32_t nbufs = sm8750cdsp::nBufsOf(sc);
        if (inlineOuts) {
            for (uint32_t i = inBufs; i < nbufs; ++i) {
                if (!args[i].isDma && args[i].length && inlineOuts[i])
                    memcpy(inlineOuts[i], gInvokeVa + inlineOffsets[i], args[i].length);
            }
        }
        *remoteRetval = rval;
        if (rval != 0) logSmmuFault("fastrpc nonzero retval");
    } else {
        say("fastrpc: invoke rc=%d handle=%u sc=%#x ctx=%#llx pd=%u",
            rc, handle, sc, (unsigned long long)ctx, pd);
        logSmmuFault("fastrpc timeout/io");
    }
    IOLockUnlock(gRpcLock);
    return rc;
}

DmaBuf *findDmaLocked(uint32_t sessionId, uint32_t bufId) {
    if (!bufId) return nullptr;
    for (uint32_t i = 0; i < kMaxDmaBufs; ++i) {
        if (gDmaBufs[i].inUse && gDmaBufs[i].id == bufId && gDmaBufs[i].sessionId == sessionId)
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

void cdspThread(void *, int) {
    Image dtb, cdsp;
    // Source: drivers/soc/power/Sm8750Power/Sm8750Adsp.cpp boot-time ADSP/SoCCP/sensors burst window (20 s).
    IOSleep(20000);
    Sm8750ScmInit(&gScm, &gScmOps);
    gScm.budget_us = 30u * 1000u * 1000u;
    gStage = 1;
    say("bring-up begin");
    if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutexW, kMutex, 0x1000) ||
        !mapWindow(gIpccW, kIpcc, 0x1000) || !mapWindow(gAossW, kAoss, 0x1000)) {
        gError = -1; strlcpy(gText, "CDSP window mapping failed", sizeof gText); return;
    }
    if (!prepareSmmu()) { gError = -8; if (!gText[0]) strlcpy(gText, "CDSP SMMU stage-1 setup failed", sizeof gText); return; }
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        gError = -2; strlcpy(gText, "CDSP SMEM partition missing", sizeof gText); return;
    }
    gPartReady = true;
    if (allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES)) {
        gError = -3; strlcpy(gText, "CDSP SMP2P allocation failed", sizeof gText); return;
    }
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    enableDoorbells();
    kickSmp2p();
    if (!assignGlobalSync()) { gError = -10; return; }
    if (!preparePower()) {
        gError = -9;
        releaseProxyPower("preparePower failed");
        sendLoadStateOff();
        return;
    }
    if (!openImage(dtb, "modem:cdsp_dtb") || !openImage(cdsp, "modem:cdsp")) {
        gError = -4; strlcpy(gText, "CDSP firmware not found", sizeof gText);
        release(dtb); release(cdsp);
        releaseProxyPower("firmware missing");
        sendLoadStateOff();
        return;
    }
    gCdspKib = (uint32_t)(cdsp.size >> 10);
    gCdspSpan = qcom_mdt_span(&cdsp.mdt);
    const bool dtbOk = startImage(dtb, "CDSP-DTB", kPasDtb, kDtbBase, kDtbSize);
    const bool cdspOk = dtbOk && startImage(cdsp, "CDSP", kPasCdsp, kCdspBase, kCdspSize);
    release(dtb); release(cdsp);
    if (!cdspOk) {
        gError = -5;
        if (!gText[0]) strlcpy(gText, "CDSP PAS start failed", sizeof gText);
        if (dtbOk) shutdownPas(kPasDtb);
        releaseProxyPower("PAS start failed");
        sendLoadStateOff();
        return;
    }
    const uint64_t begin = mach_absolute_time();
    // Source: drivers/remoteproc/qcom_q6v5_pas.c ready SMP2P wait, bounded to 5 s.
    while (!(gSlave & (kReady | kFatal))) {
        serviceSmp2p();
        IOSleep(1);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns);
        if (ns > 5000000000ull) break;
    }
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns); gReadyMs = (uint32_t)(ns / 1000000);
    if (!(gSlave & kReady) || (gSlave & kFatal)) {
        char crash[64];
        readCrashReason(crash, sizeof crash);
        logPartitionItems();
        gError = -6;
        snprintf(gText, sizeof gText, "no ready (slave=%#x in=%s irqs=%u span=%#llx crash=%s)",
                 gSlave, gP2p.in ? "yes" : "no", __atomic_load_n(&gCdspIrqs, __ATOMIC_RELAXED),
                 (unsigned long long)gCdspSpan, crash[0] ? crash : "none");
        say("FAILED: %s", gText);
        shutdownPas(kPasCdsp);
        shutdownPas(kPasDtb);
        releaseProxyPower("ready timeout");
        sendLoadStateOff();
        return;
    }
    say("CDSP ready in %u ms (slave=%#x irqs=%u span=%#llx smmu_bank=%u)",
        gReadyMs, gSlave, __atomic_load_n(&gCdspIrqs, __ATOMIC_RELAXED),
        (unsigned long long)gCdspSpan, gSmmuPlan.bank);
    snprintf(gText, sizeof gText, "ready %ums bank=%u span=%#llx",
             gReadyMs, gSmmuPlan.bank, (unsigned long long)gCdspSpan);
    gStage = 2;
    int glinkAlloc = allocItem(kGlinkDesc, 32);
    if (!glinkAlloc) glinkAlloc = allocItem(kGlinkTx, kGlinkFifo);
    if (!glinkAlloc) {
        uint32_t size = 0; volatile uint8_t *desc = item(kGlinkDesc), *tx = item(kGlinkTx, &size);
        if (desc && tx) {
            volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
            qcom_glink_init(&gGlink, {&d[1], &d[0], tx, size}, {&d[3], &d[2], nullptr, 0}, kick, nullptr);
            gGlink.dynamic_intents = 1;
            gGlink.intent_alloc = allocIntent;
            gGlink.intent_free = freeIntent;
            gGlinkStarted = true;
            gStage = 3;
            say("GLINK started (tx=%u bytes)", size);
            while (gStarted) {
                const uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
                if (bits & kEvSmp2p || !gHandedOver) serviceSmp2p();
                if (bits & (kEvGlink | kEvSend) || !gGlink.version_agreed) pollLink();
                if (gGlinkStarted && gGlink.rx.data == nullptr) {
                    uint32_t rxSize = 0;
                    volatile uint8_t *rx = item(kGlinkRx, &rxSize);
                    if (rx) {
                        qcom_glink_set_rx(&gGlink, rx, rxSize);
                        say("GLINK rx FIFO present (%u bytes)", rxSize);
                    }
                }
                if (!gChannel && gClient.storage) {
                    static const QcomGlinkClient kGlinkClient = {channelState, channelReceive};
                    gChannel = qcom_glink_channel(&gGlink, SM8750_CDSP_CHANNEL_NAME, gClient.intentSize, gClient.intentCount,
                                                  gClient.storage, &kGlinkClient, &gClient, gClient.initiator);
                    pollLink();
                }
                while (gClient.tail != gClient.head && gChannel && gChannel->up) {
                    Message &m = gClient.tx[gClient.tail % kQueue];
                    const int rc = qcom_glink_send(&gGlink, gChannel, m.data, m.length);
                    if (rc != QcomGlinkOk) break;
                    gClient.tail++;
                }
                uint64_t deadline; clock_interval_to_deadline(10, kMillisecondScale, &deadline);
                assert_wait_deadline((event_t)(uintptr_t)&gPending, THREAD_UNINT, deadline);
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }
}
} // namespace

extern "C" void sm8750_cdsp_start(void) {
    if (gStarted) return;
    gStarted = true;
    if (!gLock) gLock = IOLockAlloc();
    if (!gRpcLock) gRpcLock = IOLockAlloc();
    if (!gDmaLock) gDmaLock = IOLockAlloc();
    if (!gSessionLock) gSessionLock = IOLockAlloc();
    if (!gScmLock) gScmLock = IOLockAlloc();
    strlcpy(gClient.name, SM8750_CDSP_CHANNEL_NAME, sizeof gClient.name);
    gClient.intentSize = kMessage;
    gClient.intentCount = 8;
    gClient.initiator = 1;
    gClient.client = {rpcState, rpcReceive};
    gClient.context = &gClient;
    gClient.storage = static_cast<uint8_t *>(IOMallocData((size_t)gClient.intentSize * gClient.intentCount));
    if (!gClient.storage) { gStarted = false; gError = -7; strlcpy(gText, "CDSP GLINK intent allocation failed", sizeof gText); return; }
    if (!gLock || !gRpcLock || !gDmaLock || !gSessionLock || !gScmLock ||
        kernel_thread_start(cdspThread, nullptr, &gThread) != KERN_SUCCESS) {
        gStarted = false; gError = -7; strlcpy(gText, "CDSP thread allocation failed", sizeof gText);
    }
}
extern "C" void sm8750_cdsp_ipcc_irq(uint32_t id) {
    __atomic_fetch_add(&gCdspIrqs, 1u, __ATOMIC_RELAXED);
    if (id == ipccId(kClientCdsp, kSignalSmp2p)) wake(kEvSmp2p);
    else if (id == ipccId(kClientCdsp, kSignalGlink)) wake(kEvGlink);
}
extern "C" Sm8750CdspChannel *sm8750_cdsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count, int initiator,
                                                   const Sm8750CdspClient *client, void *context) {
    if (!name || !client || !client->state || !client->receive || strcmp(name, SM8750_CDSP_CHANNEL_NAME) || !intent_size || !intent_count || gClient.storage) return nullptr;
    if (intent_size > QCOM_GLINK_DYNAMIC_INTENT_MAX || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) return nullptr;
    strlcpy(gClient.name, name, sizeof gClient.name); gClient.intentSize = intent_size; gClient.intentCount = intent_count; gClient.initiator = initiator;
    gClient.client = *client; gClient.context = context; gClient.storage = static_cast<uint8_t *>(IOMallocData((size_t)intent_size * intent_count));
    return gClient.storage ? &gClient : nullptr;
}
extern "C" int sm8750_cdsp_send(Sm8750CdspChannel *channel, const void *data, uint32_t length) {
    if (channel != &gClient || !data || !length || length > kMessage || !gStarted) return -1;
    IOLockLock(gLock);
    if (gClient.head - gClient.tail >= kQueue) { IOLockUnlock(gLock); return -1; }
    Message &m = gClient.tx[gClient.head % kQueue]; m.length = length; memcpy(m.data, data, length); ++gClient.head; IOLockUnlock(gLock); wake(kEvSend); return 0;
}

extern "C" int sm8750_cdsp_session_open(uint32_t *session_id) {
    if (!session_id || !gSessionLock) return -EINVAL;
    IOLockLock(gSessionLock);
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!gSessions[i].inUse) {
            if (!++gNextSessionId) gNextSessionId = 1u;
            gSessions[i] = {};
            gSessions[i].inUse = true;
            gSessions[i].id = gNextSessionId;
            gSessions[i].clientId = i + 1u;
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
    using namespace sm8750cdsp::smmu;
    if (!resp || !bytes || bytes > kMaxDmaAllocBytes || !gSmmuReady || !gDmaLock || !gSessionLock) return -EINVAL;
    IOLockLock(gSessionLock);
    const bool validSess = findSessionLocked(session_id) != nullptr;
    IOLockUnlock(gSessionLock);
    if (!validSess) return -ENOENT;

    const uint32_t size = sm8750cdsp::alignUp(bytes, kPage);
    const uint32_t pages = size / kPage;
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut, size, 0x0000000ffffff000ull);
    if (!desc || desc->prepare() != kIOReturnSuccess) {
        if (desc) desc->release();
        return -ENOMEM;
    }
    uint8_t *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (!va) { desc->complete(); desc->release(); return -ENOMEM; }
    memset(va, 0, size);
    cleanToPoc(va, size);

    IOLockLock(gDmaLock);
    DmaBuf *slot = nullptr;
    for (uint32_t i = 0; i < kMaxDmaBufs; ++i) {
        if (!gDmaBufs[i].inUse) { slot = &gDmaBufs[i]; break; }
    }
    uint32_t firstPage = 0;
    if (!slot || !gIovaPool.alloc(pages, &firstPage, kDynFirstPage)) {
        IOLockUnlock(gDmaLock);
        desc->complete(); desc->release();
        return -ENOMEM;
    }
    if (!mapDescriptorToL3(desc, firstPage, pages, gSmmuPlan.pasize)) {
        gIovaPool.release(firstPage, pages);
        IOLockUnlock(gDmaLock);
        desc->complete(); desc->release();
        return -EIO;
    }
    if (!syncSmmuTlb()) {
        unmapPages(gPtVa, firstPage, pages);
        cleanToPoc(gPtVa + 1024 + firstPage, size_t(pages) * sizeof(uint64_t));
        gIovaPool.release(firstPage, pages);
        IOLockUnlock(gDmaLock);
        desc->complete(); desc->release();
        return -EIO;
    }
    if (!++gNextDmaId) gNextDmaId = 1u;
    *slot = {};
    slot->inUse = true;
    slot->id = gNextDmaId;
    slot->sessionId = session_id;
    slot->firstPage = firstPage;
    slot->pageCount = pages;
    slot->bytes = size;
    slot->desc = desc;
    slot->va = va;
    ++gDmaCount;
    const uint32_t iova = kIovaBase + firstPage * kPage;
    resp->buf_id = slot->id;
    resp->size = size;
    resp->iova = iova;
    resp->bus_addr = sm8750cdsp::bus(iova);
    IOLockUnlock(gDmaLock);
    return 0;
}

extern "C" int sm8750_cdsp_dma_free(uint32_t session_id, uint32_t buf_id) {
    using namespace sm8750cdsp::smmu;
    if (!gDmaLock || !buf_id) return -EINVAL;
    IOLockLock(gDmaLock);
    DmaBuf *b = findDmaLocked(session_id, buf_id);
    if (!b) { IOLockUnlock(gDmaLock); return -ENOENT; }
    if (b->busy) { IOLockUnlock(gDmaLock); return -EBUSY; }
    const uint32_t firstPage = b->firstPage, pages = b->pageCount;
    IOBufferMemoryDescriptor *desc = b->desc;
    *b = {};
    if (gDmaCount) --gDmaCount;
    unmapPages(gPtVa, firstPage, pages);
    cleanToPoc(gPtVa + 1024 + firstPage, size_t(pages) * sizeof(uint64_t));
    const bool synced = syncSmmuTlb();
    if (synced) gIovaPool.release(firstPage, pages);
    IOLockUnlock(gDmaLock);
    /* Fail closed: only release backing pages once the SMMU TLB no longer sees them. */
    if (synced && desc) { desc->complete(); desc->release(); }
    return synced ? 0 : -EIO;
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
    if (!gSessionLock) return -ENODEV;
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s) { IOLockUnlock(gSessionLock); return -ENOENT; }
    const bool attached = s->attached;
    const uint32_t clientId = s->clientId, pd = s->pd, imemBufId = s->imemBufId;
    s->attached = false;
    s->imemBufId = 0;
    IOLockUnlock(gSessionLock);

    int rc = 0;
    int32_t rval = 0;
    if (attached && gChannel && gChannel->up && !gFatalCount) {
        sm8750cdsp::WireArg arg;
        arg.inData = reinterpret_cast<const uint8_t *>(&clientId);
        arg.length = sizeof clientId;
        const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitRelease, 1u, 0u);
        rc = invokeRaw(true, clientId, pd, sm8750cdsp::kHandleInit, sc, &arg, 1u, nullptr, &rval);
    }
    if (imemBufId) (void)sm8750_cdsp_dma_free(session_id, imemBufId);
    if (remote_retval) *remote_retval = rval;
    return rc;
}

extern "C" void sm8750_cdsp_session_close(uint32_t session_id) {
    if (!session_id || !gSessionLock) return;
    int32_t ignored = 0;
    (void)sm8750_cdsp_session_release(session_id, &ignored);
    if (gDmaLock) {
        uint32_t ids[kMaxDmaBufs] = {};
        uint32_t count = 0;
        IOLockLock(gDmaLock);
        for (uint32_t i = 0; i < kMaxDmaBufs; ++i)
            if (gDmaBufs[i].inUse && gDmaBufs[i].sessionId == session_id) ids[count++] = gDmaBufs[i].id;
        IOLockUnlock(gDmaLock);
        for (uint32_t i = 0; i < count; ++i) (void)sm8750_cdsp_dma_free(session_id, ids[i]);
    }
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (s) {
        *s = {};
        if (gSessionCount) --gSessionCount;
    }
    IOLockUnlock(gSessionLock);
}

extern "C" int sm8750_cdsp_session_init(uint32_t session_id, const Sm8750CdspSessionInitReq *req, Sm8750CdspSessionInitResp *resp) {
    if (!req || !resp || !gSessionLock) return -EINVAL;
    *resp = {};
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s) { IOLockUnlock(gSessionLock); return -ENOENT; }
    if (s->attached) { IOLockUnlock(gSessionLock); return -EBUSY; }
    const uint32_t clientId = s->clientId;
    IOLockUnlock(gSessionLock);

    if (req->mode == SM8750_CDSP_SESSION_ROOT_PD) {
        sm8750cdsp::WireArg arg;
        arg.inData = reinterpret_cast<const uint8_t *>(&clientId);
        arg.length = sizeof clientId;
        const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitAttach, 1u, 0u);
        int32_t rval = -1;
        const int rc = invokeRaw(true, clientId, sm8750cdsp::kPdRoot, sm8750cdsp::kHandleInit, sc, &arg, 1u, nullptr, &rval);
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

    if (req->mode == SM8750_CDSP_SESSION_USER_PD) {
        if (req->file_len > (2u << 20)) return -EINVAL;
        uint32_t fileIova = 0;
        if (req->file_len) {
            if (!req->file_buf_id || !gDmaLock) return -EINVAL;
            IOLockLock(gDmaLock);
            DmaBuf *fb = findDmaLocked(session_id, req->file_buf_id);
            if (!fb || req->file_len > fb->bytes) { IOLockUnlock(gDmaLock); return -EINVAL; }
            fb->busy++;
            fileIova = sm8750cdsp::smmu::kIovaBase + fb->firstPage * sm8750cdsp::smmu::kPage;
            cleanToPoc(fb->va, req->file_len);
            IOLockUnlock(gDmaLock);
        }
        uint32_t memlen = req->file_len * 4u;
        if (memlen < (2u << 20)) memlen = 2u << 20;
        memlen = sm8750cdsp::alignUp(memlen, 1u << 20);
        if (memlen > (8u << 20)) memlen = 8u << 20;
        Sm8750CdspDmaAllocResp imem = {};
        int rc = sm8750_cdsp_dma_alloc(session_id, memlen, &imem);
        if (rc) {
            if (req->file_len && gDmaLock) {
                IOLockLock(gDmaLock);
                if (DmaBuf *fb = findDmaLocked(session_id, req->file_buf_id)) if (fb->busy) --fb->busy;
                IOLockUnlock(gDmaLock);
            }
            return rc;
        }
        char procName[64] = {};
        strlcpy(procName, req->name[0] ? req->name : "erhai-npu", sizeof procName);
        const uint32_t nameLen = uint32_t(strlen(procName) + 1u);
        struct {
            int32_t client_id;
            uint32_t namelen;
            uint32_t filelen;
            uint32_t pageslen;
            uint32_t attrs;
            uint32_t siglen;
        } inbuf = {int32_t(clientId), nameLen, req->file_len, 1u, req->attrs, req->sig_len};
        struct {
            uint64_t addr;
            uint64_t size;
        } page = {imem.bus_addr, imem.size};

        sm8750cdsp::WireArg args[4];
        args[0].inData = reinterpret_cast<const uint8_t *>(&inbuf);
        args[0].length = sizeof inbuf;
        args[1].inData = reinterpret_cast<const uint8_t *>(procName);
        args[1].length = nameLen;
        if (req->file_len) {
            args[2].isDma = true;
            args[2].dmaIova = fileIova;
            args[2].length = req->file_len;
        } else {
            args[2].length = 0;
        }
        args[3].inData = reinterpret_cast<const uint8_t *>(&page);
        args[3].length = sizeof page;

        const uint32_t rmid = req->attrs ? sm8750cdsp::kRmidInitCreateAttr : sm8750cdsp::kRmidInitCreate;
        const uint32_t sc = sm8750cdsp::makeScalars(0u, rmid, 4u, 0u);
        int32_t rval = -1;
        rc = invokeRaw(true, clientId, sm8750cdsp::kPdUser, sm8750cdsp::kHandleInit, sc, args, 4u, nullptr, &rval);
        if (req->file_len && gDmaLock) {
            IOLockLock(gDmaLock);
            if (DmaBuf *fb = findDmaLocked(session_id, req->file_buf_id)) if (fb->busy) --fb->busy;
            IOLockUnlock(gDmaLock);
        }
        resp->remote_retval = rval;
        resp->client_id = clientId;
        if (rc == 0 && rval == 0) {
            IOLockLock(gSessionLock);
            if (Session *cur = findSessionLocked(session_id)) {
                cur->attached = true;
                cur->pd = sm8750cdsp::kPdUser;
                cur->imemBufId = imem.buf_id;
            }
            IOLockUnlock(gSessionLock);
        } else {
            (void)sm8750_cdsp_dma_free(session_id, imem.buf_id);
        }
        return rc;
    }

    return -EINVAL;
}

extern "C" int sm8750_cdsp_session_mmap(uint32_t session_id, const Sm8750CdspMmapReq *req, Sm8750CdspMmapResp *resp) {
    if (!req || !resp || !gSessionLock || !gDmaLock) return -EINVAL;
    *resp = {};
    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s || !s->attached) { IOLockUnlock(gSessionLock); return -ENOTCONN; }
    const uint32_t clientId = s->clientId, pd = s->pd;
    IOLockUnlock(gSessionLock);

    if (req->op == SM8750_CDSP_MMAP_ADD_PAGES || req->op == SM8750_CDSP_MMAP_MEM_MAP) {
        IOLockLock(gDmaLock);
        DmaBuf *b = findDmaLocked(session_id, req->buf_id);
        if (!b) { IOLockUnlock(gDmaLock); return -ENOENT; }
        const uint64_t busAddr = sm8750cdsp::bus(sm8750cdsp::smmu::kIovaBase + b->firstPage * sm8750cdsp::smmu::kPage);
        const uint64_t len = req->size ? req->size : b->bytes;
        if (len > b->bytes) { IOLockUnlock(gDmaLock); return -EINVAL; }
        b->busy++;
        IOLockUnlock(gDmaLock);

        struct { uint64_t addr; uint64_t size; } page = {busAddr, len};
        struct { uint64_t vaddr; } rspMsg = {};
        uint8_t *outs[4] = {};
        int rc = -EINVAL;
        int32_t rval = -1;
        if (req->op == SM8750_CDSP_MMAP_ADD_PAGES) {
            struct { int32_t client_id; uint32_t flags; uint64_t vaddr; int32_t num; } msg = {
                int32_t(clientId), req->flags ? req->flags : sm8750cdsp::kMmapAddPages, req->vaddr, int32_t(sizeof page)
            };
            sm8750cdsp::WireArg args[3];
            args[0].inData = reinterpret_cast<const uint8_t *>(&msg); args[0].length = sizeof msg;
            args[1].inData = reinterpret_cast<const uint8_t *>(&page); args[1].length = sizeof page;
            args[2].length = sizeof rspMsg;
            outs[2] = reinterpret_cast<uint8_t *>(&rspMsg);
            const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitMmap, 2u, 1u);
            rc = invokeRaw(true, clientId, pd, sm8750cdsp::kHandleInit, sc, args, 3u, outs, &rval);
        } else {
            struct { int32_t client_id; int32_t fd; int32_t offset; uint32_t flags; uint64_t vaddrin; int32_t num; int32_t data_len; } msg = {
                int32_t(clientId), int32_t(req->buf_id), int32_t(req->offset), req->flags, req->vaddr, int32_t(sizeof page), 0
            };
            sm8750cdsp::WireArg args[4];
            args[0].inData = reinterpret_cast<const uint8_t *>(&msg); args[0].length = sizeof msg;
            args[1].inData = reinterpret_cast<const uint8_t *>(&page); args[1].length = sizeof page;
            args[2].length = 0;
            args[3].length = sizeof rspMsg;
            outs[3] = reinterpret_cast<uint8_t *>(&rspMsg);
            const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitMemMap, 3u, 1u);
            rc = invokeRaw(true, clientId, pd, sm8750cdsp::kHandleInit, sc, args, 4u, outs, &rval);
        }
        IOLockLock(gDmaLock);
        if (DmaBuf *cur = findDmaLocked(session_id, req->buf_id)) if (cur->busy) --cur->busy;
        IOLockUnlock(gDmaLock);
        resp->remote_retval = rval;
        resp->vaddr_out = rspMsg.vaddr;
        return rc;
    }

    if (req->op == SM8750_CDSP_MMAP_MUNMAP || req->op == SM8750_CDSP_MMAP_MEM_UNMAP) {
        int rc = -EINVAL;
        int32_t rval = -1;
        if (req->op == SM8750_CDSP_MMAP_MUNMAP) {
            struct { int32_t client_id; uint64_t vaddr; uint64_t size; } msg = {int32_t(clientId), req->vaddr, req->size};
            sm8750cdsp::WireArg arg;
            arg.inData = reinterpret_cast<const uint8_t *>(&msg); arg.length = sizeof msg;
            const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitMunmap, 1u, 0u);
            rc = invokeRaw(true, clientId, pd, sm8750cdsp::kHandleInit, sc, &arg, 1u, nullptr, &rval);
        } else {
            struct { int32_t client_id; int32_t fd; uint64_t vaddrin; uint64_t len; } msg = {
                int32_t(clientId), int32_t(req->buf_id), req->vaddr, req->size
            };
            sm8750cdsp::WireArg arg;
            arg.inData = reinterpret_cast<const uint8_t *>(&msg); arg.length = sizeof msg;
            const uint32_t sc = sm8750cdsp::makeScalars(0u, sm8750cdsp::kRmidInitMemUnmap, 1u, 0u);
            rc = invokeRaw(true, clientId, pd, sm8750cdsp::kHandleInit, sc, &arg, 1u, nullptr, &rval);
        }
        resp->remote_retval = rval;
        return rc;
    }
    return -EINVAL;
}

extern "C" int sm8750_cdsp_session_invoke(uint32_t session_id, const Sm8750CdspInvokeReq *req, Sm8750CdspInvokeResp *resp) {
    if (!req || !resp || !gSessionLock || !gDmaLock) return -EINVAL;
    *resp = {};
    if (req->handle == sm8750cdsp::kHandleInit) return -EPERM; /* Linux fastrpc.c:1370 */
    const uint32_t inBufs = sm8750cdsp::inBufsOf(req->sc);
    const uint32_t nbufs = sm8750cdsp::nBufsOf(req->sc);
    const uint32_t nscalars = sm8750cdsp::nScalarsOf(req->sc);
    if (req->arg_count != nscalars || nscalars > SM8750_CDSP_MAX_ARGS || req->inline_bytes > SM8750_CDSP_MAX_INLINE_BYTES)
        return -EINVAL;

    IOLockLock(gSessionLock);
    Session *s = findSessionLocked(session_id);
    if (!s || !s->attached) { IOLockUnlock(gSessionLock); return -ENOTCONN; }
    const uint32_t clientId = s->clientId, pd = s->pd;
    IOLockUnlock(gSessionLock);

    sm8750cdsp::WireArg wire[SM8750_CDSP_MAX_ARGS];
    uint8_t *inlineOuts[SM8750_CDSP_MAX_ARGS] = {};
    uint32_t pinnedIds[SM8750_CDSP_MAX_ARGS] = {};
    uint32_t pinnedCount = 0;
    uint32_t outCursor = 0;

    auto releasePinned = [&]() {
        if (!pinnedCount) return;
        IOLockLock(gDmaLock);
        for (uint32_t p = 0; p < pinnedCount; ++p)
            if (DmaBuf *b = findDmaLocked(session_id, pinnedIds[p])) if (b->busy) --b->busy;
        IOLockUnlock(gDmaLock);
    };

    for (uint32_t i = 0; i < nscalars; ++i) {
        const Sm8750CdspInvokeArgDesc &d = req->args[i];
        wire[i].length = d.length;
        if (d.kind == SM8750_CDSP_ARG_INLINE) {
            if (i >= nbufs) { releasePinned(); return -EINVAL; }
            if (i < inBufs) {
                if (d.length && (d.offset > req->inline_bytes || d.length > req->inline_bytes - d.offset)) {
                    releasePinned();
                    return -EINVAL;
                }
                wire[i].inData = d.length ? (req->data + d.offset) : nullptr;
            } else {
                if (d.length > SM8750_CDSP_MAX_INLINE_BYTES - outCursor) {
                    releasePinned();
                    return -EINVAL;
                }
                resp->out_offsets[i] = outCursor;
                resp->out_lengths[i] = d.length;
                inlineOuts[i] = d.length ? (resp->data + outCursor) : nullptr;
                outCursor += d.length;
            }
        } else if (d.kind == SM8750_CDSP_ARG_DMA_BUF || d.kind == SM8750_CDSP_ARG_DMA_HANDLE) {
            IOLockLock(gDmaLock);
            DmaBuf *b = findDmaLocked(session_id, d.buf_id);
            if (!b || d.offset > b->bytes || d.length > b->bytes - d.offset) {
                IOLockUnlock(gDmaLock);
                releasePinned();
                return -EINVAL;
            }
            b->busy++;
            pinnedIds[pinnedCount++] = d.buf_id;
            wire[i].isDma = true;
            wire[i].dmaIova = sm8750cdsp::smmu::kIovaBase + b->firstPage * sm8750cdsp::smmu::kPage;
            wire[i].dmaOffset = d.offset;
            wire[i].dmaFd = int32_t(d.buf_id);
            if (d.length) cleanToPoc(b->va + d.offset, d.length);
            IOLockUnlock(gDmaLock);
        } else {
            releasePinned();
            return -EINVAL;
        }
    }
    resp->inline_bytes = outCursor;

    int32_t rval = -1;
    const int rc = invokeRaw(false, clientId, pd, req->handle, req->sc, wire, nscalars, inlineOuts, &rval);
    releasePinned();
    resp->remote_retval = rval;
    return rc;
}

extern "C" int sm8750_cdsp_get_dsp_info(Sm8750CdspDspInfo *out) {
    if (!out) return -EINVAL;
    *out = {};
    uint32_t sid = 0;
    int rc = sm8750_cdsp_session_open(&sid);
    if (rc) return rc;

    Sm8750CdspSessionInitReq initReq = {};
    Sm8750CdspSessionInitResp initResp = {};
    initReq.mode = SM8750_CDSP_SESSION_ROOT_PD;
    rc = sm8750_cdsp_session_init(sid, &initReq, &initResp);
    if (rc || initResp.remote_retval) {
        out->remote_retval = initResp.remote_retval;
        sm8750_cdsp_session_close(sid);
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
    rc = invokeRaw(true, initResp.client_id, sm8750cdsp::kPdRoot, sm8750cdsp::kHandleDspUtilities,
                   sc, args, 2u, outs, &rval);
    out->remote_retval = rval;
    out->count = (rc == 0 && rval == 0) ? SM8750_CDSP_MAX_DSP_ATTRS : 0u;
    sm8750_cdsp_session_close(sid);
    return rc;
}

extern "C" int sm8750_cdsp_invoke_attach(int32_t *remote_retval) {
    if (!remote_retval) return -EINVAL;
    uint32_t sid = 0;
    int rc = sm8750_cdsp_session_open(&sid);
    if (rc) return rc;
    Sm8750CdspSessionInitReq req = {};
    Sm8750CdspSessionInitResp resp = {};
    req.mode = SM8750_CDSP_SESSION_ROOT_PD;
    rc = sm8750_cdsp_session_init(sid, &req, &resp);
    *remote_retval = resp.remote_retval;
    sm8750_cdsp_session_close(sid);
    return rc;
}

extern "C" void sm8750_cdsp_status(Sm8750CdspStatus *out) {
    if (!out) return;
    *out = {};
    out->version = SM8750_CDSP_STATUS_VERSION;
    out->stage = gStage;
    out->error = gError;
    out->slave_bits = gSlave;
    out->glink_up = gChannel ? gChannel->up : 0;
    out->glink_version = gGlink.version_agreed;
    out->rx_messages = gGlink.rx_messages;
    out->tx_messages = gGlink.tx_messages;
    out->ready_ms = gReadyMs;
    out->cdsp_kib = gCdspKib;
    out->fatal_count = gFatalCount;
    out->smmu_bank = gSmmuReady ? gSmmuPlan.bank : 0u;
    out->iova_base = gSmmuReady ? sm8750cdsp::smmu::kIovaBase : 0u;
    out->iova_bytes = gSmmuReady ? sm8750cdsp::smmu::kWindowBytes : 0u;
    out->active_sessions = gSessionCount;
    out->dma_buffers = gDmaCount;
    out->cdsp_span = gCdspSpan;
    strlcpy(out->text, gText, sizeof out->text);
}
