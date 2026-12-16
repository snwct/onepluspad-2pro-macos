// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "CoverAttach.h"
class IOService;
namespace erhaiuart {
bool setupPins();
bool pollGpioIrqAttach(IOService *owner, bool currentlyPowered);
bool gpioIrqsLive();
bool detectIrqLive();
bool hallIrqLive();
void setGpioPowered(bool powered);
void suspendGpioIrqs();
bool resumeGpioIrqs();
erhaiwire::GpioIrqState::Events serviceGpioIrqs();
uint64_t detectIrqCount();
uint64_t hallIrqCount();
bool detected();
int hallOpen();
bool start(IOService *owner);
void power(bool enabled);
bool stop();
void publishDma(IOService *owner);
unsigned read(uint8_t *out,unsigned capacity);
struct RxIrqObservation {
    unsigned statusBits, errorBits, errorReads, overrunReads;
};
RxIrqObservation rxIrqs();
struct PadSamples {
    unsigned low,high,changes,last;
    void add(unsigned level) {
        if(low || high)changes+=(last!=level);
        if(level)++high;else ++low;
        last=level;
    }
};
struct PinConfigSamples {
    unsigned first,last,changes;
    void add(unsigned config,bool initial) {
        if(initial)first=config;
        else if(config!=last)++changes;
        last=config;
    }
};
struct TxObservation {
    unsigned bytes,elapsedUs,irqAfterClear,irqAtEnd,geniStatus,command,gpLength,fifo,ios;
    unsigned txCtl,rxCtl,directionCtl,supplyCtl,directionBefore,directionHigh,directionLow;
    unsigned ioMacro,outputControl,txCfg,wordLength,pack0,pack1;
    unsigned forceDefault,clkCtrlRo,cgc,loopback,manualRfr,sIrqEnable;
    unsigned dmaStatus,dmaLenIn;
    PadSamples txPad,rxPad,directionPad,supplyPad;
    PinConfigSamples dirConfigs,supplyConfigs;
    unsigned directionLatchLow,supplyLatchLow;
    unsigned padFirstUs,padLastUs,padMaxGapUs,highToCmdUs,highToDmaUs,doneToLowUs;
    bool done,dmaDone;
};
bool send(const uint8_t *bytes,unsigned size,void (*drainRx)(),TxObservation *observation);
uint64_t milliseconds();
unsigned generation();
void notify();
void wait(unsigned observed,unsigned timeoutMs);
unsigned irqCount();
}
