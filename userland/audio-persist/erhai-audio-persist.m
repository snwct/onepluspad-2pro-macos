// SPDX-License-Identifier: BSD-2-Clause-Patent
// Event-driven LaunchAgent that persists built-in Speaker output volume and
// mute state on CoreAudio property changes and restores them on login or
// device/daemon reconnect.
#import <CoreAudio/CoreAudio.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "AudioPersistState.h"

static const AudioObjectPropertyAddress kDevicesAddr = {
    kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};
static const AudioObjectPropertyAddress kServiceRestartedAddr = {
    kAudioHardwarePropertyServiceRestarted, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};
static const AudioObjectPropertyAddress kVolumeAddr = {
    kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain
};
static const AudioObjectPropertyAddress kMuteAddr = {
    kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain
};

typedef struct {
    char statePath[PATH_MAX];
    AudioDeviceID targetDevice;
} DaemonCtx;

static DaemonCtx gCtx;
static ErhaiAudioPersist gPersist;
static dispatch_queue_t gQueue;
static AudioDeviceID gListenedDevice = kAudioObjectUnknown;
static AudioObjectPropertyListenerBlock gDeviceBlock;
static AudioObjectPropertyListenerBlock gSystemBlock;
static dispatch_source_t gTermSource;
static dispatch_source_t gIntSource;

static AudioDeviceID findSpeaker(void) {
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &kDevicesAddr, 0, NULL, &size) != noErr ||
        size < sizeof(AudioDeviceID)) {
        return kAudioObjectUnknown;
    }
    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(size);
    if (!devs) return kAudioObjectUnknown;
    AudioDeviceID found = kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &kDevicesAddr, 0, NULL, &size, devs) == noErr) {
        const AudioObjectPropertyAddress tAddr = {
            kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
        };
        const AudioObjectPropertyAddress uAddr = {
            kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
        };
        for (UInt32 i = 0; i < count; ++i) {
            UInt32 transport = 0, tSize = sizeof(transport);
            if (AudioObjectGetPropertyData(devs[i], &tAddr, 0, NULL, &tSize, &transport) != noErr ||
                transport != kAudioDeviceTransportTypeBuiltIn) {
                continue;
            }
            CFStringRef uid = NULL;
            UInt32 uSize = sizeof(uid);
            if (AudioObjectGetPropertyData(devs[i], &uAddr, 0, NULL, &uSize, &uid) != noErr || !uid) continue;
            bool match = (CFGetTypeID(uid) == CFStringGetTypeID()) && CFEqual(uid, CFSTR("Speaker"));
            CFRelease(uid);
            if (match && AudioObjectHasProperty(devs[i], &kVolumeAddr)) {
                found = devs[i];
                break;
            }
        }
    }
    free(devs);
    return found;
}

static bool halReadDevice(void *ctx, ErhaiAudioState *out) {
    DaemonCtx *c = (DaemonCtx *)ctx;
    if (c->targetDevice == kAudioObjectUnknown) return false;
    Float32 scalar = 0.0f;
    UInt32 vSize = sizeof(scalar);
    if (AudioObjectGetPropertyData(c->targetDevice, &kVolumeAddr, 0, NULL, &vSize, &scalar) != noErr) return false;
    UInt32 muted = 0, mSize = sizeof(muted);
    if (AudioObjectHasProperty(c->targetDevice, &kMuteAddr) &&
        AudioObjectGetPropertyData(c->targetDevice, &kMuteAddr, 0, NULL, &mSize, &muted) != noErr) {
        return false;
    }
    out->percent = erhai_audio_scalar_to_percent(scalar);
    out->muted = (muted != 0u);
    return true;
}

static bool halWriteDevice(void *ctx, ErhaiAudioState state) {
    DaemonCtx *c = (DaemonCtx *)ctx;
    if (c->targetDevice == kAudioObjectUnknown) return false;
    Float32 scalar = erhai_audio_percent_to_scalar(state.percent);
    UInt32 muted = state.muted ? 1u : 0u;
    bool hasMute = AudioObjectHasProperty(c->targetDevice, &kMuteAddr);
    OSStatus mStatus = noErr, vStatus = noErr;
    if (state.muted && hasMute) {
        mStatus = AudioObjectSetPropertyData(c->targetDevice, &kMuteAddr, 0, NULL, sizeof(muted), &muted);
    }
    vStatus = AudioObjectSetPropertyData(c->targetDevice, &kVolumeAddr, 0, NULL, sizeof(scalar), &scalar);
    if (!state.muted && hasMute) {
        mStatus = AudioObjectSetPropertyData(c->targetDevice, &kMuteAddr, 0, NULL, sizeof(muted), &muted);
    }
    return vStatus == noErr && mStatus == noErr;
}

static bool fsLoadFile(void *ctx, ErhaiAudioState *out) {
    return erhai_audio_load_file(((DaemonCtx *)ctx)->statePath, out);
}

static bool fsSaveFile(void *ctx, ErhaiAudioState state) {
    return erhai_audio_save_file(((DaemonCtx *)ctx)->statePath, state);
}

static void detachDeviceListeners(void) {
    if (gListenedDevice == kAudioObjectUnknown) return;
    (void)AudioObjectRemovePropertyListenerBlock(gListenedDevice, &kVolumeAddr, gQueue, gDeviceBlock);
    (void)AudioObjectRemovePropertyListenerBlock(gListenedDevice, &kMuteAddr, gQueue, gDeviceBlock);
    gListenedDevice = kAudioObjectUnknown;
}

static void attachDeviceListeners(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return;
    if (AudioObjectAddPropertyListenerBlock(dev, &kVolumeAddr, gQueue, gDeviceBlock) != noErr) {
        erhai_audio_persist_service_restarted(&gPersist);
        return;
    }
    if (AudioObjectHasProperty(dev, &kMuteAddr) &&
        AudioObjectAddPropertyListenerBlock(dev, &kMuteAddr, gQueue, gDeviceBlock) != noErr) {
        (void)AudioObjectRemovePropertyListenerBlock(dev, &kVolumeAddr, gQueue, gDeviceBlock);
        erhai_audio_persist_service_restarted(&gPersist);
        return;
    }
    gListenedDevice = dev;
}

static void reconcileSpeaker(void) {
    AudioDeviceID dev = findSpeaker();
    gCtx.targetDevice = dev;
    ErhaiAudioBindResult res = erhai_audio_persist_bind(&gPersist, (uint32_t)dev);
    if (res == ERHAI_AUDIO_BIND_DETACHED) {
        detachDeviceListeners();
    } else if (res == ERHAI_AUDIO_BIND_ATTACHED) {
        detachDeviceListeners();
        attachDeviceListeners(dev);
    }
}

static dispatch_source_t installExitSignal(int sig) {
    signal(sig, SIG_IGN);
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0, gQueue);
    dispatch_source_set_event_handler(src, ^{
        detachDeviceListeners();
        (void)AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDevicesAddr, gQueue, gSystemBlock);
        (void)AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestartedAddr, gQueue, gSystemBlock);
        exit(0);
    });
    dispatch_resume(src);
    return src;
}

int main(void) {
    @autoreleasepool {
        if (!erhai_audio_state_path(getenv("HOME"), gCtx.statePath, sizeof(gCtx.statePath))) return 1;
        gCtx.targetDevice = kAudioObjectUnknown;
        ErhaiAudioOps ops = { halReadDevice, halWriteDevice, fsLoadFile, fsSaveFile };
        erhai_audio_persist_init(&gPersist, ops, &gCtx);
        gQueue = dispatch_queue_create("org.erhai.audio-persist", DISPATCH_QUEUE_SERIAL);
        gDeviceBlock = ^(UInt32 count, const AudioObjectPropertyAddress *addrs) {
            (void)count;
            (void)addrs;
            gCtx.targetDevice = gListenedDevice;
            (void)erhai_audio_persist_on_change(&gPersist, (uint32_t)gListenedDevice);
        };
        gSystemBlock = ^(UInt32 count, const AudioObjectPropertyAddress *addrs) {
            for (UInt32 i = 0; i < count; ++i) {
                if (addrs[i].mSelector == kAudioHardwarePropertyServiceRestarted) {
                    detachDeviceListeners();
                    erhai_audio_persist_service_restarted(&gPersist);
                    break;
                }
            }
            reconcileSpeaker();
        };
        gTermSource = installExitSignal(SIGTERM);
        gIntSource = installExitSignal(SIGINT);
        (void)AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDevicesAddr, gQueue, gSystemBlock);
        (void)AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestartedAddr, gQueue, gSystemBlock);
        dispatch_async(gQueue, ^{ reconcileSpeaker(); });
        dispatch_main();
    }
    return 0;
}
