// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano's audio DSP (ADSP, LPASS), which runs the charger firmware. UniXNU-sheng's AdspProbe.cpp (SM8550, hardware-verified there;
// UPSTREAM) with SM8750's addresses and three changes for the native k27 kernel collection: no interrupts (it has no SPI attach, so
// the IPCC doorbells and the RSC done bit are polled from the DSP thread), the secure calls through Sm8750Scm (Adreno830, MIT: the
// SM8750 wait-queue protocol, verified there for the GPU's PAS), and a console line at every stage.
//
// sm8750-power=1 runs only sm8750_adsp_survey: it reads what the boot stages left (the SMEM partition and items, the DSP's SMP2P state,
// the AOSS mailbox, the RSC id) and writes nothing. sm8750-power=2 runs sm8750_adsp_start: the DSP's images from modem_a, then the
// bring-up order of sheng: our SMP2P item, the doorbells, the AOSS load_state "adsp", the lcx/lmx proxy votes, the DTB image (PAS 36)
// and the DSP image (PAS 1), "ready" on SMP2P, then GLINK and the IPC router.
//
// Devicetree facts (piano's live DT, out/inputs/sm8750-boot.dtb): remoteproc@6800000 (qcom,sm8750-adsp-pas), firmware
// qcom/sm8750/piano/adsp.mdt and adsp_dtb.mdt (from modem_a image/, split into .bNN), carveouts adspslpi 0xb8200000 + 0x5780000 and
// q6-adsp-dtb 0x9ed80000 + 0x80000 (both outside XNU's RAM window at 0x8c0000000); proxy power domains lcx and lmx and the AOSS
// load_state "adsp"; SMEM 0x81d00000 + 0x200000 with TCSR mutex 3 (hwlock@1f40000, stride 0x1000); smp2p-adsp items 443 (in) and 429
// (out), remote pid 2, entries "master-kernel" (bit 0 stop) and "slave-kernel" (fatal 0, ready 1, handover 2, stop ack 3); IPCC
// mailbox@406000: LPASS client 3 with signal 0 GLINK and 2 SMP2P, AOP client 0 signal 0; GLINK items 478 (descriptor), 479 (our FIFO),
// 480 (the DSP's FIFO); AOSS message RAM 0xc300000 + 0x400; apps RSC drv-2 at 0x16520000, tcs-offset 0xd00, active TCSs 0-2
// (tcs-config); cmd-db 0x81c60000 + 0x20000. PAS ids 1 and 36 (0x24) as Linux's SM8750 ADSP resource and sheng.
//
// Design (sheng's): one kernel thread owns every step and all protocol state. The thread waits on an event with a deadline for each
// step (QMP 1 s per phase, RPMh 100 ms, DSP ready 5 s) and polls the doorbells every few milliseconds while it waits; afterwards it
// sleeps between doorbells (20 ms idle, 1 ms for a bounded command reply wait) and client sends. No lock is held across a wait. Clients (Sm8750Adsp.h) register
// channels and queue sends from any thread; their callbacks run on this thread. SMEM is read only inside the APPS partitions and the
// global one (other partitions may be closed to the HLOS: a whole-SMEM read on the 13T faulted).
//
// Bring-up steps (Sm8750AdspStage 3..18) are announced with "step N (...): begin" before they touch anything and "step N done" after,
// with a short sleep after the announcement so the console has the line before the access; every secure call and (with
// sm8750-power-trace, default on) every RSC/IPCC register write has a line before and after it, so a hang names its access.
// Boot arguments (read by sm8750_adsp_start): sm8750-power-delay=S (seconds before the bring-up, default 30: the root mount and the
// other drivers' bring-up are done by then), sm8750-power-stop=N (stop before step N; what the earlier steps did stays),
// sm8750-power-qmp=0 (no AOSS load_state), sm8750-power-rpmh=0 (no lcx/lmx proxy votes), sm8750-power-trace=0, sm8750-power-map=N
// (the carveout mapping: 0 write-combined = Normal non-cacheable as Linux's ioremap_wc, 1 Device-nGnRE, 2 Device-nGnRnE),
// sm8750-power-load-first=1 (an image's segments are written before its init_image and mem_setup).
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750ObserveSysctl.h>
#include "AdspObserve.h"
#include "AdspTrace.h"
#define SM8750_SCM_LOCK_KERNEL 1
#include <Sm8750ScmLock.h>
extern "C" {
boolean_t pmap_valid_address(uint64_t addr);
void sm8750_cdsp_ipcc_irq(uint32_t id);
void erhai_adsp_charger_transport_lost(void);
void erhai_adsp_publish_irq(bool attached, uint32_t spi);
// Resolve ArmCpu SPI exports as direct kernel imports (same pattern as Sm8750Video and Sm8750Gpu).
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
void sm8750_rpmh_adsp_handover(void);
uint32_t sm8750_soccp_dstate(void);
kern_return_t sm8750_rpmh_proxy_arc(uint32_t addr, uint32_t level);
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#include "Sm8750Adsp.h"
#include "AdspHealth.h"
#include "ErhaiAudioBoard.h"
}

namespace {
// IPCC (inter-processor doorbells; Linux drivers/mailbox/qcom-ipcc.c): a doorbell id is client << 16 | signal.
constexpr uint32_t kIpccConfig = 0x08, kIpccClearOnRecvRd = 1u << 0;
constexpr uint32_t kIpccSend = 0x0c, kIpccRecvId = 0x10;
constexpr uint32_t kIpccRecvEnable = 0x14, kIpccRecvDisable = 0x18, kIpccRecvClear = 0x1c;
constexpr uint32_t kIpccNone = 0xffffffffu;
// sm8750.dtsi ipcc: mailbox@406000, interrupts = <GIC_SPI 229 IRQ_TYPE_LEVEL_HIGH> (INTID 261).
constexpr uint32_t kIpccSpi = 229u, kIpccIntid = kIpccSpi + 32u;
constexpr uint32_t kClientAop = 0, kClientLpass = 3, kClientCdsp = 6, kSignalGlinkQmp = 0, kSignalSmp2p = 2;
constexpr uint32_t ipccId(uint32_t client, uint32_t signal) { return client << 16 | (signal & 0xffff); }

constexpr uint64_t kSmem = ERHAI_ADSP_SMEM, kSmemSize = ERHAI_ADSP_SMEM_SIZE, kMutex = ERHAI_ADSP_MUTEX;
constexpr uint64_t kIpcc = ERHAI_ADSP_IPCC, kAoss = ERHAI_ADSP_AOSS, kRscDrv = ERHAI_ADSP_RSC_DRV;
constexpr uint64_t kCmdDb = ERHAI_ADSP_CMD_DB, kCmdDbSize = ERHAI_ADSP_CMD_DB_SIZE;
constexpr uint64_t kAdspBase = ERHAI_ADSP_IMAGE_BASE, kAdspSize = ERHAI_ADSP_IMAGE_SIZE;
constexpr uint64_t kDtbBase = ERHAI_ADSP_DTB_BASE, kDtbSize = ERHAI_ADSP_DTB_SIZE;
constexpr uint32_t kPasAdsp = 1, kPasDtb = 36, kRemotePid = 2, kItemIn = 443, kItemOut = 429, kItemCrash = 423;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1, kEvGlink = 2, kEvAop = 4, kEvSend = 16;
// Six channels: Sm8750Power's IPCRTR and PMIC_RTR_ADSP_APPS, then the clients' (Sm8750AdspContract.h); a queue of 16 messages each.
constexpr unsigned kClients = SM8750_ADSP_CHANNELS, kQueue = 16;
static_assert(kClients <= QCOM_GLINK_MAX_CHANNELS, "a GLINK channel per client slot");
constexpr uint32_t kSlowCallbackMs = 20;
constexpr uint32_t kReplyTrackMs = 2000;

struct Knobs {uint32_t delay, stop, qmp, rpmh, trace, map, loadFirst;};
Knobs gKnobs = {0, 0, 1, 1, 0, 0, 0};
int gCurrent;   // the step begun last

struct Window {IOMemoryMap *map; volatile uint8_t *va;};
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    if (w.va) return true;
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) {if (w.map) w.map->release(); w = {};}
uint32_t rd(const Window &w, uint64_t at) {return *reinterpret_cast<volatile uint32_t *>(w.va + at);}
void wr(const Window &w, uint64_t at, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory");}

// ---- status for the owner's report ----
volatile int32_t gStage, gError, gSlaveBits = -1;
volatile uint32_t gDoorbells, gReadyMs, gAdspKib, gRestarts;
int64_t gScmX0;
uint64_t gScmX1;
char gText[96];

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    erhai_log::vlogf("ErhaiAdsp: ", fmt, ap);
    va_end(ap);
}
void stage(int value) {gStage = value; say("step %d done: %s", value, sm8750_adsp_stage_name(value));}
void fail(int step, int error) {
    gError = error;
    gStage = -step;
    say("FAILED at step %d (%s): error %d%s%s", step, sm8750_adsp_stage_name(step), error, gText[0] ? ", " : "", gText);
}
// A step that touches hardware is announced before it starts; the sleep lets the console take the line first. false: sm8750-power-stop
// asks to stop before this step (what the earlier steps did stays: votes, doorbells, SMP2P item).
bool begin(int step, const char *detail) {
    if (gKnobs.stop && step >= (int)gKnobs.stop) {
        say("step %d (%s) not started: sm8750-power-stop=%u; the earlier steps stay as they are", step, sm8750_adsp_stage_name(step),
            gKnobs.stop);
        return false;
    }
    gCurrent = step;
    say("step %d (%s): begin%s%s", step, sm8750_adsp_stage_name(step), detail[0] ? ": " : "", detail);
    return true;
}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof gText - 1; ++at) gText[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof gText - 1; ++i) gText[at++] = text[i];
    gText[at] = 0;
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
bool gHavePart;
QcomSmp2p gP2p;
int gStopEntry = -1;
QcomQmp gQmp;
QcomGlink gGlink;
bool gGlinkStarted;
QcomRscLayout gLayout;
volatile uint32_t gPending;
bool gDoorbellsOn;
volatile uint64_t gIrqCount, gIrqWakeups, gIrqFallbackTimeouts;
// Observation bookkeeping only: no reader takes the owner lock, wakes it or changes a protocol decision.
uint32_t gObserveEpoch, gObservePolls, gObserveReads, gObserveRecv, gObserveLastRecv = kIpccNone;
uint32_t gObserveClears, gObserveLastClear = kIpccNone, gObserveSends, gObserveLastSend, gObserveEnabled;
uint64_t gObserveRecvMs, gObserveSendMs;
struct ObserveWrite {
    ObserveWrite() {__atomic_add_fetch(&gObserveEpoch,1u,__ATOMIC_ACQ_REL);}
    ~ObserveWrite() {__atomic_add_fetch(&gObserveEpoch,1u,__ATOMIC_RELEASE);}
};

struct Message {uint32_t length, trace_id; uint8_t data[SM8750_ADSP_MAX_MESSAGE];};
}  // namespace

struct Sm8750AdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    Sm8750AdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;  // kQueue slots
    uint32_t head, count;
};

namespace {
Sm8750AdspChannel gClients[kClients];
uint32_t gClientCount;
IOLock *gClientLock;
// Health (sm8750_adsp_health): the crash reason of the last fatal report (under gClientLock), the link generation.
char gCrash[80];
AdspLinkTrack gLinkTrack;
volatile uint32_t gLinkGeneration, gSlowCallbacks;
thread_t gThread;

// The client lock, made once whoever comes first (a client kext may register before Sm8750Power starts the DSP).
IOLock *clientLock() {
    IOLock *lock = __atomic_load_n(&gClientLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *fresh = IOLockAlloc(), *expected = nullptr;
    if (!fresh) return nullptr;
    if (__atomic_compare_exchange_n(&gClientLock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
    IOLockFree(fresh);
    return expected;
}
// Sm8750Power's own channels: the router (Sm8750Qrtr.c) and the charger (ErhaiPower).
bool ownChannel(const char *name) {return !strcmp(name, "IPCRTR") || !strcmp(name, "PMIC_RTR_ADSP_APPS");}
uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

// Only the DSP thread touches this bookkeeping. GPR's control commands (type 1) have replies; the continuously queued PCM
// READ/WRITE commands (type 4) must not keep the shared GLINK poll fast. Wire facts: Sm8750Audio/Sm8750Gpr.c and AudioSequence.c.
// These records observe successful publishes and matching receives; they never change a packet or a client's timeout/decision.
struct ReplyWait {Sm8750AdspChannel *channel; uint32_t token, port, opcode, answer; uint64_t sent;};
ReplyWait gReplyWait[kQueue];
uint32_t gReplyExpired, gReplyOverflow;
uint32_t replyWord(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
bool replyHeader(const uint8_t *data, uint32_t length, uint32_t &header, uint32_t &size) {
    if (length < 24) return false;
    const uint32_t w = replyWord(data);
    header = ((w >> 4) & 15u) * 4; size = w >> 8;
    return !(w & 15u) && header >= 24 && header <= size && size <= length;
}
bool firstSpfQueued, firstSpfPublished;
unsigned spfTxEvents, spfLastValid, spfLastFit, spfLastAsked;
int spfLastResult;
bool isSpfQuery(const Sm8750AdspChannel *c, const uint8_t *data, uint32_t length) {
    return length >= 24 && !strcmp(c->name, "adsp_apps") && replyWord(data + 20) == 0x01001021;
}
void logReplyExpiredDiag(uint32_t opcode, uint32_t token, uint32_t port);
void replySent(Sm8750AdspChannel *c, const uint8_t *data, uint32_t length) {
    uint32_t header, size;
    if (strcmp(c->name, "adsp_apps") || !replyHeader(data, length, header, size) ||
        (replyWord(data + 4) & 0xffffu) != 0x0302u) return; // APPS -> ADSP
    const uint32_t opcode = replyWord(data + 20), token = replyWord(data + 16), port = replyWord(data + 8);
    if ((opcode >> 24) != 1) return;
    ReplyWait *free = nullptr;
    const uint64_t now = nowMs();
    for (auto &r : gReplyWait) {
        if (r.channel && now - r.sent >= kReplyTrackMs) {r.channel = nullptr; ++gReplyExpired;}
        if (r.channel == c && r.token == token && r.port == port) return; // a retry cannot renew a lost reply's fast budget
        if (!r.channel && !free) free = &r;
    }
    if (!free) {++gReplyOverflow; return;}
    uint32_t answer = 0x02001005u; // BASIC_RESULT includes the original opcode
    switch (opcode) {
    case 0x0100100cu: answer = 0x02001001u; break; // MEM_MAP
    case 0x0100100fu: answer = 0x02001002u; break; // PRM_REQUEST
    case 0x01001010u: answer = 0x02001003u; break; // PRM_RELEASE
    case 0x01001021u: answer = 0x02001007u; break; // GET_SPF_STATE
    }
    *free = {c, token, port, opcode, answer, now};
}
void replyReceived(Sm8750AdspChannel *c, const uint8_t *data, uint32_t length) {
    uint32_t header, size;
    if (strcmp(c->name, "adsp_apps") || !replyHeader(data, length, header, size) ||
        (replyWord(data + 4) & 0xffffu) != 0x0203u) return; // ADSP -> APPS
    const uint32_t opcode = replyWord(data + 20), token = replyWord(data + 16), port = replyWord(data + 12);
    for (auto &r : gReplyWait) {
        if (r.channel != c || r.token != token || r.port != port) continue;
        if (opcode == 0x02001005u) {
            if (size - header < 8 || replyWord(data + header) != r.opcode) continue;
        } else if (opcode != r.answer || size - header < 4) continue;
        const uint64_t elapsed = nowMs() - r.sent;
        r.channel = nullptr;
        if (elapsed >= kReplyTrackMs) ++gReplyExpired;
        return;
    }
}
uint32_t expireAndNextReplyMs(uint64_t now) {
    uint32_t nearest = UINT32_MAX;
    for (auto &r : gReplyWait) {
        if (!r.channel) continue;
        const uint64_t elapsed = now - r.sent;
        if (elapsed >= kReplyTrackMs) {
            const uint32_t op = r.opcode, tok = r.token, pt = r.port;
            r.channel = nullptr; ++gReplyExpired;
            logReplyExpiredDiag(op, tok, pt);
            continue;
        }
        const uint32_t left = uint32_t(kReplyTrackMs - elapsed);
        if (left < nearest) nearest = left;
    }
    return nearest;
}
void linkChanged() {__atomic_store_n(&gLinkGeneration, gLinkTrack.generation, __ATOMIC_RELEASE);}

// Observation only, enabled by the existing level-4 sensor mode. Start at its first 514, not at an assumed local port number.
// Each boundary has 64 records per port; edge doorbells have 64 records per direction. No payload/calibration values are printed.
bool gTraceEnabled;
uint32_t gIntentGrant = 1;
uint32_t gLastRxHead;
uint64_t gIntentSummaryMs;
uint8_t *allocIntent(uint32_t size) {return static_cast<uint8_t *>(IOMallocData(size));}
void freeIntent(uint8_t *data, uint32_t size) {IOFreeData(data, size);}
void intentEvent(void *, const QcomGlinkChannel *c, uint16_t cmd, uint16_t rcid,
                 uint32_t size, uint32_t granted, const char *reason) {
    static unsigned logged;
    if (logged >= 16) return;
    ++logged;
    say("[glink-intent] ev=%s ms=%llu ch=%s lcid=%u rcid=%u asked=%u intent_size=%u granted=%u reason=%s",
        cmd == QCOM_GLINK_RX_INTENT_REQ ? "intent-req" : "intent-ack", (unsigned long long)nowMs(),
        c ? c->name : "unknown", c ? c->lcid : 0, rcid, size, c ? c->intent_size : 0, granted, reason);
}
void intentSummary(bool force = false) {
    if (!gTraceEnabled) return;
    const uint64_t ms = nowMs();
    if (!force && ms - gIntentSummaryMs < 30000) return;
    gIntentSummaryMs = ms;
    const auto &s = gGlink.intents;
    say("[sens-trace3] ev=summary ms=%llu grant=%u req=%u granted=%u refused=%u ack=%u yes=%u no=%u dyn=%u th=%u tt=%u rh=%u rt=%u",
        (unsigned long long)ms, gGlink.dynamic_intents, s.requests, s.granted, s.refused,
        s.acks, s.ack_granted, s.ack_refused, gGlink.dynamic_bytes, *gGlink.tx.head, *gGlink.tx.tail, *gGlink.rx.head, *gGlink.rx.tail);
    for (const auto &c : gGlink.channel) {
        if (!c.used) continue;
        const auto &i = c.intents;
        say("[sens-trace3] ev=channel ms=%llu ch=%s lcid=%u req=%u granted=%u refused=%u last=%u min=%u max=%u sum=%llu fixed=%u",
            (unsigned long long)ms, c.name, c.lcid, i.requests, i.granted, i.refused, i.last_size, i.min_size, i.max_size,
            (unsigned long long)i.size_sum, c.intent_size);
        say("[sens-trace3] ev=acks ms=%llu ch=%s lcid=%u sent=%u asked=%u ack=%u granted=%u refused=%u",
            (unsigned long long)ms, c.name, c.lcid, i.requests_tx, i.last_tx_size, i.acks, i.ack_granted, i.ack_refused);
    }
}
volatile uint32_t gTracePort;
uint32_t gTraceSerial, gTraceCounts[2][5], gTraceBells[2];
enum {kTraceEnqueue, kTracePublish, kTraceConsume, kTraceRx, kTraceBlocked, kTraceCap = 64};
struct TraceFlight {uint32_t id, port; uint64_t end; AdspTraceHeader header;};
TraceFlight gTraceFlight[2 * kTraceCap];
bool gTraceTailValid;
uint32_t gTraceTail;
uint64_t gTraceRead;

int tracePort(const Sm8750AdspChannel *c, const AdspTraceHeader &h, bool rx) {
    const uint32_t port = __atomic_load_n(&gTracePort, __ATOMIC_ACQUIRE);
    if (!port) return -1;
    if (!strcmp(c->name, "PMIC_RTR_ADSP_APPS")) return 1;
    return !strcmp(c->name, "IPCRTR") && (rx ? h.dst_port : h.src_port) == port ? 0 : -1;
}
void tracePacket(unsigned port, unsigned event, const char *name, uint32_t id, const AdspTraceHeader &h, uint32_t bytes,
                 uint32_t before, uint64_t end, int rc = 0) {
    uint32_t &n = gTraceCounts[port][event];
    if (n >= kTraceCap) return;
    ++n;
    say("[sens-trace1] ev=%s port=%s id=%u ms=%llu n=%u/64 v=%u type=%u src=%u:%u dst=%u:%u size=%u bytes=%u "
        "txn=%d qmi=%d msg=%d sns=%d owner=%u op=%u confirm=%u wh=%u th=%u tt=%u rh=%u rt=%u len=%u end=%llu read=%llu rc=%d",
        name, port ? "pmic" : "light", id, (unsigned long long)nowMs(), n, h.version, h.type, h.src_node, h.src_port,
        h.dst_node, h.dst_port, h.size, bytes, h.txn, h.qmi_type, h.msg, h.sns, h.owner, h.op, h.confirm, before,
        gGlink.tx.head ? *gGlink.tx.head : 0, gGlink.tx.tail ? *gGlink.tx.tail : 0,
        gGlink.rx.head ? *gGlink.rx.head : 0, gGlink.rx.tail ? *gGlink.rx.tail : 0, gGlink.tx.length,
        (unsigned long long)end, (unsigned long long)__atomic_load_n(&gTraceRead, __ATOMIC_RELAXED), rc);
}
// Runs on the existing DSP thread's hardware polls and around sends. The remote owns tx.tail; never write an index here.
void traceConsume() {
    if (!__atomic_load_n(&gTracePort, __ATOMIC_ACQUIRE) || !gGlinkStarted || !gGlink.tx.tail) return;
    const uint32_t tail = *gGlink.tx.tail;
    if (tail >= gGlink.tx.length) return;
    if (gTraceTailValid) __atomic_add_fetch(&gTraceRead, (uint64_t)atrDistance(gTraceTail, tail, gGlink.tx.length), __ATOMIC_RELAXED);
    gTraceTail = tail; gTraceTailValid = true;
    for (auto &f : gTraceFlight) {
        if (!f.id || gTraceRead < f.end) continue;
        tracePacket(f.port, kTraceConsume, "consume", f.id, f.header, 0, tail, f.end);
        f.id = 0;
    }
}
void traceBell(bool rx, uint32_t id) {
    if (!__atomic_load_n(&gTracePort, __ATOMIC_ACQUIRE) || gTraceBells[rx] >= kTraceCap) return;
    say("[sens-trace1] ev=doorbell dir=%s port=edge light-port=%u ms=%llu n=%u/64 bell=%u th=%u tt=%u rh=%u rt=%u",
        rx ? "rx" : "tx", gTracePort, (unsigned long long)nowMs(), ++gTraceBells[rx], id,
        gGlink.tx.head ? *gGlink.tx.head : 0, gGlink.tx.tail ? *gGlink.tx.tail : 0,
        gGlink.rx.head ? *gGlink.rx.head : 0, gGlink.rx.tail ? *gGlink.rx.tail : 0);
}

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup_prim((event_t)(uintptr_t)&gPending, FALSE, THREAD_AWAKENED);
}

// Primary interrupt context (ArmCpu.cpp, before EOI): must not allocate, sleep or log.
// Mirrors Linux qcom_ipcc_irq_fn() (drivers/mailbox/qcom-ipcc.c): read RECV_ID, clear via
// RECV_SIGNAL_CLEAR, classify by client/signal and wake the receive thread.
void ipccPrimaryIrq(void *) {
    if (!gIpcc.va) return;
    __atomic_fetch_add(&gIrqCount, 1u, __ATOMIC_RELAXED);
    uint32_t bits = 0;
    for (;;) {
        const uint32_t id = rd(gIpcc, kIpccRecvId);
        if (id == kIpccNone) break;
        if (id == ipccId(kClientLpass, kSignalSmp2p)) bits |= kEvSmp2p;
        else if (id == ipccId(kClientLpass, kSignalGlinkQmp)) bits |= kEvGlink;
        else if (id == ipccId(kClientAop, kSignalGlinkQmp)) bits |= kEvAop;
        else if (id == ipccId(kClientCdsp, kSignalGlinkQmp) || id == ipccId(kClientCdsp, kSignalSmp2p)) sm8750_cdsp_ipcc_irq(id);
        else wr(gIpcc, kIpccRecvDisable, id); // mask unexpected firmware-enabled signal
        wr(gIpcc, kIpccRecvClear, id);
    }
    if (bits) {
        __atomic_fetch_add(&gDoorbells, 1u, __ATOMIC_RELAXED);
        wake(bits);
    }
}

bool glinkRxPending() {
    return gGlinkStarted && gGlink.rx.data && !gGlink.broken &&
           *gGlink.rx.head != *gGlink.rx.tail && *gGlink.rx.head != gLastRxHead;
}

// Fallback hardware check used only when a bounded deadline expires without an interrupt.
uint32_t pollHardware() {
    ++gObservePolls;
    traceConsume();
    uint32_t bits = 0;
    if (gDoorbellsOn) {
        for (unsigned n = 0; n < 32; ++n) {
            const uint32_t id = rd(gIpcc, kIpccRecvId);
            ++gObserveReads;
            if (id == kIpccNone) break;
            wr(gIpcc, kIpccRecvClear, id);
            ++gObserveRecv; gObserveLastRecv = id; gObserveRecvMs = nowMs();
            ++gObserveClears; gObserveLastClear = id;
            if (id == ipccId(kClientLpass, kSignalGlinkQmp)) traceBell(true, id);
            if (id == ipccId(kClientLpass, kSignalSmp2p)) bits |= kEvSmp2p;
            else if (id == ipccId(kClientLpass, kSignalGlinkQmp)) bits |= kEvGlink;
            else if (id == ipccId(kClientAop, kSignalGlinkQmp)) bits |= kEvAop;
            else if (id == ipccId(kClientCdsp, kSignalGlinkQmp) || id == ipccId(kClientCdsp, kSignalSmp2p)) sm8750_cdsp_ipcc_irq(id);
        }
        if (bits) __atomic_fetch_add(&gDoorbells, 1u, __ATOMIC_RELAXED);
        if (glinkRxPending()) bits |= kEvGlink;
    }
    return bits;
}

// Blocks until IPCC SPI 229 or a client send wakes this thread; ms == 0 waits without a timer
// unless a tracked control command has a pending reply deadline.
uint32_t waitEvents(uint32_t ms) {
    if (gGlinkStarted) intentSummary();
    const uint32_t replyLeft = expireAndNextReplyMs(nowMs());
    uint32_t waitMs = ms;
    if (replyLeft != UINT32_MAX && (!waitMs || replyLeft < waitMs)) waitMs = replyLeft;

    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (glinkRxPending()) bits |= kEvGlink;
    if (bits) return bits;

    if (waitMs) {
        uint64_t deadline;
        clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
        assert_wait_deadline((event_t)(uintptr_t)&gPending, THREAD_UNINT, deadline);
    } else {
        assert_wait((event_t)(uintptr_t)&gPending, THREAD_UNINT);
    }
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (glinkRxPending()) bits |= kEvGlink;
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    const wait_result_t r = thread_block(THREAD_CONTINUE_NULL);
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (glinkRxPending()) bits |= kEvGlink;
    if (r == THREAD_AWAKENED || bits) {
        __atomic_fetch_add(&gIrqWakeups, 1u, __ATOMIC_RELAXED);
        return bits;
    }
    // Bounded deadline expired without an interrupt: count once, inspect IPCC/GLINK once,
    // and remain interrupt-driven.
    const uint64_t n = __atomic_add_fetch(&gIrqFallbackTimeouts, 1u, __ATOMIC_RELAXED);
    bits = pollHardware();
    if ((n & (n - 1)) == 0)
        say("irq: timeout fallback #%llu (bits %#x irqs %llu wakeups %llu)",
            (unsigned long long)n, bits,
            (unsigned long long)__atomic_load_n(&gIrqCount, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&gIrqWakeups, __ATOMIC_RELAXED));
    expireAndNextReplyMs(nowMs());
    return bits ? bits : (kEvAop | kEvSmp2p | kEvGlink);
}

void ipccWrite(uint32_t at, uint32_t value, const char *what) {
    if (gKnobs.trace) say("ipcc: write %s (+%#x) = %#x", what, at, value);
    wr(gIpcc, at, value);
    if (gKnobs.trace) say("ipcc: written %s", what);
}
void ring(uint32_t client, uint32_t signal) {
    wr(gIpcc, kIpccSend, ipccId(client, signal));
    ++gObserveSends; gObserveLastSend = ipccId(client, signal); gObserveSendMs = nowMs();
}
void kickAop(void *) {ring(kClientAop, kSignalGlinkQmp);}
void kickGlink(void *) {ring(kClientLpass, kSignalGlinkQmp); traceBell(false, ipccId(kClientLpass, kSignalGlinkQmp));}
void kickSmp2p() {ring(kClientLpass, kSignalSmp2p);}

// ---- SMEM helpers (allocation under the TCSR hardware mutex) ----
bool lockSmem() {
    // The mutex is held only for the few writes of one allocation by whichever processor has it; it is tried a bounded number of times.
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() {wr(gMutex, 0, 0);}
int allocItemIn(const QcomSmemPartition &part, uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &part, item, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *itemIn(const QcomSmemPartition &part, uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &part, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}
int allocItem(uint16_t item, uint32_t size) {return allocItemIn(gPart, item, size);}
volatile uint8_t *item(uint16_t id, uint32_t *size) {return gHavePart ? itemIn(gPart, id, size) : nullptr;}

void readCrashReason(char *out, size_t capacity) {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    out[0] = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    size_t n = 0;
    for (; n < capacity - 1 && n < size; ++n) {const char c = (char)gSmemW.va[at + n]; if (!c) break; out[n] = c >= 32 && c < 127 ? c : '.';}
    out[n] = 0;
}
void noteCrash() {
    char text[80];
    readCrashReason(text, sizeof text);
    if (text[0]) {note("crash: ", text); say("crash reason: %s", text);}
    if (IOLock *lock = clientLock()) {   // the health's own copy (gText is shared with the open: notes)
        IOLockLock(lock);
        strlcpy(gCrash, text, sizeof gCrash);
        IOLockUnlock(lock);
    }
}

bool mapAll() {
    int which = 0;
    if (!mapWindow(gSmemW, kSmem, kSmemSize)) which = 1;
    else if (!mapWindow(gMutex, kMutex, 0x1000)) which = 2;
    else if (!mapWindow(gIpcc, kIpcc, 0x1000)) which = 3;
    else if (!mapWindow(gAoss, kAoss, 0x1000)) which = 4;
    else if (!mapWindow(gRsc, kRscDrv, 0x10000)) which = 5;
    if (which) {gError = which; return false;}
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    gLayout = qcom_rsc_layout(rd(gRsc, 0));
    return true;
}

// ---- the survey: reads only ----
void survey(Sm8750AdspSurvey *s) {
    *s = {};
    s->slave = -1;
    s->partition = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart);
    gHavePart = s->partition == 0;
    if (gHavePart) {
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) s->items |= 1u << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) s->items |= 1u << 9;
    if (volatile uint8_t *in = item(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) s->slave = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    gSlaveBits = s->slave;
    const uint32_t up = 0xffff;
    s->aoss = (rd(gAoss, 0) == 0x4d41494cu ? 1u : 0u) << 12 | (uint32_t)(rd(gAoss, 0xc) == up) << 8 | (uint32_t)(rd(gAoss, 0x24) == up) << 9 |
              (uint32_t)(rd(gAoss, 0x14) == up) << 10 | (uint32_t)(rd(gAoss, 0x2c) == up) << 11;
    s->rsc_id = rd(gRsc, 0);
    readCrashReason(s->crash, sizeof s->crash);
}

void service(uint32_t bits);
void watchSoccp();

// ---- RPMh proxy votes ----
bool readCmdDb(uint8_t *copy) {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = rd(db, i); memcpy(copy + i, &w, 4);}
    unmap(db);
    return true;
}
QcomRpmhResource gLcx, gLmx;
bool gVoted;

// Apps RSC DRV-2 writes go through XNU's unified RPMh transport (sm8750_rpmh_write_batch).
int writeBatch(const uint32_t *addresses, const uint32_t *values, unsigned count, const char *why) {
    if (!count || count > 3) return -22;
    sm8750_rpmh_cmd batch[3];
    for (unsigned i = 0; i < count; ++i) batch[i] = {addresses[i], values[i], 1u};
    const int kr = sm8750_rpmh_write_batch(0u, batch, count);
    const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
    say("rsc: %s count %u value0 %u value1 %u via sm8750_rpmh_write_batch rc %d (kr %d)",
        why, count, values[0], count > 1 ? values[1] : 0, rc, kr);
    return rc;
}

int vote(uint32_t lcx, uint32_t lmx, const char *why) {
    const uint32_t addresses[] = {gLcx.address, gLmx.address};
    const uint32_t values[] = {lcx, lmx};
    return writeBatch(addresses, values, 2, why);
}

// ---- secure world calls (Sm8750Scm: INTERRUPTED, WAITQ_SLEEP polled, EBUSY) ----
Sm8750Scm gScm;
IOLock *gScmLock;
uint64_t nowUs(void *) {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000;}
void sleepUs(void *, uint32_t us) {if (us >= 1000) IOSleep(us / 1000); else IODelay(us);}
// The kernel-wide secure-call lock (package/include/Sm8750ScmLock.h, docs/scm-lock.md): Sm8750Gpu's word, imported (Sm8750Power.json
// names Sm8750Gpu as a library). Taken after our own SCM mutex around every yielding request, and once around each image's PAS
// sequence (startImage), so no other kext's secure call runs between init_image and auth_and_reset.
SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagPower, "Sm8750Power");
void scmLock(void *) {IOLockLock(gScmLock); sm8750_scm_kernel_take(&gScmShared);}
void scmUnlock(void *) {sm8750_scm_kernel_give(&gScmShared); IOLockUnlock(gScmLock);}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs, scmLock, scmUnlock, nullptr, nullptr};
// A secure call with a line before it (and a moment for the console) and one after it: a call the secure world does not return from
// leaves the first line last in the log.
template <typename F> bool secure(const char *what, F call) {
    say("smc: %s: calling", what);
    IOSleep(20);
    Sm8750SmcResult r = {};
    const uint64_t t0 = nowUs(nullptr);
    const Sm8750ScmStatus status = call(&r);
    const uint64_t us = nowUs(nullptr) - t0;
    gScmX0 = r.x0;
    gScmX1 = r.x1;
    say("smc: %s: %s (status %d, x0 %lld, x1 %#llx, %u SMCs: %u interrupted, %u wait-queue, %u busy; %llu us)", what,
        status == Sm8750ScmOk ? "ok" : "FAILED", (int)status, (long long)r.x0, (unsigned long long)r.x1, r.calls, r.interrupted, r.waitq,
        r.busy, (unsigned long long)us);
    return status == Sm8750ScmOk;
}
void shutdownPas(uint32_t pas) {
    const uint64_t args[4] = {pas, 0, 0, 0};
    char what[32];
    snprintf(what, sizeof what, "PAS %u shutdown", pas);
    secure(what, [&](Sm8750SmcResult *out) {
        return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, out);
    });
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// ---- a firmware image: parsed from its file, metadata handed over, segments written into the carveout ----
struct Image {  // plain data, zero at start: the two live in static storage (a few KiB of header table each, kept off the stack)
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
};
Image gDtbImage, gAdspImage;
int fileRead(void *context, uint64_t offset, void *to, size_t length) {return sm8750_fw_read(context, offset, to, length);}
void release(Image &image) {
    if (image.file) sm8750_fw_close(image.file);
    if (image.meta) image.meta->release();
    image.file = nullptr; image.meta = nullptr;
}
int openImage(Image &image, const char *path) {
    int rc = sm8750_fw_open(path, &image.file, &image.size);
    if (rc) {image.file = nullptr; return rc;}
    rc = qcom_mdt_parse(&image.mdt, image.size, fileRead, image.file);
    return rc ? 1000 - rc : 0;
}
// The metadata (ELF and program headers, then the hash segment) in physically contiguous memory, cleaned to the point of coherency.
int prepareMetadata(Image &image, uint64_t *phys) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes,
                                                                 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    uint8_t *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&image.mdt, fileRead, image.file, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    *phys = image.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    say("metadata: %llu bytes at %#llx (%s image, cleaned)", (unsigned long long)bytes, (unsigned long long)*phys,
        image.mdt.relocatable ? "a relocatable" : "a fixed");
    return *phys && !(*phys & 0xfff) ? 0 : -14;
}
IOOptionBits carveoutCache() {
    return gKnobs.map == 1 ? kIOMapPostedWrite : gKnobs.map == 2 ? kIOMapInhibitCache : kIOMapWriteCombineCache;
}
const char *carveoutCacheName() {
    return gKnobs.map == 1 ? "Device-nGnRE" : gKnobs.map == 2 ? "Device-nGnRnE" : "write-combined (Normal non-cacheable)";
}
// Stores of 8 aligned bytes (bytes at the ends), no memcpy/bzero: the copy works on every mapping type and uses no DC ZVA.
void copyOut(volatile uint8_t *to, const uint8_t *from, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) {*to++ = *from++; --n;}
    for (; n >= 8; n -= 8, to += 8, from += 8) {
        uint64_t v;
        memcpy(&v, from, 8);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}
void zeroOut(volatile uint8_t *to, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) {*to++ = 0; --n;}
    for (; n >= 8; n -= 8, to += 8) *reinterpret_cast<volatile uint64_t *>(to) = 0;
    while (n--) *to++ = 0;
}
int loadSegments(Image &image, uint64_t base, uint64_t size) {
    Window region = {};
    // A relocatable image is mapped only as far as mem_setup declared it (its span), a fixed one as the whole carveout.
    const uint64_t span = image.mdt.relocatable ? qcom_mdt_span(&image.mdt) : size;
    if (span < size) size = span;
    say("carveout %#llx + %#llx: mapping %s", (unsigned long long)base, (unsigned long long)size, carveoutCacheName());
    if (!mapWindow(region, base, size, carveoutCache())) return -12;
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    unsigned written = 0;
    for (unsigned i = 0; !rc && i < image.mdt.count; ++i) {
        const QcomMdtSegment &s = image.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image.mdt, i, base, size, &at)) {rc = -7; break;}
        if (gKnobs.trace && (written < 3 || i + 1 == image.mdt.count))
            say("segment %u: %llu bytes from the file, %llu zero, at +%#llx", i, (unsigned long long)s.file_size,
                (unsigned long long)(s.memory_size > s.file_size ? s.memory_size - s.file_size : 0), (unsigned long long)at);
        const bool verbose = gKnobs.trace && (written < 3 || i + 1 == image.mdt.count);
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (sm8750_fw_read(image.file, s.file_offset + done, bounce, n)) {rc = -5; break;}
            if (verbose && !done) say("segment %u: %zu bytes read from the file; storing them", i, n);
            copyOut(to + done, bounce, n);
            if (verbose && !done) say("segment %u: first %zu bytes stored", i, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) zeroOut(to + s.file_size, s.memory_size - s.file_size);
        written++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmap(region);
    say("carveout: %u segments written, unmapped (%d)", written, rc);
    return rc;
}

// One image: metadata, init_image, mem_setup (relocatable images), segments, auth_and_reset, each its own step (firstStep .. +4).
// Returns 0 when started, 1 when sm8750-power-stop ended it, negative on a failure. startImage holds the secure-call lock across it.
// A negative firstStep is an image outside the DSP's steps (the SoCCP): the same calls, without the step bookkeeping.
bool beginOf(int first, int offset, const char *name) {return first < 0 || begin(first + offset, name);}
void stageOf(int first, int offset) {if (first >= 0) stage(first + offset);}
int startImageHeld(Image &image, const char *name, uint32_t pas, uint64_t base, uint64_t size, int firstStep) {
    char what[64];
    uint64_t phys = 0;
    int rc;
    if (!size || base % 4096 || size % 4096 || qcom_mdt_span(&image.mdt) > size) return -22;
    for (uint64_t off = 0; off < size; off += 4096) {
        if (!pmap_valid_address(base + off)) continue;
        say("refusing firmware write to XNU-managed page %#llx", (unsigned long long)(base + off));
        return -22;
    }
    if (!beginOf(firstStep, 0, name)) return 1;
    if ((rc = prepareMetadata(image, &phys))) return rc;

    stageOf(firstStep, 0);
    if (gKnobs.loadFirst) {   // sm8750-power-load-first: the segments before init_image and mem_setup
        if (!beginOf(firstStep, 3, name)) return 1;
        if ((rc = loadSegments(image, base, size))) return rc;
        stageOf(firstStep, 3);
    }
    if (!beginOf(firstStep, 1, name)) return 1;
    snprintf(what, sizeof what, "PAS init_image (%s, PAS %u)", name, pas);
    if (!secure(what, [&](Sm8750SmcResult *r) {return Sm8750ScmPasInitImage(&gScm, pas, phys, r);})) return -1;
    stageOf(firstStep, 1);
    if (image.mdt.relocatable) {
        if (!beginOf(firstStep, 2, name)) return 1;
        const uint64_t span = qcom_mdt_span(&image.mdt);
        snprintf(what, sizeof what, "PAS mem_setup (%s, %#llx + %#llx)", name, (unsigned long long)base, (unsigned long long)span);
        if (!secure(what, [&](Sm8750SmcResult *r) {return Sm8750ScmPasMemSetup(&gScm, pas, base, span, r);})) return -2;
        stageOf(firstStep, 2);
    } else {
        if (firstStep >= 0) say("step %d (%s): not needed, a fixed image", firstStep + 2, sm8750_adsp_stage_name(firstStep + 2));
    }
    if (!gKnobs.loadFirst) {
        if (!beginOf(firstStep, 3, name)) return 1;

        if ((rc = loadSegments(image, base, size))) return rc;
        stageOf(firstStep, 3);
    }
    if (!beginOf(firstStep, 4, name)) return 1;
    snprintf(what, sizeof what, "PAS auth_and_reset (%s, PAS %u)", name, pas);
    if (!secure(what, [&](Sm8750SmcResult *r) {return Sm8750ScmPasAuthAndReset(&gScm, pas, r);})) return -3;
    stageOf(firstStep, 4);
    return 0;
}
int startImage(Image &image, const char *name, uint32_t pas, uint64_t base, uint64_t size, int firstStep) {
    sm8750_scm_kernel_take(&gScmShared);
    const int rc = startImageHeld(image, name, pas, base, size, firstStep);
    sm8750_scm_kernel_give(&gScmShared);
    return rc;
}

// ---- events ----
uint32_t gSlave;
bool gHandedOver;
uint32_t gSlaveChanges, gHandoverAgain;
void serviceSmp2p() {
    if (!gP2p.in) {
        if (volatile uint8_t *in = item(kItemIn, nullptr)) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    // The piano ADSP raises handover again after every power collapse (kernel.md §2.5, K:9adeb3213d24), so the bits may change often:
    // the first 16 changes are logged, then every 64th; fatal and ready changes always are (below).
    if (value != gSlave && (++gSlaveChanges <= 16 || gSlaveChanges % 64 == 0)) say("slave-kernel bits %#x (change %u)", value, gSlaveChanges);
    gSlave = value;
    gSlaveBits = (int32_t)value;
    if ((changed & value & kFatal)) {
        erhai_adsp_charger_transport_lost();
        // Every DSP crash puts the charger back on its defaults (Ubuntu #3: a sensor-framework loop restarted the ADSP about 8
        // times a minute; natively nothing serves the sensors' files). Nothing here restarts it: the count and the reason are logged.
        gRestarts = gRestarts + 1;
        say("the DSP reports a FATAL error (%u since the start)", gRestarts);
        noteCrash();
    }
    if ((changed & ~value & kReady) && gStage >= Sm8750AdspReady) say("the DSP is no longer ready (slave-kernel %#x)", value);
    if ((changed & value & kHandover) && gHandedOver && ++gHandoverAgain <= 3)
        say("handover raised again (%u; a DSP power collapse): ignored, it is one-shot per DSP boot", gHandoverAgain);
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        sm8750_rpmh_adsp_handover();
        say("handover: the DSP holds its own votes now");
        if (gVoted) {vote(0, 0, "proxy votes off at handover"); gVoted = false;}
    }
}
void logReplyExpiredDiag(uint32_t opcode, uint32_t token, uint32_t port) {
    static unsigned logged;
    if (logged >= 8) return;
    ++logged;
    serviceSmp2p();
    char crash[80];
    readCrashReason(crash, sizeof crash);
    const uint32_t txH = gGlink.tx.head ? *gGlink.tx.head : 0xffffffffu;
    const uint32_t txT = gGlink.tx.tail ? *gGlink.tx.tail : 0xffffffffu;
    const uint32_t rxH = gGlink.rx.head ? *gGlink.rx.head : 0xffffffffu;
    const uint32_t rxT = gGlink.rx.tail ? *gGlink.rx.tail : 0xffffffffu;
    say("ADSP reply timeout #%u: op=%#x tok=%u port=%#x slave=%#x tx=%u/%u rx=%u/%u broken=%u crash=\"%s\"",
        logged, opcode, token, port, gSlave, txH, txT, rxH, rxT, gGlink.broken, crash);
}

void applyClients();
void pumpSends();
uint32_t gUnknownSeen, gReturnsSeen, gReturnRetrySeen, gReturnLogs;
bool gReturnsLogged, gReturnRecoveryLogged;
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) {
            qcom_glink_set_rx(&gGlink, rx, size);
            say("GLINK: the DSP's FIFO is there (%u bytes)", size);
        }
    }
    const bool agreed = gGlink.version_agreed;
    traceConsume();
    qcom_glink_poll(&gGlink);
    if (gGlink.rx.head) gLastRxHead = *gGlink.rx.head;
    traceConsume();
    if ((gGlink.broken != 0) != (gLinkTrack.broken != 0)) {
        adsp_link_broken(&gLinkTrack, gGlink.broken != 0);
        linkChanged();
        if (gGlink.broken) {
            erhai_adsp_charger_transport_lost();
            say("GLINK: the transport is broken (link generation %u)", gLinkTrack.generation);
        }
    }
    pumpSends();
    const uint32_t retired = gGlink.done_retried + gGlink.reply_retried;
    const uint32_t returns = gGlink.done_deferred + gGlink.reply_deferred + retired;
    const bool changed = returns != gReturnsSeen || gGlink.retry_pending != gReturnRetrySeen;
    if (!gReturnsLogged || (changed && (gReturnLogs < 8 || !(returns & 63u))) || (!gReturnRecoveryLogged && retired)) {
        say("GLINK returns: done %u deferred/%u retired, replies %u/%u, tx-full %u, retry %u [sens-ab2:rx-return-debt]",
            gGlink.done_deferred, gGlink.done_retried, gGlink.reply_deferred, gGlink.reply_retried, gGlink.tx_blocked,
            gGlink.retry_pending);
        gReturnsLogged = true; gReturnsSeen = returns; gReturnRetrySeen = gGlink.retry_pending;
        if (retired) gReturnRecoveryLogged = true;
        ++gReturnLogs;
    }
    if (!agreed && gGlink.version_agreed) say("GLINK: version agreed (features %#x)", gGlink.features);
    if (gGlink.unknown_opens != gUnknownSeen) {
        gUnknownSeen = gGlink.unknown_opens;
        if (strncmp(gText, "crash: ", 7)) note("open: ", gGlink.unknown_names);
    }
    if (gGlink.version_agreed && gStage >= Sm8750AdspReady && gStage < Sm8750AdspGlink) stage(Sm8750AdspGlink);
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    if (up && gStage >= Sm8750AdspGlink && gStage < Sm8750AdspChannelUp) stage(Sm8750AdspChannelUp);
}
void service(uint32_t bits) {
    ObserveWrite observing;
    if ((bits & kEvAop) && gQmp.ram) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink | kEvSend)) {serviceSmp2p(); watchSoccp();}
    if (bits & (kEvGlink | kEvSend)) {applyClients(); serviceGlink();}
    sm8750_qrtr_poll();   // server changes a client's open asked for (Sm8750Qrtr.c)
}
// Runs events until done() holds or ms pass; returns done().
template <typename F> bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000) + 1));
    }
    return true;
}

// ---- client glue (DSP thread side) ----
// No lock is held across these: a client's callback may queue sends (gClientLock, taken and dropped inside) and nothing else waits.
void timed(uint64_t since, const char *name) {
    const uint64_t ms = nowMs() - since;
    if (ms > kSlowCallbackMs) sm8750_adsp_slow_callback(name, (uint32_t)ms);
}
void clientState(void *context, QcomGlinkChannel *, int up) {
    Sm8750AdspChannel *c = static_cast<Sm8750AdspChannel *>(context);
    if (!up) for (auto &r : gReplyWait) if (r.channel == c) r.channel = nullptr;
    adsp_link_channel(&gLinkTrack, (unsigned)(c - gClients), up);
    linkChanged();
    say("channel %s %s%s", c->name, up ? "up" : "down", up ? "" : " (link generation moves)");
    if (c->client.state) {
        const uint64_t t = nowMs();
        c->client.state(c->context, up);
        timed(t, c->name);
    }
}
void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    Sm8750AdspChannel *c = static_cast<Sm8750AdspChannel *>(context);
    replyReceived(c, data, length);
    if (__atomic_load_n(&gTracePort, __ATOMIC_ACQUIRE)) {
        const AdspTraceHeader h = atrHeader(data, length, !strcmp(c->name, "IPCRTR"), true);
        const int port = tracePort(c, h, true);
        if (port >= 0) tracePacket(port, kTraceRx, "rx", 0, h, length, 0, 0);
    }
    if (c->client.receive) {
        const uint64_t t = nowMs();
        c->client.receive(c->context, data, length);
        timed(t, c->name);
    }
}
void applyClients() {
    if (!gGlinkStarted) return;
    const QcomGlinkClient glue = {clientState, clientReceive};
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        Sm8750AdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(&gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}
// One message per channel per round, so a busy channel (a client's) never holds the charger's behind it in the shared FIFO.
void pumpSends() {
    uint32_t blocked = 0;
    for (bool progress = true; progress;) {
        progress = false;
        for (unsigned i = 0; i < gClientCount; ++i) {
            Sm8750AdspChannel &c = gClients[i];
            if ((blocked >> i) & 1 || !c.glink || !c.glink->up) continue;
            IOLockLock(gClientLock);
            Message *m = c.count ? &c.queue[c.head] : nullptr;
            IOLockUnlock(gClientLock);
            if (!m) continue;
            // Only this thread takes messages off the queue, so m stays valid while the lock is dropped for the send.
            traceConsume();
            const uint32_t head = m->trace_id ? *gGlink.tx.head : 0, tail = gTraceTail;
            const uint64_t read = gTraceRead;
            const int rc = qcom_glink_send(&gGlink, c.glink, m->data, m->length);
            if (!firstSpfPublished && isSpfQuery(&c, m->data, m->length)) {
                unsigned valid = 0, fit = 0;
                for (const auto &intent : c.glink->remote) {
                    valid += intent.valid;
                    fit += intent.valid && !intent.busy && intent.size >= m->length;
                }
                const unsigned asked = c.glink->intent_asked;
                if (!spfTxEvents || rc != spfLastResult || valid != spfLastValid || fit != spfLastFit || asked != spfLastAsked) {
                    if (spfTxEvents < 8 || rc == QcomGlinkOk)
                        say("SPF GLINK send rc %d token %u remote-valid %u free-fit-after-send %u intent-asked %u",
                            rc, replyWord(m->data + 16), valid, fit, asked);
                    ++spfTxEvents;
                    spfLastResult = rc; spfLastValid = valid; spfLastFit = fit; spfLastAsked = asked;
                }
                firstSpfPublished = rc == QcomGlinkOk;
            }
            if (m->trace_id) {
                const AdspTraceHeader h = atrHeader(m->data, m->length, !strcmp(c.name, "IPCRTR"), false);
                const int port = tracePort(&c, h, false);
                if (port >= 0 && rc == QcomGlinkOk && gTraceCounts[port][kTracePublish] < kTraceCap) {
                    const uint64_t end = read + atrDistance(tail, head, gGlink.tx.length) + ((16 + m->length + 7) & ~7u);
                    tracePacket(port, kTracePublish, "publish", m->trace_id, h, m->length, head, end);
                    for (auto &f : gTraceFlight) if (!f.id) {f = {m->trace_id, (uint32_t)port, end, h}; break;}
                } else if (port >= 0 && rc != QcomGlinkOk) {
                    tracePacket(port, kTraceBlocked, "blocked", m->trace_id, h, m->length, head, 0, rc);
                    if (gTraceCounts[port][kTraceBlocked] < kTraceCap) {
                        unsigned valid = 0, busy = 0, fit = 0;
                        for (const auto &r : c.glink->remote) {valid += r.valid; busy += r.valid && r.busy;
                            fit += r.valid && !r.busy && r.size >= m->length;}
                        say("[sens-trace1] ev=intents port=%s id=%u valid=%u busy=%u fit=%u asked=%u up=%u broken=%u",
                            port ? "pmic" : "light", m->trace_id, valid, busy, fit, c.glink->intent_asked, c.glink->up, gGlink.broken);
                    }
                }
            }
            traceConsume();
            if (rc != QcomGlinkOk) {blocked |= 1u << i; continue;}
            replySent(&c, m->data, m->length);
            IOLockLock(gClientLock);
            c.head = (c.head + 1) % kQueue;
            c.count--;
            IOLockUnlock(gClientLock);
            progress = true;
        }
    }
}

// ---- the bring-up ----
bool enableDoorbells() {
    const uint32_t enable[3] = {ipccId(kClientLpass, kSignalSmp2p), ipccId(kClientLpass, kSignalGlinkQmp), ipccId(kClientAop, kSignalGlinkQmp)};
    static const char *const kNames[3] = {"RECV_ENABLE LPASS SMP2P", "RECV_ENABLE LPASS GLINK", "RECV_ENABLE AOP QMP"};
    // Mirror Linux qcom_ipcc_probe(): disable clear-on-read so clears are explicit via RECV_SIGNAL_CLEAR.
    const uint32_t cfg = rd(gIpcc, kIpccConfig);
    if (cfg & kIpccClearOnRecvRd) wr(gIpcc, kIpccConfig, cfg & ~kIpccClearOnRecvRd);
    // Mask our signals and drain any stale boot-era pending doorbells before attaching level-high SPI 229.
    for (unsigned i = 0; i < 3; ++i) wr(gIpcc, kIpccRecvDisable, enable[i]);
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd(gIpcc, kIpccRecvId);
        if (id == kIpccNone) break;
        if (id != enable[0] && id != enable[1] && id != enable[2]) wr(gIpcc, kIpccRecvDisable, id);
        wr(gIpcc, kIpccRecvClear, id);
    }
    uint32_t readback = 0;
    uint64_t router = 0;
    const IOReturn rc = armcpu_spi_attach(kIpccIntid, false, ipccPrimaryIrq, nullptr, &readback, &router);
    // Group 1 (bit 0), enabled (bit 1), level-triggered (bit 2 == 0).
    if (rc != kIOReturnSuccess || (readback & 0x7u) != 0x3u) {
        if (rc == kIOReturnSuccess) armcpu_spi_set_enabled(kIpccIntid, false);
        say("irq: SPI %u (INTID %u) attach failed rc %#x readback %#x", kIpccSpi, kIpccIntid, unsigned(rc), readback);
        erhai_adsp_publish_irq(false, kIpccSpi);
        return false;
    }
    for (unsigned i = 0; i < 3; ++i) ipccWrite(kIpccRecvEnable, enable[i], kNames[i]);
    gObserveEnabled = 7; // only records the existing three enable strobes, never a mask readback
    gDoorbellsOn = true;
    erhai_adsp_publish_irq(true, kIpccSpi);
    return true;
}

int openPair(Image &dtb, Image &adsp, const char *source, char *path, size_t size) {
    const bool modem = !strcmp(source, "modem:");
    snprintf(path, size, modem ? "%sadsp_dtb" : "%s/adsp_dtb.mbn", source);
    int rc = openImage(dtb, path);
    if (rc) return rc;
    snprintf(path, size, modem ? "%sadsp" : "%s/adsp.mbn", source);
    if ((rc = openImage(adsp, path))) release(dtb);
    return rc;
}
int openFirmware(Image &dtb, Image &adsp, char *path, size_t size, const char *chosen) {
    static const uint32_t pauses[] = {1, 2, 4, 8, 16, 30, 30, 30};
    const char *source = chosen ? chosen : "modem:";
    for (unsigned i = 0;; ++i) {
        const int rc = openPair(dtb, adsp, source, path, size);
        if (!rc) return 0;
        if (rc != ENOENT && rc != ENXIO && rc != EIO) return rc;  // found but unusable
        if (i == sizeof pauses / sizeof pauses[0]) return rc;
        if (!i) say("firmware not readable yet (%s: %d); trying again for about two minutes", path, rc);
        IOSleep(pauses[i] * 1000);
    }
}

void shutdownDsp(bool dtb, bool adsp) {
    if (adsp) shutdownPas(kPasAdsp);
    if (dtb) shutdownPas(kPasDtb);
}

void dropVotes() {
    if (gVoted) {vote(0, 0, "proxy votes off after a failure"); gVoted = false;}
}

bool start() {
    char dir[80] = "";
    const bool chosen = PE_parse_boot_argn("sm8750-power-fw", dir, sizeof dir) && dir[0];
    char path[112];
    Image &dtb = gDtbImage, &adsp = gAdspImage;
    if (!begin(Sm8750AdspFirmware, chosen ? dir : "modem_a (else modem_b) image/ through NativeUfs, read only")) return false;
    int rc = openFirmware(dtb, adsp, path, sizeof path, chosen ? dir : nullptr);
    if (rc) {note("fw: ", path); fail(Sm8750AdspFirmware, rc); return false;}
    gAdspKib = (uint32_t)(adsp.size >> 10);
    say("firmware: %s (%u KiB, %u segments; DTB image %u segments)", path, gAdspKib, adsp.mdt.count, dtb.mdt.count);
    stage(Sm8750AdspFirmware);
    if (gSlaveBits > 0) {  // running already: left alone
        note("", "the DSP is running already");
        fail(Sm8750AdspFirmware, -114); release(dtb); release(adsp); return false;
    }

    // Our SMP2P item, before the DSP starts (it looks for it at boot).
    if (!begin(Sm8750AdspSmp2p, "SMEM item 429 under TCSR mutex 3 (0x1f43000)")) {release(dtb); release(adsp); return false;}
    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) {fail(Sm8750AdspSmp2p, rc); release(dtb); release(adsp); return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut, nullptr)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    stage(Sm8750AdspSmp2p);
    if (!begin(Sm8750AdspDoorbells, "IPCC 0x406000: receive LPASS SMP2P/GLINK and AOP, ring LPASS SMP2P")) {
        release(dtb); release(adsp); return false;
    }
    if (!enableDoorbells()) {fail(Sm8750AdspDoorbells, -5); release(dtb); release(adsp); return false;}
    ipccWrite(kIpccSend, ipccId(kClientLpass, kSignalSmp2p), "SEND LPASS SMP2P");
    stage(Sm8750AdspDoorbells);

    if (gKnobs.qmp) {
        if (!begin(Sm8750AdspLoadState, "AOSS QMP 0xc300000: open, then {class: image, res: load_state, name: adsp, val: on}")) {
            release(dtb); release(adsp); return false;
        }
        qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
        for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase) {
            waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0;});
            say("qmp: state %d after phase %d", gQmp.state, phase);
        }
        if (gQmp.state != QcomQmpOpen) {fail(Sm8750AdspLoadState, gQmp.state); release(dtb); release(adsp); return false;}
        say("qmp: open; sending load_state");
        qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
        if (!waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen;})) {
            qcom_qmp_abandon(&gQmp);
            fail(Sm8750AdspLoadState, -60); release(dtb); release(adsp); return false;
        }
        say("qmp: the AOP took the message");
        stage(Sm8750AdspLoadState);
    } else {
        say("step %d (%s) skipped: sm8750-power-qmp=0", Sm8750AdspLoadState, sm8750_adsp_stage_name(Sm8750AdspLoadState));
    }

    if (gKnobs.rpmh) {
        if (!begin(Sm8750AdspRails, "cmd-db lcx.lvl/lmx.lvl, highest level, apps RSC drv-2 active TCS")) {release(dtb); release(adsp); return false;}
        // A copy of the command database, held only while the levels are looked up.
        struct CmdDbCopy {uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize)); ~CmdDbCopy() {if (bytes) IOFreeData(bytes, kCmdDbSize);}} copy;
        uint8_t *const db = copy.bytes;
        uint32_t lcx = 0, lmx = 0;
        if (!db || !readCmdDb(db) || qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gLcx) || qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gLmx) ||
            qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcx) || qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmx)) {
            fail(Sm8750AdspRails, -2); release(dtb); release(adsp); return false;
        }
        say("cmd-db: lcx.lvl at %#x (%u levels, top %u), lmx.lvl at %#x (%u levels, top %u)", gLcx.address, gLcx.level_count,
            gLcx.level_count ? gLcx.levels[gLcx.level_count - 1] : 0, gLmx.address, gLmx.level_count,
            gLmx.level_count ? gLmx.levels[gLmx.level_count - 1] : 0);
        gVoted = true;   // a vote that did not complete may still take effect: it is taken back at handover or on a failure
        if ((rc = vote(lcx, lmx, "proxy votes for the DSP start"))) {
            fail(Sm8750AdspRails, rc); dropVotes(); release(dtb); release(adsp); return false;
        }
        stage(Sm8750AdspRails);
    } else {
        say("step %d (%s) skipped: sm8750-power-rpmh=0 (the rails stay where the boot stages and the AOP left them)", Sm8750AdspRails,
            sm8750_adsp_stage_name(Sm8750AdspRails));
    }

    // The DSP's devicetree image first, as its own authenticated image, then the DSP image.
    rc = startImage(dtb, "DTB", kPasDtb, kDtbBase, kDtbSize, Sm8750AdspDtbMeta);
    if (rc) {
        if (rc < 0) {
            const int step = gCurrent;
            fail(step, rc);
            if (step > Sm8750AdspDtbInit) shutdownDsp(true, false);
            dropVotes();
        }
        release(dtb); release(adsp); return false;
    }
    rc = startImage(adsp, "DSP", kPasAdsp, kAdspBase, kAdspSize, Sm8750AdspMeta);
    if (rc) {
        if (rc < 0) {
            const int step = gCurrent;
            fail(step, rc);
            shutdownDsp(true, step > Sm8750AdspInit);
            dropVotes();
        }
        release(dtb); release(adsp); return false;
    }
    if (!begin(Sm8750AdspReady, "SMP2P slave-kernel ready (bit 1) or fatal (bit 0), at most 5 s")) {release(dtb); release(adsp); return false;}
    const uint64_t began = mach_absolute_time();
    const bool ready = waitUntil(5000, [] {return (gSlave & (kReady | kFatal)) != 0;});
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    gReadyMs = (uint32_t)(ns / 1000000);
    release(dtb);
    release(adsp);  // the metadata may go once the images are authenticated
    if (!ready || (gSlave & kFatal)) {
        noteCrash();
        fail(Sm8750AdspReady, ready ? -5 : -60);
        shutdownDsp(true, true);
        if (!gHandedOver) dropVotes();
        return false;
    }
    say("ready after %u ms", gReadyMs);
    stage(Sm8750AdspReady);
    return true;
}

bool startGlink() {
    ObserveWrite observing;
    say("GLINK: SMEM items 478 (descriptor) and 479 (our FIFO, %u bytes); the DSP's FIFO is item 480", kGlinkFifo);
    int rc = allocItem(kItemGlinkDesc, 32);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) {fail(Sm8750AdspGlink, rc ? rc : -2); return false;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    // Descriptor words: our FIFO's tail and head, then the DSP's FIFO's tail and head.
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    gGlink.dynamic_intents = gIntentGrant == 1;
    gGlink.intent_alloc = allocIntent;
    gGlink.intent_free = freeIntent;
    gGlink.intent_event = intentEvent;
    gGlinkStarted = true;
    say("GLINK: our FIFO %u bytes, version sent (dynamic_intents=%u)", size, gGlink.dynamic_intents);
    applyClients();
    serviceGlink();
    return true;
}

// ---- the SoCCP ----
// The bootloader leaves an early SoCCP image running in D0 with no bus vote of its own; it reaches DDR through aggre2 and the
// system NoC. The vendor's image, soccp.mbn from the device's own firmware partition (read as the DSP's images are), parks itself
// in D3 once started through PAS 51. The kernel holds the SoCCP's path to DDR and the boot chain's bus votes in the sleep set until
// a suspend's entry reads D3 (sm8750_rpmh_soccp_gate in sm8750_rpmh.h): that read is the gate, so this code only starts the image
// and says how it went. Facts as Linux's erhai remoteproc qcom_q6v5_pas.c (the SM8750 SoCCP) and sm8750.dtsi have them: PAS 51,
// the carveout soccp_mem, the CX and MX proxy domains while it starts, SMP2P with remote pid 19 over SMEM items 617 (in) and 616
// (out), IPCC client 46, a start that waits at most 5 s; the D-state bits 2 D0, 4 D1, 8 D3. Runs on the DSP thread: the firmware
// reads and the secure calls are its own.
constexpr uint32_t kPasSoccp = 51, kSoccpPid = 19, kSoccpItemIn = 617, kSoccpItemOut = 616, kClientSoccp = 46;
constexpr uint32_t kSoccpD3 = 1u << 3, kSoccpStartMs = 5000, kSoccpPollMs = 10;
constexpr uint64_t kSoccpBase = ERHAI_ADSP_SOCCP_BASE, kSoccpSize = ERHAI_ADSP_SOCCP_SIZE;
Image gSoccpImage;
QcomSmp2p gSoccpP2p;
QcomSmemPartition gSoccpPart;
bool gSoccpWatch;
uint32_t gSoccpBits;
QcomRpmhResource gCx, gMx;
const char *soccpDstateName(uint32_t v) {
    return v == 0xffffffffu ? "not read" : v & kSoccpD3 ? "D3" : v & 4u ? "D1" : v & 2u ? "D0" : "unknown";
}

// CX and MX at their highest level while the image starts (Linux's proxy power domains). sm8750_rpmh_proxy_arc sends the maximum
// of the level and the HLOS's own vote and keeps the proxy out of the cache, so taking it back leaves the GPU's or the boot chain's
// vote on DRV-2 as it was.
bool soccpProxy(bool on) {
    if (!on) {
        if (!gCx.address) return true;
        const kern_return_t cx = sm8750_rpmh_proxy_arc(gCx.address, 0xffffffffu), mx = sm8750_rpmh_proxy_arc(gMx.address, 0xffffffffu);
        say("soccp: CX/MX proxy votes taken back (kr %d, %d)", cx, mx);
        gCx = {}; gMx = {};
        return !cx && !mx;
    }
    struct CmdDbCopy {uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize)); ~CmdDbCopy() {if (bytes) IOFreeData(bytes, kCmdDbSize);}} copy;
    uint32_t cx = 0, mx = 0;
    if (!copy.bytes || !readCmdDb(copy.bytes) || qcom_cmd_db_find(copy.bytes, kCmdDbSize, "cx.lvl", &gCx) ||
        qcom_cmd_db_find(copy.bytes, kCmdDbSize, "mx.lvl", &gMx) || qcom_rpmh_level_index(&gCx, 0xffffffffu, &cx) ||
        qcom_rpmh_level_index(&gMx, 0xffffffffu, &mx)) {
        gCx = {}; gMx = {};
        say("soccp: cx.lvl/mx.lvl not found in cmd-db: no proxy votes, the start goes on at the rails' current levels");
        return false;
    }
    const kern_return_t krc = sm8750_rpmh_proxy_arc(gCx.address, cx), krm = sm8750_rpmh_proxy_arc(gMx.address, mx);
    say("soccp: CX/MX proxy votes for the start: cx.lvl %#x level %u (kr %d), mx.lvl %#x level %u (kr %d)", gCx.address, cx, krc,
        gMx.address, mx, krm);
    return !krc && !krm;
}

// SMP2P with the SoCCP, polled (its doorbell is not taken): our item made before the start, as Linux's smp2p does at its probe;
// returns the slave-kernel bits seen so far (fatal 0, ready 1, handover 2), 0 before the SoCCP has made its item.
uint32_t serviceSoccpSmp2p(const QcomSmemPartition &part) {
    if (!gSoccpP2p.out) return 0;
    if (!gSoccpP2p.in) {
        if (volatile uint8_t *in = itemIn(part, kSoccpItemIn, nullptr)) gSoccpP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return 0;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gSoccpP2p, "slave-kernel", &value, &changed)) ring(kClientSoccp, kSignalSmp2p);
    return value;
}

// After the start, at every SMP2P event (each system wake drains them): a change of the SoCCP's slave-kernel bits (fatal 0, ready 1,
// handover 2), with the D-state then. Linux takes the same bits as interrupts; an image that crashed or started again shows here.
void watchSoccp() {
    if (!gSoccpWatch) return;
    const uint32_t bits = serviceSoccpSmp2p(gSoccpPart);
    if (bits == gSoccpBits) return;
    const uint32_t now = sm8750_soccp_dstate();
    say("soccp: slave-kernel %#x -> %#x, D-state %#x (%s)%s", gSoccpBits, bits, now, soccpDstateName(now),
        bits & ~gSoccpBits & kFatal ? ": FATAL" : "");
    gSoccpBits = bits;
}

// Every outcome ends in one line that starts "soccp: result:", with the load's result and how long D3 took.
void startSoccp(bool serviceDsp) {
    const uint32_t before = sm8750_soccp_dstate();
    if (before != 0xffffffffu && (before & kSoccpD3)) {
        say("soccp: result: already in D3 (D-state %#x), nothing loaded; the kernel withdraws its votes asleep", before);
        return;
    }
    Image &image = gSoccpImage;
    int rc = openImage(image, "modem:soccp");
    if (rc) {
        release(image);
        say("soccp: result: image/soccp.mbn not readable (%d), nothing loaded; the early image stays in %s (D-state %#x) and the "
            "kernel keeps its votes asleep", rc, soccpDstateName(before), before);
        return;
    }
    say("soccp: image/soccp.mbn, %llu bytes, %u segments (%s); the early image is in %s (D-state %#x)", (unsigned long long)image.size,
        image.mdt.count, image.mdt.relocatable ? "relocatable" : "fixed", soccpDstateName(before), before);
    QcomSmemPartition &part = gSoccpPart;
    const bool smp2p = !qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kSoccpPid, &part) &&
        !allocItemIn(part, kSoccpItemOut, QCOM_SMP2P_ITEM_BYTES);
    if (volatile uint8_t *out = smp2p ? itemIn(part, kSoccpItemOut, nullptr) : nullptr) {
        qcom_smp2p_init_out(&gSoccpP2p, reinterpret_cast<volatile uint32_t *>(out), 0, kSoccpPid);
        (void)qcom_smp2p_add_entry(&gSoccpP2p, "master-kernel");
        ring(kClientSoccp, kSignalSmp2p);
        say("soccp: SMP2P item %u (master-kernel) made for pid %u", kSoccpItemOut, kSoccpPid);
    } else {
        say("soccp: no SMEM partition or item for SMP2P with pid %u: the image starts without it", kSoccpPid);
    }
    (void)soccpProxy(true);
    rc = startImage(image, "SoCCP", kPasSoccp, kSoccpBase, kSoccpSize, -1);
    release(image);
    if (rc) {
        (void)soccpProxy(false);
        const uint32_t now = sm8750_soccp_dstate();
        say("soccp: result: PAS %u start FAILED (%d); the SoCCP is in %s (D-state %#x) and the kernel keeps its votes asleep",
            kPasSoccp, rc, soccpDstateName(now), now);
        return;
    }
    // D3, a fatal report or kSoccpStartMs after auth_and_reset, whichever comes first.
    const uint64_t started = nowMs();
    uint32_t now = sm8750_soccp_dstate(), bits = serviceSoccpSmp2p(part);
    while (!(now & kSoccpD3) && !(bits & kFatal) && nowMs() - started < kSoccpStartMs) {
        if (serviceDsp) service(waitEvents(kSoccpPollMs));
        else IOSleep(kSoccpPollMs);
        bits = serviceSoccpSmp2p(part);
        now = sm8750_soccp_dstate();
    }
    const uint64_t took = nowMs() - started;
    gSoccpBits = bits;   // watchSoccp from here on
    gSoccpWatch = true;
    (void)soccpProxy(false);
    if (now & kSoccpD3)
        say("soccp: result: started through PAS %u, in D3 %llu ms after auth_and_reset (D-state %#x, SMP2P slave-kernel %#x); the "
            "kernel withdraws its votes asleep from the next suspend", kPasSoccp, (unsigned long long)took, now, bits);
    else
        say("soccp: result: started through PAS %u but %s %llu ms after auth_and_reset (D-state %#x, SMP2P slave-kernel %#x%s); the "
            "kernel keeps its votes asleep and reads the D-state again at each suspend", kPasSoccp, soccpDstateName(now),
            (unsigned long long)took, now, bits, bits & kFatal ? ", FATAL" : "");
}

void adspThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "erhai-adsp");
    __atomic_store_n(&gThread, current_thread(), __ATOMIC_RELEASE);
    if (!gStage) {
        if (!mapAll()) {fail(Sm8750AdspMapped, gError); return;}
        stage(Sm8750AdspMapped);
        Sm8750AdspSurvey s;
        survey(&s);
    }
    stage(Sm8750AdspSurveyed);
    if (gKnobs.delay) {
        say("waiting %u s before the bring-up (sm8750-power-delay)", gKnobs.delay);
        IOSleep(gKnobs.delay * 1000);
    }
    const bool dsp = start() && startGlink();
    startSoccp(dsp);   // whether or not the DSP came up: the SoCCP's image is its own
    if (!dsp) return;
    // Interrupt-driven loop: wait without a periodic poll timer unless a TX retry or tracked
    // control reply carries a bounded deadline.
    for (;;) {
        bool pending = gGlinkStarted && gGlink.retry_pending;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= gClients[i].count != 0;
        service(waitEvents(pending ? 1000 : 0) | (pending ? kEvSend : 0));
    }
}



bool gStarted;
}  // namespace

extern "C" void erhai_adsp_irq_counters(uint64_t *irqs, uint64_t *wakeups, uint64_t *fallbacks) {
    if (irqs) *irqs = __atomic_load_n(&gIrqCount, __ATOMIC_RELAXED);
    if (wakeups) *wakeups = __atomic_load_n(&gIrqWakeups, __ATOMIC_RELAXED);
    if (fallbacks) *fallbacks = __atomic_load_n(&gIrqFallbackTimeouts, __ATOMIC_RELAXED);
}

extern "C" int erhai_adsp_vrm_enable(const char *resource, uint32_t millivolts) {
    if (!resource) return -22;
    auto *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return -12;
    QcomRpmhResource target = {};
    int rc = readCmdDb(db) ? qcom_cmd_db_find(db, kCmdDbSize, resource, &target) : -5;
    IOFreeData(db, kCmdDbSize);
    if (rc) return rc;
    const uint32_t base = target.address;
    const uint32_t address[] = {base, base + 8, base + 4};
    const uint32_t data[] = {millivolts, 7, 1};
    // Preserve programmable system regulators when millivolts is zero.
    const unsigned first = millivolts ? 0 : 1;
    rc = writeBatch(address + first, data + first, 3 - first, resource);
    return rc;
}

extern "C" int sm8750_adsp_survey(Sm8750AdspSurvey *out) {
    if (!mapAll()) {*out = {}; out->mapped = gError; out->slave = -1; return -1;}
    if (!gStage) gStage = Sm8750AdspMapped;
    survey(out);
    return 0;
}

extern "C" Sm8750AdspChannel *sm8750_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count, int initiator,
                                                const Sm8750AdspClient *client, void *context) {
    IOLock *lock = clientLock();
    if (!lock || !name || !name[0] || strlen(name) >= QCOM_GLINK_NAME || !client || !intent_size || intent_size > 0x10000 ||
        !intent_count || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS)
        return nullptr;
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMallocData(sizeof(Message) * kQueue));
    IOLockLock(lock);
    // One owner per channel name (a second registration of IPCRTR or PMIC_RTR_ADSP_APPS is refused), and two of the six slots stay
    // Sm8750Power's own whatever registers first: a client kext may start before Sm8750Power's level 2.
    bool taken = false;
    unsigned others = 0;
    for (unsigned i = 0; i < gClientCount; ++i) {
        taken |= !strncmp(gClients[i].name, name, sizeof gClients[i].name);
        others += !ownChannel(gClients[i].name);
    }
    const bool room = adsp_channel_room(gClientCount, others, ownChannel(name), kClients);
    Sm8750AdspChannel *c = !taken && room && storage && queue ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof *c);
        strlcpy(c->name, name, sizeof c->name);
        c->intent_size = intent_size; c->intent_count = intent_count; c->initiator = initiator;
        c->client = *client; c->context = context; c->storage = storage; c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(Message) * kQueue);
        say("channel %s: not registered (%s)", name, taken ? "the name is taken" : "no slot or no memory");
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int sm8750_adsp_send_keep(Sm8750AdspChannel *c, const void *data, uint32_t length, uint32_t keep_free) {
    if (!c || !data || !length) return -2;
    if (length > SM8750_ADSP_MAX_MESSAGE) return -1;
    IOLock *lock = clientLock();
    if (!lock) return -1;
    IOLockLock(lock);
    if (c->count + keep_free >= kQueue) {IOLockUnlock(lock); return -1;}
    Message &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    m.trace_id = 0;
    if (__atomic_load_n(&gTraceEnabled, __ATOMIC_ACQUIRE)) {
        const bool qrtr = !strcmp(c->name, "IPCRTR");
        const AdspTraceHeader h = atrHeader(m.data, length, qrtr, false);
        if (qrtr && h.sns == 514 && !__atomic_load_n(&gTracePort, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gTracePort, h.src_port, __ATOMIC_RELEASE);
            say("[sens-trace1] ev=window port=light local=%u txn=%d ms=%llu cap=64-per-boundary pmic-window=first-514",
                h.src_port, h.txn, (unsigned long long)nowMs());
        }
        const int port = tracePort(c, h, false);
        if (port >= 0 && gTraceCounts[port][kTraceEnqueue] < kTraceCap) {
            m.trace_id = ++gTraceSerial;
            tracePacket(port, kTraceEnqueue, "enqueue", m.trace_id, h, length, 0, 0);
        }
    }
    c->count++;
    const bool firstSpf = !firstSpfQueued && isSpfQuery(c, m.data, m.length);
    if (firstSpf) firstSpfQueued = true;
    const unsigned depth = c->count;
    IOLockUnlock(lock);
    if (firstSpf) say("first SPF query accepted by ADSP queue, depth %u", depth);
    wake(kEvSend);
    return 0;
}

extern "C" int sm8750_adsp_send(Sm8750AdspChannel *c, const void *data, uint32_t length) {
    return sm8750_adsp_send_keep(c, data, length, 0);
}

extern "C" int sm8750_adsp_on_thread(void) {
    return current_thread() == __atomic_load_n(&gThread, __ATOMIC_ACQUIRE);
}

extern "C" void sm8750_adsp_wake(void) {wake(kEvSend);}

extern "C" uint64_t sm8750_adsp_now_ms(void) {return nowMs();}

extern "C" void sm8750_adsp_slow_callback(const char *who, uint32_t ms) {
    const uint32_t n = __atomic_add_fetch(&gSlowCallbacks, 1u, __ATOMIC_RELAXED);
    if (n <= 8 || (n & (n - 1)) == 0)
        say("%s: a client callback took %u ms on the DSP thread (the charger waited; %u so far)", who, ms, n);
}

extern "C" void sm8750_adsp_health(Sm8750AdspHealth *out) {
    if (!out) return;
    bzero(out, sizeof *out);
    out->version = SM8750_ADSP_HEALTH_VERSION;
    out->stage = gStage;
    const uint32_t slave = gSlaveBits < 0 ? 0 : (uint32_t)gSlaveBits;
    out->fatal = (slave & kFatal) ? 1 : 0;
    out->fatal_reports = gRestarts;
    out->link_generation = __atomic_load_n(&gLinkGeneration, __ATOMIC_ACQUIRE);
    out->dsp_up = adsp_health_dsp_up(gStage, slave, gGlinkStarted && gGlink.version_agreed && !gGlink.broken, sm8750_qrtr_link_up());
    out->charger_pd = sm8750_qrtr_charger_pd(&out->charger_generation);
    if (IOLock *lock = clientLock()) {
        IOLockLock(lock);
        strlcpy(out->crash, gCrash, sizeof out->crash);
        IOLockUnlock(lock);
    }
}

// Unconditionally wake the ADSP thread on system resume to drain any GLINK FIFO
// messages whose IPCC doorbell was cleared in s2idle.
extern "C" void sm8750_adsp_wake_drain(void) {
    if (gStarted) wake(kEvGlink | kEvSmp2p | kEvAop);
}

extern "C" void sm8750_adsp_start(void) {
    if (gStarted) return;
    gStarted = true;
    gScmLock = IOLockAlloc();
    if (!clientLock() || !gScmLock) {fail(Sm8750AdspMapped, -12); return;}
    gTraceEnabled = false;
    PE_parse_boot_argn("sm8750-glink-intent-grant", &gIntentGrant, sizeof gIntentGrant);
    Sm8750ScmInit(&gScm, &gScmOps);
    gScm.budget_us = 30u * 1000u * 1000u;  // a large image's authentication takes longer than the default second
    sm8750_qrtr_start();                    // the router link registers before the DSP can open it
    thread_t thread = nullptr;
    if (kernel_thread_start(adspThread, nullptr, &thread) != KERN_SUCCESS) {fail(Sm8750AdspMapped, -7); return;}
    thread_deallocate(thread);
}

extern "C" void sm8750_adsp_status(Sm8750AdspStatus *out) {
    *out = {};
    out->stage = gStage;
    out->error = gError;
    out->slave = gSlaveBits;
    out->doorbells = gDoorbells;
    out->glink_in = gGlink.rx_messages;
    out->glink_out = gGlink.tx_messages;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) out->channels_up |= 1u << i;
    out->version_agreed = gGlink.version_agreed;
    out->broken = gGlink.broken;
    out->unknown_opens = gGlink.unknown_opens;
    out->ready_ms = gReadyMs;
    out->fatal = gRestarts;
    out->adsp_kib = gAdspKib;
    out->scm_x0 = gScmX0;
    out->scm_x1 = gScmX1;
    sm8750_qrtr_counters(&out->qrtr_stage, &out->qrtr_requests, &out->qrtr_answers, &out->qrtr_services);
    strlcpy(out->text, gText, sizeof out->text);
}

extern "C" const char *sm8750_adsp_stage_name(int stage) {
    static const char *const names[] = {"none", "windows mapped", "surveyed", "firmware opened", "SMP2P item", "doorbells",
                                        "AOSS load_state", "lcx/lmx votes", "DTB metadata", "DTB PAS init_image", "DTB PAS mem_setup",
                                        "DTB segments", "DTB PAS auth_and_reset", "DSP metadata", "DSP PAS init_image",
                                        "DSP PAS mem_setup", "DSP segments", "DSP PAS auth_and_reset", "DSP ready",
                                        "GLINK version agreed", "a channel up"};
    const int s = stage < 0 ? -stage : stage;
    return s < (int)(sizeof names / sizeof names[0]) ? names[s] : "?";
}
