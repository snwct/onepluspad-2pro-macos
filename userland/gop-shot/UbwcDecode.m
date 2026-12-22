// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decode raw SM8750 UBWC 5.0 BGRA8 scanout payload to tightly packed RGBX8 via Adreno 830 Metal blit.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "Pixels.h"

int gop_shot_decode_ubwc5(const uint8_t *payload, size_t payload_bytes,
                          uint32_t width, uint32_t height, uint8_t *out_rgbx)
{
    if (!payload || !out_rgbx || !width || !height)
        return EINVAL;
    size_t expected = 0;
    if (gop_shot_ubwc5_payload_bytes(width, height, &expected) != 0 || payload_bytes != expected)
        return EPROTO;

    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device)
            return ENODEV;

        const size_t px_pitch = (((size_t)width * 4u + 255u) / 256u) * 256u;
        const size_t row_bytes = (size_t)width * 4u;
        const size_t dst_bytes = row_bytes * (size_t)height;

        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width),
            (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @(4u),
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(px_pitch),
            (__bridge NSString *)kIOSurfaceAllocSize: @(payload_bytes),
            (__bridge NSString *)kIOSurfacePixelFormat: @(GOP_SHOT_BGRA8),
            (__bridge NSString *)kIOSurfaceCacheMode: @(0x400u),  // kIOMapWriteCombineCache
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf)
            return ENOMEM;

        int err = 0;
        if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
            CFRelease(surf);
            return EIO;
        }
        void *base = IOSurfaceGetBaseAddress(surf);
        const size_t alloc_size = IOSurfaceGetAllocSize(surf);
        if (!base || alloc_size < payload_bytes) {
            IOSurfaceUnlock(surf, 0, NULL);
            CFRelease(surf);
            return EIO;
        }
        memcpy(base, payload, payload_bytes);
        IOSurfaceUnlock(surf, 0, NULL);
        IOSurfaceSetValue(surf, CFSTR("Sm8750Ubwc5"), kCFBooleanTrue);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> srcTex = [device newTextureWithDescriptor:td iosurface:surf plane:0];
        id<MTLBuffer> dstBuf = [device newBufferWithLength:dst_bytes options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cb = queue ? [queue commandBuffer] : nil;
        id<MTLBlitCommandEncoder> blit = cb ? [cb blitCommandEncoder] : nil;
        if (!srcTex || !dstBuf || !queue || !cb || !blit) {
            CFRelease(surf);
            return ENOMEM;
        }

        [blit copyFromTexture:srcTex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1)
                     toBuffer:dstBuf
            destinationOffset:0
       destinationBytesPerRow:row_bytes
     destinationBytesPerImage:dst_bytes];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            err = EIO;
        } else {
            memcpy(out_rgbx, [dstBuf contents], dst_bytes);
            for (size_t pos = 0; pos < dst_bytes; pos += 4)
                gop_shot_rgbx(out_rgbx + pos, 0);
        }

        CFRelease(surf);
        return err;
    }
}
