// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <cstdio>
#include "bridge/NativeMetalObjects.h"

#define NBLOG(...) ((void)0)
struct NmbBuffer {};
struct NmbTexture { NmbTextureDescriptor descriptor; };
static unsigned viewCalls, externalBuffers, surfaceImports;

#include "view_formats.inc"

// The base descriptor has no storage for these runtime facts. Keep the same fixture runnable on the base.
template<typename Descriptor>
static auto describeParentRange(Descriptor &d, uint64_t level, uint64_t slice, int)
    -> decltype((void)(d.parent_relative_level = level), (void)(d.parent_relative_slice = slice)) {
    d.parent_relative_level = level;
    d.parent_relative_slice = slice;
}
template<typename Descriptor>
static void describeParentRange(Descriptor &, uint64_t, uint64_t, long) {}

static NmbTexture *alias(NmbTexture *src, uint64_t format, uint64_t type, const uint64_t *levels,
                         const uint64_t *slices, uint64_t swizzle) {
    ++viewCalls;
    if (levels && (!levels[1] || levels[0] >= src->descriptor.levels || levels[1] > src->descriptor.levels - levels[0])) return nullptr;
    if (slices && (!slices[1] || slices[0] >= src->descriptor.array_length ||
                   slices[1] > src->descriptor.array_length - slices[0] ||
                   (type == MTLTextureType2D && slices[1] != 1))) return nullptr;
    NmbTexture *view = new NmbTexture{src->descriptor};
    describeParentRange(view->descriptor, levels ? levels[0] : 0, slices ? slices[0] : 0, 0);
    view->descriptor.format = format;
    view->descriptor.type = type;
    view->descriptor.swizzle = swizzle;
    if (levels) view->descriptor.levels = levels[1];
    if (slices) view->descriptor.array_length = slices[1];
    return view;
}

NmbTexture *nmb_texture_new_view(NmbTexture *src, uint64_t format, uint64_t type, const uint64_t levels[2],
                                 const uint64_t slices[2], bool whole) {
    return alias(src, format, whole ? src->descriptor.type : type, levels, slices, src->descriptor.swizzle);
}
NmbTexture *nmb_texture_new_view_swizzle(NmbTexture *src, uint64_t format, uint64_t type, const uint64_t levels[2],
                                        const uint64_t slices[2], uint64_t swizzle) {
    return alias(src, format, type, levels, slices, swizzle);
}
void nmb_texture_describe(const NmbTexture *texture, NmbTextureDescriptor *out) { *out = texture->descriptor; }
NmbTexture *nmb_texture_new_on_buffer(NmbBuffer *, const NmbTextureDescriptor *d, uint64_t, uint64_t, bool) {
    ++externalBuffers;
    return new NmbTexture{*d};
}
NmbTexture *nmb_texture_new_linear(NmbBuffer *, const NmbTextureDescriptor *d, uint64_t, uint64_t, uint64_t) {
    ++externalBuffers;
    return new NmbTexture{*d};
}

@interface NBBuffer : NSObject
@property(nonatomic) NmbBuffer *handle;
@end
@implementation NBBuffer
@end
@interface NBBuffer (LinearTexture)
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
                                    bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image;
@end
@interface NBTexture : NSObject
@property(nonatomic) NmbTexture *handle;
@property(nonatomic) NmbTextureDescriptor descriptor;
@property(nonatomic) uint32_t pvrtc;
@property(nonatomic,strong) NBBuffer *buffer;
@property(nonatomic,strong) id<MTLTexture> parent;
@property(nonatomic) IOSurfaceRef surface;
@property(nonatomic) NSUInteger surfacePlane;
@property(nonatomic) BOOL ycbcrInPlace;
@property(nonatomic) NSUInteger offset, rowBytes;
- (void)countUse;
@end
@implementation NBTexture
- (void)dealloc { delete _handle; if (_surface) CFRelease(_surface); }
- (void)countUse {}
#include "view_methods.inc"
@end
@protocol TextureStorageOrigin
- (id<MTLResource>)rootResource;
@end
@interface SurfaceFactory : NSObject
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
@end
static void refuseSurface(unsigned, IOSurfaceRef, MTLTextureDescriptor *, NSUInteger, uintptr_t, size_t) {}
static bool textureDescriptor(MTLTextureDescriptor *d, NmbTextureDescriptor *out) {
    if (!d) return false;
    *out = {};
    out->format = isPvrtc(d.pixelFormat) ? pvrtcCarrier(d.pixelFormat) : d.pixelFormat;
    return true;
}
#include "view_external.inc"

static int failures;
static void check(bool passed, const char *message) {
    if (!passed) { fprintf(stderr, "%s\n", message); ++failures; }
}

static NBTexture *source(MTLPixelFormat format, uint32_t pvrtc = 0) {
    NBTexture *t = [NBTexture new];
    NmbTextureDescriptor descriptor{};
    descriptor.type = MTLTextureType2DArray;
    descriptor.format = format;
    descriptor.levels = 7;
    descriptor.array_length = 4;
    t.descriptor = descriptor;
    t.handle = new NmbTexture{descriptor};
    t.pvrtc = pvrtc;
    return t;
}

static id<MTLResource> root(id<MTLTexture> texture) {
    return [(id<TextureStorageOrigin>)texture rootResource];
}

static void checkParentRange(id<MTLTexture> texture, NSUInteger level, NSUInteger slice, const char *message) {
    check([texture respondsToSelector:@selector(parentRelativeLevel)] &&
          [texture respondsToSelector:@selector(parentRelativeSlice)] &&
          texture.parentRelativeLevel == level && texture.parentRelativeSlice == slice, message);
}

int main() {
    @autoreleasepool {
        NBTexture *base = source(MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> metal = (id<MTLTexture>)base;
        NBBuffer *buffer = [NBBuffer new];
        id<MTLTexture> ordinary = [metal newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        check(ordinary.pixelFormat == MTLPixelFormatRGBA8Unorm, "the ordinary format-only view must still work");
        checkParentRange(metal, 0, 0, "an owned texture must report zero parent-relative offsets");
        check([metal respondsToSelector:@selector(rootResource)] && root(metal) == nil, "owned texture must have a nil root");
        base.buffer = buffer;
        check([metal respondsToSelector:@selector(rootResource)] && root(metal) == (id)buffer, "buffer texture must report its buffer");
        check([ordinary respondsToSelector:@selector(rootResource)] && root(ordinary) == metal, "view must report its immediate source");
        id<MTLTexture> bufferView = [metal newTextureViewWithPixelFormat:metal.pixelFormat];
        id<MTLTexture> nested = [bufferView newTextureViewWithPixelFormat:bufferView.pixelFormat];
        check([nested respondsToSelector:@selector(rootResource)] && root(nested) == bufferView, "nested view must report its immediate source");

        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString *)kIOSurfaceWidth: @16, (__bridge NSString *)kIOSurfaceHeight: @16,
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        });
        if (!surface) return 2;
        base.surface = surface; // The texture owns it.
        base.surfacePlane = 1;
        base.ycbcrInPlace = YES;
        check([metal respondsToSelector:@selector(rootResource)] && root(metal) == nil, "IOSurface texture must not expose its import buffer");
        check(metal.iosurfacePlane == 1, "IOSurface texture must report its requested surface plane");
        id<MTLTexture> surfaceView = [metal newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        check(surfaceView.iosurface == surface && surfaceView.iosurfacePlane == 1 && [(NBTexture *)surfaceView ycbcrInPlace],
              "view over IOSurface texture must preserve iosurfacePlane and ycbcrInPlace");

        MTLTextureViewDescriptor *desc = [MTLTextureViewDescriptor new];
        const bool hasDescriptor = [metal respondsToSelector:@selector(newTextureViewWithDescriptor:)];
        check(hasDescriptor && [metal newTextureViewWithDescriptor:desc] != nil, "the stock default descriptor must create a view");
        desc.pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        desc.textureType = MTLTextureType2D;
        desc.levelRange = NSMakeRange(1, 2);
        desc.sliceRange = NSMakeRange(2, 1);
        desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        // The range overload lets the two public getters fail independently when the descriptor selector is missing.
        id<MTLTexture> ranged = hasDescriptor ? [metal newTextureViewWithDescriptor:desc] :
            [metal newTextureViewWithPixelFormat:desc.pixelFormat textureType:desc.textureType
                   levels:desc.levelRange slices:desc.sliceRange swizzle:desc.swizzle];
        checkParentRange(ranged, 1, 2, "the first view must expose level 1 and slice 2");
        MTLTextureViewDescriptor *child = [desc copy];
        child.levelRange = NSMakeRange(1, 1);
        child.sliceRange = NSMakeRange(0, 1);
        id<MTLTexture> rangedChild = hasDescriptor ? [ranged newTextureViewWithDescriptor:child] :
            [ranged newTextureViewWithPixelFormat:child.pixelFormat textureType:child.textureType
                    levels:child.levelRange slices:child.sliceRange swizzle:child.swizzle];
        checkParentRange(rangedChild, 1, 0, "the nested view must report offsets relative to the immediate parent");
        check([rangedChild respondsToSelector:@selector(rootResource)] && root(rangedChild) == ranged,
              "the nested descriptor view must report its immediate parent");
        check(ranged.iosurfacePlane == 1 && rangedChild.iosurfacePlane == 1 &&
              [(NBTexture *)ranged ycbcrInPlace] && [(NBTexture *)rangedChild ycbcrInPlace],
              "descriptor views must preserve iosurfacePlane and ycbcrInPlace through nested views");
        if (hasDescriptor) {
            MTLTextureViewDescriptor *absent = nil;
            check([metal newTextureViewWithDescriptor:absent] == nil, "nil descriptor must be refused");
            NmbTextureDescriptor facts = [(NBTexture *)ranged descriptor];
            check(ranged && facts.levels == 2 && facts.array_length == 1 && facts.format == desc.pixelFormat &&
                  facts.type == desc.textureType && facts.swizzle == packedSwizzle(desc.swizzle),
                  "descriptor must forward format, type, both ranges and all swizzle channels");
            desc.levelRange = NSMakeRange(7, 1);
            check([metal newTextureViewWithDescriptor:desc] == nil, "an out-of-bounds mip range must be refused");
            desc.levelRange = NSMakeRange(0, 1);
            desc.sliceRange = NSMakeRange(0, 2);
            check([metal newTextureViewWithDescriptor:desc] == nil, "a 2D view cannot take two slices");
        }

        // MTLPixelFormat.h's public enum values still travel over the ABI.
        constexpr MTLPixelFormat linear = (MTLPixelFormat)166; // PVRTC_RGBA_4BPP
        constexpr MTLPixelFormat srgb = (MTLPixelFormat)167; // PVRTC_RGBA_4BPP_sRGB
        id<MTLTexture> pv = (id<MTLTexture>)source(MTLPixelFormatRGBA8Unorm, linear);
        const unsigned before = viewCalls;
        NSRange first = NSMakeRange(0, 1);
        // PVRTC is decoded into an RGBA8 carrier; its views and external storage take the carrier format and stay usable.
        check([pv newTextureViewWithPixelFormat:linear].pixelFormat == MTLPixelFormatRGBA8Unorm, "a PVRTC view takes the carrier format");
        check([pv newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm] != nil, "the carrier can be viewed as RGBA8");
        check([metal newTextureViewWithPixelFormat:linear].pixelFormat == MTLPixelFormatRGBA8Unorm,
              "a regular texture viewed as PVRTC takes the carrier format");
        check([pv newTextureViewWithPixelFormat:srgb textureType:MTLTextureType2D levels:first slices:first] != nil,
              "the ranged overload maps PVRTC to the carrier");
        check([pv newTextureViewWithPixelFormat:srgb textureType:MTLTextureType2D levels:first slices:first swizzle:desc.swizzle] != nil,
              "the swizzled overload maps PVRTC to the carrier");
        if (hasDescriptor) {
            desc.pixelFormat = srgb;
            desc.sliceRange = first;
            check([pv newTextureViewWithDescriptor:desc] != nil, "the descriptor overload maps PVRTC to the carrier");
        }
        check(viewCalls == before + (hasDescriptor ? 6 : 5), "every PVRTC view reaches the bridge");

        MTLTextureDescriptor *data = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:linear width:16 height:16 mipmapped:NO];
        check(textureOnBuffer(buffer, data, 0, 64, false).descriptor.format == pvrtcCarrier(linear),
              "external buffer PVRTC takes the carrier format");
        check([buffer newLinearTextureWithDescriptor:data offset:0 bytesPerRow:64 bytesPerImage:1024] != nil,
              "linear buffer PVRTC stays usable");
        SurfaceFactory *factory = [SurfaceFactory new];
        [factory newTextureWithDescriptor:data iosurface:surface plane:0];
        check(externalBuffers == 2 && surfaceImports == 1, "external PVRTC reaches its storage");
        data.pixelFormat = MTLPixelFormatRGBA8Unorm;
        check(textureOnBuffer(buffer, data, 0, 64, false).descriptor.format == MTLPixelFormatRGBA8Unorm,
              "valid external RGBA storage must remain usable");
    }
    return failures ? 1 : 0;
}
