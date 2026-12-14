// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Sm8750CameraABI.h"
#include <stddef.h>
namespace sm8750camera {
// Caller holds the service lock. A held slot can never be overwritten by DMA
// or reused until the consumer releases the exact sequence it received.
enum LiveSlotState { slotFree, slotWriting, slotReady, slotHeld };
inline unsigned leaseOldest(LiveSlotState *state, const Sm8750CameraLiveFrame *frames) {
    unsigned best=kSm8750CameraSlots;
    for (unsigned i=0;i<kSm8750CameraSlots;++i)
        if (state[i]==slotReady && (best==kSm8750CameraSlots || frames[i].sequence<frames[best].sequence)) best=i;
    if (best<kSm8750CameraSlots) state[best]=slotHeld;
    return best;
}
inline bool releaseLease(LiveSlotState *state, const Sm8750CameraLiveFrame *frames, const Sm8750CameraLiveReleaseArgs &arg) {
    if (arg.version!=kSm8750CameraLiveVersion || arg.slot>=kSm8750CameraSlots || state[arg.slot]!=slotHeld ||
        frames[arg.slot].sequence!=arg.sequence) return false;
    state[arg.slot]=slotFree;
    return true;
}
static_assert(kSm8750CameraLiveStart==2 && kSm8750CameraLiveStop==3 && kSm8750CameraLiveInfo==4 &&
              kSm8750CameraLiveWait==5 && kSm8750CameraLiveRelease==6, "UserClient method ABI");
static_assert(sizeof(Sm8750CameraLiveStartArgs)==8 && sizeof(Sm8750CameraLiveReleaseArgs)==16, "Request ABI");
static_assert(sizeof(Sm8750CameraLiveFrame)==72 && offsetof(Sm8750CameraLiveFrame,sequence)==48, "Frame ABI");
static_assert(sizeof(Sm8750CameraLiveStatus)==56, "Status ABI");
}

namespace sm8750camera {
// Both SmartSens sensors read out BGGR in the binned modes used here (no mirror or flip,
// 0x3221 = 0, even window start). The Linux reference drivers declare RGGB from Android
// bus captures without a colour target, which swaps red and blue in the software ISP.
constexpr uint32_t kSensorBayer = kSm8750CameraBGGR;
inline bool validAntiBandingHz(uint32_t hz) { return hz == 0u || hz == 50u || hz == 60u; }
inline Sm8750CameraLiveFrame describeLiveFrame(uint32_t sensor, uint32_t slot, uint32_t width, uint32_t height,
    uint32_t bytes, uint32_t exposure, uint32_t gain, uint64_t sequence, uint64_t sof, uint64_t drops) {
    return {kSm8750CameraLiveVersion,sensor,slot,width,height,bytes/height,kSensorBayer,64,
            exposure,gain,1024,bytes,sequence,sof,drops};
}
}
