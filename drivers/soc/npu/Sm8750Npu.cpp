// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 NPU (Hexagon CDSP) IOKit service and administrator-only user client.
// Joins the Sm8750Power tree so system sleep cleanly shuts down CDSP, and gates
// CDSP on-demand power strictly on active (type 0) clients while read-only (type 1)
// status clients never wake an idle DSP.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <Sm8750CdspContract.h>
#include <Sm8750PowerContract.h>
#include "Sm8750NpuPolicy.h"
#include "../../common/privilege/CallerPrivilege.h"

static_assert(sizeof(Sm8750CdspStatus) <= 4096, "status fits inline IOConnectCallStructMethod");
static_assert(sizeof(Sm8750CdspDspInfo) <= 4096, "dsp info fits inline IOConnectCallStructMethod");
static_assert(sizeof(Sm8750CdspInvokeReq) <= 4096, "invoke req fits inline IOConnectCallStructMethod");
static_assert(sizeof(Sm8750CdspInvokeResp) <= 4096, "invoke resp fits inline IOConnectCallStructMethod");

namespace {
IOReturn mapErr(int rc) {
    switch (rc) {
    case 0: return kIOReturnSuccess;
    case -EINVAL: return kIOReturnBadArgument;
    case -ENOMEM: return kIOReturnNoMemory;
    case -EBUSY: return kIOReturnBusy;
    case -EAGAIN: return kIOReturnNotReady;
    case -EPERM: return kIOReturnNotPermitted;
    case -ENOENT: return kIOReturnNotFound;
    case -ENOTCONN: return kIOReturnNotOpen;
    case -ECONNRESET: return kIOReturnAborted;
    case -ETIMEDOUT: return kIOReturnTimeout;
    case -ENODEV: return kIOReturnNotReady;
    default: return kIOReturnIOError;
    }
}
}  // namespace

class Sm8750Npu;
static Sm8750Npu *gOwner;

class Sm8750NpuUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Sm8750NpuUserClient)
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!sm8750_npu_client_type_valid(type) ||
            callerPrivilege(task) != CallerPrivilege::Root)
            return false;
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        clientTask_ = task;
        clientLock_ = IOLockAlloc();
        if (!clientLock_) return false;
        clientType_ = type;
        acquired_ = false;
        sessionId_ = 0u;
        if (sm8750_npu_client_acquires_cdsp(type)) {
            if (sm8750_cdsp_acquire() != 0) {
                IOLockFree(clientLock_);
                clientLock_ = nullptr;
                return false;
            }
            acquired_ = true;
            if (sm8750_cdsp_session_open(&sessionId_) != 0) {
                sm8750_cdsp_release();
                acquired_ = false;
                IOLockFree(clientLock_);
                clientLock_ = nullptr;
                return false;
            }
        }
        closed_ = false;
        return true;
    }

    IOReturn clientClose() override {
        teardownClient();
        terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        teardownClient();
        if (clientLock_) {
            IOLockFree(clientLock_);
            clientLock_ = nullptr;
        }
        IOUserClient::free();
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override;

private:
    static constexpr uint32_t kMaxClientMaps = 64u;
    struct ClientMap {
        uint32_t bufId = 0u;
        IOMemoryMap *map = nullptr;
    };

    struct ClientGuard {
        IOLock *lock;
        explicit ClientGuard(IOLock *l) : lock(l) { IOLockLock(lock); }
        ~ClientGuard() { IOLockUnlock(lock); }
    };

    bool recordClientMap(uint32_t bufId, IOMemoryMap *map) {
        if (!clientLock_ || !bufId || !map) return false;
        for (uint32_t i = 0; i < kMaxClientMaps; ++i) {
            if (!maps_[i].bufId) {
                maps_[i] = {bufId, map};
                return true;
            }
        }
        return false;
    }

    void releaseClientMap(uint32_t bufId) {
        if (!clientLock_ || !bufId) return;
        IOMemoryMap *toRelease = nullptr;
        for (uint32_t i = 0; i < kMaxClientMaps; ++i) {
            if (maps_[i].bufId == bufId) {
                toRelease = maps_[i].map;
                maps_[i] = {};
                break;
            }
        }
        if (toRelease) toRelease->release();
    }

    void releaseAllClientMaps() {
        if (!clientLock_) return;
        IOMemoryMap *toRelease[kMaxClientMaps]{};
        uint32_t count = 0u;
        for (uint32_t i = 0; i < kMaxClientMaps; ++i) {
            if (maps_[i].map) toRelease[count++] = maps_[i].map;
            maps_[i] = {};
        }
        for (uint32_t i = 0; i < count; ++i) toRelease[i]->release();
    }

    void teardownClient() {
        if (!clientLock_) return;
        ClientGuard guard(clientLock_);
        if (!closed_) {
            closed_ = true;
            releaseAllClientMaps();
            if (sessionId_) {
                sm8750_cdsp_session_close(sessionId_);
                sessionId_ = 0u;
            }
            if (acquired_) {
                sm8750_cdsp_release();
                acquired_ = false;
            }
        }
    }

    task_t clientTask_ = nullptr;
    IOLock *clientLock_ = nullptr;
    ClientMap maps_[kMaxClientMaps]{};
    uint32_t clientType_ = SM8750_NPU_CLIENT_READONLY;
    uint32_t sessionId_ = 0u;
    bool acquired_ = false;
    bool closed_ = true;
};
OSDefineMetaClassAndStructors(Sm8750NpuUserClient, IOUserClient)

class Sm8750Npu : public IOService {
    OSDeclareDefaultStructors(Sm8750Npu)

    // Sm8750PowerContract.h caps an asynchronous transition at 30 seconds.
    // Reserve its final synchronous second for cancelling an unsafe sleep.
    static constexpr uint32_t kPowerBudgetUs = 30u * 1000000u;
    thread_call_t powerCall_ = nullptr;
    thread_call_t cancelCall_ = nullptr;
    enum : uint32_t { Idle, Stopping, Expired };
    uint32_t transition_ = Idle;

    static void cancelSleep(void *context, void *) {
        auto *self = static_cast<Sm8750Npu *>(context);
        uint32_t expected = Stopping;
        if (!__atomic_compare_exchange_n(&self->transition_, &expected, Expired, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
        (void)sm8750power::cancelSystemSleep("Sm8750Npu", "CDSP stop deadline");
        self->acknowledgeSetPowerState();
    }

    static void changePower(void *context, void *) {
        auto *self = static_cast<Sm8750Npu *>(context);
        if (__atomic_load_n(&self->transition_, __ATOMIC_ACQUIRE) == Stopping) {
            const int rc = sm8750_cdsp_suspend();
            if (rc) cancelSleep(self, nullptr);
        }
        // Never reuse the timer until its callback has finished. If it already
        // acknowledged a cancelled transition, late work must not acknowledge
        // again or leave the suspend gate set after the corresponding kOn.
        thread_call_cancel_wait(self->cancelCall_);
        if (__atomic_load_n(&self->transition_, __ATOMIC_ACQUIRE) == Expired) {
            sm8750_cdsp_resume();
            __atomic_store_n(&self->transition_, Idle, __ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&self->transition_, Idle, __ATOMIC_RELEASE);
        self->acknowledgeSetPowerState();
    }

    void releasePowerCalls() {
        if (powerCall_) {
            thread_call_cancel_wait(powerCall_);
            thread_call_free(powerCall_);
            powerCall_ = nullptr;
        }
        if (cancelCall_) {
            thread_call_cancel_wait(cancelCall_);
            thread_call_free(cancelCall_);
            cancelCall_ = nullptr;
        }
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider) || gOwner) return false;
        powerCall_ = thread_call_allocate_with_options(changePower, this, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                       THREAD_CALL_OPTIONS_ONCE);
        cancelCall_ = thread_call_allocate(cancelSleep, this);
        if (!powerCall_ || !cancelCall_) {
            releasePowerCalls();
            return false;
        }
        if (sm8750power::join(this) != kIOReturnSuccess) {
            PMstop();
            releasePowerCalls();
            return false;
        }
        gOwner = this;
        setProperty("IOUserClientClass", "Sm8750NpuUserClient");
        registerService();
        return true;
    }

    void stop(IOService *provider) override {
        PMstop();
        releasePowerCalls();
        if (gOwner == this) gOwner = nullptr;
        IOService::stop(provider);
    }

    IOReturn setPowerState(unsigned long state, IOService *) override {
        if (state == sm8750power::kOn) {
            sm8750_cdsp_resume();
            return kIOPMAckImplied;
        }
        if (!powerCall_ || state != sm8750power::kOff) return kIOPMAckImplied;
        uint32_t expected = Idle;
        if (!__atomic_compare_exchange_n(&transition_, &expected, Stopping, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            (void)sm8750power::cancelSystemSleep("Sm8750Npu", "previous stop pending");
            return kIOPMAckImplied;
        }
        uint64_t deadline = 0;
        clock_interval_to_deadline(kPowerBudgetUs - 1000000u, kMicrosecondScale, &deadline);
        thread_call_enter_delayed(cancelCall_, deadline);
        thread_call_enter(powerCall_);
        return kPowerBudgetUs;
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override {
        if (!handler) return kIOReturnBadArgument;
        *handler = nullptr;
        Sm8750NpuUserClient *client = OSTypeAlloc(Sm8750NpuUserClient);
        if (!client || !client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            if (client) client->release();
            return kIOReturnNotPermitted;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnNotReady;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Sm8750Npu, IOService)

IOReturn Sm8750NpuUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) {
    ClientGuard guard(clientLock_);
    if (current_task() != clientTask_ || callerPrivilege(current_task()) != CallerPrivilege::Root) return kIOReturnNotPermitted;
    if (!a || !gOwner || closed_ || a->scalarInputCount || a->scalarOutputCount) return kIOReturnBadArgument;
    if (!sm8750_npu_selector_allowed(clientType_, selector)) return kIOReturnNotOpen;

    switch (selector) {
    case SM8750_NPU_SEL_STATUS: {
        if (!a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspStatus)) return kIOReturnBadArgument;
        Sm8750CdspStatus status;
        sm8750_cdsp_status(&status);
        memcpy(a->structureOutput, &status, sizeof status);
        a->structureOutputSize = sizeof status;
        return kIOReturnSuccess;
    }
    case SM8750_NPU_SEL_RECOVER: {
        if (a->structureInputSize || !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspStatus))
            return kIOReturnBadArgument;
        int rc = sm8750_cdsp_recover();
        if (!rc) {
            releaseAllClientMaps();
            sm8750_cdsp_session_close(sessionId_);
            sessionId_ = 0;
            rc = sm8750_cdsp_session_open(&sessionId_);
        }
        if (!rc) {
            Sm8750CdspStatus status;
            sm8750_cdsp_status(&status);
            memcpy(a->structureOutput, &status, sizeof status);
            a->structureOutputSize = sizeof status;
        }
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_PROBE: {
        if (!sessionId_ || !a->structureOutput || a->structureOutputSize < sizeof(int32_t)) return kIOReturnBadArgument;
        int32_t remote = 0;
        const int rc = sm8750_cdsp_invoke_attach(&remote);
        if (rc) return mapErr(rc);
        memcpy(a->structureOutput, &remote, sizeof remote);
        a->structureOutputSize = sizeof remote;
        return kIOReturnSuccess;
    }
    case SM8750_NPU_SEL_GET_DSP_INFO: {
        if (!sessionId_ || !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspDspInfo)) return kIOReturnBadArgument;
        Sm8750CdspDspInfo *info = static_cast<Sm8750CdspDspInfo *>(IOMallocData(sizeof(Sm8750CdspDspInfo)));
        if (!info) return kIOReturnNoMemory;
        const int rc = sm8750_cdsp_get_dsp_info(info);
        if (rc == 0) {
            memcpy(a->structureOutput, info, sizeof *info);
            a->structureOutputSize = sizeof *info;
        }
        IOFreeData(info, sizeof *info);
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_SESSION_INIT: {
        if (!sessionId_ || a->structureInputSize ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspSessionInitResp))
            return kIOReturnBadArgument;
        Sm8750CdspSessionInitResp resp = {};
        const int rc = sm8750_cdsp_session_init(sessionId_, &resp);
        if (rc == 0) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_DMA_ALLOC: {
        if (!sessionId_ || !a->structureInput || a->structureInputSize != sizeof(Sm8750CdspDmaAllocReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspDmaAllocResp))
            return kIOReturnBadArgument;
        Sm8750CdspDmaAllocReq req;
        Sm8750CdspDmaAllocResp resp = {};
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_dma_alloc(sessionId_, req.bytes, &resp);
        if (!rc) {
            IOMemoryDescriptor *desc = static_cast<IOMemoryDescriptor *>(
                sm8750_cdsp_dma_retain_descriptor(sessionId_, resp.buf_id));
            IOMemoryMap *map = (desc && clientTask_) ? desc->createMappingInTask(clientTask_, 0, kIOMapAnywhere) : nullptr;
            if (desc) desc->release();
            if (!map || !recordClientMap(resp.buf_id, map)) {
                if (map) map->release();
                (void)sm8750_cdsp_dma_free(sessionId_, resp.buf_id);
                return kIOReturnNoMemory;
            }
            resp.user_va = map->getAddress();
        }
        if (rc == 0) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_DMA_FREE: {
        if (!sessionId_ || !a->structureInput || a->structureInputSize != sizeof(Sm8750CdspDmaFreeReq))
            return kIOReturnBadArgument;
        Sm8750CdspDmaFreeReq req;
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_dma_free(sessionId_, req.buf_id);
        if (!rc) releaseClientMap(req.buf_id);
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_INVOKE: {
        if (!sessionId_ || !a->structureInput || a->structureInputSize != sizeof(Sm8750CdspInvokeReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspInvokeResp))
            return kIOReturnBadArgument;
        Sm8750CdspInvokeReq req;
        Sm8750CdspInvokeResp resp = {};
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_session_invoke(sessionId_, &req, &resp);
        if (!rc) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case SM8750_NPU_SEL_SESSION_RELEASE: {
        if (a->structureInputSize || a->structureInputDescriptor) return kIOReturnBadArgument;
        if (!sessionId_) return kIOReturnNotOpen;
        int32_t remote = 0;
        const int rc = sm8750_cdsp_session_release(sessionId_, &remote);
        if (rc == 0 && a->structureOutput && a->structureOutputSize >= sizeof remote) {
            memcpy(a->structureOutput, &remote, sizeof remote);
            a->structureOutputSize = sizeof remote;
        }
        return mapErr(rc);
    }
    default:
        return kIOReturnUnsupported;
    }
}
