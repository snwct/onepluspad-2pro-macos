// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750AirLinkController: native IO80211Controller (macOS 27.3 / 26C5035r) matching
// Sm8750Wifi to host awdl0 via Sm8750AirLinkInterface (IO80211AWDLProtocol) without
// claiming en0 or publishing Infrastructure interface properties.
#include "AppleController26C5035r.h"
#include "Sm8750AirLinkInfra.h"
#include "Sm8750AirLinkInterface.h"
#include "Sm8750AirLinkState.h"
#include "Sm8750WifiRadio.h"

#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <LogLine.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>

namespace {

constexpr const char kBundleId[] = "org.erhai.driver.Sm8750AirLink";

// Binary-verified 26C5035r corecapture option layouts.
struct PipeOptions {
  uint64_t type;
  uint64_t logType;
  uint64_t size;
  uint64_t minimumNotify;
  uint32_t notifyThreshold;
  char filename[0x100];
  char channel[0x100];
  uint32_t fileLimit;
  uint32_t fileCount;
  uint64_t fileOptions;
  uint64_t logPolicy;
  uint32_t reserved;
  char directory[0x100];
  uint8_t padding[12];
};
static_assert(sizeof(PipeOptions) == 0x350u && offsetof(PipeOptions, directory) == 0x244u,
              "26C5035r CCPipeOptions layout");

struct StreamOptions {
  uint64_t type;
  uint64_t consoleLevel;
  uint8_t padding[0x348];
};
static_assert(sizeof(StreamOptions) == 0x358u, "26C5035r CCStreamOptions layout");

// Verified 26C5035r exported factory/control entry points in IO80211Family and corecapture.
extern "C" IOWorkLoop *appleWorkQueue()
    __asm__("__ZN16IO80211WorkQueue9workQueueEv");
extern "C" IOService *applePipe(IOService *, const char *, const char *, const PipeOptions *)
    __asm__("__ZN6CCPipe21withOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions");
extern "C" bool appleStartPipe(IOService *)
    __asm__("__ZN6CCPipe9startPipeEv");
extern "C" void appleStopPipe(IOService *)
    __asm__("__ZN6CCPipe8stopPipeEv");
extern "C" OSObject *appleStream(IOService *, const char *, const StreamOptions *)
    __asm__("__ZN8CCStream15withPipeAndNameEP6CCPipePKcPK15CCStreamOptions");
extern "C" OSObject *appleFaultStream(OSObject *, IOWorkLoop *)
    __asm__("__ZN15CCFaultReporter18withStreamWorkloopEP12CCDataStreamP10IOWorkLoop");
extern "C" OSObject *appleFaultReporter(OSObject *)
    __asm__("__ZN20IO80211FaultReporter15allocWithParamsEP15CCFaultReporter");

bool readMacProperty(IOService *provider, const char *key, IOEthernetAddress *out)
{
  if (!provider || !key || !out) return false;
  auto property = provider->copyProperty(key);
#if defined(IOKIT_ENABLE_SHARED_PTR)
  auto *data = OSDynamicCast(OSData, property.get());
#else
  auto *data = OSDynamicCast(OSData, property);
#endif
  const bool valid = data && data->getLength() == sizeof(out->bytes);
  if (valid) memcpy(out->bytes, data->getBytesNoCopy(), sizeof(out->bytes));
#if !defined(IOKIT_ENABLE_SHARED_PTR)
  if (property) property->release();
#endif
  return valid;
}

}  // namespace

class Sm8750AirLinkController : public IO80211Controller {
  OSDeclareDefaultStructors(Sm8750AirLinkController)

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;

  bool createWorkQueue() override;
  IO80211WorkQueue *getWorkQueue() const override;
  bool getLogPipes(CCPipe **log, CCPipe **event, CCPipe **snapshot) override;
  IOReturn getHardwareAddress(IOEthernetAddress *address) override;

  // All 12 pure virtuals of IO80211Controller.
  bool isCommandProhibited(int command) override;
  SInt32 handleCardSpecific(IO80211SkywalkInterface *iface, unsigned long cmd, void *data, bool isSet) override;
  IOReturn getDRIVER_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *out) override;
  IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *out) override;
  IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface *iface, apple80211_capability_data *out) override;
  IOReturn getPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *out) override;
  IOReturn setPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *req) override;
  IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *out) override;
  IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *req) override;
  IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface *iface, apple80211_debug_command *cmd) override;
  CCLogStream *getLogger() const override;
  CommonFaultReporter *getFaultReporterFromDriver() override;

private:
  bool startReporting();
  void stopReporting();
  bool startFailed(const char *stage);

  static int onVirtualIfCreate(void *ctx, const uint8_t mac[6], uint32_t role);
  static void onCreateWake(OSObject *owner, IOInterruptEventSource *source, int count);
  static IOReturn retireInterfaceAction(OSObject *owner, void *, void *, void *, void *);

  IOService *radio_ = nullptr;
  IOWorkLoop *workQueue_ = nullptr;
  IOService *pipes_[3]{};
  bool pipeStarted_[3]{};
  OSObject *logStream_ = nullptr;
  OSObject *faultData_ = nullptr;
  OSObject *captureFault_ = nullptr;
  OSObject *fault_ = nullptr;
  mutable bool baseTookLogger_ = false;

  IOLock *createLock_ = nullptr;
  IOInterruptEventSource *createWake_ = nullptr;
  bool createWakeAdded_ = false;
  bool bridgeRegistered_ = false;
  bool stopping_ = false;
  bool pendingCreate_ = false;
  uint8_t pendingMac_[6]{};

  Sm8750AirLinkInfra *infraInterface_ = nullptr;
  Sm8750AirLinkInterface *awdlInterface_ = nullptr;
};

OSDefineMetaClassAndStructors(Sm8750AirLinkController, IO80211Controller)

IOService *Sm8750AirLinkController::probe(IOService *provider, SInt32 *score)
{
  if (!provider || !provider->metaCast("Sm8750Wifi")) return nullptr;
  return IO80211Controller::probe(provider, score);
}

bool Sm8750AirLinkController::startFailed(const char *stage)
{
  erhai_log::logf("Sm8750AirLinkController: ", "start failed: %s", stage);
  setProperty("Sm8750AirLinkState", stage);
  if (createWake_) {
    if (createWakeAdded_ && getWorkLoop()) getWorkLoop()->removeEventSource(createWake_);
    createWakeAdded_ = false;
    createWake_->release();
    createWake_ = nullptr;
  }
  if (createLock_) {
    IOLockFree(createLock_);
    createLock_ = nullptr;
  }
  if (infraInterface_) {
    detachInterface(infraInterface_, false);
    infraInterface_->detachShadow();
    infraInterface_->release();
    infraInterface_ = nullptr;
  }
  radio_ = nullptr;
  return false;
}

bool Sm8750AirLinkController::start(IOService *provider)
{
  if (!provider || !provider->metaCast("Sm8750Wifi")) return false;
  radio_ = provider;
  __atomic_store_n(&stopping_, false, __ATOMIC_RELEASE);

  IOEthernetAddress hwAddr{};
  if (getHardwareAddress(&hwAddr) != kIOReturnSuccess) return startFailed("missing-mac-address");
  if (!createWorkQueue()) return startFailed("work-queue-unavailable");
  if (!startReporting()) return startFailed("corecapture-unavailable");

  if (!IO80211Controller::start(provider)) {
    // Stock start saves our logger globally only after superclass setup; matching stop clears it.
    if (baseTookLogger_) IO80211Controller::stop(provider);
    return startFailed("apple-start-failed");
  }

  IOWorkLoop *loop = getWorkLoop();
  if (!loop || !getWorkQueue() || !getIO80211CommandGate()) {
    IO80211Controller::stop(provider);
    return startFailed("missing-controller-resources");
  }

  auto *infra = new Sm8750AirLinkInfra;
  if (!infra || !infra->initShadow(this)) {
    if (infra) infra->release();
    IO80211Controller::stop(provider);
    return startFailed("shadow-infra-init-failed");
  }
  if (!attachInterface(infra, this)) {
    infra->detachShadow();
    infra->release();
    IO80211Controller::stop(provider);
    return startFailed("shadow-infra-attach-failed");
  }
  infraInterface_ = infra;

  createLock_ = IOLockAlloc();
  createWake_ = IOInterruptEventSource::interruptEventSource(this, &Sm8750AirLinkController::onCreateWake);
  if (createLock_ == nullptr || createWake_ == nullptr || loop->addEventSource(createWake_) != kIOReturnSuccess) {
    if (infraInterface_) {
      detachInterface(infraInterface_, false);
      infraInterface_->detachShadow();
      infraInterface_->release();
      infraInterface_ = nullptr;
    }
    IO80211Controller::stop(provider);
    return startFailed("create-event-source-failed");
  }
  createWakeAdded_ = true;

  if (sm8750_wifi_airlink_register_create(&Sm8750AirLinkController::onVirtualIfCreate, this) != 0) {
    // Detach createWake_ from loop before IO80211Controller::stop() tears down the workLoop reference.
    if (createWakeAdded_) {
      loop->removeEventSource(createWake_);
      createWakeAdded_ = false;
    }
    if (createWake_) {
      createWake_->release();
      createWake_ = nullptr;
    }
    if (createLock_) {
      IOLockFree(createLock_);
      createLock_ = nullptr;
    }
    if (infraInterface_) {
      detachInterface(infraInterface_, false);
      infraInterface_->detachShadow();
      infraInterface_->release();
      infraInterface_ = nullptr;
    }
    IO80211Controller::stop(provider);
    return startFailed("radio-handoff-register-failed");
  }
  bridgeRegistered_ = true;

  // Deliberately omit IOInterfaceName="en*" and IO80211InterfaceRole="Infrastructure" so
  // CoreWiFi / airportd keep en0 exclusively on Sm8750Wifi80211.
  setProperty("Sm8750AirLinkState", "ready");
  registerService();
  erhai_log::logf("Sm8750AirLinkController: ", "started and registered VIRTUAL_IF_CREATE handoff");
  return true;
}

IOReturn Sm8750AirLinkController::retireInterfaceAction(OSObject *owner, void *, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AirLinkController *>(owner);
  if (self && self->awdlInterface_) {
    Sm8750AirLinkInterface *iface = self->awdlInterface_;
    self->awdlInterface_ = nullptr;
    iface->retire();
    iface->release();
  }
  return kIOReturnSuccess;
}

void Sm8750AirLinkController::stop(IOService *provider)
{
  __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);

  // Unregister handoff first; Sm8750Wifi guarantees no in-flight create callbacks remain on return.
  if (bridgeRegistered_) {
    sm8750_wifi_airlink_unregister_create(this);
    bridgeRegistered_ = false;
  }

  IOWorkLoop *loop = getWorkLoop();
  if (createWake_) {
    if (createWakeAdded_ && loop) loop->removeEventSource(createWake_);
    createWakeAdded_ = false;
    createWake_->release();
    createWake_ = nullptr;
  }

  if (awdlInterface_) {
    if (loop) {
      loop->runAction(&Sm8750AirLinkController::retireInterfaceAction, this);
    } else {
      retireInterfaceAction(this, nullptr, nullptr, nullptr, nullptr);
    }
  }

  if (infraInterface_) {
    detachInterface(infraInterface_, false);
    infraInterface_->detachShadow();
    infraInterface_->release();
    infraInterface_ = nullptr;
  }

  IO80211Controller::stop(provider);
  radio_ = nullptr;
}

void Sm8750AirLinkController::free()
{
  if (createLock_) {
    IOLockFree(createLock_);
    createLock_ = nullptr;
  }
  stopReporting();
  if (IOWorkLoop *queue = workQueue_) {
    workQueue_ = nullptr;
    queue->release();
  }
  IO80211Controller::free();
}

bool Sm8750AirLinkController::createWorkQueue()
{
  if (workQueue_) return true;
  IOWorkLoop *created = appleWorkQueue();
  if (!created) return false;
  if (!created->metaCast("IO80211WorkQueue")) {
    created->release();
    return false;
  }
  workQueue_ = created;
  return true;
}

IO80211WorkQueue *Sm8750AirLinkController::getWorkQueue() const
{
  return reinterpret_cast<IO80211WorkQueue *>(workQueue_);
}

bool Sm8750AirLinkController::startReporting()
{
  // Values match macOS 27.3 (26C5035r) AppleBCMWLANCore CoreCapture CCPipe initialization (DriverLogs/DatapathEvents/StateSnapshots).
  static const char *const kNames[3] = {"DriverLogs", "DatapathEvents", "StateSnapshots"};
  for (unsigned i = 0u; i < 3u; ++i) {
    PipeOptions opts{};
    opts.type = (i == 2u) ? 0x200000001ULL : 0ULL;
    opts.logType = (i == 0u) ? 1ULL : (i == 2u) ? 2ULL : 0ULL;
    opts.size = (i == 2u) ? 128ULL : 0x200000ULL;
    if (i != 2u) {
      opts.minimumNotify = 0xcccccULL;
      opts.notifyThreshold = 1000u;
      opts.fileLimit = 0x1000000u;
      opts.fileCount = 2u;
    }
    strlcpy(opts.filename, kNames[i], sizeof(opts.filename));
    strlcpy(opts.channel, "Erhai", sizeof(opts.channel));
    strlcpy(opts.directory, "WiFi", sizeof(opts.directory));
    pipes_[i] = applePipe(this, kBundleId, kNames[i], &opts);
    if (!pipes_[i] || !pipes_[i]->metaCast("CCPipe")) return false;
    pipeStarted_[i] = appleStartPipe(pipes_[i]);
    if (!pipeStarted_[i]) return false;
  }

  const StreamOptions ordinary{};
  const StreamOptions snapshot{1ULL, 0ULL, {}};
  logStream_ = appleStream(pipes_[0], "Sm8750AirLink", &ordinary);
  faultData_ = appleStream(pipes_[2], "FaultReporter", &snapshot);
  if (!logStream_ || !logStream_->metaCast("CCLogStream") ||
      !faultData_ || !faultData_->metaCast("CCDataStream")) {
    return false;
  }

  captureFault_ = appleFaultStream(faultData_, workQueue_);
  if (!captureFault_ || !captureFault_->metaCast("CCFaultReporter")) return false;

  fault_ = appleFaultReporter(captureFault_);
  return fault_ != nullptr && fault_->metaCast("CommonFaultReporter") != nullptr;
}

void Sm8750AirLinkController::stopReporting()
{
  if (fault_) {
    fault_->release();
    fault_ = nullptr;
  }
  if (captureFault_) {
    captureFault_->release();
    captureFault_ = nullptr;
  }
  if (faultData_) {
    faultData_->release();
    faultData_ = nullptr;
  }
  if (logStream_) {
    logStream_->release();
    logStream_ = nullptr;
  }
  for (unsigned i = 3u; i-- > 0u;) {
    if (pipeStarted_[i] && pipes_[i]) {
      appleStopPipe(pipes_[i]);
      pipeStarted_[i] = false;
    }
    if (pipes_[i]) {
      pipes_[i]->release();
      pipes_[i] = nullptr;
    }
  }
}

bool Sm8750AirLinkController::getLogPipes(CCPipe **log, CCPipe **event, CCPipe **snapshot)
{
  if (log) *log = reinterpret_cast<CCPipe *>(pipes_[0]);
  if (event) *event = reinterpret_cast<CCPipe *>(pipes_[1]);
  if (snapshot) *snapshot = reinterpret_cast<CCPipe *>(pipes_[2]);
  return log || event || snapshot;
}

IOReturn Sm8750AirLinkController::getHardwareAddress(IOEthernetAddress *address)
{
  if (!address) return kIOReturnBadArgument;
  if (!radio_) return kIOReturnNotReady;
  if (readMacProperty(radio_, "local-mac-address", address)) return kIOReturnSuccess;
  if (readMacProperty(radio_, "sm8750-wifi-mac", address)) return kIOReturnSuccess;
  return kIOReturnNotReady;
}

// Handoff invoked by Sm8750Wifi80211 on SET VIRTUAL_IF_CREATE (IOC 94).
// Always dispatches asynchronously onto getWorkLoop() so awdl0 activation never nests in the ioctl.
int Sm8750AirLinkController::onVirtualIfCreate(void *ctx, const uint8_t mac[6], uint32_t role)
{
  auto *self = static_cast<Sm8750AirLinkController *>(ctx);
  if (!self || !mac || role != sm8750_airlink::kAwdlRole || !sm8750_airlink::isNonZeroMac(mac)) {
    return EINVAL;
  }
  if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) || !self->createLock_ || !self->createWake_) {
    return ENODEV;
  }
  IOLockLock(self->createLock_);
  memcpy(self->pendingMac_, mac, sizeof(self->pendingMac_));
  self->pendingCreate_ = true;
  IOLockUnlock(self->createLock_);
  self->createWake_->interruptOccurred(nullptr, nullptr, 0);
  return 0;
}

void Sm8750AirLinkController::onCreateWake(OSObject *owner, IOInterruptEventSource *, int)
{
  auto *self = static_cast<Sm8750AirLinkController *>(owner);
  if (!self || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) || !self->createLock_) return;

  uint8_t mac[6]{};
  IOLockLock(self->createLock_);
  const bool doCreate = self->pendingCreate_;
  if (doCreate) {
    memcpy(mac, self->pendingMac_, sizeof(mac));
    self->pendingCreate_ = false;
  }
  IOLockUnlock(self->createLock_);
  if (!doCreate) return;

  if (self->awdlInterface_) {
    ether_addr addr{};
    memcpy(addr.octet, mac, sizeof(addr.octet));
    // setMacAddress() keeps IOSkywalkEthernetInterface's hardware address synchronized too.
    const IOReturn macRc = self->awdlInterface_->setMacAddress(addr);
    if (macRc != kIOReturnSuccess) {
      erhai_log::logf("Sm8750AirLinkController: ", "setMacAddress failed (%#x)", static_cast<unsigned>(macRc));
    }
    return;
  }

  IOWorkLoop *loop = self->getWorkLoop();
  if (!loop) return;

  auto *iface = new Sm8750AirLinkInterface;
  if (!iface) {
    self->setProperty("Sm8750AirLinkCreateError", uint32_t(kIOReturnNoMemory), 32);
    return;
  }

  const IOReturn rc = iface->activate(self, loop, mac);
  if (rc == kIOReturnSuccess) {
    self->awdlInterface_ = iface;
    self->setProperty("Sm8750AirLinkState", "awdl0-active");
  } else {
    iface->retire();
    iface->release();
    self->setProperty("Sm8750AirLinkCreateError", uint32_t(rc), 32);
  }
}

// ------------------------------------------------------------------ 12 pure virtuals of IO80211Controller
bool Sm8750AirLinkController::isCommandProhibited(int command)
{
  return !sm8750_airlink::isCommandAllowed(command);
}

SInt32 Sm8750AirLinkController::handleCardSpecific(IO80211SkywalkInterface *, unsigned long, void *, bool)
{
  return kIOReturnUnsupported;
}

IOReturn Sm8750AirLinkController::getDRIVER_VERSION(IO80211SkywalkInterface *, apple80211_version_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!radio_) return kIOReturnNotReady;
  return sm8750_airlink::fillVersionData(out, "Sm8750AirLink 1.0") ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkController::getHARDWARE_VERSION(IO80211SkywalkInterface *, apple80211_version_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!radio_) return kIOReturnNotReady;
  return sm8750_airlink::fillVersionData(out, "Qualcomm WCN7860") ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn Sm8750AirLinkController::getCARD_CAPABILITIES(IO80211SkywalkInterface *, apple80211_capability_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return sm8750_airlink::fillCardCapabilities(out, radio_ != nullptr) ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn Sm8750AirLinkController::getPOWER(IO80211SkywalkInterface *, apple80211_power_data *out)
{
  if (!out) return kIOReturnBadArgument;
  *out = {1u, 1u, {radio_ ? 1u : 0u, 0u, 0u, 0u}};
  return kIOReturnSuccess;
}

IOReturn Sm8750AirLinkController::setPOWER(IO80211SkywalkInterface *, apple80211_power_data *)
{
  // Never power off Sm8750Wifi's STA radio from the AWDL controller.
  return kIOReturnUnsupported;
}

IOReturn Sm8750AirLinkController::getCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!radio_) return kIOReturnNotReady;
  char cc[4]{};
  sm8750_wifi_awdl_get_country(cc);
  return sm8750_airlink::fillCountryCode(out, cc) ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn Sm8750AirLinkController::setCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *)
{
  return kIOReturnUnsupported;
}

IOReturn Sm8750AirLinkController::setGET_DEBUG_INFO(IO80211SkywalkInterface *, apple80211_debug_command *)
{
  return kIOReturnUnsupported;
}

CCLogStream *Sm8750AirLinkController::getLogger() const
{
  baseTookLogger_ = true;
  return reinterpret_cast<CCLogStream *>(logStream_);
}

CommonFaultReporter *Sm8750AirLinkController::getFaultReporterFromDriver()
{
  return reinterpret_cast<CommonFaultReporter *>(fault_);
}
