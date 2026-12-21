// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include "Sm8750CdspContract.h"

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
    case -EPERM: return kIOReturnNotPermitted;
    case -ENOENT: return kIOReturnNotFound;
    case -ENOTCONN: return kIOReturnNotOpen;
    case -ETIMEDOUT: return kIOReturnTimeout;
    case -ENODEV: return kIOReturnNotReady;
    default: return kIOReturnIOError;
    }
}
} // namespace

class ErhaiNpu;
static ErhaiNpu *gOwner;

class ErhaiNpuUserClient : public IOUserClient {
    OSDeclareDefaultStructors(ErhaiNpuUserClient)
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (type != 0 || clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return false;
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        if (sm8750_cdsp_session_open(&sessionId_) != 0) return false;
        closed_ = false;
        return true;
    }
    IOReturn clientClose() override {
        if (!closed_) {
            closed_ = true;
            if (sessionId_) {
                sm8750_cdsp_session_close(sessionId_);
                sessionId_ = 0;
            }
        }
        terminate();
        return kIOReturnSuccess;
    }
    void free() override {
        if (sessionId_) {
            sm8750_cdsp_session_close(sessionId_);
            sessionId_ = 0;
        }
        IOUserClient::free();
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (closed_ || !sessionId_ || !type || !options || !memory) return kIOReturnBadArgument;
        IOMemoryDescriptor *desc = static_cast<IOMemoryDescriptor *>(sm8750_cdsp_dma_retain_descriptor(sessionId_, type));
        if (!desc) return kIOReturnNotFound;
        *memory = desc;
        *options = 0;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override;

private:
    uint32_t sessionId_ = 0;
    bool closed_ = false;
};
OSDefineMetaClassAndStructors(ErhaiNpuUserClient, IOUserClient)

class ErhaiNpu : public IOService {
    OSDeclareDefaultStructors(ErhaiNpu)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider) || gOwner) return false;
        gOwner = this;
        setProperty("IOUserClientClass", "ErhaiNpuUserClient");
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override {
        if (!handler) return kIOReturnBadArgument;
        *handler = nullptr;
        ErhaiNpuUserClient *client = OSTypeAlloc(ErhaiNpuUserClient);
        if (!client || !client->initWithTask(task, security, type, properties) || !client->attach(this) || !client->start(this)) {
            if (client) client->release();
            return kIOReturnNotPermitted;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(ErhaiNpu, IOService)

IOReturn ErhaiNpuUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) {
    if (!a || !gOwner || closed_ || !sessionId_ || a->scalarInputCount || a->scalarOutputCount) return kIOReturnBadArgument;

    switch (selector) {
    case ERHAI_NPU_SEL_STATUS: {
        if (!a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspStatus)) return kIOReturnBadArgument;
        Sm8750CdspStatus status;
        sm8750_cdsp_status(&status);
        memcpy(a->structureOutput, &status, sizeof status);
        a->structureOutputSize = sizeof status;
        return kIOReturnSuccess;
    }
    case ERHAI_NPU_SEL_PROBE: {
        if (!a->structureOutput || a->structureOutputSize < sizeof(int32_t)) return kIOReturnBadArgument;
        int32_t remote = 0;
        const int rc = sm8750_cdsp_invoke_attach(&remote);
        if (rc) return mapErr(rc);
        memcpy(a->structureOutput, &remote, sizeof remote);
        a->structureOutputSize = sizeof remote;
        return kIOReturnSuccess;
    }
    case ERHAI_NPU_SEL_GET_DSP_INFO: {
        if (!a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspDspInfo)) return kIOReturnBadArgument;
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
    case ERHAI_NPU_SEL_SESSION_INIT: {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CdspSessionInitReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspSessionInitResp))
            return kIOReturnBadArgument;
        Sm8750CdspSessionInitReq req;
        Sm8750CdspSessionInitResp resp = {};
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_session_init(sessionId_, &req, &resp);
        if (rc == 0) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case ERHAI_NPU_SEL_DMA_ALLOC: {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CdspDmaAllocReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspDmaAllocResp))
            return kIOReturnBadArgument;
        Sm8750CdspDmaAllocReq req;
        Sm8750CdspDmaAllocResp resp = {};
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_dma_alloc(sessionId_, req.bytes, &resp);
        if (rc == 0) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case ERHAI_NPU_SEL_DMA_FREE: {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CdspDmaFreeReq))
            return kIOReturnBadArgument;
        Sm8750CdspDmaFreeReq req;
        memcpy(&req, a->structureInput, sizeof req);
        return mapErr(sm8750_cdsp_dma_free(sessionId_, req.buf_id));
    }
    case ERHAI_NPU_SEL_INVOKE: {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CdspInvokeReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspInvokeResp))
            return kIOReturnBadArgument;
        Sm8750CdspInvokeReq *req = static_cast<Sm8750CdspInvokeReq *>(IOMallocData(sizeof(Sm8750CdspInvokeReq)));
        Sm8750CdspInvokeResp *resp = static_cast<Sm8750CdspInvokeResp *>(IOMallocData(sizeof(Sm8750CdspInvokeResp)));
        if (!req || !resp) {
            if (req) IOFreeData(req, sizeof *req);
            if (resp) IOFreeData(resp, sizeof *resp);
            return kIOReturnNoMemory;
        }
        memcpy(req, a->structureInput, sizeof *req);
        const int rc = sm8750_cdsp_session_invoke(sessionId_, req, resp);
        if (rc == 0) {
            memcpy(a->structureOutput, resp, sizeof *resp);
            a->structureOutputSize = sizeof *resp;
        }
        IOFreeData(req, sizeof *req);
        IOFreeData(resp, sizeof *resp);
        return mapErr(rc);
    }
    case ERHAI_NPU_SEL_MMAP: {
        if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CdspMmapReq) ||
            !a->structureOutput || a->structureOutputSize < sizeof(Sm8750CdspMmapResp))
            return kIOReturnBadArgument;
        Sm8750CdspMmapReq req;
        Sm8750CdspMmapResp resp = {};
        memcpy(&req, a->structureInput, sizeof req);
        const int rc = sm8750_cdsp_session_mmap(sessionId_, &req, &resp);
        if (rc == 0) {
            memcpy(a->structureOutput, &resp, sizeof resp);
            a->structureOutputSize = sizeof resp;
        }
        return mapErr(rc);
    }
    case ERHAI_NPU_SEL_SESSION_RELEASE: {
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
