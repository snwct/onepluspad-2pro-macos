// SPDX-License-Identifier: BSD-2-Clause-Patent
// System-wide CoreMediaIO camera extension for OnePlus Pad 2 Pro (erhai).
// Bridges Sm8750CameraUserClient ABI 2 live RAW10 frames directly into
// IOSurface-backed BT.709 420v / BGRA CMSampleBuffers for macOS apps.

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach_time.h>
#import <os/log.h>
#import <stdatomic.h>
#include <errno.h>
#include <unistd.h>

#include "ErhaiCameraIsp.h"
#include "Sm8750CameraABI.h"

static os_log_t gLog;

enum {
  kErhaiFormat720p420v = 0,
  kErhaiFormat960p420v = 1,
  kErhaiFormatVga420v = 2,
  kErhaiFormatVgaBgra = 3,
  kErhaiFormatCount = 4,
};

// SC820CS live mode streams at fixed 30 fps (drivers/soc/camera/SmartSens.h, CameraTables.h).
enum {
  kErhaiFps = 30,
  kErhaiPoolBuffers = 24,
  kErhaiTransportBuiltIn = 'bltn', // kIOAudioDeviceTransportTypeBuiltIn
};

typedef struct {
  uint32_t width;
  uint32_t height;
  OSType pixelFormat;
  int is420v;
} ErhaiFormatSpec;

static const ErhaiFormatSpec kFormats[kErhaiFormatCount] = {
    {1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {1280, 960, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {640, 480, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {640, 480, kCVPixelFormatType_32BGRA, 0},
};

static NSString *erhaiSystemCountryCode(void)
{
  // Running under _cmiodalassistants: read system-wide /Library/Preferences/.GlobalPreferences before daemon locale.
  CFPropertyListRef country = CFPreferencesCopyValue(CFSTR("Country"), kCFPreferencesAnyApplication,
                                                     kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (country) {
    NSString *cc = (CFGetTypeID(country) == CFStringGetTypeID()) ? [(__bridge NSString *)country copy] : nil;
    CFRelease(country);
    if (cc.length == 2) return cc;
  }
  CFPropertyListRef localeId = CFPreferencesCopyValue(CFSTR("AppleLocale"), kCFPreferencesAnyApplication,
                                                      kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (localeId) {
    NSString *ident = (CFGetTypeID(localeId) == CFStringGetTypeID()) ? [(__bridge NSString *)localeId copy] : nil;
    CFRelease(localeId);
    if (ident.length) {
      NSString *cc = [[NSLocale localeWithLocaleIdentifier:ident] objectForKey:NSLocaleCountryCode];
      if (cc.length == 2) return cc;
    }
  }
  return [[NSLocale autoupdatingCurrentLocale] objectForKey:NSLocaleCountryCode];
}

static uint32_t erhaiPreferredAntiBandingHz(void)
{
  // Explicit system-wide override: /Library/Preferences/org.erhai.camera.extension.plist (AntiBandingHz: 0, 50, or 60).
  CFPropertyListRef pref = CFPreferencesCopyValue(CFSTR("AntiBandingHz"), CFSTR("org.erhai.camera.extension"),
                                                  kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (pref) {
    int64_t v = -1;
    if (CFGetTypeID(pref) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pref, kCFNumberSInt64Type, &v);
    CFRelease(pref);
    if (v == 0 || v == 50 || v == 60) return (uint32_t)v;
  }
  NSString *cc = erhaiSystemCountryCode();
  if (cc) {
    // Regions on 60 Hz AC mains (IEC World Plugs reference); default 50 Hz elsewhere.
    static NSSet<NSString *> *hz60 = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      hz60 = [NSSet setWithObjects:
          @"US", @"CA", @"MX", @"TW", @"KR", @"PH", @"BR", @"CO", @"PE", @"VE", @"SA",
          @"PA", @"CR", @"DO", @"EC", @"GT", @"HN", @"NI", @"PR", @"SV", @"TT", @"JM",
          @"BS", @"BB", @"BM", @"BZ", @"GY", @"SR", @"GU", @"VI", @"AS", @"MP", @"FM",
          @"MH", @"PW", nil];
    });
    if ([hz60 containsObject:cc.uppercaseString]) return 60u;
  }
  return 50u;
}

static uint64_t erhaiTicksToNs(uint64_t ticks)
{
  static mach_timebase_info_data_t tb = {0, 0};
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    mach_timebase_info(&tb);
  });
  if (!tb.denom) return ticks;
  return (uint64_t)(((__uint128_t)ticks * tb.numer) / tb.denom);
}

static NSDictionary *erhaiTimeDict(CMTime t)
{
  return CFBridgingRelease(CMTimeCopyAsDictionary(t, kCFAllocatorDefault));
}

static BOOL erhaiMakeFormatDescription(const ErhaiFormatSpec *spec, CMFormatDescriptionRef *outDesc)
{
  NSDictionary *ext = nil;
  if (spec->is420v) {
    ext = @{
      (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
          (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
          (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix :
          (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
    };
  }
  OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, spec->pixelFormat,
                                               (int32_t)spec->width, (int32_t)spec->height,
                                               (__bridge CFDictionaryRef)ext, outDesc);
  return st == noErr && *outDesc != NULL;
}

static BOOL erhaiMakePool(const ErhaiFormatSpec *spec, CVPixelBufferPoolRef *outPool)
{
  NSDictionary *poolAttrs = @{
    (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(kErhaiPoolBuffers),
  };
  NSDictionary *pbAttrs = @{
    (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(spec->pixelFormat),
    (__bridge NSString *)kCVPixelBufferWidthKey : @(spec->width),
    (__bridge NSString *)kCVPixelBufferHeightKey : @(spec->height),
    (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
  };
  CVReturn cvr = CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                         (__bridge CFDictionaryRef)pbAttrs, outPool);
  return cvr == kCVReturnSuccess && *outPool != NULL;
}

static void erhaiAttachColorSpace(CVPixelBufferRef pb, int is420v)
{
  if (!is420v) return;
  CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
}

// ----------------------------------------------------------------------------- Stream Source

@interface ErhaiCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
@property(nonatomic, readonly) uint32_t sensor;
- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor;
@end

@implementation ErhaiCameraStreamSource {
  uint32_t _sensor;
  NSArray<CMIOExtensionStreamFormat *> *_formats;
  CMFormatDescriptionRef _descs[kErhaiFormatCount];
  CVPixelBufferPoolRef _pools[kErhaiFormatCount];

  NSObject *_stateLock;
  NSUInteger _activeFormatIndex;
  CMTime _frameDuration;
  CMTime _maxFrameDuration;

  NSObject *_lifecycleLock;
  uint64_t _nextGen;
  _Atomic(uint64_t) _activeGen;
  dispatch_queue_t _captureQueue;
  dispatch_group_t _captureGroup;
}

@synthesize stream = _stream;
@synthesize sensor = _sensor;

- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
{
  self = [super init];
  if (!self) return nil;
  _sensor = sensor;
  _stateLock = [NSObject new];
  _lifecycleLock = [NSObject new];
  _activeFormatIndex = kErhaiFormat720p420v;
  _frameDuration = CMTimeMake(1, kErhaiFps);
  _maxFrameDuration = CMTimeMake(1, kErhaiFps);
  _nextGen = 0;
  atomic_init(&_activeGen, 0);

  dispatch_queue_attr_t qattr =
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
  _captureQueue = dispatch_queue_create("org.erhai.camera.capture", qattr);
  _captureGroup = dispatch_group_create();

  NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray arrayWithCapacity:kErhaiFormatCount];
  for (NSUInteger i = 0; i < kErhaiFormatCount; ++i) {
    if (!erhaiMakeFormatDescription(&kFormats[i], &_descs[i]) || !erhaiMakePool(&kFormats[i], &_pools[i])) {
      os_log_error(gLog, "failed to create format/pool %lu", (unsigned long)i);
      return nil;
    }
    CMIOExtensionStreamFormat *fmt =
        [CMIOExtensionStreamFormat streamFormatWithFormatDescription:_descs[i]
                                                    maxFrameDuration:CMTimeMake(1, kErhaiFps)
                                                    minFrameDuration:CMTimeMake(1, kErhaiFps)
                                                 validFrameDurations:nil];
    [fmts addObject:fmt];
  }
  _formats = [fmts copy];
  _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                streamID:streamID
                                               direction:CMIOExtensionStreamDirectionSource
                                               clockType:CMIOExtensionStreamClockTypeHostTime
                                                  source:self];
  return self;
}

- (void)dealloc
{
  [self stopStreamAndReturnError:NULL];
  for (NSUInteger i = 0; i < kErhaiFormatCount; ++i) {
    if (_descs[i]) CFRelease(_descs[i]);
    if (_pools[i]) CVPixelBufferPoolRelease(_pools[i]);
  }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats
{
  return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyStreamActiveFormatIndex,
      CMIOExtensionPropertyStreamFrameDuration,
      CMIOExtensionPropertyStreamMaxFrameDuration,
      nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  @synchronized(_stateLock) {
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex])
      p.activeFormatIndex = @(_activeFormatIndex);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration])
      p.frameDuration = erhaiTimeDict(_frameDuration);
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration])
      p.maxFrameDuration = erhaiTimeDict(_maxFrameDuration);
  }
  return p;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)outError
{
  // Validate all requested properties before mutating any state so rejected calls stay atomic.
  BOOL setFmt = NO;
  NSUInteger nextFmt = 0;
  if (streamProperties.activeFormatIndex) {
    NSInteger idx = streamProperties.activeFormatIndex.integerValue;
    if (idx < 0 || idx >= kErhaiFormatCount) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setFmt = YES;
    nextFmt = (NSUInteger)idx;
  }
  BOOL setDur = NO;
  if (streamProperties.frameDuration) {
    CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.frameDuration);
    if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setDur = YES;
  }
  BOOL setMaxDur = NO;
  if (streamProperties.maxFrameDuration) {
    CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.maxFrameDuration);
    if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setMaxDur = YES;
  }

  NSMutableDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *changed = [NSMutableDictionary dictionary];
  const CMTime fixedDur = CMTimeMake(1, kErhaiFps);
  @synchronized(_stateLock) {
    if (setFmt) {
      _activeFormatIndex = nextFmt;
      changed[CMIOExtensionPropertyStreamActiveFormatIndex] =
          [CMIOExtensionPropertyState propertyStateWithValue:@(_activeFormatIndex)];
    }
    if (setDur) {
      // Sensor live mode is fixed at 30 fps; clamp accepted requests to the supported hardware duration.
      _frameDuration = fixedDur;
      changed[CMIOExtensionPropertyStreamFrameDuration] =
          [CMIOExtensionPropertyState propertyStateWithValue:erhaiTimeDict(_frameDuration)];
    }
    if (setMaxDur) {
      _maxFrameDuration = fixedDur;
      changed[CMIOExtensionPropertyStreamMaxFrameDuration] =
          [CMIOExtensionPropertyState propertyStateWithValue:erhaiTimeDict(_maxFrameDuration)];
    }
  }
  if (changed.count) [self.stream notifyPropertiesChanged:changed];
  return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
  (void)client;
  return YES;
}

- (BOOL)isActiveGeneration:(uint64_t)gen
{
  return atomic_load(&_activeGen) == gen;
}

- (BOOL)sleepInterruptibleMs:(uint32_t)totalMs generation:(uint64_t)gen
{
  // 50 ms wake slice (1/5 of Sm8750CameraABI.h LiveWait 250 ms timeout in Sm8750Camera.cpp) so stopStream exits promptly.
  const uint32_t stepMs = 50u;
  for (uint32_t elapsed = 0; elapsed < totalMs; elapsed += stepMs) {
    if (![self isActiveGeneration:gen]) return NO;
    // Interruptible 50 ms step matching 1/5 of Sm8750CameraABI.h LiveWait (250 ms).
    usleep(stepMs * 1000u);
  }
  return [self isActiveGeneration:gen];
}

- (void)captureLoopForGeneration:(uint64_t)gen
{
  uint16_t *linBuf = NULL;
  size_t linCap = 0;
  ErhaiIspDenoiseBuf denoiseBuf = {0};
  uint64_t totalSent = 0;
  uint64_t lastPtsNs = 0;
  unsigned consecutiveOpenFailures = 0;
  unsigned consecutiveReconnects = 0;
  // Bounded busy/reconnect caps matching Sm8750CameraABI.h / Sm8750Camera.cpp 4000 ms live-stop window (8 x 500 ms).
  const unsigned kMaxOpenRetries = 8u;
  const unsigned kMaxReconnects = 3u;

  while ([self isActiveGeneration:gen]) {
    @autoreleasepool {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Camera"));
    if (!service) {
      os_log_error(gLog, "Sm8750Camera IOService not found");
      break;
    }

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || !conn) {
      os_log_error(gLog, "Sm8750Camera IOServiceOpen failed: 0x%x", kr);
      break;
    }

    const uint32_t antiBandingHz = erhaiPreferredAntiBandingHz();
    kern_return_t propKr = IOConnectSetCFProperty(conn, CFSTR("AntiBandingHz"), (__bridge CFNumberRef)@(antiBandingHz));
    if (propKr != KERN_SUCCESS) {
      os_log(gLog, "AntiBandingHz=%u property not applied (0x%x); continuing with kernel default", antiBandingHz, propKr);
    }

    Sm8750CameraLiveStartArgs startArgs = {kSm8750CameraLiveVersion, _sensor};
    kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveStart, &startArgs, sizeof(startArgs), NULL, NULL);
    if (kr != KERN_SUCCESS) {
      IOServiceClose(conn);
      if (kr == kIOReturnBusy && ++consecutiveOpenFailures <= kMaxOpenRetries) {
        if (consecutiveOpenFailures == 1u || consecutiveOpenFailures == kMaxOpenRetries) {
          os_log(gLog, "kSm8750CameraLiveStart(sensor=%u) busy (attempt %u/%u), retrying", _sensor,
                 consecutiveOpenFailures, kMaxOpenRetries);
        }
        if ([self sleepInterruptibleMs:500u generation:gen]) continue;
        break;
      }
      os_log_error(gLog, "kSm8750CameraLiveStart(sensor=%u) failed: 0x%x", _sensor, kr);
      break;
    }

    mach_vm_address_t ringAddr = 0;
    mach_vm_size_t ringLen = 0;
    kr = IOConnectMapMemory64(conn, kSm8750CameraMemoryRing, mach_task_self(), &ringAddr, &ringLen,
                              kIOMapAnywhere | kIOMapReadOnly);
    if (kr != KERN_SUCCESS || !ringAddr) {
      os_log_error(gLog, "IOConnectMapMemory64(ring) failed: 0x%x", kr);
      Sm8750CameraLiveStatus st = {0};
      size_t stSize = sizeof(st);
      IOConnectCallStructMethod(conn, kSm8750CameraLiveStop, NULL, 0, &st, &stSize);
      IOServiceClose(conn);
      break;
    }

    os_log(gLog, "ABI 2 live stream started sensor=%u ring=%llu bytes", _sensor, (unsigned long long)ringLen);

    ErhaiIspAwbState awb = {0};
    erhaiIspDenoiseReset(&denoiseBuf);
    uint64_t sessionSent = 0;
    uint64_t prevSeq = 0;
    BOOL haveSeq = NO;
    BOOL needReconnect = NO;
    BOOL hadDrop = NO;
    NSDictionary *poolAux = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @(kErhaiPoolBuffers)};

    while ([self isActiveGeneration:gen]) {
      @autoreleasepool {
        Sm8750CameraLiveFrame f = {0};
        size_t fSize = sizeof(f);
        kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveWait, NULL, 0, &f, &fSize);
        if (kr == kIOReturnTimeout) continue;
        if (kr != KERN_SUCCESS) {
          if ((kr == kIOReturnNotOpen || kr == kIOReturnAborted) && [self isActiveGeneration:gen]) {
            os_log(gLog, "kSm8750CameraLiveWait interrupted (0x%x); checking stop status before reconnect", kr);
            needReconnect = YES;
          } else {
            os_log_error(gLog, "kSm8750CameraLiveWait failed: 0x%x", kr);
          }
          break;
        }

        const uint64_t offset = (uint64_t)f.slot * kSm8750CameraSlotBytes;
        const BOOL valid = (fSize == sizeof(f) && f.version == kSm8750CameraLiveVersion &&
                            f.slot < kSm8750CameraSlots && f.width >= 8 && f.height >= 8 &&
                            (f.width & 3u) == 0 && (f.height & 1u) == 0 && f.bayer < 4u && f.black < 1023u &&
                            f.stride >= (uint64_t)(f.width / 4u) * 5u &&
                            (uint64_t)f.stride * f.height <= f.bytes &&
                            f.bytes <= kSm8750CameraSlotBytes &&
                            offset <= ringLen && f.bytes <= ringLen - offset);

        if (valid && [self isActiveGeneration:gen]) {
          if (haveSeq && f.sequence > prevSeq + 1u) hadDrop = YES;
          prevSeq = f.sequence;
          haveSeq = YES;
          const size_t need = (size_t)f.width * f.height;
          if (need > linCap) {
            uint16_t *nextBuf = (uint16_t *)realloc(linBuf, need * sizeof(uint16_t));
            if (nextBuf) {
              linBuf = nextBuf;
              linCap = need;
            }
          }

          NSUInteger fmtIdx = kErhaiFormat720p420v;
          CMTime frameDur = CMTimeMake(1, kErhaiFps);
          @synchronized(_stateLock) {
            fmtIdx = _activeFormatIndex;
            frameDur = _frameDuration;
          }
          const ErhaiFormatSpec *spec = &kFormats[fmtIdx];

          CVPixelBufferRef pb = NULL;
          CVReturn cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
              kCFAllocatorDefault, _pools[fmtIdx], (__bridge CFDictionaryRef)poolAux, &pb);

          if (cvr == kCVReturnSuccess && pb && linBuf && linCap >= need) {
            erhaiAttachColorSpace(pb, spec->is420v);
            if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
              uint8_t *p0 = NULL;
              uint8_t *p1 = NULL;
              size_t s0 = 0, s1 = 0;
              if (spec->is420v) {
                p0 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                p1 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                s0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                s1 = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
              } else {
                p0 = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                s0 = CVPixelBufferGetBytesPerRow(pb);
              }

              const uint8_t *rawPtr = (const uint8_t *)(uintptr_t)(ringAddr + offset);
              const float sensorGain = (float)f.gain / (float)(f.gainUnit ? f.gainUnit : 1024u);
              int ispRc = erhaiIspRenderEx(rawPtr, f.bytes, f.width, f.height, f.stride, f.bayer, f.black,
                                           1 /* rotate180 */, linBuf, linCap, &awb, sensorGain, &denoiseBuf,
                                           spec->is420v, p0, s0, p1, s1, spec->width, spec->height);
              CVPixelBufferUnlockBaseAddress(pb, 0);

              if (ispRc == 0) {
                uint64_t hostNs = f.sofTicks ? erhaiTicksToNs(f.sofTicks) : erhaiTicksToNs(mach_absolute_time());
                if (hostNs <= lastPtsNs) hostNs = lastPtsNs + 1000ULL;
                lastPtsNs = hostNs;

                CMSampleTimingInfo timing = {
                    .duration = frameDur,
                    .presentationTimeStamp = CMTimeMake((int64_t)hostNs, 1000000000),
                    .decodeTimeStamp = kCMTimeInvalid,
                };
                CMSampleBufferRef sb = NULL;
                OSStatus st = CMSampleBufferCreateForImageBuffer(
                    kCFAllocatorDefault, pb, true, NULL, NULL, _descs[fmtIdx], &timing, &sb);
                if (st == noErr && sb) {
                  CMIOExtensionStreamDiscontinuityFlags disc = CMIOExtensionStreamDiscontinuityFlagNone;
                  if (sessionSent == 0) disc |= CMIOExtensionStreamDiscontinuityFlagTime;
                  if (hadDrop) {
                    disc |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
                    hadDrop = NO;
                  }
                  [self.stream sendSampleBuffer:sb discontinuity:disc hostTimeInNanoseconds:hostNs];
                  CFRelease(sb);
                  ++sessionSent;
                  ++totalSent;
                  consecutiveOpenFailures = 0;
                  consecutiveReconnects = 0;
                  if (sessionSent == 1 || (sessionSent % 150) == 0) {
                    const double gainX = (double)f.gain / (double)(f.gainUnit ? f.gainUnit : 1024u);
                    os_log_debug(gLog,
                                 "delivered frames=%llu sensor=%u src=%ux%u dst=%ux%u fmt=%lu exp=%u gain=%u(%.2fx) "
                                 "awb=%.2f/%.2f dig=%.2f",
                                 (unsigned long long)totalSent, _sensor, f.width, f.height, spec->width, spec->height,
                                 (unsigned long)fmtIdx, f.exposure, f.gain, gainX, awb.gainR, awb.gainB, awb.digital);
                  }
                } else {
                  hadDrop = YES;
                }
              } else {
                hadDrop = YES;
              }
            } else {
              hadDrop = YES;
            }
            CVPixelBufferRelease(pb);
          } else {
            hadDrop = YES;
            if (pb) CVPixelBufferRelease(pb);
          }
        } else if ([self isActiveGeneration:gen]) {
          hadDrop = YES;
        }

        Sm8750CameraLiveReleaseArgs rel = {kSm8750CameraLiveVersion, f.slot, f.sequence};
        kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveRelease, &rel, sizeof(rel), NULL, NULL);
        if (kr != KERN_SUCCESS) {
          if (kr == kIOReturnNotOpen && [self isActiveGeneration:gen]) {
            needReconnect = YES;
          } else {
            os_log_error(gLog, "kSm8750CameraLiveRelease failed: 0x%x", kr);
          }
          break;
        }
      }
    }

    Sm8750CameraLiveStatus st = {0};
    size_t stSize = sizeof(st);
    kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveStop, NULL, 0, &st, &stSize);
    IOConnectUnmapMemory64(conn, kSm8750CameraMemoryRing, mach_task_self(), ringAddr);
    IOServiceClose(conn);
    os_log(gLog, "ABI 2 live stream stopped sensor=%u sent=%llu stopRc=0x%x state=%u step=%u cleanOff=%u produced=%llu dropped=%llu",
           _sensor, (unsigned long long)sessionSent, kr, st.state, st.failedStep, st.cleanOff,
           (unsigned long long)st.produced, (unsigned long long)st.dropped);

    // Fail closed: stop immediately on unconfirmed teardown, hardware/SMMU/guard fault, or failed sensor stream.
    const BOOL stopOk = (kr == KERN_SUCCESS && stSize == sizeof(st));
    const BOOL hwUnsafe = (!stopOk || !st.cleanOff || st.guardFault || st.smmuFault);
    const BOOL streamFailed = (stopOk && (st.state == kSm8750CameraFailed || st.failedStep != 0));
    if (needReconnect && !hwUnsafe && !streamFailed &&
        ++consecutiveReconnects <= kMaxReconnects && [self isActiveGeneration:gen]) {
      if ([self sleepInterruptibleMs:350u generation:gen]) continue;
    }
    break;
    }
  }

  free(linBuf);
  erhaiIspDenoiseFree(&denoiseBuf);
  // Lock-free CAS avoids acquiring _lifecycleLock while stopStream waits on _captureGroup.
  uint64_t expected = gen;
  atomic_compare_exchange_strong(&_activeGen, &expected, 0);
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
  (void)outError;
  @synchronized(_lifecycleLock) {
    if (atomic_load(&_activeGen) != 0) return YES;
    const uint64_t gen = ++_nextGen;
    os_log(gLog, "startStream sensor=%u gen=%llu", _sensor, (unsigned long long)gen);
    atomic_store(&_activeGen, gen);
    dispatch_group_async(_captureGroup, _captureQueue, ^{
      [self captureLoopForGeneration:gen];
    });
  }
  return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
  // Cover worst-case Sm8750CameraABI.h / Sm8750Camera.cpp teardown (LiveWait 250 ms + LiveStop 4000 ms + clientClose 4000 ms).
  const int64_t stopWaitNs = 9LL * NSEC_PER_SEC;
  @synchronized(_lifecycleLock) {
    if (atomic_exchange(&_activeGen, 0) != 0) {
      os_log(gLog, "stopStream sensor=%u", _sensor);
    }
    if (dispatch_group_wait(_captureGroup, dispatch_time(DISPATCH_TIME_NOW, stopWaitNs)) != 0) {
      os_log_error(gLog, "stopStream sensor=%u timed out waiting for capture teardown", _sensor);
      if (outError) {
        *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:ETIMEDOUT userInfo:nil];
      }
      return NO;
    }
  }
  return YES;
}

@end

// ----------------------------------------------------------------------------- Device Source

@interface ErhaiCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) ErhaiCameraStreamSource *streamSource;
- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor;
@end

@implementation ErhaiCameraDeviceSource

- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
{
  self = [super init];
  if (!self) return nil;
  _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                deviceID:deviceID
                                          legacyDeviceID:deviceID.UUIDString
                                                  source:self];
  _streamSource = [[ErhaiCameraStreamSource alloc] initWithLocalizedName:name
                                                                streamID:streamID
                                                                  sensor:sensor];
  if (!_streamSource) return nil;
  NSError *err = nil;
  if (![_device addStream:_streamSource.stream error:&err]) {
    os_log_error(gLog, "addStream failed: %{public}@", err);
    return nil;
  }
  return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyDeviceModel,
      CMIOExtensionPropertyDeviceTransportType,
      CMIOExtensionPropertyDeviceIsSuspended,
      nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"OnePlus Pad 2 Pro";
  if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType])
    p.transportType = @((uint32_t)kErhaiTransportBuiltIn);
  if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) p.suspended = @NO;
  return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError
{
  (void)deviceProperties;
  (void)outError;
  return YES;
}

@end

// ----------------------------------------------------------------------------- Provider Source

@interface ErhaiCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) ErhaiCameraDeviceSource *frontDevice;
- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue;
@end

@implementation ErhaiCameraProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue
{
  self = [super init];
  if (!self) return nil;
  _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:clientQueue];

  NSUUID *frontDevId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9001-000000000001"];
  NSUUID *frontStrId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9002-000000000001"];
  _frontDevice = [[ErhaiCameraDeviceSource alloc] initWithLocalizedName:@"Front Camera"
                                                               deviceID:frontDevId
                                                               streamID:frontStrId
                                                                 sensor:kSm8750CameraFront];
  if (!_frontDevice) return nil;

  NSError *err = nil;
  if (![_provider addDevice:_frontDevice.device error:&err]) {
    os_log_error(gLog, "addDevice(front) failed: %{public}@", err);
    return nil;
  }
  return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
  (void)outError;
  os_log(gLog, "client connected: %{public}@", client.clientID);
  return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
  os_log(gLog, "client disconnected: %{public}@", client.clientID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyProviderName,
      CMIOExtensionPropertyProviderManufacturer,
      nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                               error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyProviderName]) p.name = @"Erhai Camera";
  if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"OnePlus Pad 2 Pro";
  return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError
{
  (void)providerProperties;
  (void)outError;
  return YES;
}

@end

static ErhaiCameraProviderSource *gProviderSource;

int main(void)
{
  @autoreleasepool {
    gLog = os_log_create("org.erhai.camera.extension", "provider");
    os_log(gLog, "ErhaiCameraExtension starting (uid=%u euid=%u)", (unsigned)getuid(), (unsigned)geteuid());
    // CMIOExtensionProvider.source is weak; retain in a static global so -O3 ARC cannot release it before CFRunLoopRun().
    gProviderSource = [[ErhaiCameraProviderSource alloc] initWithClientQueue:nil];
    if (!gProviderSource) {
      os_log_error(gLog, "failed to initialize ErhaiCameraProviderSource");
      return 1;
    }
    [CMIOExtensionProvider startServiceWithProvider:gProviderSource.provider];
    CFRunLoopRun();
  }
  return 0;
}
