// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercises the exact production YCbCr in-place switch and surface-request predicates
// extracted from userland/metal/NativeMetal/NativeBridgeMetalFrontend.mm.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

using NSUInteger = unsigned long;
enum MTLTextureType : NSUInteger {
    MTLTextureType1D = 0,
    MTLTextureType2D = 2,
    MTLTextureType2DArray = 3,
    MTLTextureTypeCube = 5,
    MTLTextureType3D = 7,
};
enum MTLTextureUsage : NSUInteger {
    MTLTextureUsageUnknown = 0x0000,
    MTLTextureUsageShaderRead = 0x0001,
    MTLTextureUsageShaderWrite = 0x0002,
    MTLTextureUsageRenderTarget = 0x0004,
    MTLTextureUsagePixelFormatView = 0x0010,
};
enum MTLTextureSwizzle : uint8_t {
    MTLTextureSwizzleZero = 0,
    MTLTextureSwizzleOne = 1,
    MTLTextureSwizzleRed = 2,
    MTLTextureSwizzleGreen = 3,
    MTLTextureSwizzleBlue = 4,
    MTLTextureSwizzleAlpha = 5,
};
struct MTLTextureSwizzleChannels {
    MTLTextureSwizzle red, green, blue, alpha;
};
static constexpr MTLTextureSwizzleChannels kDefaultSwizzle{
    MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};

#include "ycbcr_frontend.inc"

int main() {
    // 1. Single opt-out switch policy: enabled by default on macOS, disabled on non-macOS or NATIVE_METAL_YCBCR_PLANES=0.
    assert(ycbcrPlanesInPlace(true, nullptr));
    assert(ycbcrPlanesInPlace(true, "1"));
    assert(ycbcrPlanesInPlace(true, ""));
    assert(!ycbcrPlanesInPlace(false, nullptr));
    assert(!ycbcrPlanesInPlace(false, "1"));
    assert(!ycbcrPlanesInPlace(true, "0"));

    // 2. Supported 4:2:0 formats (500, 505, 540, 543) with ShaderRead or ShaderRead|PixelFormatView.
    const uint64_t supported[] = {500, 505, 540, 543};
    const MTLTextureUsage readOnly = MTLTextureUsageShaderRead;
    const MTLTextureUsage readView = static_cast<MTLTextureUsage>(MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
    for (uint64_t fmt : supported) {
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readOnly, kDefaultSwizzle, nullptr));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readView, kDefaultSwizzle, "ITU_R_709_2"));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readView, kDefaultSwizzle, "ITU_R_2020"));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readOnly, kDefaultSwizzle, "ITU_R_601_4"));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readOnly, kDefaultSwizzle, "SMPTE_240M_1995"));
        // Disabled, single-plane, plane != 0, non-2D must all be rejected.
        assert(!isInPlaceYCbCr420Request(false, 2, MTLTextureType2D, fmt, 0, readOnly, kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 1, MTLTextureType2D, fmt, 0, readOnly, kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 1, readOnly, kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2DArray, fmt, 0, readOnly, kDefaultSwizzle, nullptr));
        // Usages beyond ShaderRead | PixelFormatView (or Unknown=0) cannot stay planes_alone.
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, MTLTextureUsageUnknown, kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, MTLTextureUsageRenderTarget, kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0,
            static_cast<MTLTextureUsage>(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget), kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0,
            static_cast<MTLTextureUsage>(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite), kDefaultSwizzle, nullptr));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, MTLTextureUsagePixelFormatView, kDefaultSwizzle, nullptr));
        // Non-default swizzle disqualifies in-place reading.
        MTLTextureSwizzleChannels swizzled = kDefaultSwizzle;
        swizzled.red = MTLTextureSwizzleBlue;
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readOnly, swizzled, nullptr));
        swizzled = kDefaultSwizzle;
        swizzled.alpha = MTLTextureSwizzleOne;
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, fmt, 0, readOnly, swizzled, nullptr));
    }

    // 3. P3 matrices fall back to swizzled code image on converted formats (500, 505), but code formats (540, 543) stay in place.
    for (const char *p3 : {"DCI_P3", "P3_D65"}) {
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, 500, 0, readOnly, kDefaultSwizzle, p3));
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, 505, 0, readView, kDefaultSwizzle, p3));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, 540, 0, readOnly, kDefaultSwizzle, p3));
        assert(isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, 543, 0, readView, kDefaultSwizzle, p3));
    }

    // 4. Non-4:2:0 YCbCr and plain formats are never marked in-place 4:2:0.
    for (uint64_t other : {80ull, 502ull, 503ull, 506ull, 507ull, 520ull, 522ull, 541ull, 542ull, 544ull, 545ull}) {
        assert(!isInPlaceYCbCr420Request(true, 2, MTLTextureType2D, other, 0, readOnly, kDefaultSwizzle, nullptr));
    }
    return 0;
}
