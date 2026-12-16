/* SPDX-License-Identifier: MIT */
/* The ABI shell (ARCHITECTURE 2.2, 3.3, 6): the IOKit surface of the running A830. At S9 the orchestrator hands this file the live
 * VM, submit object, ring, clock, timer and DeviceInfo; one IOService (NativeAdrenoGpuPublished, named "NativeAdrenoGpu") is
 * published, and the staged AGXAccelerator (NativeAdrenoAccelerator.cpp) routes its newUserClient here too. Each GPU connection
 * (open type 0x4147) mounts its own NativeAdrenoUserClient core in one of NativeAdrenoMaxClients slots: own handles, own queue
 * range and reserved job slot on the one ring, own window of the one GPU address space (slot 0, the render server's, the large
 * one), own fault and suspend counters. Closing a connection waits for its own jobs only, then unmaps and frees what it created.
 * Locks (M10, ARCHITECTURE 5.4): every connection has its own lock around its core; the submit object's Ring lock and the BO
 * pool's Memory lock (pooled BOs and imports; a BO outside the pool takes none) are the shell's IOLocks; the VM serialises itself;
 * g.lock guards the slot registry and the per-name rows. Fence waits
 * and the submit retry sleep with no lock held (ARCHITECTURE 4.13.3). This is not the Metal or Turnip ABI: it carries
 * NativeAdrenoABI.h unchanged. BO CPU mappings are physical-range views (non-cacheable unless the DeviceInfo is CachedCoherent)
 * matching the GPU's PTEs, or retained VM-object views for the optional unmapped user fallback. The connection class is named AGXDeviceUserClient on purpose: the original sandbox profiles of the
 * processes that use Metal allow IOServiceOpen for that user-client class name, and nothing else in this system can create one
 * (the Apple AGX kext is never loaded without an Apple GPU), so the name only decides whether the Adreno Metal plugin may open
 * its own driver. */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/sched_prim.h>
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoPublish.h"
#include "DisplayHold.h"
#ifdef ADRENO830_MACOS
extern "C" bool erhai_gpu_diagnostics;
#include "NativeAdrenoMapLines.h"   /* UniXNU-piano */
#include "NativeAdrenoPagedLine.h"   /* UniXNU-piano: GPU-PAGED P1 */
#include "NativeAdrenoPoolBypass.h"   /* UniXNU-piano: GPU-PAGED P0b */
#include "NativeAdrenoPciIdentity.h"   /* UniXNU-piano: BR1 */
#include <sys/codesign.h>
#include <sys/proc.h>
#include <sys/ubc.h>
#else
struct NativeAdrenoFailureSnapshot {};
struct NativeAdrenoSubmitRefusal {};
#endif
#include "NativeAdrenoMeter.h"
#include "Adreno830Status.h"
#include "A830Fence.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
#include "FrameTrace.h"   /* erhai: the frame timeline ring (Sm8750Gpu.cpp), off by default */
extern "C" ErhaiTraceRing erhai_trace_gpu;
extern "C" uint32_t adreno830_dcvs_idle(void);
extern "C" void erhai_gpu_gmu_power_state(uint32_t *rpmh_state,uint32_t *gx_pwr_clk);
#endif
#ifdef ADRENO830_MACOS
#include "Sm8750GpuIdle.h"   /* UniXNU-piano: the mailbox server's pace (board/Sm8750GpuIdle.h) */
#endif

extern "C" void proc_selfname(char *, int);
/* The render server (slot 0, the mailbox page, the cache export) is told by its code signature, not its name: a platform binary
 * signed as WindowServer (backboardd on iPadOS). A process name can be chosen by anyone. */
#ifdef ADRENO830_MACOS
static constexpr char kRenderServerSigningId[]="com.apple.WindowServer";
#else
static constexpr char kRenderServerSigningId[]="com.apple.backboardd";
#endif
static bool callerIsRenderServer()
{
    proc_t process=current_proc();
    const char *id=process && csproc_get_platform_binary(process)?cs_identity_get(process):nullptr;
    return id && !strcmp(id,kRenderServerSigningId);
}
extern "C" int snprintf(char *,size_t,const char *,...) __attribute__((format(printf,3,4)));
/* The plugin's telemetry table (rows of text the Metal bridge keeps), sent as markers: 0xC000|row starts a row, 0x8000|(a<<7)|b appends two characters. */
extern "C" {char native_adreno_metal_rows[48][96];volatile uint32_t native_adreno_metal_rows_seq;}

extern "C" {
/* What the processes that reached this driver did, for the boot diagnostic page. Plain counters and short strings. */
struct NativeAdrenoMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];      /* process names of the latest connections, newest first */
    char reader[3][17];      /* process names that read a registry property of the accelerator, newest first */
    char name_reader[17];    /* latest process that read MetalPluginName specifically */
    char starter[3][17];     /* processes that sent plugin marker 1 (the plugin's initWithAcceleratorPort: started), newest first */
    char report[64];         /* the plugin's own result line (SetMetadata text), latest */
    char report2[64];        /* the plugin's Turnip-phase line (text starting "T " or "W "), latest */
    uint32_t grants;         /* opens granted to the render server by this driver in place of the sandbox verdict */
} native_adreno_metal_diag;
/* BO CPU views (clientMemoryForType for a BO token): [0] calls, [1] new descriptors, [2] served from the view cache, [3] refused (not a BO / out of
 * resources), [4] last refusal's IOReturn, [5] threads inside now. int-115 showed a backboardd thread in IOConnectMapMemory64 ~650 times a second. */
volatile uint32_t native_adreno_view_diag[6],native_adreno_view_kept;   /* kept: BoCpuUnmap calls that left the view for another lease */
/* The display hand-off as this driver forwards it: [0] WAIT_SWAP/WAIT_SWAP2 that returned a frame (offers), [1] COMPLETE_SWAP done,
 * [2] calls that failed (not counting a wait that timed out), [3] BAND calls, [4] the last failure's IOReturn. */
volatile uint32_t native_adreno_ngp_stats[5];
/* Fence waits as the callers see them: [0] waits, [1] us waited in total, [2] lock-free sleeps, [3] the longest wait in us,
 * [4] waits that ended as kIOReturnTimeout, [5] waits refused for a lost device. */
volatile uint64_t native_adreno_wait_outer[6];
/* Submissions: [0] retries in the kernel (ring full, caller idle), [1] Busy answers, [2] the sampled submission time (us, every 256th),
 * [3] the longest sampled, [4] samples, [5] refusals for a lost device. */
volatile uint64_t native_adreno_submit_outer[6];
/* Faults the shell delivered: [0] page faults attributed to a connection, [1] page faults no connection owns (kernel range, free or
 * no window), [2] global losses, [3] recoveries begun, [4] recoveries ended well, [5] the last unattributed FAR (low 32 bits),
 * [6] the last attributed slot, [7] the A830Reason of the loss. */
volatile uint32_t native_adreno_fault_stats[8];
}

/* The display hand-off (boot-arg sheng-fb-gpu=1, PD NativeGOPPresenter) reaches the plugin through this already admitted connection:
 * the original sandbox profiles admit this class but not the presenter's own service. Methods 0x7000 + the presenter's NGP_METHOD
 * numbers are forwarded unchanged, without any GPU lock (a wait sleeps); memory type NativeAdrenoScanoutType is the writable scanout.
 * Nothing here touches the GPU. Weak defaults for boards without the presenter (the statically linked kernel refuses undefined weak
 * references, so they are definitions). */
extern "C" __attribute__((weak)) IOReturn native_gop_handoff_call(uint32_t,task_t,const void *,size_t,void *,size_t)
{
    return kIOReturnUnsupported;
}
extern "C" __attribute__((weak)) IOMemoryDescriptor *native_gop_handoff_memory(void)
{
    return nullptr;
}
/* The connection through which task called the hand-off methods closed (the task died or closed it): the presenter treats it as its own
 * user client's stop, abandoning a frame it delivered to that task and dropping its mappings in that task. Without this, a render server
 * that died between WAIT_SWAP and COMPLETE_SWAP left the frame delivered for good: the presenter refused every later offer (the display
 * copied each frame with the CPU) and kept the dead task and its mappings referenced. A weak no-op until the presenter defines it. */
extern "C" __attribute__((weak)) void native_gop_handoff_closed(task_t)
{
}
/* Export (int-147): method NativeAdrenoExportMethod hands one in-order piece of a blob to the board's UFS log, which writes the newest
 * complete blob to its export area. The render server sends its pipeline caches this way. Input: {generation, total, offset, bytes}
 * then the bytes. No GPU state is touched; any connection of the render server may send it. */
extern "C" __attribute__((weak)) int boot_log_export_put(uint32_t,uint32_t,uint32_t,const void *,uint32_t)
{
    return -1;
}
/* DCVS (A830Dcvs.cpp, ARCHITECTURE 4.16): one call per accepted submission, lock-free (the wake boost and the idle detection). A weak
 * empty default keeps the shell linkable without the governor; A830Dcvs.cpp's definition replaces it. */
extern "C" __attribute__((weak)) void adreno830_dcvs_submit(void) {}
extern "C" __attribute__((weak)) uint32_t adreno830_dcvs_input_active(void) {return 0;}
enum : uint32_t {NativeAdrenoTunnelMagic=0x4e544e4c /* 'NTNL' */,NativeAdrenoExportMethod=0x7100,NativeAdrenoExportMaxPiece=3968,
                 NativeAdrenoMarkerDoorbell=0x7db0};
extern "C" {volatile uint32_t native_adreno_export_stats[4];}   /* [0] pieces taken, [1] refused, [2] last generation, [3] its total bytes */
#ifdef ADRENO830_MACOS
static NativeAdrenoFailureRecord native_adreno_first_refusals[NativeAdrenoFailureEntries];
static void rememberFailure(const NativeAdrenoFailureSnapshot &snapshot,unsigned slot,int pid,uint32_t method,IOReturn status)
{
    if(slot>=NativeAdrenoMaxClients)return;
    const unsigned kind=method==NativeAdrenoMethodBoAlloc?0:method==NativeAdrenoMethodBoImport?1:method==NativeAdrenoMethodBoMap?2:3;
    if(kind<3)native_adreno_first_refusals[slot*3+kind].remember(snapshot,slot,pid,method,status);
}
static uint64_t native_adreno_failure_sequence;   /* one correlation sequence for all capacity methods */
static uint32_t native_adreno_va_due;   /* UniXNU-piano: a BoMap was refused, the address-space lines at the next tick */
#endif
extern "C" int native_adreno_failure_line(unsigned entry,unsigned row,char *line,size_t size)
{
#ifdef ADRENO830_MACOS
    if(entry<NativeAdrenoFailureEntries && row<NativeAdrenoFailureRows)
        return native_adreno_first_refusals[entry].line(line,size,row);
#else
    (void)entry;(void)row;
#endif
    if(line && size)line[0]=0;return 0;
}
/* Hand-off method numbers of NativeGOPWire.h (NGP_METHOD_*), as offsets from NativeAdrenoHandoffBase. */
enum : uint32_t {HandoffWaitSwap=2,HandoffCompleteSwap=3,HandoffBand=4,HandoffWaitSwap2=5};

/* Mailbox: a last-resort command channel for a sandbox that admits no external-method selector at all. It is one shared page (memory
 * type NativeAdrenoMailboxType through IOConnectMapMemory64, which the selector filter does not cover) served by a kernel thread for the
 * render server's connection. The thread sleeps until that connection exists AND has mapped the page (event driven: no resident
 * 1 kHz poll, ARCHITECTURE 5.4), then polls the page every millisecond while it is used and every 16 ms after a second without a
 * request; the open marker 0x4147_7DB0 rings it at once. Layout (little endian dwords): +0 magic, +4 request seq, +8 response seq,
 * +12 method, +16 status, +20 input bytes, +24 output bytes, input at +0x40 (max 0x700), output at +0x800 (max 0x700). */
enum : uint32_t {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* 'MAIL' */};

class AGXDeviceUserClient;
namespace {
/* A connection's core and its counters, on the heap: when a teardown cannot finish, they outlive the connection object as an orphan
 * that holds its slot until a later attempt releases everything (nothing is forced). */
struct CoreBox {
    NativeAdrenoUserClient core;
    NativeAdrenoStatus status;
    char name[20];   /* the process that opened it (kept for an orphan: the MEM row names who holds the memory) */
    uint32_t quiet_s=0;   /* seconds of native_adreno_client_tick without a call (under g.lock): the slot refusal's table */
#ifdef ADRENO830_MACOS
    unsigned slot=NativeAdrenoMaxClients,connection=0;
    int pid=0;
    NativeAdrenoResidencyRecord residency() const
    {
        NativeAdrenoResidencyRecord record{};
        strlcpy(record.name,name,sizeof record.name);
        record.connection=connection;record.pid=pid;record.usage=core.residencyUsage();
        return record;
    }
#endif
};
struct Slot {
    AGXDeviceUserClient *connection;   /* live connection */
    CoreBox *orphan;                   /* a closed connection's core that still holds objects */
#ifdef ADRENO830_MACOS
    NativeAdrenoResidencyRecord last_closed;   /* kept until the next close in this slot */
#endif
};
struct Published {
    bool published=false;
    NativeAdrenoVm *vm=nullptr;
    NativeAdrenoSubmit *submit=nullptr;
    NativeAdrenoRing *ring=nullptr;
    NativeAdrenoRingClock clock{};
    const NativeAdrenoTimer *timer=nullptr;
    const NativeAdrenoAbiDeviceInfo *info=nullptr;
    const NativeAdrenoClientWindow *windows=nullptr;
    IOLock *lock=nullptr;          /* the slot registry, the mailbox owner and the recovery event */
    IOLock *ring_lock=nullptr;     /* NativeAdrenoSubmitLockRing */
    IOLock *memory_lock=nullptr;   /* NativeAdrenoSubmitLockMemory */
    IOLock *display_hold_lock=nullptr; /* leaf lock exclusively for displayHold / displayHoldWait */
    IOService *service=nullptr;
    Slot slots[NativeAdrenoMaxClients]{};
    AGXDeviceUserClient *kernel_client=nullptr;
    CoreBox *kernel_orphan=nullptr;
    uint32_t input_bits=0,output_bits=0;
    uint32_t opened=0,closed=0;
    NativeAdrenoRecoveryGate gate;   /* lost / recovering state under the shell's slot lock */
    uint32_t replaying=0;     /* UniXNU-piano: between native_adreno_recovery_begin_replay and _end (the replay released the jobs) */
    NativeAdrenoSlotLog slot_log{};   /* the slot refusal line's rate limit */
    char slot_line[NativeAdrenoSlotLineBytes]{};   /* that line: too long for a stack; under g.lock */
    bool past_4g_noted=false;  /* notePast4G wrote its line */
    DisplayHoldTracker displayHold{};
    uint32_t displayHoldWait=0;
    uint64_t displayHoldTicketed=0;
    uint64_t displayHoldSync=0;
} g;
IOBufferMemoryDescriptor *gMailbox=nullptr;
volatile uint32_t *gMailboxWords=nullptr;
IOBufferMemoryDescriptor *gFencePageDesc=nullptr;
volatile NativeAdrenoAbiFencePage *gFencePage=nullptr;
bool gPollerStarted=false,gMailboxMapped=false;
uint32_t gMailboxDoorbell;   /* event only */
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12, docs/power.md "Idle wakeups by driver"): the server's pace (board/Sm8750GpuIdle.h). The doorbell's rings
 * are counted (a request found after one is a rung request: the doorbell is trusted once they are the rule), the display's state comes
 * from the board (native_adreno_mailbox_display, NativeGopDisplay's sm8750-display-power). */
sm8750gpu::MailboxPace gMailboxPace;
volatile uint32_t gMailboxRings=0,gMailboxDark=0;
#endif
/* The render server's connection serves the mailbox; it is retained while set (under g.lock), so the poller never runs on a freed object. */
AGXDeviceUserClient *gMailboxOwner=nullptr;

uint64_t nowUs()
{
    uint64_t nanoseconds=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&nanoseconds);
    return nanoseconds/1000;
}
bool lost() {return g.gate.deviceLost();}
bool recovering() {return adreno830_recovery_report_pending() || g.gate.closed();}
void syncFencePageState()
{
    if(A830Fence *fence=A830Fence::instance()) {
        fence->syncFencePage();
        return;
    }
    if(!gFencePage)return;
    const uint32_t flags=(g.gate.deviceLost()?NativeAdrenoFenceFlagLost:0u)|
                         NativeAdrenoFenceFlagPolling|
                         (g.gate.closed()?NativeAdrenoFenceFlagRecovering:0u);
    __atomic_store_n(&gFencePage->flags,flags,__ATOMIC_RELEASE);
}
void bumpFencePageEpoch()
{
    if(!gFencePage)return;
    uint32_t next=__atomic_add_fetch(&gFencePage->epoch,1u,__ATOMIC_RELEASE);
    if(next==0u)__atomic_add_fetch(&gFencePage->epoch,1u,__ATOMIC_RELEASE);
}
/* IOLockLock for the locks the calls queue on: the call meter sees who waited for which (NativeAdrenoMeter.h). */
void lockMetered(IOLock *lock,unsigned which)
{
    NativeAdrenoMeterLock(which,nowUs,[&] {return IOLockTryLock(lock)!=0;},[&] {IOLockLock(lock);});
}
void lockHook(void *,NativeAdrenoSubmitLock which)
{
    if(which==NativeAdrenoSubmitLockRing)lockMetered(g.ring_lock,Adreno830WaitRing);
    else lockMetered(g.memory_lock,Adreno830WaitMemory);
}
void unlockHook(void *,NativeAdrenoSubmitLock which)
{
    IOLockUnlock(which==NativeAdrenoSubmitLockRing?g.ring_lock:g.memory_lock);
}
void shiftName(char names[3][17]) {
    memcpy(names[2], names[1], 17);
    memcpy(names[1], names[0], 17);
    proc_selfname(names[0], 17);
}
/* The box of slot s (a live connection's or an orphan's), under g.lock. */
CoreBox *slotBox(unsigned s);
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the session's GPU events (NativeAdrenoPublish.h: NativeAdrenoEventNote's first-then-every-decade rule),
 * printed by the board as "Sm8750Gpu: gpu <text>" (boot_progress_gpu_event) whatever the trace and status settings are. The event table
 * has its own lock: a call's note comes from any thread with no other lock of the shell held. */
extern "C" int proc_selfpid(void);
namespace {
NativeAdrenoEventTable gEvents;
IOLock *gEventLock=nullptr;   /* allocated with the shell's locks (native_adreno_publish) */
enum : uint32_t {EventCall=1,EventOpen=2,EventFault=3};
uint32_t noteEvent(const char *name,uint32_t kind,uint32_t status,int32_t pid=0)
{
    if(!gEventLock)return 0;
    IOLockLock(gEventLock);
    const uint32_t count=NativeAdrenoEventNote(&gEvents,name,kind,status,pid);
    IOLockUnlock(gEventLock);
    return count;
}
/* ", <n> times" after the first, and the IOReturn's name in brackets when it has one. */
void eventTail(char *out,size_t size,IOReturn status,uint32_t count)
{
    const char *code=NativeAdrenoReturnName(status);
    if(count>1)snprintf(out,size,"%s%s%s, %u times",code?" (":"",code?code:"",code?")":"",count);
    else snprintf(out,size,"%s%s%s",code?" (":"",code?code:"",code?")":"");
}
}
#endif
void nativeAdrenoMailboxPoller(void *,wait_result_t);
static IOReturn runCore(AGXDeviceUserClient *,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot=nullptr,NativeAdrenoSubmitRefusal *refusal=nullptr);

/* The two sandbox gates IOServiceOpen applies after newUserClient (XNU IOUserClient.cpp is_io_service_open_extended): the MACF open check on
 * the client object and the sandbox's filter resolver. They are run here for the caller too, only to record which one refuses it. */
extern "C" int mac_iokit_check_open(void *cred,void *client,unsigned type);
extern "C" void *kauth_cred_get(void);
extern "C" uid_t kauth_getuid(void);
extern const struct io_filter_callbacks *gIOUCFilterCallbacks;

extern "C" {
/* One entry per IOServiceOpen of the accelerator (not markers): who, which type, what the two sandbox gates said. */
struct NativeAdrenoOpenRecord {char name[20]; uint32_t type, macf, res, attach, foreign;};
struct NativeAdrenoOpenRecord native_adreno_open_log[8];
volatile uint32_t native_adreno_open_log_count;
/* One row per process name that opened the plugin type (NativeAdrenoClientRecord, NativeAdrenoPublish.h: the listed clients, the poster
 * extensions among them, the apps, and adrenoprobed), for the logs only: opens granted, refused (no free slot or a lost device),
 * closes, the slot of its live connection (0xff none), the highest GPU address its mappings reached (MiB), its last refusal, and the
 * GPU hangs its jobs caused. Once all rows are used, a new name takes the row of one with no live connection and no hang. */
enum : unsigned {NativeAdrenoClientRecords=64};
struct NativeAdrenoClientRecord native_adreno_client_log[NativeAdrenoClientRecords];
/* The last text line (the plugin's failure reason) each process other than the render server streamed: process name and a 64-byte line,
 * first thirty-two names. */
struct NativeAdrenoClientText {char name[20]; char text[64];};
struct NativeAdrenoClientText native_adreno_client_text[32];
/* Why the latest mount of a connection failed: [0] 1 no free slot, 2 the core's open, 3 the window scope, 4 no memory; [1] its IOReturn;
 * [2] the slot; [3] failures so far. */
volatile uint32_t native_adreno_mount_fail[4];
/* Processes that read MetalPluginName (the Metal discovery), first sixty-four names, with counts. */
struct NativeAdrenoAskerRecord {char name[20]; uint32_t reads;};
struct NativeAdrenoAskerRecord native_adreno_metal_askers[64];
/* GPU hangs attributed at a recovery's start (NativeAdrenoSubmit::halt's oldest range): [0] to a client other than the render server,
 * [1] to the render server or the kernel client, [2] with nothing in flight, [3] the last culprit's slot, [4] recoveries whose cause
 * charges nobody (a GMU, HFI, fenced-write, slumber, wake or self-test fault: native_adreno_recovery_begin(false)). */
volatile uint32_t native_adreno_hang_culprits[5];
/* Slot pressure (M14 P0, the input of the per-process page-table decision): [0] the most GPU connections live at once, [1] opens of a
 * process refused because no slot was free for it (native_adreno_mount_fail why 1). The ramoops meter line shows them. */
volatile uint32_t native_adreno_slot_pressure[2];
/* CB0 page faults by how the jobs in flight compared with the FAR window (NativeAdrenoFaultVerdictFor; the window's connection is the
 * one charged in every case): [0] alike, [1] apart (one other connection alone in flight, or FAR in no window), [2] undecided (nothing
 * or several connections in flight, or no history), [3] found by the poll (no fences at the fault). */
volatile uint32_t native_adreno_fault_attribution[NativeAdrenoFaultVerdicts];
}
/* Every connection slot is a submit range of its own: its queues are [slot * NativeAdrenoAbiMaxQueues, + NativeAdrenoAbiMaxQueues) with
 * one reserved job slot on the ring (ARCHITECTURE 5.4), and recovery reports the ranges with work in flight as a mask
 * (NativeAdrenoRangeMask: 64 bits on macOS, 32 upstream). */
static_assert(unsigned(NativeAdrenoMaxClients)<=unsigned(NativeAdrenoSubmitRanges) &&
              NativeAdrenoSubmitRanges<=sizeof(NativeAdrenoRangeMask)*8 &&
              uint32_t(NativeAdrenoSubmitRangeQueues)==uint32_t(NativeAdrenoAbiMaxQueues),"one submit range per connection slot");

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    IOReturn newUserClient(task_t owningTask,void *securityID,UInt32 type,
        OSDictionary *properties,IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished,IOService)

class AGXDeviceUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
    bool live_=false;
    bool handoffOnly_=false;
    bool kernel_=false;
    bool render_server_=false;
    volatile uint32_t closing_=0;
    bool closing() const {return __atomic_load_n(&closing_,__ATOMIC_ACQUIRE)!=0;}
    CoreBox *box_=nullptr;   /* own core and counters; deleted in free(), so a call that raced the close sees live_ false, never freed memory */
    IOLock *lock_=nullptr;   /* this connection's own lock (M10): the core, its views and live_ */
    unsigned slot_=NativeAdrenoMaxClients;
    char name_[20]{};
    task_t handoffTask_=nullptr;   /* referenced: the task that called the hand-off methods through this connection (first call) */
    /* Calls by class since the boot (relaxed, every call), and what native_adreno_client_tick took of them. In the object, not the box:
     * a call that raced the close may still count here, and a box can go away with its orphan. */
    uint32_t classCalls_[Adreno830CallClasses]{},classSeen_[Adreno830CallClasses]{};
    void noteCall(uint32_t method) {__atomic_fetch_add(&classCalls_[NativeAdrenoCallClassOf(method)],1u,__ATOMIC_RELAXED);}
    void noteHandoffTask();
    void handoffClosed();
    /* One user-view descriptor per BO token, reused by every clientMemoryForType call. IOConnectUnmapMemory64 asks clientMemoryForType for
     * the descriptor again and unmaps only a mapping that belongs to THAT descriptor (kIOMapReference); a fresh descriptor per call made the
     * unmap a silent no-op, the user PTEs outlived BoCpuUnmap, and BoFree handed pages with a live user mapping to the VM:
     * pmap_assert_free panicked the freeing core (the "BoFree hang"). The cache holds every BO the client can have. */
    struct View {uint32_t token;IOMemoryDescriptor *descriptor;};
    /* A token is its BO's entry index plus one, so it names its own slot: one view per object the core can hold (its capacity). */
    size_t max_views_=0;
    View *viewSlot(uint32_t token) {return views_ && token && token<=max_views_?&views_[token-1]:nullptr;}
    View *views_=nullptr;   /* on the heap: the client object must stay within the kernel allocator's fixed-size classes */
    void dropViews(uint32_t token);
    static IOReturn action(OSObject *target,void *reference,IOExternalMethodArguments *arguments);
    IOReturn run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn locked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoFailureSnapshot *failure=nullptr);
    IOReturn waitFence(const void *input,size_t input_size,void *output,size_t output_size);
    /* refusal (optional, UniXNU-piano): why the core refused the last try (lastSubmitRefusal, copied under the connection lock). */
    IOReturn submit(const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoSubmitRefusal *refusal=nullptr);
    IOReturn importBo(const void *input,size_t input_size,void *output,size_t output_size,NativeAdrenoFailureSnapshot *failure=nullptr);
    IOReturn displayHoldCall(const void *input,size_t input_size,void *output,size_t output_size);
    static bool openWaitingLocked(bool render_server);
public:
    void setHandoffOnly() {handoffOnly_=true;}
    IOReturn mount(bool kernel,const char *&why);
    CoreBox *box() const {return box_;}
    /* This second's calls by class into classes, and their sum; the tick's only, under g.lock. */
    uint32_t takeCalls(uint32_t classes[Adreno830CallClasses])
    {
        uint32_t sum=0;
        for(unsigned i=0;i<Adreno830CallClasses;++i) {
            const uint32_t now=__atomic_load_n(&classCalls_[i],__ATOMIC_RELAXED);
            classes[i]=now-classSeen_[i];classSeen_[i]=now;sum+=classes[i];
        }
        return sum;
    }
    friend IOReturn runCore(AGXDeviceUserClient *,uint32_t,const void *,size_t,void *,size_t,NativeAdrenoFailureSnapshot *,
        NativeAdrenoSubmitRefusal *);
    friend void nativeAdrenoMailboxPoller(void *,wait_result_t);
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOUserClient)

namespace {
CoreBox *slotBox(unsigned s)
{
    if(s>=NativeAdrenoMaxClients)return nullptr;
    if(g.slots[s].connection)return g.slots[s].connection->box();
    return g.slots[s].orphan;
}
bool slotFree(unsigned s) {return !g.slots[s].connection && !g.slots[s].orphan;}
bool anyOrphan()
{
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(g.slots[s].orphan)return true;
    return g.kernel_orphan!=nullptr;
}
/* Retries the teardown of orphaned cores (connections closed while their jobs or objects could not be released); under g.lock. A
 * core whose objects are all released frees its slot. Bounded work: the waits are zero-timeout checks. Run by every mount (not only one
 * that finds no free slot: the render server's own orphan in slot 0 sent its next connection to a 682 MiB window of the old slots 1-3
 * and kept the dead connection's BOs and imports for good), at the end of a recovery, and once a second by native_adreno_client_tick. */
unsigned reapOrphans()
{
    CoreBox **orphans[NativeAdrenoMaxClients+1];
    unsigned count=0;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(g.slots[s].orphan)orphans[count++]=&g.slots[s].orphan;
    if(g.kernel_orphan)orphans[count++]=&g.kernel_orphan;
    unsigned reaped=0;
    bool wakeRenderOpener=false;
    for(unsigned i=0;i<count;++i) {
        CoreBox *box=*orphans[i];
        if(box->core.releaseAll(&g.clock,0)!=kIOReturnSuccess)continue;
#ifdef ADRENO830_MACOS
        if(box->slot<NativeAdrenoMaxClients)g.slots[box->slot].last_closed=box->residency();
#endif
        if(orphans[i]==&g.slots[0].orphan && box->status.suspends())wakeRenderOpener=true;
        *orphans[i]=nullptr;
        delete box;
        ++g.closed;
        ++reaped;
    }
    if(wakeRenderOpener)IOLockWakeup(g.lock,&g.gate.recovering,false);
    return reaped;
}
}

extern "C" int native_adreno_residency_line(unsigned slot,bool closed,char *line,size_t size)
{
#ifdef ADRENO830_MACOS
    if(slot>=NativeAdrenoMaxClients || !g.lock)return 0;
    IOLockLock(g.lock);
    const Slot &entry=g.slots[slot];
    const NativeAdrenoClientWindow window=g.windows?g.windows[slot]:NativeAdrenoClientWindow{};
    const CoreBox *box=closed?nullptr:slotBox(slot);
    const NativeAdrenoResidencyRecord record=closed?entry.last_closed:box?box->residency():NativeAdrenoResidencyRecord{};
    const char *state=closed?"closed":entry.orphan?"orphan":"live";
    /* Holding the registry lock keeps the VM window paired with this connection. The VM walk takes only the VM lock. */
    const uint64_t hole=box && g.vm?g.vm->largestClientHole(window.start,window.bytes):0;
    IOLockUnlock(g.lock);
    return record.line(line,size,slot,state,window.bytes,hole);
#else
    (void)slot;(void)closed;(void)line;(void)size;
    return 0;
#endif
}

void nativeAdrenoMailboxPoller(void *,wait_result_t)
{
    thread_set_thread_name(current_thread(),"adreno830-mailbox");
    uint32_t last=0;
    uint64_t active_until=0;
#ifdef ADRENO830_MACOS
    uint32_t rings_seen=__atomic_load_n(&gMailboxRings,__ATOMIC_ACQUIRE);
#endif
    for(;;) {
        IOLockLock(g.lock);
        /* Nothing to serve: sleep until the render server's connection maps the page (or the doorbell rings). */
        while(!gMailboxOwner || !gMailboxMapped || !gMailboxWords)IOLockSleep(g.lock,&gMailboxDoorbell,THREAD_UNINT);
        const uint64_t now=nowUs();
        AbsoluteTime deadline=0;
#ifdef ADRENO830_MACOS
        /* 1 ms after a request and 16 ms otherwise was the pace before 2026-11-12 (sm8750-gpu-mailbox-poll=1 keeps it): now a look every
         * 100 ms while the doorbell rings for the requests, and the display-off wait (board/Sm8750GpuIdle.h). */
        (void)active_until;
        clock_interval_to_deadline(gMailboxPace.waitMs(now,__atomic_load_n(&gMailboxDark,__ATOMIC_ACQUIRE)!=0),kMillisecondScale,&deadline);
#else
        clock_interval_to_deadline(now<active_until?1:16,kMillisecondScale,&deadline);
#endif
        IOLockSleepDeadline(g.lock,&gMailboxDoorbell,deadline,THREAD_UNINT);
        AGXDeviceUserClient *owner=gMailboxOwner;
        if(owner)owner->retain();
        IOLockUnlock(g.lock);
        if(!owner)continue;
#ifdef ADRENO830_MACOS
        const uint32_t rings=__atomic_load_n(&gMailboxRings,__ATOMIC_ACQUIRE);
        const bool rang=rings!=rings_seen;
        rings_seen=rings;
#endif
        const uint32_t request=gMailboxWords[1];
        if(request!=last && request!=gMailboxWords[2]) {
            last=request;
            active_until=nowUs()+1000000;
#ifdef ADRENO830_MACOS
            if(gMailboxPace.request(nowUs(),rang)) {
                char line[200];
                snprintf(line,sizeof line,"mailbox: %s (%u requests found after a ring, %u without)%s",
                         gMailboxPace.trusted()?"the render server rings the doorbell: a look every 100 ms, no 1 ms polling"
                                               :"requests without the doorbell: polled again (1 ms for a second after each, else 16 ms)",
                         gMailboxPace.rung,gMailboxPace.unrung,gMailboxPace.trusted()?"":"; trusted again only while one in 64 at most is unrung");
                boot_progress_gpu_event(line);
            }
#endif
            const uint32_t method=gMailboxWords[3],in_size=gMailboxWords[5],out_size=gMailboxWords[6];
            IOReturn status=kIOReturnBadArgument;
            if(in_size<=0x700 && out_size<=0x700) {
                uint8_t *buffer=static_cast<uint8_t *>(IOMallocData(0xE00));
                if(!buffer)status=kIOReturnNoMemory;
                else {
                    uint8_t *input=buffer,*output=buffer+0x700;
                    memcpy(input,const_cast<uint32_t *>(gMailboxWords)+0x10,in_size);
                    status=runCore(owner,method,input,in_size,output,out_size);
                    if(!status)memcpy(const_cast<uint32_t *>(gMailboxWords)+0x200,output,out_size);
                    IOFreeData(buffer,0xE00);
                }
            }
            native_adreno_metal_diag.mb_calls=native_adreno_metal_diag.mb_calls+1;
            gMailboxWords[4]=uint32_t(status);
            __asm__ volatile("dmb sy" ::: "memory");
            gMailboxWords[2]=request;
            __asm__ volatile("dmb sy" ::: "memory");
        }
        owner->release();
    }
}

#ifdef ADRENO830_MACOS
/* UniXNU-piano: the board's configuration of the mailbox server's pace (sm8750-gpu-mailbox-poll, sm8750-gpu-mailbox-dark-ms; before the
 * render server connects) and the display's state (NativeGopDisplay's sm8750-display-power, from its message; any context: records,
 * and wakes the server when the display comes back so it leaves its display-off wait at once). */
extern "C" void native_adreno_mailbox_pace(bool poll,uint32_t dark_ms)
{
    gMailboxPace.poll=poll;
    gMailboxPace.darkMs=sm8750gpu::clampDarkMs(dark_ms);
}
extern "C" void native_adreno_mailbox_display(bool dark)
{
    const uint32_t before=__atomic_exchange_n(&gMailboxDark,dark?1u:0u,__ATOMIC_ACQ_REL);
    if(before && !dark)thread_wakeup(&gMailboxDoorbell);
}
#endif

/* The client log row of name (NativeAdrenoClientRecordFor: with every row used, the row of a name that holds no slot and never hung the
 * GPU is given to it, and that row's open streak restarts); null only when every row is live or charged with hangs. Under g.lock, which
 * also keeps the slots the liveness check reads. */
static NativeAdrenoClientRecord *clientRecord(const char *name)
{
    auto live=[](const char *holder) {
        for(unsigned s=0;s<NativeAdrenoMaxClients;++s)
            if(const CoreBox *box=slotBox(s))if(!strncmp(box->name,holder,sizeof box->name))return true;
        return false;
    };
    return NativeAdrenoClientRecordFor(native_adreno_client_log,NativeAdrenoClientRecords,name,live,nullptr);
}
/* The slot refusal line (NativeAdrenoSlotLine; adreno830_status_diag_lines, as the per-second line). Under g.lock. */
static void noteSlotRefusal(const char *name,bool render_server,const bool taken[NativeAdrenoMaxClients])
{
    if(!adreno830_status_diag_lines() || !NativeAdrenoSlotLogDue(&g.slot_log,nowUs()))return;
    static NativeAdrenoSlotHolder holders[NativeAdrenoMaxClients];   /* under g.lock (every caller holds it): off the opener's stack */
    for(auto &holder:holders)holder={};
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)
        if(const CoreBox *box=slotBox(s))holders[s]={box->name,box->quiet_s,g.slots[s].orphan!=nullptr};
    NativeAdrenoSlotLine(g.slot_line,name,render_server?'r':'a',NativeAdrenoClientSmallFree(g.windows,taken),0,g.slot_log.skipped,
        holders);
    g.slot_log.skipped=0;
    boot_progress_trace(g.slot_line);
}
/* The boot's first mapping past 4 GiB (NativeAdrenoPast4GLine), on the same condition. Under g.lock, once a boot. */
static void notePast4G(const char *name,unsigned slot,uint64_t iova,uint64_t end)
{
    if(g.past_4g_noted || !NativeAdrenoPast4G(end) || !adreno830_status_diag_lines())return;
    g.past_4g_noted=true;
    NativeAdrenoPast4GLine(g.slot_line,name,slot,iova,end);
    boot_progress_trace(g.slot_line);
}
static void noteMountFailure(uint32_t why,IOReturn status,unsigned slot)
{
    native_adreno_mount_fail[0]=why;native_adreno_mount_fail[1]=uint32_t(status);native_adreno_mount_fail[2]=slot;
    native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;
}
bool AGXDeviceUserClient::openWaitingLocked(bool render_server)
{
    const auto *owner=g.slots[0].connection;
    return g.gate.closed() || (render_server && owner && owner->closing());
}
IOReturn AGXDeviceUserClient::mount(bool kernel,const char *&why)
{
    proc_selfname(name_,sizeof name_);
    const bool render_server=!kernel && callerIsRenderServer();
    CoreBox *box=new CoreBox;
    IOLock *lock=IOLockAlloc();
    if(!box || !lock) {
        if(box)delete box;
        if(lock)IOLockFree(lock);
        noteMountFailure(4,kIOReturnNoMemory,NativeAdrenoMaxClients);
        why="no memory";
        return kIOReturnNoMemory;
    }
    strlcpy(box->name,name_,sizeof box->name);
    bool decoder=false;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (gpu/slots2): also on the 512 GiB table, whose decoder slot 63 nobody else takes (the 64 GiB table's slot 58 stays as
     * it was: never handed out, the decoder takes an ordinary slot there). */
    if(!kernel && (g.windows==NativeAdrenoClientWindows16G || g.windows==NativeAdrenoClientWindows512G)) {
        proc_t process=current_proc();
        if(process && csproc_get_platform_binary(process))
            decoder=NativeAdrenoDecoderClient(true,cs_identity_get(process));
    }
#endif
    IOLockLock(g.lock);
    /* An in-flight recovery or render-server close ends with a wakeup (the gate reopened or lost, the connection gone); only a signal
     * to the opener ends the wait otherwise. */
    auto sleep=[&] {
        return IOLockSleep(g.lock,&g.gate.recovering,THREAD_INTERRUPTIBLE)==THREAD_AWAKENED;
    };
    auto refusal=[&] {
        const IOReturn status=NativeAdrenoOpenRefusal(lost());
        if(status)why="the GPU is lost";
        return status;
    };
    bool orphanBusy=false;
    IOReturn status=NativeAdrenoPrepareMount([&] {return openWaitingLocked(render_server);},refusal,
        [] {if(anyOrphan())reapOrphans();},[&]() -> const NativeAdrenoStatus * {
            return render_server && g.slots[0].orphan?&g.slots[0].orphan->status:nullptr;
        },sleep,why,orphanBusy);
    if(status) {
        if(orphanBusy)noteMountFailure(1,kIOReturnBusy,0);
        IOLockUnlock(g.lock);
        delete box;IOLockFree(lock);
        return status;
    }
    /* Slot 0 is the render server's alone (NativeAdrenoClientSlotFor). The kernel's own client (a board self-test) has no window and the
     * default queue range. */
    unsigned slot=NativeAdrenoMaxClients;
    bool taken[NativeAdrenoMaxClients]={};
    for(int attempt=0;attempt<2 && slot==NativeAdrenoMaxClients;++attempt) {
        if(kernel)slot=g.kernel_client || g.kernel_orphan?NativeAdrenoMaxClients:0;
        else {
            for(unsigned i=0;i<NativeAdrenoMaxClients;++i)taken[i]=!slotFree(i);
            slot=NativeAdrenoClientSlotFor(render_server,g.windows,taken,decoder);
        }
        if(slot==NativeAdrenoMaxClients && !attempt)reapOrphans();   /* a slot an orphan held may be free now */
    }
    /* The render server's connections (in whatever slot) and the kernel's own client hold up to 16384 objects; every other connection
     * fewer and it leaves the render server its reserve of the shared VM tables and of the BO pool (NativeAdrenoClientTermsFor). */
    const NativeAdrenoClientTerms terms=NativeAdrenoClientTermsFor(kernel,render_server,slot);
    status=slot<NativeAdrenoMaxClients?box->core.open(NativeAdrenoAbiVersion,g.vm,g.submit,g.ring,g.input_bits,g.output_bits,
        terms.objects):kIOReturnBusy;
    if(status) {
        noteMountFailure(slot<NativeAdrenoMaxClients?2:1,status,slot);
        why=slot<NativeAdrenoMaxClients?"the core refused the open":"no free slot";
    }
    if(slot>=NativeAdrenoMaxClients && !kernel) {
        native_adreno_slot_pressure[1]=native_adreno_slot_pressure[1]+1;
        noteSlotRefusal(name_,render_server,taken);
    }
    if(!status) {
        if(g.timer)box->core.attachTimer(g.timer);
        if(g.info)box->core.attachDeviceInfo(g.info);
        box->core.attachStatus(&box->status);   /* counted per connection from here on (ARCHITECTURE 4.13.4) */
        box->core.setAllocationCancel(&closing_);
        /* The queue meter's attribution (ARCHITECTURE 4.13.5): the render server's jobs, in whatever slot it got, against everyone's. */
        box->core.setRenderServer(render_server);
        box->core.setClientFlags(NativeAdrenoClientRoleFlags(kernel || render_server,decoder,g.windows,slot));
        if(terms.reserve)
            (void)box->core.setReserve(NativeAdrenoVmRenderReserveObjects,NativeAdrenoVmRenderReserveSpans,
                NativeAdrenoMemory::poolBytes()/NativeAdrenoPoolRenderShare);
        status=kernel?box->core.setScope(0,0,0):
            box->core.setScope(slot*NativeAdrenoAbiMaxQueues,g.windows[slot].start,g.windows[slot].bytes);
        if(status) {
            noteMountFailure(3,status,slot);
            box->core.releaseAll(&g.clock,0);
        }
    }
    if(!status) {
        max_views_=box->core.capacity();
        box_=box;box=nullptr;lock_=lock;lock=nullptr;slot_=slot;kernel_=kernel;render_server_=render_server;live_=true;
        if(kernel)g.kernel_client=this;
        else g.slots[slot].connection=this;
        ++g.opened;
#ifdef ADRENO830_MACOS
        if(!kernel) {
            box_->slot=slot;box_->connection=g.opened;box_->pid=proc_selfpid();
        }
#endif
        unsigned live=0;
        for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(g.slots[s].connection)++live;
        if(live>native_adreno_slot_pressure[0])native_adreno_slot_pressure[0]=live;
        if(NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(name_))record->slot=slot;
    }
    /* The mailbox page and its server thread belong to the render server's connection in slot 0 only. */
    if(!status && terms.mailbox) {
        if(!gMailbox) {
            gMailbox=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,4096,4096);
            if(gMailbox)gMailboxWords=static_cast<volatile uint32_t *>(gMailbox->getBytesNoCopy());
        }
        if(gMailboxWords) {
            memset(const_cast<uint32_t *>(gMailboxWords),0,4096);
            gMailboxWords[0]=NativeAdrenoMailboxMagic;
            gMailboxMapped=false;
            if(!gPollerStarted) {
                thread_t thread=nullptr;
                if(kernel_thread_start(nativeAdrenoMailboxPoller,nullptr,&thread)==KERN_SUCCESS) {thread_deallocate(thread);gPollerStarted=true;}
            }
        }
        if(gMailboxOwner)gMailboxOwner->release();
        retain();gMailboxOwner=this;
    }
    IOLockUnlock(g.lock);
    if(!status && !kernel && g.submit)g.submit->resetRangeTiming(slot);
    if(box)delete box;
    if(lock)IOLockFree(lock);
    return status;
}
/* Removes the cached view(s) of token (0 = all) and tears down every user mapping of them, so the BO's pages are never freed while a user
 * PTE still points at them, whether or not the client unmapped. */
void AGXDeviceUserClient::dropViews(uint32_t token)
{
    for(;;) {
        IOMemoryDescriptor *view=nullptr;
        if(lock_)lockMetered(lock_,Adreno830WaitConnection);
        if(token) {View *v=viewSlot(token);if(v && v->descriptor && v->token==token) {view=v->descriptor;v->descriptor=nullptr;v->token=0;}}
        else if(views_)for(size_t i=0;i<max_views_;++i) {View &v=views_[i];if(v.descriptor) {view=v.descriptor;v.descriptor=nullptr;v.token=0;break;}}
        if(lock_)IOLockUnlock(lock_);
        if(!view)return;
        /* Each returned map comes retained (OSPtr is a plain pointer in this kernel) and that is the last reference outside the
         * descriptor's own list: releasing it frees the map, which unmaps the user range. */
        for(;;) {
            IOMemoryMap *map=removeMappingForDescriptor(view);
            if(!map)break;
            map->release();
            native_adreno_metal_diag.forced_unmaps=native_adreno_metal_diag.forced_unmaps+1;
        }
        view->release();
    }
}
IOReturn AGXDeviceUserClient::clientClose()
{
    /* Signal fence waiters and retry loops before waiting on core/connection locks. */
    if(__atomic_exchange_n(&closing_,1u,__ATOMIC_ACQ_REL))return kIOReturnSuccess;
    if(A830Fence *fence=A830Fence::instance())fence->wakeAll();
    dropViews(0);
    AGXDeviceUserClient *mailbox=nullptr;
    IOLockLock(g.lock);
    if(gMailboxOwner==this) {mailbox=gMailboxOwner;gMailboxOwner=nullptr;gMailboxMapped=false;}
    IOLockUnlock(g.lock);
    if(g.display_hold_lock) {
        IOLockLock(g.display_hold_lock);
        if(g.displayHold.releaseOwner(this))IOLockWakeup(g.display_hold_lock,&g.displayHoldWait,false);
        IOLockUnlock(g.display_hold_lock);
    }
    if(lock_) {
        IOLockLock(lock_);
        if(live_) {
            const uint64_t peak=box_->core.windowPeak();
            box_->core.setAllocationCancel(nullptr);
            /* Match existing 2 s (2000000 us) client close wait before parking an orphan slot. */
            const IOReturn status=box_->core.releaseAll(&g.clock,2000000);
            live_=false;
            IOLockLock(g.lock);
            /* Cancel the dead context's jobs so replay skips their IBs; storage stays pinned until retirement or reset. */
            const bool cancelled=!kernel_ && status && box_->core.cancelJobs();
            (void)cancelled;
            if(kernel_)g.kernel_client=nullptr;else if(slot_<NativeAdrenoMaxClients)g.slots[slot_].connection=nullptr;
            if(status) {
                /* A teardown that cannot finish (jobs not retired, an object refused) leaves the objects live: the core becomes an orphan
                 * that keeps its slot until a later attempt (a mount that finds no slot, the end of a recovery) releases everything. */
                if(kernel_)g.kernel_orphan=box_;else if(slot_<NativeAdrenoMaxClients)g.slots[slot_].orphan=box_;
                box_=nullptr;
            } else {
                ++g.closed;
#ifdef ADRENO830_MACOS
                if(!kernel_ && slot_<NativeAdrenoMaxClients)g.slots[slot_].last_closed=box_->residency();
#endif
            }
            if(!kernel_ && !slot_)IOLockWakeup(g.lock,&g.gate.recovering,false);
            native_adreno_metal_diag.closes=native_adreno_metal_diag.closes+1;
            if(NativeAdrenoClientRecord *record=kernel_?nullptr:clientRecord(name_)) {
                record->closes=record->closes+1;record->slot=0xff;
                if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
            }
            IOLockUnlock(g.lock);
        }
        IOLockUnlock(lock_);
    }
    if(!kernel_ && slot_<NativeAdrenoMaxClients && g.submit)g.submit->resetRangeTiming(slot_);
    /* Sleepers in WaitFence or the submit retry see closing_ and return. */
    if(mailbox)mailbox->release();
    handoffClosed();
    terminate();
    return kIOReturnSuccess;
}
void AGXDeviceUserClient::noteHandoffTask()
{
    if(__atomic_load_n(&handoffTask_,__ATOMIC_ACQUIRE))return;
    task_t task=current_task();
    task_reference(task);
    task_t expected=nullptr;
    if(!__atomic_compare_exchange_n(&handoffTask_,&expected,task,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))task_deallocate(task);
}
void AGXDeviceUserClient::handoffClosed()
{
    task_t task=__atomic_exchange_n(&handoffTask_,static_cast<task_t>(nullptr),__ATOMIC_ACQ_REL);
    if(!task)return;
    native_gop_handoff_closed(task);
    task_deallocate(task);
}
void AGXDeviceUserClient::free()
{
    handoffClosed();   /* freed without a close (never expected) */
    if(g.display_hold_lock) {
        IOLockLock(g.display_hold_lock);
        if(g.displayHold.releaseOwner(this))IOLockWakeup(g.display_hold_lock,&g.displayHoldWait,false);
        IOLockUnlock(g.display_hold_lock);
    }
    dropViews(0);
    if(views_) {IODelete(views_,View,max_views_);views_=nullptr;}
    if(box_ && live_ && g.lock) {
        /* Freed without a close (never expected: clientDied closes): the slot must not keep a pointer to this object. */
        IOLockLock(g.lock);
        if(kernel_) {if(g.kernel_client==this) {g.kernel_client=nullptr;g.kernel_orphan=box_;box_=nullptr;}}
        else if(slot_<NativeAdrenoMaxClients && g.slots[slot_].connection==this) {
            g.slots[slot_].connection=nullptr;g.slots[slot_].orphan=box_;box_=nullptr;
        }
        live_=false;
        IOLockUnlock(g.lock);
    }
    if(box_ && !live_) {delete box_;box_=nullptr;}
    if(lock_) {IOLockFree(lock_);lock_=nullptr;}
    IOUserClient::free();
}
IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory)
{
    if(memory)*memory=nullptr;
    if(!memory || !options)return kIOReturnBadArgument;
    IOReturn status=kIOReturnNotFound;
    if(type==NativeAdrenoScanoutType) {
        if(!live_ && !handoffOnly_)return kIOReturnNotReady;
        IOMemoryDescriptor *scanout=native_gop_handoff_memory();
        if(!scanout)return kIOReturnNotReady;
        *memory=scanout;                        /* already retained for the caller */
        *options=kIOMapAnywhere|kIOMapInhibitCache;   /* firmware framebuffer: device memory, never cached by the CPU */
        return kIOReturnSuccess;
    }
    if(type==NativeAdrenoMailboxType)return kIOReturnUnsupported;
    if(type==NativeAdrenoFencePageType) {
        if(!live_ || !gFencePageDesc)return kIOReturnNotReady;
        gFencePageDesc->retain();
        *memory=gFencePageDesc;
        *options=kIOMapAnywhere|kIOMapReadOnly|kIOMapDefaultCache;
        return kIOReturnSuccess;
    }
    if(!lock_)return kIOReturnNotReady;
    native_adreno_view_diag[0]=native_adreno_view_diag[0]+1;
    /* [5]: threads inside this function right now (a thread stuck here, on a lock or in a mapping, shows as a non-zero count that stays). */
    struct Inside {Inside() {__atomic_fetch_add(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);} ~Inside() {__atomic_fetch_sub(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);}} inside;
    /* The GPU maps own BOs non-cacheable; with CachedCoherent (pagani-gpu-coherent=2) they are snooped and the client maps them write-back
     * (the client's cache flags replace these in IOUserClient::mapClientMemory64 either way). */
    const IOOptionBits cache=g.info && (g.info->flags&NativeAdrenoDeviceCachedCoherent)?kIOMapDefaultCache:kIOMapInhibitCache;
    lockMetered(lock_,Adreno830WaitConnection);
    if(!views_ && max_views_)views_=IONewZero(View,max_views_);
    if(!views_) {IOLockUnlock(lock_);return kIOReturnNoMemory;}
    View *v=viewSlot(type);
    if(v && v->descriptor && v->token==type) {
        v->descriptor->retain();*memory=v->descriptor;*options=kIOMapAnywhere|cache;
        if(NativeAdrenoMemory *b=live_?box_->core.memoryForToken(type):nullptr)
            if(b->unmapped())*options=kIOMapAnywhere|(b->writeCombined()?kIOMapWriteCombineCache:kIOMapDefaultCache);
        native_adreno_view_diag[2]=native_adreno_view_diag[2]+1;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    NativeAdrenoMemory *backing=live_?box_->core.memoryForToken(type):nullptr;
    if(backing && backing->unmapped()) {
        if(!v || v->descriptor)status=kIOReturnNoResources;
        else {
            IOMemoryDescriptor *descriptor=backing->retainCpuView();   /* UniXNU-piano: the named entry, or the parts' view (GPU-PAGED P1b) */
            if(!descriptor)status=kIOReturnNotReady;
            else {
                v->token=type;v->descriptor=descriptor;
                descriptor->retain();*memory=descriptor;
                *options=kIOMapAnywhere|(backing->writeCombined()?kIOMapWriteCombineCache:kIOMapDefaultCache);
                native_adreno_view_diag[1]=native_adreno_view_diag[1]+1;
                status=kIOReturnSuccess;
            }
        }
    } else if(backing) {
        /* The BO's pages are mapped non-cacheable by the GPU, so the client needs a view of the same raw physical spans the SMMU maps
         * with the matching cache mode (a mapping of the buffer descriptor with another cache mode is not reliable). A BO's pages can
         * come scattered, one span per page: the descriptor takes them all, as many as the GPU's own table accepts. The descriptor
         * does not retain the pages: the client must unmap before BoCpuUnmap/BoFree (dropViews forces it). */
        enum {MaxSpans=65536};
        const size_t count=backing->spanCount();
        if(!count || count>MaxSpans)status=kIOReturnNoResources;
        else {
            IOAddressRange *ranges=IONewData(IOAddressRange,count);
            if(!ranges)status=kIOReturnNoMemory;
            else {
                for(size_t i=0;i<count;++i)ranges[i]={backing->spans()[i].physical,backing->spans()[i].bytes};
                const IOOptionBits physical=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryTypePhysical64);
                IOMemoryDescriptor *descriptor=IOMemoryDescriptor::withAddressRanges(ranges,(UInt32)count,physical,nullptr);
                IODeleteData(ranges,IOAddressRange,count);
                if(!descriptor)status=kIOReturnNoMemory;
                else if(!v || v->descriptor) {
                    /* Never hand out a view that cannot be torn down again. */
                    descriptor->release();
                    status=kIOReturnNoResources;
                } else {
                    v->token=type;v->descriptor=descriptor;descriptor->retain();
                    *memory=descriptor;
                    *options=kIOMapAnywhere|cache;
                    native_adreno_view_diag[1]=native_adreno_view_diag[1]+1;
                    status=kIOReturnSuccess;
                }
            }
        }
    }
    IOLockUnlock(lock_);
    if(status){native_adreno_view_diag[3]=native_adreno_view_diag[3]+1;native_adreno_view_diag[4]=(uint32_t)status;}
    return status;
}
/* One core call under this connection's lock. */
IOReturn AGXDeviceUserClient::locked(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot)
{
#ifndef ADRENO830_MACOS
    (void)snapshot;
#endif
    if(lock_)lockMetered(lock_,Adreno830WaitConnection);
    const IOReturn status=lock_ && live_?box_->core.dispatch(method,input,input_size,output,output_size,&g.clock):kIOReturnNotReady;
#ifdef ADRENO830_MACOS
    if(status && snapshot && lock_ && live_ && (method==NativeAdrenoMethodBoMap || method==NativeAdrenoMethodBoAlloc)) {
        NativeAdrenoCaptureFailure(snapshot,box_->core,__atomic_add_fetch(&native_adreno_failure_sequence,1ull,__ATOMIC_RELAXED));
        rememberFailure(*snapshot,slot_,proc_selfpid(),method,status);
    }
    char failure[NativeAdrenoMapLineBytes]={},totals[NativeAdrenoMapLineBytes]={};
    if(method==NativeAdrenoMethodBoAlloc && status) {
        /* Per-call by-value snapshot BEFORE unlocking: a concurrent success cannot erase this refusal. */
        static uint64_t refusalSequence;
        const unsigned long long call=__atomic_add_fetch(&refusalSequence,1ull,__ATOMIC_RELAXED);
        const NativeAdrenoAllocRefusal r=lock_ && live_?box_->core.lastAllocRefusal():NativeAdrenoAllocRefusal{};
        const char *stage=r.failure.status?r.failure.stage:
            !lock_?"connection-lock":!live_?"not-open":r.why==NativeAdrenoAllocWhyObjects?"object-slots":
            r.why==NativeAdrenoAllocWhyLimit?"object-limit":"request-dispatch";
        const uint64_t bytes=input && input_size==sizeof(NativeAdrenoAbiBoAlloc)?
            static_cast<const NativeAdrenoAbiBoAlloc *>(input)->bytes:0;
        const NativeAdrenoBackingTotals t=NativeAdrenoMemory::backingTotals();
        uint64_t free=0,pool=0;
        {NativeAdrenoSubmitGuard guard(g.submit,NativeAdrenoSubmitLockMemory);
         free=NativeAdrenoMemory::poolFreeBytes();pool=NativeAdrenoMemory::poolBytes();}
        snprintf(failure,sizeof failure,"BoAlloc refused: n=%llu slot=%u stage=%s bytes=%llu status=%#x inner=%s",call,slot_,stage,
            (unsigned long long)bytes,unsigned(status),(!strcmp(stage,"mapped-descriptor-create") || !strcmp(stage,"vm-descriptor-create"))?"not-exported":
            !strcmp(stage,"prepare")?"prepare-result":"driver-check");
        snprintf(totals,sizeof totals,"BoAlloc totals: n=%llu slot=%u pool=%llu/%llu free=%llu mapped=%llu unmapped=%llu",call,slot_,
            (unsigned long long)(pool-free),(unsigned long long)pool,(unsigned long long)free,
            (unsigned long long)t.mapped,(unsigned long long)t.unmapped);
    }
#endif
    if(lock_)IOLockUnlock(lock_);
#ifdef ADRENO830_MACOS
    if(failure[0]) {boot_progress_gpu_event(failure);boot_progress_gpu_event(totals);}
#endif
    return status;
}
/* WaitFence (ARCHITECTURE 4.13.3): one zero-timeout core call under the connection lock validates the fence and reaps it when it already
 * passed; otherwise the thread sleeps in the ring's completion wait (A830Fence::wait through the ring's waiter, or the clock's idle
 * polling without one) holding no lock and doing no MMIO, and reaps with another zero-timeout call when it wakes. Not yet complete,
 * the caller's deadline, and a sleep interrupted by a signal all answer kIOReturnTimeout, which Turnip retries; a lost device answers
 * kIOReturnNotResponding, a closing connection kIOReturnAborted; every other error is the core's. */
IOReturn AGXDeviceUserClient::waitFence(const void *input,size_t input_size,void *output,size_t output_size)
{
    if(!input || input_size!=sizeof(NativeAdrenoAbiWaitFence) || output_size)
        return locked(NativeAdrenoMethodWaitFence,input,input_size,output,output_size);   /* the core refuses the sizes */
    NativeAdrenoAbiWaitFence request{};
    memcpy(&request,input,sizeof(request));
    NativeAdrenoAbiWaitFence poll{request.fence,0};
    const uint64_t began=nowUs();
    native_adreno_wait_outer[0]=native_adreno_wait_outer[0]+1;
    adreno830_status_add64(&adreno830_status.waits,1);
    auto pollClient=[&]() -> IOReturn {
        if(lost())return NativeAdrenoReturnNotResponding;
        if(recovering())return kIOReturnTimeout;
        return locked(NativeAdrenoMethodWaitFence,&poll,sizeof(poll),nullptr,0);
    };
    IOReturn status=pollClient();
    const uint64_t limit_us=request.timeout_ns?(request.timeout_ns+999)/1000:0;
    while(status==kIOReturnTimeout) {
        if(lost()) {native_adreno_wait_outer[5]=native_adreno_wait_outer[5]+1;status=NativeAdrenoReturnNotResponding;break;}
        if(closing()) {status=NativeAdrenoReturnAborted;break;}
        if(recovering())break;
        const uint64_t waited=nowUs()-began;
        if(waited>=limit_us)break;
        const uint64_t left=limit_us-waited;
        const uint32_t slice=left>UINT32_MAX?UINT32_MAX:uint32_t(left);
        native_adreno_wait_outer[2]=native_adreno_wait_outer[2]+1;
        A830Fence *fence=A830Fence::instance();
        IOReturn slept=kIOReturnTimeout;
        if(fence)slept=fence->waitNs(uint32_t(request.fence),uint64_t(slice)*1000,nullptr,&closing_,&g.gate.recovering);
        else {
            const NativeAdrenoRingFence observed=g.ring->observeFence(uint32_t(request.fence),&g.clock,slice,nullptr);
            if(observed==NativeAdrenoRingFenceComplete)slept=kIOReturnSuccess;
            else if(observed==NativeAdrenoRingFenceLost)slept=NativeAdrenoReturnNotResponding;
        }
        status=pollClient();
        if(closing()) {status=NativeAdrenoReturnAborted;break;}
        if(lost() || slept==NativeAdrenoReturnNotResponding) {status=NativeAdrenoReturnNotResponding;break;}
        if(status!=kIOReturnTimeout)break;
        /* Not yet complete after a sleep that ended: the deadline passed or a signal interrupted it (THREAD_ABORTSAFE): Timeout. */
        if(slept!=kIOReturnSuccess)break;
    }
    const uint64_t waited=nowUs()-began;
    if(NativeAdrenoKoptOn(NativeAdrenoKoptMeter))NativeAdrenoMeterRaise(&native_adreno_meter_fence,waited);
    native_adreno_wait_outer[1]=native_adreno_wait_outer[1]+waited;
    if(waited>native_adreno_wait_outer[3])native_adreno_wait_outer[3]=waited;
    if(status==kIOReturnTimeout) {
        native_adreno_wait_outer[4]=native_adreno_wait_outer[4]+1;
        adreno830_status_add64(&adreno830_status.wait_timeouts,1);
    }
    return status;
}
static uint64_t submitClockUs(void *) {return nowUs();}
/* Submit (ARCHITECTURE 5.4): the core's submission under the connection lock; a caller with nothing in flight whose submission finds the
 * ring full (or the ring halted by a recovery) is never told Busy at once: the connection lock is dropped, the thread sleeps on the
 * fence that frees room (in the ring's completion wait), and the submission is made again, for at most 200 ms. */
IOReturn AGXDeviceUserClient::submit(const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoSubmitRefusal *refusal)
{
#ifndef ADRENO830_MACOS
    (void)refusal;
#endif
    /* Pace long-running non-WindowServer GPU clients (e.g. background 75-125 ms compute jobs) while WindowServer
     * or user input is actively running, without holding any lock. Budget is 2 * NativeAdrenoSubmitRetryLimitUs
     * (NativeAdrenoSubmit.h, 400 ms anti-starvation cap) and wait slice is A830FenceQueueFwUs (A830Fence.h, 4 ms). */
    if(!render_server_ && !kernel_ && slot_>0 && slot_<NativeAdrenoMaxClients && g.submit && g.ring) {
        constexpr uint64_t kHeavyPaceBudgetUs=2u*NativeAdrenoSubmitRetryLimitUs;
        constexpr uint32_t kHeavyPaceSliceUs=A830FenceQueueFwUs;
        const uint64_t paceBegan=nowUs();
        for(;;) {
            if(lost() || closing() || recovering())break;
            const uint64_t now=nowUs();
            if(now-paceBegan>=kHeavyPaceBudgetUs)break;
            uint32_t wsFence=0;
            if(!g.submit->shouldPaceHeavyClient(slot_,adreno830_dcvs_input_active()!=0,&wsFence))break;
            const uint64_t left=kHeavyPaceBudgetUs-(now-paceBegan);
            const uint32_t sliceUs=left<kHeavyPaceSliceUs?uint32_t(left):kHeavyPaceSliceUs;
            if(wsFence) {
                if(A830Fence *f=A830Fence::instance()) {
                    A830WaitStats ws{};
                    const IOReturn wr=f->waitNs(wsFence,uint64_t(sliceUs)*1000ull,&ws,&closing_,&g.gate.recovering);
                    if(ws.interrupted || wr==NativeAdrenoReturnNotResponding || wr==NativeAdrenoReturnAborted)break;
                } else {
                    uint32_t obs=0;
                    if(g.ring->observeFence(wsFence,&g.clock,sliceUs,&obs)==NativeAdrenoRingFenceLost)break;
                }
            } else {
                /* 1 ms yield (within A830Fence.h A830FenceQueueFwUs slice); rechecks closing/recovering and wsFence. */
                IOSleep(1);
            }
        }
    }
    static uint32_t sampled;
    const bool sample=!(__atomic_fetch_add(&sampled,1,__ATOMIC_RELAXED)&255);
    const uint64_t t0=sample?nowUs():0;
    const IOReturn status=NativeAdrenoSubmitWithRetry(
        [&](uint32_t *retry_fence)->IOReturn {
#ifdef ADRENO830_MACOS
            if(refusal)*refusal={};   /* only the last try's refusal is reported */
#endif
            if(lost())return NativeAdrenoReturnNotResponding;
            if(closing())return NativeAdrenoReturnAborted;
            if(!lock_)return kIOReturnNotReady;
            if(recovering()) {*retry_fence=0;return NativeAdrenoSubmitRetry;}
            /* M13 (ARCHITECTURE 4.17): a submission holds the GPU awake; under P1/P2 acquire() wakes it from slumber, under
             * the default P0 it is two atomics. A transition or a recovery in progress is waited out like a full ring. */
            A830PowerState *power=adreno830_power_state();
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            const bool traceSubmit=erhaiTraceOn(&erhai_trace_gpu);
            const uint32_t phaseBefore=traceSubmit && power?uint32_t(power->phase()):0xFu;
            const uint32_t wakesBefore=traceSubmit && power?power->stats().wakes:0u;
            const uint32_t dcvsIdleBefore=traceSubmit?adreno830_dcvs_idle():0u;
            const uint32_t wptrRetriesBefore=traceSubmit && g.ring?g.ring->wptrStats().retries:0u;
            const uint64_t tAcquire0=traceSubmit?nowUs():0;
#endif
            if(power && power->acquire()!=kIOReturnSuccess) {
                if(lost())return NativeAdrenoReturnNotResponding;
                *retry_fence=0;
                native_adreno_submit_outer[0]=native_adreno_submit_outer[0]+1;
                return NativeAdrenoSubmitRetry;
            }
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            uint32_t rpmhState=0xFFu,gxPwrClk=0x3u,acquireUs=0,woke=0;
            if(traceSubmit) {
                const uint64_t dt=nowUs()-tAcquire0;
                acquireUs=dt>0xFFFFFu?0xFFFFFu:uint32_t(dt);
                woke=power && power->stats().wakes!=wakesBefore?1u:0u;
                erhai_gpu_gmu_power_state(&rpmhState,&gxPwrClk);
            }
#endif
            lockMetered(lock_,Adreno830WaitConnection);
            IOReturn result=live_ && !closing()?box_->core.dispatch(NativeAdrenoMethodSubmit,input,input_size,output,output_size,&g.clock):
                kIOReturnNotReady;
            if(result==NativeAdrenoSubmitRetry)*retry_fence=box_->core.retryFence();
#ifdef ADRENO830_MACOS
            /* Call-owned, under the lock: another thread's Submit on this connection replaces the core's record. */
            if(refusal)*refusal=result && live_ && !closing()?box_->core.lastSubmitRefusal():NativeAdrenoSubmitRefusal{};
#endif
            IOLockUnlock(lock_);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            if(traceSubmit && result==kIOReturnSuccess) {
                uint32_t fenceOut=g.ring?g.ring->lastSubmitted():0;
                if(output && output_size>=sizeof(NativeAdrenoAbiSubmitReply)) {
                    NativeAdrenoAbiSubmitReply reply{};
                    memcpy(&reply,output,sizeof(reply));
                    fenceOut=uint32_t(reply.fence);
                }
                const uint32_t wptrDelta=g.ring?g.ring->wptrStats().retries-wptrRetriesBefore:0u;
                const uint32_t b=(phaseBefore&0xFu)|((power && power->ifpcActive()?1u:0u)<<4)|
                    ((dcvsIdleBefore&1u)<<5)|(woke<<6)|((rpmhState&0xFFu)<<8)|((gxPwrClk&0x3u)<<16)|
                    (uint32_t(power?power->votedLevel():0u)<<24);
                const uint32_t c=acquireUs|((wptrDelta>0xFFFu?0xFFFu:wptrDelta)<<20);
                erhaiTraceSlow(&erhai_trace_gpu,kErhaiTraceGpuSubmitState,fenceOut,b,c);
            }
#endif
            if(power)power->release();
            if(result==kIOReturnSuccess) {
                /* The fence watchdog learns of the work in flight even when nobody waits on it (ARCHITECTURE 4.13.3). */
                if(A830Fence *fence=A830Fence::instance())fence->submitted(g.ring->lastSubmitted());
            } else if(g.ring->poisoned() && !recovering() && !lost()) {
                /* The fenced WPTR write was dropped 200 times (ARCHITECTURE 4.13.2): the ring stays poisoned until the
                 * recovery restarts the CP (ARCHITECTURE 4.13.4); repeated reports coalesce. */
                adreno830_recovery_report(A830FaultWptrFence,g.ring->wptrStats().failures);
            }
            if(result==NativeAdrenoSubmitRetry)native_adreno_submit_outer[0]=native_adreno_submit_outer[0]+1;
            return result;
        },
        [&](uint32_t fence,uint64_t deadline_us) {
            const uint64_t now=nowUs();
            if(now>=deadline_us || closing())return;
            uint32_t observed=0;
            /* A halted ring (recovery) gives no fence: a short sleep, then the submission is tried again. */
            if(!fence || recovering() || g.ring->observeFence(fence,&g.clock,(uint32_t)(deadline_us-now),&observed)==NativeAdrenoRingFenceArgument)
                IOSleep(1);
        },
        []{return nowUs();});
    if(status==kIOReturnSuccess) {
        uint64_t submittedFence=0;
        if(output && output_size>=sizeof(NativeAdrenoAbiSubmitReply)) {
            NativeAdrenoAbiSubmitReply reply{};
            memcpy(&reply,output,sizeof(reply));
            submittedFence=reply.fence;
        } else if(g.ring) {
            submittedFence=g.ring->lastSubmitted();
        }
        if(submittedFence && g.display_hold_lock && displayHoldUidEligible(uint32_t(kauth_getuid()))) {
            IOLockLock(g.display_hold_lock);
            g.displayHold.noteSubmit(proc_selfpid(),0,submittedFence);
            IOLockUnlock(g.display_hold_lock);
        }
        adreno830_status_add64(&adreno830_status.submits,1);
        adreno830_dcvs_submit();
        if(sample) {
            const uint64_t spent=nowUs()-t0;
            native_adreno_submit_outer[2]=spent;native_adreno_submit_outer[4]=native_adreno_submit_outer[4]+1;
            if(spent>native_adreno_submit_outer[3])native_adreno_submit_outer[3]=spent;
        }
    } else if(status==kIOReturnBusy)native_adreno_submit_outer[1]=native_adreno_submit_outer[1]+1;
    else if(status==NativeAdrenoReturnNotResponding)native_adreno_submit_outer[5]=native_adreno_submit_outer[5]+1;
    return status;
}
/* BoImport: the pages belong to the task making this call (an external method runs in the caller's context). A range inside the task's
 * mapping of the hand-off scanout (memory type 0x5343, M9) becomes a BO of the scanout's physical range (ARCHITECTURE 5.3.2). */
IOReturn AGXDeviceUserClient::importBo(const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot)
{
#ifndef ADRENO830_MACOS
    (void)snapshot;
#endif
    const NativeAdrenoCallTimer timer(&g.clock,Adreno830CallImport);
    noteCall(NativeAdrenoMethodBoImport);
    if(!input || input_size!=sizeof(NativeAdrenoAbiBoImport) || !output || output_size!=sizeof(NativeAdrenoAbiBoAllocReply))
        return kIOReturnBadArgument;
    NativeAdrenoAbiBoImport request{};
    memcpy(&request,input,sizeof(request));
    NativeAdrenoAbiBoAllocReply reply{};
    task_t task=current_task();
    NativeAdrenoScanoutMapping scanout{};
    IOMemoryDescriptor *memory=native_gop_handoff_memory();   /* retained for this call; the presenter keeps its own */
    if(memory) {
        /* The task's existing mapping of the scanout descriptor (made through clientMemoryForType), found without creating one. */
        IOMemoryMap *map=memory->createMappingInTask(task,0,kIOMapAnywhere|kIOMapReference,0,0);
        if(map) {
            scanout={task,map->getAddress(),map->getLength(),memory};
            map->release();
        }
    }
    native_adreno_metal_diag.inflight=NativeAdrenoMethodBoImport+1;
    IOReturn status=kIOReturnNotReady;
    if(lock_) {
        lockMetered(lock_,Adreno830WaitConnection);
        if(live_) {
            box_->core.setScanout(scanout.memory?&scanout:nullptr);
            status=box_->core.importBo(&request,task,&reply);
#ifdef ADRENO830_MACOS
            if(status && snapshot) {
                NativeAdrenoCaptureFailure(snapshot,box_->core,
                    __atomic_add_fetch(&native_adreno_failure_sequence,1ull,__ATOMIC_RELAXED));
                rememberFailure(*snapshot,slot_,proc_selfpid(),NativeAdrenoMethodBoImport,status);
            }
#endif
            box_->core.setScanout(nullptr);
        }
        IOLockUnlock(lock_);
    }
    if(memory)memory->release();
    native_adreno_metal_diag.inflight=0;
    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
    native_adreno_metal_diag.last_selector=NativeAdrenoMethodBoImport;
    native_adreno_metal_diag.last_status=uint32_t(status);
    if(!status)memcpy(output,&reply,sizeof(reply));
    return status;
}
static IOReturn runCore(AGXDeviceUserClient *connection,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,
    NativeAdrenoFailureSnapshot *snapshot,NativeAdrenoSubmitRefusal *refusal)
{
    /* The call meter: the whole call as its caller sees it, the waits for the connection's lock, a full ring's sleep and the teardown of a
     * freed BO's CPU view included; the waits are counted apart as well (ARCHITECTURE 8.8). */
    const NativeAdrenoCallTimer timer(&g.clock,NativeAdrenoMeterKindOf(method));
    connection->noteCall(method);
    if(method==NativeAdrenoMethodSetMetadata && input && input_size==sizeof(NativeAdrenoAbiMetadata)) {
        const NativeAdrenoAbiMetadata *meta=static_cast<const NativeAdrenoAbiMetadata *>(input);
        /* The raw test's line and the Turnip phase's line ("T ..." result or "W ..." watchdog sample) are kept apart, so neither hides the other. */
        const bool turnip=meta->bytes>=2 && (meta->text[0]=='T' || meta->text[0]=='W') && meta->text[1]==' ';
        char *line=turnip?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
        uint32_t n=meta->bytes<sizeof(native_adreno_metal_diag.report)-1?meta->bytes:uint32_t(sizeof(native_adreno_metal_diag.report)-1);
        memset(line,0,sizeof(native_adreno_metal_diag.report));
        memcpy(line,meta->text,n);
        native_adreno_metal_diag.reports=native_adreno_metal_diag.reports+1;
    }
    /* A call that is still running when the boot page is photographed shows as inflight = its method number + 1 (0 = none), so a hang in the
     * kernel is attributable to one ABI method. */
    native_adreno_metal_diag.inflight=method+1;
    native_adreno_metal_diag.inflight_since_calls=native_adreno_metal_diag.calls;
    /* The CPU views of the connection's BOs (clientMemoryForType), for the external methods and the mailbox alike (the mailbox used to
     * bypass this, so a BoCpuUnmap through it left the view and its user mapping behind). A view is shared by every CPU mapping of its
     * BO and dropViews removes all of them: only the last lease takes the view down; the earlier ones leave their mapping until it, or
     * the client unmaps it itself (IOConnectUnmapMemory64 works on the cached view). A BO that is freed loses whatever view is left,
     * so no user mapping outlives its pages and a later BO with the same token never gets the old view. */
    uint32_t freed_token=0;
    if(method==NativeAdrenoMethodBoCpuUnmap && input && input_size==sizeof(NativeAdrenoAbiBoCpuUnmap) && connection->lock_) {
        const uint32_t token=static_cast<const NativeAdrenoAbiBoCpuUnmap *>(input)->token;
        lockMetered(connection->lock_,Adreno830WaitConnection);
        const uint32_t leases=connection->live_?connection->box_->core.mappingLeases(token):0;
        IOLockUnlock(connection->lock_);
        if(leases>1)native_adreno_view_kept=native_adreno_view_kept+1;
        else connection->dropViews(token);
    } else if(method==NativeAdrenoMethodBoFree && input && input_size==sizeof(NativeAdrenoAbiBoFree) && connection->lock_) {
        lockMetered(connection->lock_,Adreno830WaitConnection);
        freed_token=connection->live_?connection->box_->core.tokenOf(static_cast<const NativeAdrenoAbiBoFree *>(input)->handle):0;
        IOLockUnlock(connection->lock_);
    }
    IOReturn status;
    if(method==NativeAdrenoMethodWaitFence)status=connection->waitFence(input,input_size,output,output_size);
    else if(method==NativeAdrenoMethodSubmit)status=connection->submit(input,input_size,output,output_size,refusal);
    else {
        status=connection->locked(method,input,input_size,output,output_size,snapshot);
        if(method==NativeAdrenoMethodBoMap && !status && !connection->kernel_ && connection->lock_) {
            lockMetered(connection->lock_,Adreno830WaitConnection);
            const uint64_t peak=connection->live_?connection->box_->core.windowPeak():0;
            IOLockUnlock(connection->lock_);
            IOLockLock(g.lock);
            if(NativeAdrenoClientRecord *record=clientRecord(connection->name_))
                if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
            notePast4G(connection->name_,connection->slot_,static_cast<const NativeAdrenoAbiBoMap *>(input)->iova,peak);
            IOLockUnlock(g.lock);
        }
        if(freed_token && !status)connection->dropViews(freed_token);
    }
    native_adreno_metal_diag.inflight=0;
    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
    native_adreno_metal_diag.last_selector=method;
    native_adreno_metal_diag.last_status=uint32_t(status);
    return status;
}
IOReturn AGXDeviceUserClient::run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size)
{
    if(NativeAdrenoIsHandoffMethod(method)) {
        const uint32_t op=method-NativeAdrenoHandoffBase;
        noteHandoffTask();
        const IOReturn status=native_gop_handoff_call(op,current_task(),input,input_size,output,output_size);
        if(!status && (op==HandoffWaitSwap || op==HandoffWaitSwap2))native_adreno_ngp_stats[0]=native_adreno_ngp_stats[0]+1;
        if(!status && op==HandoffCompleteSwap)native_adreno_ngp_stats[1]=native_adreno_ngp_stats[1]+1;
        if(op==HandoffBand)native_adreno_ngp_stats[3]=native_adreno_ngp_stats[3]+1;
        if(status && status!=kIOReturnTimeout) {native_adreno_ngp_stats[2]=native_adreno_ngp_stats[2]+1;native_adreno_ngp_stats[4]=uint32_t(status);}
        return status;
    }
    if(method==NativeAdrenoExportMethod) {
        struct Piece {uint32_t generation,total,offset,bytes;};
        Piece piece{};
        if(input && input_size>=sizeof(piece))memcpy(&piece,input,sizeof(piece));
        const bool valid=!output_size && input && input_size>=sizeof(piece) && piece.bytes && piece.bytes<=NativeAdrenoExportMaxPiece &&
            input_size==sizeof(piece)+piece.bytes && callerIsRenderServer();
        const int stored=valid?boot_log_export_put(piece.generation,piece.total,piece.offset,
            static_cast<const uint8_t *>(input)+sizeof(piece),piece.bytes):-1;
        if(stored) {native_adreno_export_stats[1]=native_adreno_export_stats[1]+1;return kIOReturnBadArgument;}
        native_adreno_export_stats[0]=native_adreno_export_stats[0]+1;
        native_adreno_export_stats[2]=piece.generation;native_adreno_export_stats[3]=piece.total;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoFrontendMethod) {
        if(!adreno830_status_diag_lines())return kIOReturnUnsupported;
        if(!input || input_size!=sizeof(Adreno830StatusFrontend) || output_size || !callerIsRenderServer())return kIOReturnBadArgument;
        Adreno830StatusFrontend frontend;
        memcpy(&frontend,input,sizeof frontend);
        adreno830_status_frontend(&frontend);
        return kIOReturnSuccess;
    }
    if(method==17u)return displayHoldCall(input,input_size,output,output_size);
    if(handoffOnly_)return kIOReturnUnsupported;   /* a hand-off connection mounts no GPU core */
#ifndef ADRENO830_MACOS
    if(method==NativeAdrenoMethodBoImport)return importBo(input,input_size,output,output_size);
    return runCore(this,method,input,input_size,output,output_size);
#else
    NativeAdrenoFailureSnapshot snapshot{};
    NativeAdrenoSubmitRefusal refused{};   /* 2026-11-21: a refused Submit's check (lastSubmitRefusal), call-owned */
    const IOReturn status=method==NativeAdrenoMethodBoImport?importBo(input,input_size,output,output_size,&snapshot):
        runCore(this,method,input,input_size,output,output_size,&snapshot,&refused);
    /* UniXNU-piano: a failed call (but the answers Turnip expects, NativeAdrenoCallRoutine) on the console: the process, its slot, the ABI
     * method and the IOReturn, the first time per process, method and status and then every decade. */
    if(!NativeAdrenoCallRoutine(method,status))
        if(const uint32_t count=noteEvent(name_,EventCall|method<<8,uint32_t(status),proc_selfpid())) {
            char what[24],tail[48],line[160];
            if(const char *known=NativeAdrenoMethodName(method))snprintf(what,sizeof what,"%s",known);
            else snprintf(what,sizeof what,"method %#x",method);
            eventTail(tail,sizeof tail,status,count);
            snprintf(line,sizeof line,"call failed: %s[%d] slot %u %s -> %#x%s",name_,proc_selfpid(),slot_,what,unsigned(status),tail);
            boot_progress_gpu_event(line);
            /* 2026-11-21 (20261121-ws-crash): which check refused a Submit, under the same key and decade rule as its line above. */
            if(method==NativeAdrenoMethodSubmit && refused.why) {
                char detail[NativeAdrenoMapLineBytes];
                NativeAdrenoSubmitRefusalLine(detail,sizeof detail,refused);
                boot_progress_gpu_event(detail);
            }
            /* Every field is call-owned; never read core.last*Refusal() after releasing its lock. */
            if(snapshot.captured) {
                for(unsigned row=0;row<NativeAdrenoFailureLines;++row) {
                    if(method!=NativeAdrenoMethodBoMap && (row==6 || row==7))continue;
                    char detail[NativeAdrenoMapLineBytes];
                    NativeAdrenoFailureLine(detail,sizeof detail,row,snapshot,slot_,proc_selfpid(),method,status);
                    boot_progress_gpu_event(detail);
                }
                __atomic_store_n(&native_adreno_va_due,1u,__ATOMIC_RELEASE);
            }
        }
    return status;
#endif
}
IOReturn AGXDeviceUserClient::displayHoldCall(const void *input,size_t input_size,void *output,size_t output_size)
{
    const uid_t uid=kauth_getuid();
    if(!displayHoldUidEligible(uint32_t(uid)))return kIOReturnNotPrivileged;
    if(!input || input_size!=sizeof(NativeAdrenoAbiDisplayHold) || !output || output_size!=sizeof(NativeAdrenoAbiDisplayHoldReply))
        return kIOReturnBadArgument;
    NativeAdrenoAbiDisplayHold req{};
    memcpy(&req,input,sizeof(req));
    if(req.reserved)return kIOReturnBadArgument;
    if(!g.display_hold_lock)return kIOReturnNotReady;
    NativeAdrenoAbiDisplayHoldReply reply{};
    const int32_t pid=proc_selfpid();
    if(req.op==kDisplayHoldOpTakeOrEnd && req.ticket==0) {
        IOLockLock(g.display_hold_lock);
        const uint64_t ticket=g.displayHold.take(this,pid);
        const uint32_t active=g.displayHold.slotCount;
        IOLockUnlock(g.display_hold_lock);
        if(ticket) {
            const uint64_t tc=__atomic_add_fetch(&g.displayHoldTicketed,1ull,__ATOMIC_RELAXED);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            ERHAI_TRACE(&erhai_trace_gpu,kErhaiTraceGpuDisplayHold,1u|(active<<16),uint32_t(pid),uint32_t(tc));
#else
            (void)tc;(void)active;
#endif
        } else {
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
            ERHAI_TRACE(&erhai_trace_gpu,kErhaiTraceGpuDisplayHold,2u|(active<<16),uint32_t(pid),0u);
#endif
        }
        reply.ticket=ticket;
    } else if(req.op==kDisplayHoldOpTakeOrEnd) {
        uint64_t boundSeqno=0;
        IOLockLock(g.display_hold_lock);
        const bool ended=g.displayHold.end(this,pid,req.ticket,&boundSeqno);
        if(ended)IOLockWakeup(g.display_hold_lock,&g.displayHoldWait,false);
        IOLockUnlock(g.display_hold_lock);
        if(!ended)return kIOReturnNotFound;
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        ERHAI_TRACE(&erhai_trace_gpu,kErhaiTraceGpuDisplayHold,3u,uint32_t(req.ticket),uint32_t(boundSeqno));
#else
        (void)boundSeqno;
#endif
        reply.ticket=req.ticket;
    } else if(req.op==kDisplayHoldOpAbandon) {
        IOLockLock(g.display_hold_lock);
        const bool abandoned=g.displayHold.abandon(this,req.ticket);
        if(abandoned)IOLockWakeup(g.display_hold_lock,&g.displayHoldWait,false);
        IOLockUnlock(g.display_hold_lock);
        if(!abandoned)return kIOReturnNotFound;
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        ERHAI_TRACE(&erhai_trace_gpu,kErhaiTraceGpuDisplayHold,4u,uint32_t(req.ticket),0u);
#endif
        reply.ticket=req.ticket;
    } else if(req.op==kDisplayHoldOpNoteSync) {
        const uint64_t sc=__atomic_add_fetch(&g.displayHoldSync,1ull,__ATOMIC_RELAXED);
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
        ERHAI_TRACE(&erhai_trace_gpu,kErhaiTraceGpuDisplayHold,5u,uint32_t(pid),uint32_t(sc));
#else
        (void)sc;
#endif
        reply.ticket=0;
    } else {
        return kIOReturnBadArgument;
    }
    memcpy(output,&reply,sizeof(reply));
    return kIOReturnSuccess;
}
IOReturn AGXDeviceUserClient::action(OSObject *target,void *,IOExternalMethodArguments *arguments)
{
    AGXDeviceUserClient *connection=OSDynamicCast(AGXDeviceUserClient,target);
    if(!connection || !arguments)return kIOReturnBadArgument;
    return connection->run(arguments->selector,arguments->structureInput,arguments->structureInputSize,
        arguments->structureOutput,arguments->structureOutputSize);
}
IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *,OSObject *target,void *reference)
{
    /* One entry per ABI method; sizes are the exact wire records. */
    static const IOExternalMethodDispatch table[]={
        {&action,0,0,0,sizeof(NativeAdrenoAbiParams)},
        {&action,0,sizeof(NativeAdrenoAbiBoAlloc),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoMap),0,sizeof(NativeAdrenoAbiBoMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoFree),0,0},
        {&action,0,sizeof(NativeAdrenoAbiSubmit),0,sizeof(NativeAdrenoAbiSubmitReply)},
        {&action,0,sizeof(NativeAdrenoAbiWaitFence),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiTimestamp)},
        {&action,0,0,0,sizeof(NativeAdrenoAbiStatus)},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,0},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,sizeof(NativeAdrenoAbiMetadata)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,sizeof(NativeAdrenoAbiQueueReply)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,0},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuMap),0,sizeof(NativeAdrenoAbiBoCpuMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuUnmap),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiDeviceInfo)},
        {&action,0,sizeof(NativeAdrenoAbiBoImport),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiDisplayHold),0,sizeof(NativeAdrenoAbiDisplayHoldReply)}};
    native_adreno_metal_diag.ext_entries=native_adreno_metal_diag.ext_entries+1;
    if(selector<256)native_adreno_metal_diag.sel_bits[selector>>5]|=1u<<(selector&31);
    native_adreno_metal_diag.ext_selector=selector;
    native_adreno_metal_diag.ext_in=arguments?arguments->structureInputSize:0xffff;
    native_adreno_metal_diag.ext_out=arguments?arguments->structureOutputSize:0xffff;
    if(selector<1 || selector>sizeof(table)/sizeof(table[0])) {
        native_adreno_metal_diag.ext_status=uint32_t(kIOReturnUnsupported);
        return kIOReturnUnsupported;
    }
    const IOReturn result=IOUserClient::externalMethod(selector,arguments,const_cast<IOExternalMethodDispatch *>(&table[selector-1]),
        target?target:this,reference);
    native_adreno_metal_diag.ext_status=uint32_t(result);
    return result;
}
/* Progress markers: open types 0x4147xxxx (xxxx nonzero) are not connections. The plugin sends one before and after each step so that a
 * sandbox that admits neither selectors nor mapping, or a crash, still leaves a trace of how far it got. Always kIOReturnUnsupported. */
static IOReturn noteMarker(uint32_t value)
{
    const uint32_t slot=native_adreno_metal_diag.marks_total&15;
    /* Text stream into the rows table, two characters per marker: 0xC000|row starts a row. Not counted as markers. */
    if(value>=0x8000) {
        static unsigned row=48,length;
        if(value>=0xC000) {
            row=value&0x3f;length=0;
            if(row<48)memset(native_adreno_metal_rows[row],0,sizeof(native_adreno_metal_rows[row]));
            native_adreno_metal_rows_seq=native_adreno_metal_rows_seq+1;
        } else if(row<48) {
            const char pair[2]={char((value>>7)&0x7f),char(value&0x7f)};
            for(unsigned i=0;i<2;++i)if(pair[i] && length<sizeof(native_adreno_metal_rows[row])-1)native_adreno_metal_rows[row][length++]=pair[i];
        }
        return kIOReturnUnsupported;
    }
    if(value==NativeAdrenoMarkerDoorbell) {
        /* The mailbox doorbell: the server thread looks at the page now instead of at its next poll. */
#ifdef ADRENO830_MACOS
        __atomic_add_fetch(&gMailboxRings,1u,__ATOMIC_ACQ_REL);
#endif
        if(g.lock) {IOLockLock(g.lock);IOLockWakeup(g.lock,&gMailboxDoorbell,false);IOLockUnlock(g.lock);}
        return kIOReturnUnsupported;
    }
    if(value>=0x7000 && value<0x8000) {
        /* One character per marker into report2 (0x7fff starts a line) or report (0x7ffe): needs no connection, so the plugin's Turnip
         * watchdog can report while Turnip itself holds its connection slot. A line from a process other than the render server goes
         * to that process's own row (the render server rewrites report2 every ten seconds). */
        static uint32_t length;
        static char *line=native_adreno_metal_diag.report2;
        static_assert(sizeof(native_adreno_metal_diag.report)==sizeof(native_adreno_metal_diag.report2),"stream lines");
        if(value==0x7fff || value==0x7ffe) {
            line=value==0x7fff?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
            char who[20]={};
            proc_selfname(who,sizeof who);
            if(value==0x7fff && !callerIsRenderServer()) {
                for(auto &entry:native_adreno_client_text) {
                    if(!entry.name[0]) strlcpy(entry.name,who,sizeof entry.name);
                    if(!strncmp(entry.name,who,sizeof entry.name)) {line=entry.text;break;}
                }
            }
            memset(line,0,sizeof(native_adreno_metal_diag.report2));length=0;
        }
        else if(value<0x7100 && length<sizeof(native_adreno_metal_diag.report2)-1) {line[length++]=char(value&0xff);line[length]=0;}
        return kIOReturnUnsupported;
    }
    native_adreno_metal_diag.marks[slot]=value;
    native_adreno_metal_diag.marks_total=native_adreno_metal_diag.marks_total+1;
    if(value==1) {
        memcpy(native_adreno_metal_diag.starter[2],native_adreno_metal_diag.starter[1],17);
        memcpy(native_adreno_metal_diag.starter[1],native_adreno_metal_diag.starter[0],17);
        proc_selfname(native_adreno_metal_diag.starter[0],17);
    }
    return kIOReturnUnsupported;
}
/* The only bound on connections is concurrency: NativeAdrenoMaxClients at a time (ARCHITECTURE 6.2). */
static IOReturn openGpuClient(IOService *provider,task_t owningTask,void *securityID,uint32_t type,
    OSDictionary *properties,IOUserClient **handler)
{
    if(handler)*handler=nullptr;
    if(!handler || !g.published)return kIOReturnNotReady;
    if((type>>16)==NativeAdrenoPluginOpenType && (type&0xffff))return noteMarker(type&0xffff);
    shiftName(native_adreno_metal_diag.opener);
    AGXDeviceUserClient *connection=new AGXDeviceUserClient;
    if(!connection)return kIOReturnNoMemory;
    if(!connection->initWithTask(owningTask,securityID,type,properties)) {
        connection->release();
        native_adreno_metal_diag.bad=native_adreno_metal_diag.bad+1;
        return kIOReturnNoResources;
    }
    /* IOService::newUserClient attaches and starts what it creates (a client without a provider chain is also a reason for the sandbox to
     * refuse). Then the two sandbox gates IOServiceOpen would apply afterwards are run here for every opener and logged with the
     * process name and open type, so the boot page shows which processes the sandbox lets reach this class and with which type. */
    unsigned attach_state=0;
    if(provider) {
        const bool attached=connection->attach(provider);
        attach_state=attached?1:2;
        if(attached && !connection->start(provider)) {
            connection->detach(provider);
            attach_state=3;
        }
    }
    native_adreno_metal_diag.attach_status=attach_state;
    /* A refused open must leave nothing attached: the provider's child link kept every refused connection object for the rest of the boot
     * (the IOGPU library's type-1 opens, the per-name cap, no free slot, a lost device), and past 1019 children every IOService::attach
     * to the accelerator stalls 15 s, uninterruptibly, before it fails (XNU IOService::attach, kIOServiceBusyMax). */
    auto discard=[&]() {
        if(attach_state==1)connection->detach(provider);
        connection->release();
    };
    const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),connection,type));
    uint32_t resolver=0xfeedfeed;
    if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
        io_filter_policy_t policy=0;
        const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,connection,type,&policy);
        resolver=uint32_t(resolved);
        if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)gIOUCFilterCallbacks->io_filter_release(policy);
    }
    native_adreno_metal_diag.chk_type=type;
    native_adreno_metal_diag.chk_macf=macf;
    native_adreno_metal_diag.chk_res=resolver;
    {
        NativeAdrenoOpenRecord &record=native_adreno_open_log[native_adreno_open_log_count&7];
        proc_selfname(record.name,sizeof(record.name));
        record.type=type;record.macf=macf;record.res=resolver;record.attach=attach_state;record.foreign=type!=NativeAdrenoPluginOpenType;
        native_adreno_open_log_count=native_adreno_open_log_count+1;
    }
    if(type==NativeAdrenoHandoffOpenType) {
        connection->setHandoffOnly();
        *handler=connection;
        return kIOReturnSuccess;
    }
    /* Only the Adreno plugin's open (type NativeAdrenoPluginOpenType) is served. The original IOGPU library opens the accelerator with type 1
     * (and an API value in the upper bits) for an IOGPUDeviceUserClient, which this driver is not; refuse it cleanly. */
    if(type!=NativeAdrenoPluginOpenType) {
        discard();
        native_adreno_metal_diag.foreign_opens=native_adreno_metal_diag.foreign_opens+1;
        native_adreno_metal_diag.foreign_type=type;
        return kIOReturnUnsupported;
    }
    /* The plugin's open types are granted by this driver: the grant is a property of the client object that the kernel's open path
     * (patches/xnu/native-adreno-sandbox-grant.patch) honours in place of the sandbox verdict. The verdict is still taken above and logged.
     * Which processes run the plugin at all is the plugin's allow-list (NativeAdrenoMetal.clients). */
    const bool kernel=owningTask==kernel_task;
    char opener[20]={};
    proc_selfname(opener,sizeof opener);
    const char *why="mount";
    const IOReturn refusal=connection->mount(kernel,why);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: a refused GPU open on the console, with why: the process then has no Metal device (Core Image no Metal context). */
    if(refusal && !kernel)
        if(const uint32_t count=noteEvent(opener,EventOpen,uint32_t(refusal))) {
            char tail[48],line[160];
            eventTail(tail,sizeof tail,refusal,count);
            snprintf(line,sizeof line,"open refused: %s[%d] -> %#x%s: %s",opener,proc_selfpid(),unsigned(refusal),tail,why);
            boot_progress_gpu_event(line);
        }
#endif
    /* The row is looked up again under each hold of g.lock: while it was free, another open may have been given this name's row (an
     * idle row without hangs, NativeAdrenoClientRecordFor). */
    if(refusal) {
        discard();
        native_adreno_metal_diag.busy=native_adreno_metal_diag.busy+1;
        IOLockLock(g.lock);
        NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
        if(record) {record->refused=record->refused+1;record->last_refusal=uint32_t(refusal);}
        IOLockUnlock(g.lock);
        return refusal;
    }
    IOLockLock(g.lock);
    NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
    if(record)record->opens=record->opens+1;
    IOLockUnlock(g.lock);
    native_adreno_metal_diag.opens=native_adreno_metal_diag.opens+1;
    *handler=connection;
    return kIOReturnSuccess;
}
extern "C" IOReturn native_adreno_new_user_client(IOService *provider, task_t owningTask, void *securityID, uint32_t type,
    OSDictionary *properties, IOUserClient **handler)
{
    IOReturn status = openGpuClient(provider, owningTask, securityID, type, properties, handler);
    char name[32] = {};
    proc_selfname(name, sizeof name);
    IOLog("Sm8750Gpu: %s opens the accelerator, type %#x: %#x (pid %d, service %s)\n",
          name, unsigned(type), unsigned(status), proc_selfpid(), provider->getName());
    return status;
}

extern "C" void native_adreno_note_property_read(const char *key)
{
    if(key && !strcmp(key,"MetalPluginName")) {
        proc_selfname(native_adreno_metal_diag.name_reader,17);
        native_adreno_metal_diag.name_reads=native_adreno_metal_diag.name_reads+1;
        char name[20]={};
        proc_selfname(name,sizeof name);
        /* Unlocked: the discovery runs at process start, a lost count is harmless and a row is claimed by its first byte. */
        for(auto &asker:native_adreno_metal_askers) {
            if(!asker.name[0]) {strlcpy(asker.name,name,sizeof asker.name);asker.reads=1;break;}
            if(!strncmp(asker.name,name,sizeof asker.name)) {asker.reads=asker.reads+1;break;}
        }
    }
    shiftName(native_adreno_metal_diag.reader);
    native_adreno_metal_diag.property_reads=native_adreno_metal_diag.property_reads+1;
}
IOReturn NativeAdrenoGpuPublished::newUserClient(task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler)
{
    return native_adreno_new_user_client(this,owningTask,securityID,type,properties,handler);
}

/* ---- Device-level fault plumbing (NativeAdrenoStatus.h) ------------------------------------------------------------------------ */
extern "C" bool native_adreno_note_page_fault(uint64_t far,uint32_t completed,uint32_t issued,bool sampled)
{
    bool attributed=false;
    unsigned slot=NativeAdrenoMaxClients;
    /* The window holding FAR is charged; the jobs in flight when the top half took the fault are only compared with it and counted
     * (M14 P0, ARCHITECTURE 4.12.3). */
    const unsigned at=NativeAdrenoFaultNote(g.published?g.windows:nullptr,g.published?g.submit:nullptr,far,completed,issued,sampled,
        native_adreno_fault_attribution);
    if(at<NativeAdrenoMaxClients) {
        IOLockLock(g.lock);
        if(slotBox(at)) {attributed=true;slot=at;}
        IOLockUnlock(g.lock);
    }
    if(attributed) {
        native_adreno_fault_stats[0]=native_adreno_fault_stats[0]+1;native_adreno_fault_stats[6]=slot;
        adreno830_status_add32(&adreno830_status.faults,1);
    } else {
        native_adreno_fault_stats[1]=native_adreno_fault_stats[1]+1;native_adreno_fault_stats[5]=uint32_t(far);
    }
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the fault's address and whose window it is in, the first fault and then every decade (one key for every fault). */
    if(const uint32_t count=noteEvent("",EventFault,0)) {
        char name[20]="nobody";
        if(attributed) {
            IOLockLock(g.lock);
            if(const CoreBox *box=slotBox(slot))strlcpy(name,box->name,sizeof name);
            IOLockUnlock(g.lock);
        }
        /* The jobs in flight against the window, so far (NativeAdrenoFaultNote's verdicts): alike / apart / undecided / polled. */
        char line[160];
        snprintf(line,sizeof line,"page fault at %#llx: %s%s (slot %u), %u fault%s so far; in flight alike %u apart %u undecided %u polled %u",
            (unsigned long long)far,attributed?name:"no client's window",attributed?"'s window":"",at,count,count==1?"":"s",
            native_adreno_fault_attribution[NativeAdrenoFaultAlike],native_adreno_fault_attribution[NativeAdrenoFaultApart],
            native_adreno_fault_attribution[NativeAdrenoFaultUndecided],native_adreno_fault_attribution[NativeAdrenoFaultPolled]);
        boot_progress_gpu_event(line);
        /* An address outside every live window: is it a live mapping's address with its high word off by a multiple of 4 GiB (a word
         * lost or wrong in a command stream or descriptor), and whose? One line per hit. */
        if(!attributed && g.published && g.vm)
            for(int k=-3;k<=3;++k) {
                if(!k || (k<0 && far<uint64_t(-k)*NativeAdrenoVa4G))continue;
                const uint64_t probe=k<0?far-uint64_t(-k)*NativeAdrenoVa4G:far+uint64_t(k)*NativeAdrenoVa4G;
                const unsigned owner=NativeAdrenoClientSlotAt(g.windows,probe);
                if(owner>=NativeAdrenoMaxClients || !g.vm->handleAt(probe))continue;
                char who[20]="no connection";
                IOLockLock(g.lock);
                if(const CoreBox *box=slotBox(owner))strlcpy(who,box->name,sizeof who);
                IOLockUnlock(g.lock);
                snprintf(line,sizeof line,"page fault at %#llx: %+d x 4 GiB = %#llx is mapped in slot %u (%s)",(unsigned long long)far,k,
                    (unsigned long long)probe,owner,who);
                boot_progress_gpu_event(line);
            }
    }
#endif
    return attributed;
}
/* Every connection and orphan, under g.lock. */
template<class F> static void forEachBox(F f)
{
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(CoreBox *box=slotBox(s))f(s,box);
    if(g.kernel_client && g.kernel_client->box())f(NativeAdrenoMaxClients,g.kernel_client->box());
    if(g.kernel_orphan)f(NativeAdrenoMaxClients,g.kernel_orphan);
}
extern "C" void native_adreno_device_lost(uint32_t reason)
{
    if(!reason)reason=A830ReasonHang;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&g.gate.lost,&expected,reason,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;   /* already lost */
    if(A830Fence *fence=A830Fence::instance())fence->markLost();
    syncFencePageState();
    native_adreno_fault_stats[2]=native_adreno_fault_stats[2]+1;native_adreno_fault_stats[7]=reason;
    adreno830_status_add32(&adreno830_status.faults,1);
#ifdef ADRENO830_MACOS
    {
        /* UniXNU-piano: once a boot (the exchange above). */
        char line[160];
        snprintf(line,sizeof line,"DEVICE LOST (reason %u): the GPU is given up for this boot; every call answers %#x and every GPU open is "
            "refused (WindowServer then has no Metal device)",unsigned(reason),unsigned(NativeAdrenoReturnNotResponding));
        boot_progress_gpu_event(line);
    }
#endif
    if(!g.published)return;
    IOLockLock(g.lock);
    forEachBox([](unsigned,CoreBox *box) {
        box->status.loseContext();
        g.submit->cancelContext(box->core.context());
    });
    bumpFencePageEpoch();
    syncFencePageState();
    /* Opens waiting for a recovery give up now. */
    IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
    if(g.display_hold_lock) {
        IOLockLock(g.display_hold_lock);
        IOLockWakeup(g.display_hold_lock,&g.displayHoldWait,false);
        IOLockUnlock(g.display_hold_lock);
    }
}
static void beginRecoveryGate()
{
    __atomic_store_n(&g.gate.recovering,1u,__ATOMIC_RELEASE);
    syncFencePageState();
    if(A830Fence *fence=A830Fence::instance())fence->wakeAll();
    native_adreno_fault_stats[3]=native_adreno_fault_stats[3]+1;
}
/* The hang count of a recovery's culprit (native_adreno_hang_culprits and its client log row), under g.lock: [0] a client connection,
 * [1] the kernel client, [2] nothing in flight, [3] the culprit's range, [4] the driver's own fault. Counted only. */
static void chargeCulpritLocked(bool charge_culprit,uint32_t culprit,CoreBox *box)
{
    if(!charge_culprit)native_adreno_hang_culprits[4]=native_adreno_hang_culprits[4]+1;
    else if(culprit>=NativeAdrenoMaxClients)native_adreno_hang_culprits[2]=native_adreno_hang_culprits[2]+1;
    else {
        native_adreno_hang_culprits[3]=culprit;
        if(box) {
            native_adreno_hang_culprits[0]=native_adreno_hang_culprits[0]+1;
            if(NativeAdrenoClientRecord *record=clientRecord(box->name))record->hangs=record->hangs+1;
        } else native_adreno_hang_culprits[1]=native_adreno_hang_culprits[1]+1;
    }
}
extern "C" void native_adreno_recovery_begin(bool charge_culprit)
{
    beginRecoveryGate();
    if(!g.published)return;
    /* Halt first, under the ring lock: from here no submission reaches the ring, and the snapshot of the ranges with work in flight is
     * exact. Those connections lose their jobs: faults += 1 (Turnip sees the device lost for that process only), whatever the cause. */
    NativeAdrenoRangeMask ranges=0;
    uint32_t oldest=UINT32_MAX;
    g.submit->halt(&ranges,&oldest);
    IOLockLock(g.lock);
    /* The culprit (counted only, for the client log), for a cause a client's job can produce: the range whose job the CP stood in.
     * The consequence is the connection's alone: its context is lost (below), as Linux msm faults the submitqueue. */
    chargeCulpritLocked(charge_culprit,oldest,oldest<NativeAdrenoMaxClients?slotBox(oldest):nullptr);
    bool any=false;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)
        if(ranges&NativeAdrenoRangeBit(s))if(CoreBox *box=slotBox(s)) {box->status.loseContext();any=true;}
    if((ranges&1u) && !slotBox(0)) {
        /* range 0 without a user connection is the kernel client's */
        if(g.kernel_client && g.kernel_client->box()) {g.kernel_client->box()->status.loseContext();any=true;}
        else if(g.kernel_orphan) {g.kernel_orphan->status.loseContext();any=true;}
    }
    if(any)bumpFencePageEpoch();
#ifdef ADRENO830_MACOS
    /* Who the recovery charges and whose jobs fail; a recovery takes a hang detection (>= 500 ms) first, so no rate limit. */
    char line[160];
    {
        const CoreBox *culprit=oldest<NativeAdrenoMaxClients?slotBox(oldest):nullptr;
        int at=snprintf(line,sizeof line,"recovery: %s",!charge_culprit?"the driver's own fault, nobody charged":
            oldest>=NativeAdrenoMaxClients?"nothing in flight":culprit?"culprit":"in the kernel's job");
        if(charge_culprit && culprit && at>0 && size_t(at)<sizeof line)
            at+=snprintf(line+at,sizeof line-size_t(at)," slot %u %s",oldest,culprit->name);
        if(at>0 && size_t(at)<sizeof line)at+=snprintf(line+at,sizeof line-size_t(at),"; jobs in flight fail:");
        for(unsigned s=0;s<NativeAdrenoMaxClients && at>0 && size_t(at)<sizeof line;++s)
            if(ranges&NativeAdrenoRangeBit(s))
                if(const CoreBox *box=slotBox(s))at+=snprintf(line+at,sizeof line-size_t(at)," %u:%s",s,box->name);
    }
#endif
    IOLockUnlock(g.lock);
    if(any)adreno830_status_add32(&adreno830_status.faults,1);
#ifdef ADRENO830_MACOS
    boot_progress_gpu_event(line);
#endif
}
extern "C" void native_adreno_recovery_begin_replay(void)
{
    beginRecoveryGate();
    if(!g.published)return;
    /* Halt first, under the ring lock: from here no submission reaches the ring. Nobody is faulted yet: the plan, once the GPU
     * stopped, knows the job the CP stood in. */
    NativeAdrenoRangeMask ranges=0;
    uint32_t oldest=UINT32_MAX;
    g.submit->halt(&ranges,&oldest);
    __atomic_store_n(&g.replaying,1u,__ATOMIC_RELEASE);
}
extern "C" uint32_t native_adreno_recovery_plan(bool charge_culprit,uint32_t *restart)
{
    if(!g.published || !__atomic_load_n(&g.replaying,__ATOMIC_ACQUIRE))return 0;
    charge_culprit=charge_culprit && !lost();   /* a revive has no new fault to charge */
    NativeAdrenoSubmitPlan plan{};
    if(g.submit->plan(charge_culprit,&plan)!=kIOReturnSuccess)return A830RecoveryPlanUnavailable;
    if(restart)*restart=plan.restart;
    IOLockLock(g.lock);
    CoreBox *culprit=nullptr;
    if(plan.culprit_fence)forEachBox([&](unsigned,CoreBox *box) {
        if(box->core.context()==plan.culprit_context)culprit=box;
    });
    chargeCulpritLocked(charge_culprit,plan.culprit_fence?plan.culprit_range:UINT32_MAX,culprit);
    /* Fences that cannot be reconstructed lose the device (loseLocked); a revive discards old jobs whose owners that loss invalidated. */
    const bool unavailable=plan.mode==NativeAdrenoSubmitPlanFailAll && !lost();
    const bool attributed=culprit && !unavailable;
#ifdef ADRENO830_MACOS
    /* The skipped job's owner and the jobs replayed; every connection keeps its context. */
    char line[240];
    {
        const CoreBox *culprit=plan.culprit_fence && plan.culprit_range<NativeAdrenoMaxClients?slotBox(plan.culprit_range):nullptr;
        int at=snprintf(line,sizeof line,"recovery: %s",!charge_culprit?"the driver's own fault, nobody charged":
            !plan.culprit_fence?"nothing in flight":culprit?"culprit":"in the kernel's job");
        if(plan.culprit_fence && at>0 && size_t(at)<sizeof line)
            at+=snprintf(line+at,sizeof line-size_t(at)," slot %u %s fence %u",plan.culprit_range,culprit?culprit->name:"(kernel)",
                plan.culprit_fence);
        if(plan.mode==NativeAdrenoSubmitPlanFailAll) {
            static const char *const why[]={"","the submit object is poisoned","a fence in flight is not a client's job",
                                            "the jobs do not fit the ring again","no replay store"};
            if(at>0 && size_t(at)<sizeof line)
                at+=snprintf(line+at,sizeof line-size_t(at),"; no replay (%s): jobs in flight fail:",why[plan.fallback<5?plan.fallback:0]);
            for(unsigned s=0;s<NativeAdrenoMaxClients && at>0 && size_t(at)<sizeof line;++s)
                if(plan.fault_ranges&NativeAdrenoRangeBit(s))
                    if(const CoreBox *box=slotBox(s))at+=snprintf(line+at,sizeof line-size_t(at)," %u:%s",s,box->name);
        } else {
            if(at>0 && size_t(at)<sizeof line)
                at+=snprintf(line+at,sizeof line-size_t(at),"; skipped %u; jobs in flight replayed: %u (fences %u-%u):",plan.failed,
                    plan.replay_jobs,plan.first_replay,plan.last_replay);
            for(unsigned s=0;s<NativeAdrenoMaxClients && at>0 && size_t(at)<sizeof line;++s)
                if(plan.replay_ranges&NativeAdrenoRangeBit(s)) {
                    const CoreBox *box=slotBox(s);
                    at+=snprintf(line+at,sizeof line-size_t(at)," %u:%s x%u",s,box?box->name:s?"(closed)":"(kernel)",
                        unsigned(plan.replay_count[s]));
                }
        }
    }
#endif
    IOLockUnlock(g.lock);
    if(unavailable)return A830RecoveryPlanUnavailable;
    if(attributed)adreno830_status_add32(&adreno830_status.faults,1);
#ifdef ADRENO830_MACOS
    boot_progress_gpu_event(line);
#endif
    return plan.failed;
}
extern "C" IOReturn native_adreno_recovery_replay(uint32_t *replayed)
{
    if(replayed)*replayed=0;
    if(!g.published || !__atomic_load_n(&g.replaying,__ATOMIC_ACQUIRE))return kIOReturnSuccess;
    const uint64_t began=nowUs();
    uint32_t count=0;
    const IOReturn status=g.submit->replay(&count);
    if(replayed)*replayed=count;
    /* The fence watchdog learns of the replayed work (a replayed job that hangs again is a hang like any other). */
    if(status==kIOReturnSuccess && count)if(A830Fence *fence=A830Fence::instance())fence->submitted(g.ring->lastSubmitted());
#ifdef ADRENO830_MACOS
    char line[160];
    const NativeAdrenoSubmitStats stats=g.submit->stats();
    snprintf(line,sizeof line,"recovery replay: %u job%s resubmitted in %llu us (%#x); so far replayed %u, culprit jobs skipped %u, "
        "no-replay plans %u",count,count==1?"":"s",(unsigned long long)(nowUs()-began),unsigned(status),stats.replayed,stats.skipped,
        stats.fallbacks);
    boot_progress_gpu_event(line);
#endif
    return status;
}
#ifdef ADRENO830_MACOS
extern "C" unsigned native_adreno_fault_hold(int pid,char *name)
{
    if(name)name[0]=0;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock || pid<=0)return 0;
    NativeAdrenoRangeMask ranges=0;
    unsigned connections=0;
    IOLockLock(g.lock);
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)
        if(g.slots[s].connection)if(CoreBox *box=slotBox(s))if(box->pid==pid) {
            ranges|=NativeAdrenoRangeBit(s);++connections;
            if(name)strlcpy(name,box->name,20);
        }
    IOLockUnlock(g.lock);
    if(!connections || g.submit->armHold(ranges)!=kIOReturnSuccess)return 0;
    return connections;
}
#endif
extern "C" void native_adreno_recovery_end(bool recovered,uint8_t cause)
{
    __atomic_store_n(&g.replaying,0u,__ATOMIC_RELEASE);
    if(!g.published) {
        if(!recovered)native_adreno_device_lost(A830Recovery::reasonOf(cause));
        else if(__atomic_exchange_n(&g.gate.lost,0u,__ATOMIC_ACQ_REL)) {
            if(A830Fence *fence=A830Fence::instance())fence->clearLost();
        }
        __atomic_store_n(&g.gate.recovering,0u,__ATOMIC_RELEASE);
        syncFencePageState();
        return;
    }
    if(!recovered) {
        native_adreno_device_lost(A830Recovery::reasonOf(cause));
        IOLockLock(g.lock);
        __atomic_store_n(&g.gate.recovering,0u,__ATOMIC_RELEASE);
        syncFencePageState();
        IOLockWakeup(g.lock,&g.gate.recovering,false);
        IOLockUnlock(g.lock);
        return;
    }
    native_adreno_fault_stats[4]=native_adreno_fault_stats[4]+1;
#ifdef ADRENO830_MACOS
    {
        char line[160];
        snprintf(line,sizeof line,"recovery done (%u of %u begun so far): the GPU restarted",
            native_adreno_fault_stats[4],native_adreno_fault_stats[3]);
        boot_progress_gpu_event(line);
    }
#endif
    IOLockLock(g.lock);
    forEachBox([](unsigned,CoreBox *box) {box->status.noteSuspend();});
    g.submit->resume();
    (void)g.gate.reopen([] {
        if(A830Fence *fence=A830Fence::instance())fence->clearLost();
    },reapOrphans);
    syncFencePageState();
    IOLockWakeup(g.lock,&g.gate.recovering,false);
    IOLockUnlock(g.lock);
}
extern "C" void native_adreno_retire_completed(void)
{
    if(g.published && g.submit)(void)g.submit->retireCompleted();
}
/* Once a second (Adreno830Start's memory row on the DCVS thread). First the orphans: a closed connection whose jobs had not completed
 * within its 2 s teardown (or whose objects refused) is released as soon as that is possible, not only when a later open finds every
 * slot taken; only while the GPU is awake (the unmaps touch the SMMU), never during a recovery (its end reaps) or after a loss. Then
 * the figures of the MEM row: the client holding the most GPU memory (own BOs and imports) with its process name, every client's own
 * BOs outside the BO pool, and how many connections and orphans there are. Reads the cores' byte counters without their locks. */
extern "C" unsigned native_adreno_client_tick(Adreno830StatusClients *out)
{
    if(!out || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock)return 0;
    *out={};
    IOLockLock(g.lock);
    const bool orphans=anyOrphan();
    IOLockUnlock(g.lock);
    if(orphans && !recovering() && !lost()) {
        A830PowerState *power=adreno830_power_state();
        if(!power || power->accessBegin(false)) {
            IOLockLock(g.lock);
            if(!recovering())reapOrphans();
            IOLockUnlock(g.lock);
            if(power)power->accessEnd(false);
        }
    }
    auto mib=[](uint64_t bytes) {const uint64_t m=(bytes+(1u<<20)-1)>>20;return uint32_t(m<UINT32_MAX?m:UINT32_MAX);};
    uint64_t top=0,top_imported=0,fallback=0;
    IOLockLock(g.lock);
    auto visit=[&](CoreBox *box,bool orphan) {
        if(orphan)++out->orphans;else ++out->clients;
        uint64_t pool=0,other=0,imported=0;
        box->core.usage(&pool,&other,&imported);
        fallback+=other;
        if(pool+other+imported>top) {
            top=pool+other+imported;top_imported=imported;out->top_orphan=orphan?1:0;
            strlcpy(out->top,box->name,sizeof out->top);
        }
    };
    uint32_t classes[Adreno830CallClasses];
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s) {
        if(AGXDeviceUserClient *connection=g.slots[s].connection) {
            CoreBox *box=connection->box();
            if(!box)continue;
            visit(box,false);
            /* This second's busiest connection, and who has been quiet for how long (the slot refusal's table). */
            const uint32_t calls=connection->takeCalls(classes);
            box->quiet_s=calls?0:box->quiet_s+1;
            if(calls>out->second_top_calls) {
                out->second_top_calls=calls;
                memcpy(out->second_classes,classes,sizeof classes);
                strlcpy(out->second_top,box->name,sizeof out->second_top);
            }
        } else if(g.slots[s].orphan) {
            visit(g.slots[s].orphan,true);
            g.slots[s].orphan->quiet_s=g.slots[s].orphan->quiet_s+1;
        }
    }
    if(g.kernel_client && g.kernel_client->box())visit(g.kernel_client->box(),false);
    if(g.kernel_orphan)visit(g.kernel_orphan,true);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the live GPU connections (slot, process, MiB of own BOs and imports) on the console when the set changed, at most
     * every 10 s (this runs once a second): how many Metal clients a session has and who holds the GPU memory. */
    struct ClientEntry {uint32_t slot,mib;char name[15];NativeAdrenoMapUsage map;NativeAdrenoSizeUsage sizes;};
    /* Static, not on the stack (UniXNU-piano, GPU-SLOTS): 64 entries are ~9.5 KiB, most of a kernel stack. The DCVS thread is this
     * function's only caller (once a second), so one array serves it. */
    static ClientEntry entries[NativeAdrenoMaxClients];
    unsigned listed=0;
    uint32_t signature=2166136261u;
    for(unsigned s=0;erhai_gpu_diagnostics && s<NativeAdrenoMaxClients;++s) {
        AGXDeviceUserClient *connection=g.slots[s].connection;
        CoreBox *box=connection?connection->box():nullptr;
        if(!box)continue;
        uint64_t pool=0,other=0,imported=0;
        box->core.usage(&pool,&other,&imported);
        ClientEntry &e=entries[listed++];
        e.slot=s;e.mib=mib(pool+other+imported);
        strlcpy(e.name,box->name,sizeof e.name);
        box->core.mapUsage(&e.map);
        box->core.sizeUsage(&e.sizes);
        signature=(signature^s)*16777619u;
        for(const char *c=box->name;*c && c<box->name+sizeof box->name;++c)signature=(signature^uint8_t(*c))*16777619u;
    }
#endif
    IOLockUnlock(g.lock);
#ifdef ADRENO830_MACOS
    {
        static uint32_t ticks,printedAt,printedSignature;
        ++ticks;
        if(erhai_gpu_diagnostics && signature!=printedSignature && (!printedAt || ticks-printedAt>=10)) {
            printedAt=ticks;printedSignature=signature;
            char line[150];   /* the board's ring keeps 159 characters with its "gpu " */
            int at=snprintf(line,sizeof line,"clients %u (peak %u, refused for want of a slot %u):",listed,native_adreno_slot_pressure[0],
                native_adreno_slot_pressure[1]);
            for(unsigned i=0;i<listed && at>0;++i) {
                char entry[40];
                const int length=snprintf(entry,sizeof entry," %u:%s %uM",entries[i].slot,entries[i].name,entries[i].mib);
                if(length<=0)break;
                if(size_t(at)+size_t(length)>=sizeof line-1) {
                    boot_progress_gpu_event(line);
                    at=snprintf(line,sizeof line,"clients (more):");
                }
                if(at>0 && size_t(at)+size_t(length)<sizeof line) {memcpy(line+at,entry,size_t(length)+1);at+=length;}
            }
            boot_progress_gpu_event(line);
        }
        /* 2026-11-12: the address space (NativeAdrenoMapLines.h): the VM's records and ranges, the pool and what is outside it, then
         * every connection's mappings against its window. Every 30 s while it changes, and at the tick after a refused BoMap. */
        static uint32_t vaAt;

        const bool due=__atomic_exchange_n(&native_adreno_va_due,0u,__ATOMIC_ACQ_REL)!=0;
        if(g.vm && listed && (due || (!vaAt || ticks-vaAt>=30))) {
            vaAt=ticks;
            uint32_t pool_mib=0,used_mib=0;
            NativeAdrenoMemory::usage(&pool_mib,&used_mib,nullptr);
            char totals[NativeAdrenoMapLineBytes];
            NativeAdrenoVaTotalsLine(totals,sizeof totals,g.vm->objectCount(),NativeAdrenoVmMaxObjects,g.vm->spanCount(),
                g.vm->spanCapacity(),g.vm->mappedBytes()>>20,used_mib,pool_mib,mib(fallback));
            boot_progress_gpu_event(totals);
            const NativeAdrenoBackingTotals bt=NativeAdrenoMemory::backingTotals();
            snprintf(totals,sizeof totals,"bo memory: pool=%u/%uM owned-unmapped=%llu owned-mapped=%llu imports=%llu",used_mib,pool_mib,
                (unsigned long long)bt.unmapped,(unsigned long long)bt.mapped,(unsigned long long)bt.imports);
            boot_progress_gpu_event(totals);
            snprintf(totals,sizeof totals,"bo lifetime: kva-current=%llu kva-peak=%llu allocs=%llu frees=%llu range-hole=unavailable",
                (unsigned long long)(NativeAdrenoMemory::poolBytes()+bt.mapped),
                (unsigned long long)(NativeAdrenoMemory::poolBytes()+bt.mapped_peak),
                (unsigned long long)bt.allocs,(unsigned long long)bt.frees);
            boot_progress_gpu_event(totals);
            /* GPU-PAGED P0b (NativeAdrenoPoolBypass.h): BoAllocs by path, wiring, map times, TLB invalidations, while they move */
            if(NativeAdrenoPoolBypassSummary(totals,sizeof totals)>0)boot_progress_gpu_event(totals);
            char vaLine[NativeAdrenoMapLineBytes];
            int at=snprintf(vaLine,sizeof vaLine,"va/map:");
            for(unsigned i=0;i<listed && at>0;++i) {
                char entry[64];
                const int length=NativeAdrenoVaClientEntry(entry,sizeof entry,entries[i].slot,entries[i].name,entries[i].map);
                if(length<=0)break;
                if(size_t(at)+size_t(length)>=sizeof vaLine-1) {
                    boot_progress_gpu_event(vaLine);
                    at=snprintf(vaLine,sizeof vaLine,"va/map (more):");
                }
                if(at>0 && size_t(at)+size_t(length)<sizeof vaLine) {memcpy(vaLine+at,entry,size_t(length)+1);at+=length;}
            }
            boot_progress_gpu_event(vaLine);
            /* 2026-11-12 (desk-dev): what a client of 128 MiB or more holds, by size (NativeAdrenoVaSizesLine). */
            for(unsigned i=0;i<listed;++i) {
                if(entries[i].mib<128)continue;
                char sizes[NativeAdrenoMapLineBytes];
                if(NativeAdrenoVaSizesLine(sizes,sizeof sizes,entries[i].slot,entries[i].name,entries[i].sizes)>0)
                    boot_progress_gpu_event(sizes);
            }
        }
        /* UniXNU-piano (2026-11-23, GPU-PAGED P1, private P1-GATE.md): the paged VM's tick: the tables unmaps left empty are trimmed (one
         * TLBIASID + TLBSYNC, then the pages go back), the audit every sm8750-gpu-pt-audit seconds, and the `gpu pt:` lines with the va/map
         * cadence (every 30 s while they move, at once after a refused BoMap or a failed audit). */
        if(g.vm && g.vm->paged()) {
            (void)g.vm->trimTables();
            static uint32_t auditAt,ptAt;
            static uint64_t ptSignature;
            bool failed=false;
            const uint32_t every=__atomic_load_n(&native_adreno_gpu_pt_audit_s,__ATOMIC_RELAXED);
            if(every && ticks-auditAt>=every) {auditAt=ticks;failed=g.vm->auditTables()!=kIOReturnSuccess;}
            NativeAdrenoVmPagedStats ps;
            g.vm->pagedStats(&ps);
            const uint64_t signature=NativeAdrenoPagedSignature(ps);
            /* erhai: the periodic lines only with sm8750-gpu-diagnostics; a refused BoMap or a failed audit prints them anyway. */
            if(due || failed || (erhai_gpu_diagnostics && signature!=ptSignature && (!ptAt || ticks-ptAt>=30))) {
                ptAt=ticks;ptSignature=signature;
                for(unsigned row=1;row<=3;++row) {
                    char line[NativeAdrenoMapLineBytes];
                    if(row==3 && !failed && !ps.audits)break;
                    if(NativeAdrenoPagedLine(row,ps,line,sizeof line)>0)boot_progress_gpu_event(line);
                }
            }
        }
    }
#endif
    static uint32_t callsSeen;
    const uint32_t calls=native_adreno_metal_diag.calls;
    out->second_calls=calls-callsSeen;callsSeen=calls;
    out->top_mib=mib(top);out->top_import_mib=mib(top_imported);out->fallback_mib=mib(fallback);
    /* Slot pressure and the fault attribution since the boot, for the ramoops meter line (M14 P0): plain counter reads. */
    out->peak_clients=native_adreno_slot_pressure[0];out->slot_refusals=native_adreno_slot_pressure[1];
    uint32_t overflows=0;
    for(unsigned s=0;s<NativeAdrenoSubmitRanges;++s)overflows+=native_adreno_window_overflow[s][0];
    out->window_overflows=overflows;
    out->reserve_objects=native_adreno_vm_reserve_refused[0];out->reserve_spans=native_adreno_vm_reserve_refused[1];
    out->faults_alike=native_adreno_fault_attribution[NativeAdrenoFaultAlike];
    out->faults_apart=native_adreno_fault_attribution[NativeAdrenoFaultApart];
    out->faults_undecided=native_adreno_fault_attribution[NativeAdrenoFaultUndecided];
    out->faults_polled=native_adreno_fault_attribution[NativeAdrenoFaultPolled];
    /* The calls since the last tick (ARCHITECTURE 8.8): the status block folds them into the meter line's window. Without the meter nothing
     * is taken and the line has no call figures. */
    static uint64_t seen[NativeAdrenoVmKinds][2];
    if(NativeAdrenoKoptOn(NativeAdrenoKoptMeter))NativeAdrenoMeterTake(&out->calls,seen);
    return 1;
}

/* ---- Publication ------------------------------------------------------------------------------------------------------------- */
/* Publishes the service once. Everything passed in must outlive the system (the orchestrator keeps them in statics) and the VM, submit
 * object and ring must already be attached to the live GPU context. */
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,
    const NativeAdrenoRingClock *clock,const NativeAdrenoTimer *timer,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits)
{
    if(g.published || !vm || !submit || !ring || !clock || !clock->now_us || input_bits<31 || input_bits>48 || output_bits<32 ||
        output_bits>48)return kIOReturnBadArgument;
    /* The client windows of ARCHITECTURE 6.2 follow the aperture the DeviceInfo publishes: 16 GiB (va_start + va_size above 4 GiB), 4 GiB
     * (above 2 GiB) or the 2 GiB fallback (pagani-gpu-va=2). The table must fit the input range. */
    const NativeAdrenoClientWindow *windows=NativeAdrenoClientWindowsFor(info?info->va_start+info->va_size:0);
    if(NativeAdrenoClientWindowsEnd(windows)>(UINT64_C(1)<<input_bits))return kIOReturnBadArgument;
    if(!g.lock)g.lock=IOLockAlloc();
    if(!g.ring_lock)g.ring_lock=IOLockAlloc();
    if(!g.memory_lock)g.memory_lock=IOLockAlloc();
    if(!g.display_hold_lock)g.display_hold_lock=IOLockAlloc();
    if(!g.lock || !g.ring_lock || !g.memory_lock || !g.display_hold_lock)return kIOReturnNoMemory;
#ifdef ADRENO830_MACOS
    if(!gEventLock)gEventLock=IOLockAlloc();   /* UniXNU-piano: the event lines' table; without it they are only not written */
#endif
    const NativeAdrenoSubmitLocks locks={nullptr,lockHook,unlockHook};
    const IOReturn attached=submit->attachLocks(&locks);
    if(attached)return attached;
    /* UniXNU-piano (2026-11-22): the recovery's replay store (every job slot's packets), from the heap: in the kext's static data it found
     * no gap in the kext collection. Without it the recoveries fail every job in flight, as before (the plan line says so). */
    static uint32_t *replayStore;
    if(!replayStore)replayStore=static_cast<uint32_t *>(IOMallocData(NativeAdrenoSubmitReplayStoreWords*sizeof(uint32_t)));
    if(replayStore && submit->attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords)!=kIOReturnSuccess)replayStore=nullptr;
    submit->attachClock(submitClockUs,nullptr);
    /* An unmap waits only for the buffer's own last use (NativeAdrenoVm::noteUse): the VM reads the CP's completed fence. */
    if(ring->memptrs())vm->setFenceSource(ring->memptrs()+1);
    if(!gFencePageDesc) {
        gFencePageDesc=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,4096,4096);
        if(gFencePageDesc) {
            if(void *bytes=gFencePageDesc->getBytesNoCopy()) {
                memset(bytes,0,4096);
                gFencePage=static_cast<volatile NativeAdrenoAbiFencePage *>(bytes);
            }
        }
    }
    if(gFencePage) {
        if(A830Fence *fence=A830Fence::instance()) {
            fence->setFencePage(gFencePage,&g.gate.lost,&g.gate.recovering);
        } else {
            const uint32_t initial=ring->memptrs()?__atomic_load_n(&ring->memptrs()[1],__ATOMIC_ACQUIRE):0u;
            const uint32_t flags=(g.gate.deviceLost()?NativeAdrenoFenceFlagLost:0u)|
                                 NativeAdrenoFenceFlagPolling|
                                 (g.gate.closed()?NativeAdrenoFenceFlagRecovering:0u);
            __atomic_store_n(&gFencePage->version,NativeAdrenoFencePageVersion,__ATOMIC_RELAXED);
            __atomic_store_n(&gFencePage->retired,initial,__ATOMIC_RELAXED);
            __atomic_store_n(&gFencePage->flags,flags,__ATOMIC_RELAXED);
            __atomic_store_n(&gFencePage->epoch,1u,__ATOMIC_RELAXED);
            __atomic_store_n(&gFencePage->reserved,0u,__ATOMIC_RELAXED);
            __atomic_store_n(&gFencePage->magic,NativeAdrenoFencePageMagic,__ATOMIC_RELEASE);
        }
    }
    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;
    if(!service || !service->init() || !service->attach(IOService::getPlatform())) {
        if(service)service->release();
        submit->attachLocks(nullptr);
        return kIOReturnNoMemory;
    }
    g.vm=vm;g.submit=submit;g.ring=ring;g.clock=*clock;g.timer=timer;g.info=info;g.windows=windows;
    g.input_bits=input_bits;g.output_bits=output_bits;g.service=service;
    /* The VM's phase and kind counters count from here on (pagani-gpu-kopt bit 5): the clients' mappings, which is what they are for. */
    native_adreno_vm_now_us=NativeAdrenoKoptOn(NativeAdrenoKoptVmClock)?nowUs:nullptr;
    native_adreno_p0b_now_us=nowUs;   /* UniXNU-piano: GPU-PAGED P0b's figures (NativeAdrenoPoolBypass.h) are timed from here on */
    __atomic_store_n(&g.published,true,__ATOMIC_RELEASE);
    service->setName("NativeAdrenoGpu");
    service->setProperty("NativeAdrenoCoherentImports",(unsigned long long)native_adreno_coherent_imports(),32);
    service->setProperty(NativeAdrenoImportCleanKey,1ULL,32);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (2026-11-22, GPU-SLOTS): the client table in force, for a read-only check (ioreg): the windows it can hand out, the
     * aperture's end in MiB and the per-connection window of an ordinary slot (the first small one) in MiB. */
    service->setProperty("NativeAdrenoClientSlots",(unsigned long long)NativeAdrenoClientWindowCount(windows),32);
    service->setProperty("NativeAdrenoClientVaEndMiB",(unsigned long long)(NativeAdrenoClientWindowsEnd(windows)>>20),32);
    service->setProperty("NativeAdrenoClientWindowMiB",(unsigned long long)(windows[NativeAdrenoLargeSlots+1].bytes>>20),32);
    /* gpu/slots2: an ordinary slot's per-object limit in MiB (Query's max_bo_bytes: its window's, at most NativeAdrenoMemoryMaxBytes) and
     * the GPU input size the clients get (Query's input_bits). */
    {
        const uint64_t window=windows[NativeAdrenoLargeSlots+1].bytes;
        const uint64_t object=window<NativeAdrenoMemoryMaxBytes?window:uint64_t(NativeAdrenoMemoryMaxBytes);
        service->setProperty("NativeAdrenoClientObjectMiB",(unsigned long long)(object>>20),32);
        service->setProperty("NativeAdrenoClientInputBits",(unsigned long long)input_bits,32);
        /* one console line ("Sm8750Gpu: gpu windows: ...") whatever the trace: the table the boot runs with */
        char line[200];
        snprintf(line,sizeof line,"windows: %u slots up to %llu MiB (input %u bits), ordinary window %llu MiB, per-object limit %llu MiB, "
            "WindowServer %llu MiB",NativeAdrenoClientWindowCount(windows),(unsigned long long)(NativeAdrenoClientWindowsEnd(windows)>>20),
            unsigned(input_bits),(unsigned long long)(window>>20),(unsigned long long)(object>>20),(unsigned long long)(windows[0].bytes>>20));
        boot_progress_gpu_event(line);
    }
    /* UniXNU-piano (2026-11-24, BR1): the PCI-style identity Chrome's ANGLE and Dawn read from the accelerator's provider
     * (NativeAdrenoPciIdentity.h); before registerService, so the AGXAccelerator never exists without it. */
    {
        const NativeAdrenoPciBytes vendor=NativeAdrenoPciLe32(NativeAdrenoPciVendorQualcomm);
        if(OSData *data=OSData::withBytes(vendor.b,sizeof vendor.b)) {
            service->setProperty(NativeAdrenoPciVendorKey,data);
            data->release();
        }
        const uint32_t device_id=info?NativeAdrenoPciDeviceId(info->chip_id):0;
        const NativeAdrenoPciBytes device=NativeAdrenoPciLe32(device_id);
        if(OSData *data=device_id?OSData::withBytes(device.b,sizeof device.b):nullptr) {
            service->setProperty(NativeAdrenoPciDeviceKey,data);
            data->release();
        }
    }
#endif
    service->registerService();
    return kIOReturnSuccess;
}
extern "C" void native_adreno_publish_status(const Adreno830Status *status)
{
    IOService *service=__atomic_load_n(&g.published,__ATOMIC_ACQUIRE)?g.service:nullptr;
    if(!service || !status)return;
    OSData *data=OSData::withBytes(status,sizeof(*status));
    if(!data)return;
    service->setProperty("Adreno830Status",data);
    data->release();
}
/* Copies at most Adreno830StatusRowMax characters of a NUL-terminated or full-length line. */
static void copyRow(char row[Adreno830StatusRowBytes],const char *text,size_t capacity)
{
    memset(row,0,Adreno830StatusRowBytes);
    size_t n=0;
    while(n<capacity && n<Adreno830StatusRowMax && text[n])++n;
    memcpy(row,text,n);
}
extern "C" unsigned native_adreno_report_rows(char rows[3][Adreno830StatusRowBytes])
{
    if(!rows)return 0;
    const NativeAdrenoMetalDiag &diag=native_adreno_metal_diag;
    /* Nothing reported and nobody opened: the diagnostic page stays. */
    if(!diag.reports && !diag.opens && !diag.report[0] && !diag.report2[0])return 0;
    copyRow(rows[0],diag.report[0]?diag.report:"-",sizeof diag.report);
    copyRow(rows[1],diag.report2[0]?diag.report2:"-",sizeof diag.report2);
    char line[Adreno830StatusRowBytes]={};
    snprintf(line,sizeof line,"CLI o%u c%u s%x NGP %u/%u/%u",diag.opens,diag.calls,diag.last_status,native_adreno_ngp_stats[0],
        native_adreno_ngp_stats[1],native_adreno_ngp_stats[2]);
    copyRow(rows[2],line,sizeof line);
    return 3;
}
extern "C" uint32_t native_adreno_coherent_imports(void)
{
    uint32_t level=NativeAdrenoVm::coherence();
    if(level>2)level=2;
    /* Level 2 is a promise about GPU-written imports and own BOs (the plugin skips their invalidates): only with CachedCoherent published. */
    if(level==2 && !(g.info && (g.info->flags&NativeAdrenoDeviceCachedCoherent)))level=1;
    return level;
}
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed)
{
    if(closed)*closed=g.closed;
    return g.opened;
}
extern "C" IOService *native_adreno_published_service()
{
    return g.service;
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the fence rule of a display that reads the compositor's surface itself (NativeGopDisplay's CPU copy into
 * the GOP framebuffer; UniXNU Adreno740 NativeAdrenoPublish.cpp native_adreno_fences): WindowServer swaps a frame when its command
 * buffer is scheduled, not when the GPU finished it, so before copying the display waits until every fence handed out before the swap
 * arrived has retired. *submitted: the newest fence the ring handed out; *retired: the newest the CP wrote (the memptrs completed-fence
 * word, read fresh, or the ring's own record if that is newer). Fences are 32-bit sequence numbers: compare with
 * (int32_t)(retired - fence) >= 0. Lock-free (atomic reads of the ring and one uncached word), any thread context, no interrupt
 * handler; false before S9 published the GPU or after a global device loss (then nothing will retire: do not wait). */
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired)
{
    if(!submitted || !retired)return false;
    *submitted=*retired=0;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.ring || lost())return false;
    const uint32_t recorded=g.ring->completedFence();
    const volatile uint32_t *memptrs=g.ring->memptrs();
    const uint32_t written=memptrs?__atomic_load_n(&memptrs[1],__ATOMIC_ACQUIRE):recorded;
    /* Read the issued bound after sampling the completion a concurrent reset may have published. */
    *submitted=g.ring->lastSubmitted();
    *retired=int32_t(written-recorded)>=0?written:recorded;
    return true;
}
extern "C" bool native_adreno_display_hold_snapshot(DisplayHoldSnapshot *out)
{
    if(!out)return false;
    *out=DisplayHoldSnapshot{};
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.display_hold_lock || lost())return false;
    if(!g.displayHold.hasActiveHolds())return true;
    IOLockLock(g.display_hold_lock);
    *out=g.displayHold.snapshot();
    IOLockUnlock(g.display_hold_lock);
    return true;
}
extern "C" IOReturn native_adreno_display_hold_wait(uint64_t watermark,uint32_t timeoutMs,DisplayHoldWaitResult *out)
{
    if(!out || !watermark)return kIOReturnBadArgument;
    *out=DisplayHoldWaitResult{};
    out->watermark=watermark;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.display_hold_lock || lost()) {
        out->timedOut=true;
        return kIOReturnNotReady;
    }
    AbsoluteTime deadline=0;
    clock_interval_to_deadline(timeoutMs,kMillisecondScale,&deadline);
    IOLockLock(g.display_hold_lock);
    while(!g.displayHold.drained(watermark) && !lost()) {
        if(IOLockSleepDeadline(g.display_hold_lock,&g.displayHoldWait,deadline,THREAD_UNINT)==THREAD_TIMED_OUT)break;
    }
    const bool ok=g.displayHold.drained(watermark) && !lost();
    out->timedOut=!ok;
    g.displayHold.collectFences(watermark,out->fences,&out->fenceCount);
    IOLockUnlock(g.display_hold_lock);
    return ok?kIOReturnSuccess:kIOReturnTimeout;
}
/* UniXNU-piano (macOS 27): the hang verdict's snapshot (A830Recovery::capture plus the orchestrator's CP pipe and SMMU registers) as
 * three console lines, what a hang after login has to be read from: the cause, the fences, the ring pointers, where BR's IB1/IB2 stood,
 * the pipes' fault and protect status and the GPU bank's last fault. Once per recovery or loss (A830Recovery: two recoveries a minute). */
extern "C" void native_adreno_note_hang_snapshot(const A830HangSnapshot *s)
{
    if(!s)return;
    static const char *const causes[]={"none","hang detect","CP HW error","watchdog: no progress","GMU fault","GMU watchdog",
                                       "WPTR fence","self-test","slumber","wake","HFI"};
    char line[176];
    snprintf(line,sizeof line,"hang snapshot 1/3: %s (detail %#llx), fence %u of %u submitted, RBBM %08x/%08x INT0 %08x, CX %s GX %s",
        s->cause<sizeof causes/sizeof causes[0]?causes[s->cause]:"?",(unsigned long long)s->detail,s->fence,s->lastSubmitted,
        s->rbbmStatus,s->rbbmStatus1,s->int0Status,s->cxOn?"on":"off",s->gxOn?"on":"off");
    boot_progress_gpu_event(line);
    snprintf(line,sizeof line,"hang snapshot 2/3: RPTR %u WPTR %u, BR IB1 %#llx+%u IB2 %#llx+%u, RL error %08x %08x",s->cpRptr,s->cpWptr,
        (unsigned long long)s->ib1Base,s->ib1Rem,(unsigned long long)s->ib2Base,s->ib2Rem,s->cpRlError[0],s->cpRlError[1]);
    boot_progress_gpu_event(line);
    snprintf(line,sizeof line,"hang snapshot 3/3: BR hw %08x int %08x pipe %08x prot %08x, BV hw %08x int %08x, GPU bank FSR %08x FAR %#llx"
        " UCHE client %u",s->pipeHwFault[0],s->pipeIntStatus[0],s->pipeStatus[0],s->pipeProtect[0],s->pipeHwFault[1],s->pipeIntStatus[1],
        s->smmuFsr[0],(unsigned long long)s->smmuFar[0],s->ucheClientPf);
    boot_progress_gpu_event(line);
    /* 2026-11-21 (WS-CRASH-WALLPAPER.md): whose windows the IB1, IB2 and FAR are in, and who holds a window now ("-": a window nobody
     * holds), so a fault in a window with no client names the reference's owner. */
    {
        const uint64_t at[3]={s->ib1Base,s->ib2Base,s->smmuFar[0]};
        unsigned slot[3];
        char who[3][20];
        /* try only: the recovery may run while a thread holds g.lock and waits on it; without the lock no names (\"?\") */
        const bool locked=IOLockTryLock(g.lock);
        for(unsigned i=0;i<3;++i) {
            slot[i]=NativeAdrenoClientSlotAt(g.published?g.windows:nullptr,at[i]);
            const CoreBox *box=locked && slot[i]<NativeAdrenoMaxClients?slotBox(slot[i]):nullptr;
            strlcpy(who[i],box?box->name:!locked?"?":slot[i]<NativeAdrenoMaxClients?"-":"kernel/none",sizeof who[i]);
        }
        int used=snprintf(line,sizeof line,"hang snapshot slots: IB1 %u %s, IB2 %u %s, FAR %u %s; held:",slot[0],who[0],slot[1],who[1],
            slot[2],who[2]);
        for(unsigned s2=0;locked && s2<NativeAdrenoMaxClients && used>0 && size_t(used)<sizeof line;++s2)
            if(const CoreBox *box=slotBox(s2))used+=snprintf(line+used,sizeof line-size_t(used)," %u:%.10s",s2,box->name);
        if(locked)IOLockUnlock(g.lock);
    }
    boot_progress_gpu_event(line);
}
/* UniXNU-piano (2026-11-21, 20261121-ws-crash CROSS-WINDOW.txt 4(a) D2): a CB0 fault's detail, at the bottom half that found it (after its
 * "fault cb0" line; the first A830SmmuFaultLines of a boot, NativeAdrenoStatus.h), in "fault detail <n>/<lines>:" lines: the fences and
 * whose jobs are in flight now; where BR's and BV's IB1/IB2 stand (and whose windows those are); for FAR and FAR - 4 GiB (a +4 GiB carry
 * from a slot-0 address lands in slot 1) the window's holder, the mapping over the address and the nearest one below it (start, KiB,
 * kind, age in map handles, gap); whether the 32 command dwords at each IB's read position hold FAR's or FAR - 4 GiB's page as a qword
 * (its dword index: a command-stream literal). An IB1's read position is its start + 4 * (size - left), with the size from its ring
 * packet (NativeAdrenoRing::ibHolding); an IB2's (its packet is in the IB1) is its base. Locks: the Ring lock (rangesInFlight) and the
 * VM's (locate, peekWords) inside their calls, then g.lock only tried for the names (the hang snapshot's rule): without it "?". */
extern "C" void native_adreno_note_fault_detail(const NativeAdrenoFaultDetail *d)
{
    if(!d || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.vm || !g.ring)return;
    typedef unsigned long long u64;
    const uint64_t far=d->far,low=far>>32?far-(UINT64_C(1)<<32):0;   /* FAR - 4 GiB (0: FAR is below 4 GiB) */
    NativeAdrenoRangeMask ranges=0;
    const bool known=g.submit->rangesInFlight(d->completed,d->issued,&ranges)==kIOReturnSuccess;
    NativeAdrenoVmPlace over[2]{},below[2]{};
    const uint64_t at[2]={far,low};
    for(unsigned i=0;i<2;++i)if(at[i])(void)g.vm->locate(at[i],&over[i],&below[i]);
    const uint64_t next=g.vm->nextHandle();
    /* [pipe][IB1, IB2]: the read position and the dword index of FAR's page (far) and FAR - 4 GiB's (low); -1 none, -2 not read. */
    struct Scan {uint64_t pos;int far,low;};
    Scan scan[2][2]{};
    for(unsigned pipe=0;d->ibs && pipe<2;++pipe)
        for(unsigned ib=0;ib<2;++ib) {
            Scan &s=scan[pipe][ib];
            s.far=s.low=-2;
            const uint64_t base=ib?d->ib2[pipe]:d->ib1[pipe];
            const uint32_t left=ib?d->ib2_rem[pipe]:d->ib1_rem[pipe];
            if(!base)continue;
            s.pos=base;
            uint64_t start=0;uint32_t size=0;
            if(!ib && g.ring->ibHolding(d->rptr,base,&start,&size)==kIOReturnSuccess && start==base && left<=size)
                s.pos=base+4ull*(size-left);
            uint32_t words[32];
            if(g.vm->peekWords(s.pos&~UINT64_C(3),words,32)!=kIOReturnSuccess)continue;
            s.far=s.low=-1;
            for(int k=0;k+1<32;++k) {
                const uint64_t q=(uint64_t(words[k+1])<<32|words[k])&~UINT64_C(0xfff);
                if(s.far<0 && q==(far&~UINT64_C(0xfff)))s.far=k;
                if(s.low<0 && low && q==(low&~UINT64_C(0xfff)))s.low=k;
            }
        }
    const NativeAdrenoClientWindow *windows=g.published?g.windows:nullptr;
    static const char *const kinds[]={"none","own","pool","imp","scan"};
    enum : unsigned {Lines=5};
    char lines[Lines][NativeAdrenoMapLineBytes]={};
    const bool locked=IOLockTryLock(g.lock);
    {
        /* "<slot>:<name>" of a window (its holder now), "<slot>:-" for a window nobody holds, "none" outside every window. */
        const auto holder=[&](char *out,size_t size,unsigned slot) {
            const CoreBox *box=locked && slot<NativeAdrenoMaxClients?slotBox(slot):nullptr;
            if(slot>=NativeAdrenoMaxClients)snprintf(out,size,"none");
            else snprintf(out,size,"%u:%.12s",slot,box?box->name:!locked?"?":"-");
        };
        const auto place=[&](char *out,size_t size,const NativeAdrenoVmPlace &p,uint64_t gap) {
            if(!p.handle) {snprintf(out,size,"none");return;}
            const int used=snprintf(out,size,"%#llx+%lluK %s a%llu",u64(p.iova),u64((p.bytes+1023)>>10),kinds[p.kind<5?p.kind:0],
                u64(next-p.handle));
            if(gap && used>0 && size_t(used)<size)snprintf(out+used,size-size_t(used)," gap %#llx",u64(gap));
        };
        const unsigned n=d->index,of=d->lines;
        int used=snprintf(lines[0],sizeof lines[0],"fault detail %u/%u: fences done %u issued %u; in flight",n,of,d->completed,d->issued);
        if(!known)used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," ? (no fence history)");
        else if(!ranges)used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," none");
        for(unsigned s=0;known && s<NativeAdrenoMaxClients && used>0 && size_t(used)<sizeof lines[0];++s)
            if(ranges&NativeAdrenoRangeBit(s)) {
                char who[20];
                const CoreBox *box=locked?slotBox(s):nullptr;
                snprintf(who,sizeof who,"%.12s",box?box->name:!locked?"?":s?"-":"kernel");
                used+=snprintf(lines[0]+used,sizeof lines[0]-size_t(used)," %u:%s",s,who);
            }
        if(d->ibs) {
            const auto slotOf=[&](uint64_t address,char *out,size_t size) {
                const unsigned slot=NativeAdrenoClientSlotAt(windows,address);
                if(slot<NativeAdrenoMaxClients)snprintf(out,size,"s%u",slot);else snprintf(out,size,"s-");
            };
            char s[4][8];
            slotOf(d->ib1[0],s[0],sizeof s[0]);slotOf(d->ib2[0],s[1],sizeof s[1]);slotOf(d->ib1[1],s[2],sizeof s[2]);
            slotOf(d->ib2[1],s[3],sizeof s[3]);
            snprintf(lines[1],sizeof lines[1],"fault detail %u/%u: BR IB1 %#llx+%u %s IB2 %#llx+%u %s, BV IB1 %#llx+%u %s IB2 %#llx+%u %s, "
                "RPTR %u",n,of,u64(d->ib1[0]),d->ib1_rem[0],s[0],u64(d->ib2[0]),d->ib2_rem[0],s[1],u64(d->ib1[1]),d->ib1_rem[1],s[2],
                u64(d->ib2[1]),d->ib2_rem[1],s[3],d->rptr);
        } else snprintf(lines[1],sizeof lines[1],"fault detail %u/%u: IBs not read (GX not up)",n,of);
        for(unsigned i=0;i<2;++i) {
            if(!at[i])continue;
            char who[24],o[64],b[72];
            holder(who,sizeof who,NativeAdrenoClientSlotAt(windows,at[i]));
            place(o,sizeof o,over[i],0);
            place(b,sizeof b,below[i],below[i].handle?at[i]-(below[i].iova+below[i].bytes):0);
            snprintf(lines[2+i],sizeof lines[2+i],"fault detail %u/%u: %s %#llx in %s: over %s; below %s",n,of,i?"FAR-4G":"FAR",u64(at[i]),
                who,o,b);
        }
        if(d->ibs) {
            const auto hit=[](char *out,size_t size,int k) {
                if(k==-2)snprintf(out,size,"?");else if(k<0)snprintf(out,size,"-");else snprintf(out,size,"@%d",k);
            };
            char h[2][2][2][8];
            for(unsigned p=0;p<2;++p)for(unsigned ib=0;ib<2;++ib) {
                hit(h[p][ib][0],sizeof h[p][ib][0],scan[p][ib].far);
                hit(h[p][ib][1],sizeof h[p][ib][1],low?scan[p][ib].low:-1);
            }
            snprintf(lines[4],sizeof lines[4],"fault detail %u/%u: words FAR/FAR-4G: BR IB1 @%#llx %s/%s IB2 @%#llx %s/%s; BV IB1 @%#llx %s/%s "
                "IB2 @%#llx %s/%s",n,of,u64(scan[0][0].pos),h[0][0][0],h[0][0][1],u64(scan[0][1].pos),h[0][1][0],h[0][1][1],
                u64(scan[1][0].pos),h[1][0][0],h[1][0][1],u64(scan[1][1].pos),h[1][1][0],h[1][1][1]);
        }
    }
    if(locked)IOLockUnlock(g.lock);
    for(unsigned i=0;i<Lines;++i)if(lines[i][0])boot_progress_gpu_event(lines[i]);
}
#endif
