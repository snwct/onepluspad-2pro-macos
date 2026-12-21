// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread_call.h>
#include "Sm8750Adsp.h"
#include "Sm8750Cdsp.h"
extern "C" void sm8750_adsp_wake_drain(void);

namespace {
constexpr char property[]="ErhaiChargerServiceState";
IOService *owner;
thread_call_t notify;
uint32_t domainState,domainGeneration,sequence;
void notifyClients(thread_call_param_t target,thread_call_param_t) {
    static_cast<IOService *>(target)->messageClients(kIOMessageServicePropertyChange);
}
bool number(OSDictionary *d,const char *key,uint64_t value,unsigned bits){
    OSNumber *n=OSNumber::withNumber(value,bits);
    if(!n)return false;
    bool ok=d->setObject(key,n);n->release();return ok;
}
bool publish(){
    OSDictionary *d=OSDictionary::withCapacity(5);
    bool ok=d && d->setObject("Ready",domainState==0x1fffffffu?kOSBooleanTrue:kOSBooleanFalse) &&
        number(d,"DomainState",domainState,32) && number(d,"StateSequence",sequence,32) &&
        number(d,"ChargerGeneration",domainGeneration,32) && number(d,"UptimeMS",sm8750_adsp_now_ms(),64) &&
        owner->setProperty(property,d);
    if(d)d->release();
    if(!ok)owner->removeProperty(property);
    return ok;
}
}
// All changes come from the DSP thread. QRTR has released its lock here.
// Publish the new level first; arbitrary IOKit observers run off the DSP thread.
extern "C" void erhai_adsp_charger_domain(uint32_t state,uint32_t generation) {
    if(domainState==state && domainGeneration==generation)return;
    domainState=state;domainGeneration=generation;++sequence;
    publish();thread_call_enter(notify);
}
extern "C" void erhai_adsp_charger_transport_lost() {
    erhai_adsp_charger_domain(0,domainGeneration);
}
extern "C" void erhai_adsp_publish_irq(bool attached,uint32_t spi) {
    if(!owner) return;
    OSDictionary *d=OSDictionary::withCapacity(2);
    bool ok=d && d->setObject("Attached",attached?kOSBooleanTrue:kOSBooleanFalse) &&
        number(d,"Spi",spi,32) && owner->setProperty("ErhaiAdspIrq",d);
    if(d)d->release();
    if(!ok)owner->removeProperty("ErhaiAdspIrq");
}

class ErhaiAdsp : public IOService {
    OSDeclareDefaultStructors(ErhaiAdsp);
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider) || owner) return false;
        notify=thread_call_allocate_with_options(notifyClients,this,THREAD_CALL_PRIORITY_KERNEL,THREAD_CALL_OPTIONS_ONCE);
        if(!notify)return false;
        owner=this;
        if(!publish()){owner=nullptr;thread_call_free(notify);notify=nullptr;return false;}
        retain();
        setProperty("IOPlatformWakeAction", 80000u, 32);
        sm8750_adsp_start();
        sm8750_cdsp_start();
        registerService();
        return true;
    }
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (name && name->isEqualTo("IOPlatformWakeAction")) {
            sm8750_adsp_wake_drain();
            return kIOReturnSuccess;
        }
        return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
    }
};
OSDefineMetaClassAndStructors(ErhaiAdsp, IOService)
