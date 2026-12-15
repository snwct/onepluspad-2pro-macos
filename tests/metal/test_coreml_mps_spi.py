# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run CoreML/Espresso URL and IOSurface buffer SPIs against Metal.framework and IOSurface."""
from pathlib import Path
import subprocess
import sys

from submit_frontend import between, frontend_source

out, sdk = map(Path, sys.argv[1:])
frontend = frontend_source()
nb_buffer = between(frontend, '@implementation NBBuffer {', '\n@end')
nb_heap = between(frontend, '@implementation NBHeap {', '\n@end')
nb_device = between(frontend, '@implementation NBDeviceMethods', '\n@end')
reg_block = between(frontend, 'Class cls=objc_allocateClassPair(base,"NativeBridgeMetalDevice",0);', 'class_addProtocol(cls,@protocol(MTLDevice));')
assert 'supportsBufferWithIOSurface' not in nb_heap, 'MTLDevice SPI must not live on NBHeap'
assert 'newBufferWithIOSurface:' not in nb_heap, 'MTLDevice SPI must not live on NBHeap'
assert reg_block.index('NBDeviceMethods') < reg_block.index('class_addMethod(') < reg_block.index('installAnswers(cls);'), (
    'NBDeviceMethods must be registered before installAnswers(cls)'
)

program = out / 'coreml-mps-spi.mm'
program.write_text('''
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <unistd.h>

struct NmbDevice {};
struct NmbBuffer {
    void *base;
    uint64_t length;
    void (*release)(void *, void *, uint64_t);
    void *context;
};

static NmbDevice gDevStorage, *gDevice = &gDevStorage;
static NSString *gLastFilePath;
static unsigned gFileLoads, gNoCopyCalls, gSurfaceReleases;
static void *gLastNoCopyBase;
static uint64_t gLastNoCopyLen;
static std::atomic<uint64_t> gSurfaceImportsMade{0};
static int gFailNoCopyCount = 0;
static bool gLastDeviceOom = false;
static bool gRelieveReturns = false;
static unsigned gRelieveCalls = 0;
static bool nmb_last_error_is_device_oom(void) { return gLastDeviceOom; }
static bool relieveMemoryForOom() { ++gRelieveCalls; return gRelieveReturns; }

static NSError *nbError(NSString *why) {
    return [NSError errorWithDomain:@"NativeAdrenoMetal" code:1 userInfo:@{NSLocalizedDescriptionKey: why ?: @"error"}];
}
static NSString *lastError() { return @"mock no-copy error"; }
static void NBLOG(NSString *, ...) {}

static uint64_t nmb_buffer_length(const NmbBuffer *b) { return b ? b->length : 0; }
static void nmb_buffer_release(NmbBuffer *b) {
    if (!b) return;
    if (b->release) b->release(b->context, b->base, b->length);
    delete b;
}
static NmbBuffer *nmb_buffer_new_no_copy_releasing(
    NmbDevice *, void *pointer, uint64_t length, uint64_t,
    void (*release)(void *, void *, uint64_t), void *context) {
    ++gNoCopyCalls;
    gLastNoCopyBase = pointer;
    gLastNoCopyLen = length;
    if (gFailNoCopyCount > 0) { --gFailNoCopyCount; return nullptr; }
    return new NmbBuffer{pointer, length, release, context};
}
static void releaseSurface(void *context, void *, uint64_t) {
    ++gSurfaceReleases;
    CFRelease((IOSurfaceRef)context);
}

''' + between(frontend, 'template<typename Fn>\nstatic auto retryOnDeviceOom(', '\ntemplate<typename Fn>\nstatic uint64_t retryPurgeableOnDeviceOom(') + '''
''' + between(frontend, 'static bool validateIOSurfaceBacking(', '\nstatic NBBuffer *surfaceBuffer(') + '''

@interface NBBuffer : NSObject
@property(nonatomic) NmbBuffer *handle;
@property(nonatomic) MTLResourceOptions options;
@property(nonatomic) IOSurfaceRef importedSurface;
@property(nonatomic) NSUInteger surfaceLength;
@end
@implementation NBBuffer
- (void)dealloc { nmb_buffer_release(_handle); }
''' + between(nb_buffer, '- (NSUInteger)length ', '\n- (void *)contents ') + '''
''' + between(nb_buffer, '- (NSUInteger)allocatedSize ', '\nNB_RESOURCE_SPI') + '''
@end

@interface FakeDevice : NSObject
@end
@implementation FakeDevice
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    ++gFileLoads;
    gLastFilePath = [path copy];
    if (error) *error = nil;
    return (id<MTLLibrary>)[NSObject new];
}
''' + between(nb_device, '- (BOOL)supportsBufferWithIOSurface', '\n- (id<MTLTexture>)newTextureWithDescriptor:') + '''
''' + between(nb_device, '- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:', '\n- (id<MTLLibrary>)newDefaultLibraryWithBundle:') + '''
@end

static BOOL mockFlagFalse(id, SEL) { return NO; }

int main() {
    @autoreleasepool {
        FakeDevice *dev = [FakeDevice new];

        // 1. newLibraryWithURL:error: accepts file:// and scheme-less local path URLs (Espresso), rejects non-file/host/empty/nil.
        NSError *err = nil;
        NSURL *fileURL = [NSURL fileURLWithPath:@"/tmp/example.metallib"];
        assert([dev newLibraryWithURL:fileURL error:&err] != nil && err == nil);
        assert(gFileLoads == 1 && [gLastFilePath isEqualToString:@"/tmp/example.metallib"]);

        NSURL *espressoURL = [NSURL URLWithString:@"/System/Library/PrivateFrameworks/Espresso.framework/Versions/Current/Resources/default.metallib"];
        assert(!espressoURL.isFileURL && espressoURL.scheme == nil && espressoURL.host == nil);
        assert([dev newLibraryWithURL:espressoURL error:&err] != nil && err == nil);
        assert(gFileLoads == 2 && [gLastFilePath isEqualToString:@"/System/Library/PrivateFrameworks/Espresso.framework/Versions/Current/Resources/default.metallib"]);

        NSURL *nonFileURL = [NSURL URLWithString:@"mem:///default.metallib"];
        assert([dev newLibraryWithURL:nonFileURL error:&err] == nil && err != nil);
        err = nil;
        NSURL *schemeRelativeURL = [NSURL URLWithString:@"//remote-host/default.metallib"];
        assert(!schemeRelativeURL.isFileURL && schemeRelativeURL.scheme == nil && schemeRelativeURL.host.length > 0);
        assert([dev newLibraryWithURL:schemeRelativeURL error:&err] == nil && err != nil);
        err = nil;
        assert([dev newLibraryWithURL:nil error:&err] == nil && err != nil);
        err = nil;
        assert([dev newLibraryWithURL:[NSURL URLWithString:@""] error:&err] == nil && err != nil);
        assert(gFileLoads == 2);

        // 2. supportsBufferWithIOSurface + newBufferWithIOSurface: + NBBuffer length/allocatedSize/iosurface.
        assert([dev supportsBufferWithIOSurface] == YES);
        assert([dev newBufferWithIOSurface:nullptr] == nil);

        NBBuffer *plainBuf = [NBBuffer new];
        plainBuf.handle = new NmbBuffer{nullptr, 256, nullptr, nullptr};
        assert([plainBuf iosurface] == nullptr);
        assert([plainBuf length] == 256 && [plainBuf allocatedSize] == 256);

        NSDictionary *props = @{
            (__bridge id)kIOSurfaceWidth: @384,
            (__bridge id)kIOSurfaceHeight: @1,
            (__bridge id)kIOSurfaceBytesPerElement: @4,
            (__bridge id)kIOSurfaceBytesPerRow: @1536,
            (__bridge id)kIOSurfaceAllocSize: @1536,
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        assert(surf != nullptr);
        const size_t page = (size_t)getpagesize();
        const size_t allocSize = IOSurfaceGetAllocSize(surf);
        const size_t expectedBytes = (allocSize + page - 1) & ~(page - 1);
        assert(allocSize == 1536 && allocSize < expectedBytes);
        const CFIndex rcInit = CFGetRetainCount(surf);
        {
            @autoreleasepool {
                id<MTLBuffer> sbuf1 = [dev newBufferWithIOSurface:surf];
                id<MTLBuffer> sbuf2 = [dev newBufferWithIOSurface:surf];
                assert(sbuf1 != nil && sbuf2 != nil && sbuf1 != sbuf2);
                assert(gNoCopyCalls == 2 && gSurfaceImportsMade.load() == 2);
                assert(gLastNoCopyBase == IOSurfaceGetBaseAddress(surf) && gLastNoCopyLen == expectedBytes);
                assert([(NBBuffer *)sbuf1 length] == allocSize && [(NBBuffer *)sbuf1 allocatedSize] == expectedBytes);
                assert([(NBBuffer *)sbuf1 iosurface] == surf && [(NBBuffer *)sbuf2 iosurface] == surf);
                assert(CFGetRetainCount(surf) == rcInit + 2);

                // Non-OOM failure must balance CFRetain(surf) without relief/retry and return nil.
                const CFIndex rcBeforeFail = CFGetRetainCount(surf);
                const unsigned callsBeforeFail = gNoCopyCalls;
                gFailNoCopyCount = 1;
                gLastDeviceOom = false;
                gRelieveReturns = true;
                gRelieveCalls = 0;
                assert([dev newBufferWithIOSurface:surf] == nil);
                assert(gNoCopyCalls == callsBeforeFail + 1 && gRelieveCalls == 0);
                assert(CFGetRetainCount(surf) == rcBeforeFail);

                // Device OOM with nothing reclaimed must NOT retry and must keep CFRetain balanced.
                gFailNoCopyCount = 2;
                gLastDeviceOom = true;
                gRelieveReturns = false;
                gRelieveCalls = 0;
                assert([dev newBufferWithIOSurface:surf] == nil);
                assert(gNoCopyCalls == callsBeforeFail + 2 && gRelieveCalls == 1);
                assert(CFGetRetainCount(surf) == rcBeforeFail);

                // Persistent device OOM after relief retries once (2 attempts) and balances both CFRetains.
                gFailNoCopyCount = 2;
                gLastDeviceOom = true;
                gRelieveReturns = true;
                gRelieveCalls = 0;
                assert([dev newBufferWithIOSurface:surf] == nil);
                assert(gNoCopyCalls == callsBeforeFail + 4 && gRelieveCalls == 1);
                assert(CFGetRetainCount(surf) == rcBeforeFail);

                // Transient device OOM recovered on attempt 1 retains surf exactly once for the returned buffer.
                gFailNoCopyCount = 1;
                gLastDeviceOom = true;
                gRelieveReturns = true;
                gRelieveCalls = 0;
                id<MTLBuffer> sbuf3 = [dev newBufferWithIOSurface:surf];
                assert(sbuf3 != nil && gNoCopyCalls == callsBeforeFail + 6 && gRelieveCalls == 1);
                assert(CFGetRetainCount(surf) == rcBeforeFail + 1);
                gFailNoCopyCount = 0;
                gLastDeviceOom = false;
            }
        }
        assert(gSurfaceReleases == 3 && CFGetRetainCount(surf) == rcInit);
        CFRelease(surf);

        // 3. Verify ObjC type encodings against Metal.framework protocols and NBDeviceMethods-before-installAnswers precedence.
        Protocol *devSPI = objc_getProtocol("MTLDeviceSPI");
        assert(devSPI != nil);
        auto checkProto = [](Protocol *proto, Class cls, const char *name, bool required) {
            SEL s = sel_registerName(name);
            objc_method_description d = protocol_getMethodDescription(proto, s, required, YES);
            Method m = class_getInstanceMethod(cls, s);
            assert(d.types != nullptr && m != nullptr && strcmp(d.types, method_getTypeEncoding(m)) == 0);
        };
        checkProto(devSPI, [FakeDevice class], "supportsBufferWithIOSurface", true);
        checkProto(devSPI, [FakeDevice class], "newBufferWithIOSurface:", false);
        Protocol *bufSPI = objc_getProtocol("MTLBufferSPI");
        assert(bufSPI != nil);
        checkProto(bufSPI, [NBBuffer class], "iosurface", true);

        Class base = objc_getClass("_MTLDevice");
        assert(base != Nil);
        Class sub = objc_allocateClassPair(base, "NBTestDeviceOrder", 0);
        assert(sub != Nil);
        SEL supSel = sel_registerName("supportsBufferWithIOSurface");
        Method fm = class_getInstanceMethod([FakeDevice class], supSel);
        assert(class_addMethod(sub, supSel, method_getImplementation(fm), method_getTypeEncoding(fm)));
        // Mirrors installAnswers(cls): subsequent class_addMethod must not overwrite NBDeviceMethods.
        assert(!class_addMethod(sub, supSel, (IMP)mockFlagFalse, "B16@0:8"));
        objc_registerClassPair(sub);
        id inst = [sub new];
        assert(((BOOL (*)(id, SEL))objc_msgSend)(inst, supSel) == YES);
    }
    return 0;
}
''')
exe = out / 'coreml-mps-spi'
subprocess.run(['xcrun', 'clang++', '-isysroot', sdk, '-std=c++17', '-fobjc-arc', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all', program,
                '-framework', 'Foundation', '-framework', 'IOSurface', '-framework', 'Metal', '-o', exe], check=True)
subprocess.run([exe], check=True)
