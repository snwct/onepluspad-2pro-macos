// SPDX-License-Identifier: MIT
#include "RenderStateCache.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>

static void testRasterDefaultsAndValidation(void)
{
    RenderStateCache cache;
    // Fresh encoder matches Metal defaults (None=0, CW=0, Fill=0, Clip=0), so setting defaults is a no-op.
    assert(!cache.updateCullMode(0));
    assert(!cache.updateWinding(0));
    assert(!cache.updateFillMode(0));
    assert(!cache.updateDepthClipMode(0));

    // Valid transitions forward once and dedup repeats.
    assert(cache.updateCullMode(2));
    assert(!cache.updateCullMode(2));
    assert(cache.cullMode == 2);

    assert(cache.updateWinding(1));
    assert(!cache.updateWinding(1));
    assert(cache.frontFacingWinding == 1);

    assert(cache.updateFillMode(1));
    assert(!cache.updateFillMode(1));
    assert(cache.triangleFillMode == 1);

    assert(cache.updateDepthClipMode(1));
    assert(!cache.updateDepthClipMode(1));
    assert(cache.depthClipMode == 1);
    assert(cache.updateDepthClipMode(0));
    assert(!cache.updateDepthClipMode(0));
    assert(cache.depthClipMode == 0);

    // Out-of-range enum values always forward and never corrupt valid cached state.
    assert(cache.updateCullMode(3));
    assert(cache.cullMode == 2);
    assert(cache.updateWinding(2));
    assert(cache.frontFacingWinding == 1);
    assert(cache.updateFillMode(2));
    assert(cache.triangleFillMode == 1);
    assert(cache.updateDepthClipMode(2));
    assert(cache.depthClipMode == 0);
    assert(!cache.updateDepthClipMode(0));
}

static void testViewportAndScissorDedupAndInvalidation(void)
{
    RenderStateCache cache;
    const double vpA[6] = {0.0, 0.0, 3392.0, 2400.0, 0.0, 1.0};
    const double vpNegZero[6] = {-0.0, 0.0, 3392.0, 2400.0, 0.0, 1.0};
    const double vpNan[6] = {NAN, 0.0, 100.0, 100.0, 0.0, 1.0};

    assert(cache.updateViewport(vpA));
    assert(!cache.updateViewport(vpA));
    // Bitwise equality distinguishes -0.0 from +0.0.
    assert(cache.updateViewport(vpNegZero));
    assert(!cache.updateViewport(vpNegZero));
    // NaN with identical bit pattern deduplicates safely instead of looping false.
    assert(cache.updateViewport(vpNan));
    assert(!cache.updateViewport(vpNan));
    // Multi-viewport call invalidates single-viewport cache.
    cache.invalidateViewport();
    assert(cache.updateViewport(vpNan));

    const uint64_t scA[4] = {0, 0, 1696, 2400};
    const uint64_t scB[4] = {1696, 0, 1696, 2400};
    assert(cache.updateScissor(scA));
    assert(!cache.updateScissor(scA));
    assert(cache.updateScissor(scB));
    assert(!cache.updateScissor(scB));
    cache.invalidateScissor();
    assert(cache.updateScissor(scB));
}

static void testPipelineDepthStencilAndDynamicValues(void)
{
    RenderStateCache cache;
    int p1 = 0, p2 = 0, ds1 = 0;

    assert(cache.updatePipeline(&p1));
    assert(!cache.updatePipeline(&p1));
    assert(cache.updatePipeline(&p2));
    assert(!cache.updatePipeline(&p2));

    // nil depth-stencil state forwards on first call and deduplicates thereafter.
    assert(cache.updateDepthStencil(nullptr));
    assert(!cache.updateDepthStencil(nullptr));
    assert(cache.updateDepthStencil(&ds1));
    assert(!cache.updateDepthStencil(&ds1));
    assert(cache.updateDepthStencil(nullptr));

    assert(cache.updateStencilReference(0, 0));
    assert(!cache.updateStencilReference(0, 0));
    assert(cache.updateStencilReference(1, 2));
    assert(!cache.updateStencilReference(1, 2));
    assert(cache.updateStencilReference(1, 1));

    const float c0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float c1[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    const float cNegZero[4] = {-0.0f, 0.0f, 0.0f, 0.0f};
    assert(cache.updateBlendColor(c0));
    assert(!cache.updateBlendColor(c0));
    assert(cache.updateBlendColor(cNegZero));
    assert(cache.updateBlendColor(c1));
    assert(!cache.updateBlendColor(c1));

    assert(cache.updateDepthBias(0.0f, 0.0f, 0.0f));
    assert(!cache.updateDepthBias(0.0f, 0.0f, 0.0f));
    assert(cache.updateDepthBias(1.0f, 2.0f, 0.5f));
    assert(!cache.updateDepthBias(1.0f, 2.0f, 0.5f));
}

int main(void)
{
    testRasterDefaultsAndValidation();
    testViewportAndScissorDedupAndInvalidation();
    testPipelineDepthStencilAndDynamicValues();
    return 0;
}
