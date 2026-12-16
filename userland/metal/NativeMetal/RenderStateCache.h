// SPDX-License-Identifier: MIT
// Origin: UniXNU/AdrenoMetal 1ec39241a3 (PR #78, OPT-FE Tier 1)
// Pure-C++ per-encoder render state deduplication cache for NBRenderEncoder.
#pragma once

#include <stdint.h>
#include <string.h>

struct RenderStateCache {
    // Metal defaults for a fresh MTLRenderCommandEncoder:
    // MTLCullModeNone (0), MTLWindingClockwise (0), MTLTriangleFillModeFill (0),
    // MTLDepthClipModeClip (0).
    uint64_t cullMode = 0;
    uint64_t frontFacingWinding = 0;
    uint64_t triangleFillMode = 0;
    uint64_t depthClipMode = 0;
    uint64_t lastViewport[6] = {};
    uint64_t lastScissor[4] = {};
    uint32_t lastBlendColor[4] = {};
    uint32_t lastDepthBias[3] = {};
    uint32_t lastStencilFront = 0;
    uint32_t lastStencilBack = 0;
    const void *lastPipeline = nullptr;
    const void *lastDepthStencil = nullptr;
    bool hasViewport = false;
    bool hasScissor = false;
    bool hasPipeline = false;
    bool hasDepthStencil = false;
    bool hasStencilRef = false;
    bool hasBlendColor = false;
    bool hasDepthBias = false;

    bool updatePipeline(const void *ptr) {
        if (hasPipeline && lastPipeline == ptr)
            return false;
        hasPipeline = true;
        lastPipeline = ptr;
        return true;
    }

    bool updateDepthStencil(const void *ptr) {
        if (hasDepthStencil && lastDepthStencil == ptr)
            return false;
        hasDepthStencil = true;
        lastDepthStencil = ptr;
        return true;
    }

    // Compare IEEE-754 double bit patterns so -0.0/+0.0 and NaN payloads never alias.
    bool updateViewport(const double values[6]) {
        uint64_t bits[6];
        memcpy(bits, values, sizeof(bits));
        if (hasViewport && memcmp(lastViewport, bits, sizeof(bits)) == 0)
            return false;
        memcpy(lastViewport, bits, sizeof(bits));
        hasViewport = true;
        return true;
    }

    void invalidateViewport() {
        hasViewport = false;
    }

    bool updateScissor(const uint64_t values[4]) {
        if (hasScissor && memcmp(lastScissor, values, sizeof(lastScissor)) == 0)
            return false;
        memcpy(lastScissor, values, sizeof(lastScissor));
        hasScissor = true;
        return true;
    }

    void invalidateScissor() {
        hasScissor = false;
    }

    // Out-of-range enum values always forward to the runtime without updating the valid cache.
    bool updateCullMode(uint64_t mode) {
        if (mode > 2u)
            return true;
        if (cullMode == mode)
            return false;
        cullMode = mode;
        return true;
    }

    bool updateWinding(uint64_t winding) {
        if (winding > 1u)
            return true;
        if (frontFacingWinding == winding)
            return false;
        frontFacingWinding = winding;
        return true;
    }

    bool updateFillMode(uint64_t fillMode) {
        if (fillMode > 1u)
            return true;
        if (triangleFillMode == fillMode)
            return false;
        triangleFillMode = fillMode;
        return true;
    }

    bool updateDepthClipMode(uint64_t mode) {
        if (mode > 1u)
            return true;
        if (depthClipMode == mode)
            return false;
        depthClipMode = mode;
        return true;
    }

    bool updateStencilReference(uint32_t front, uint32_t back) {
        if (hasStencilRef && lastStencilFront == front && lastStencilBack == back)
            return false;
        lastStencilFront = front;
        lastStencilBack = back;
        hasStencilRef = true;
        return true;
    }

    bool updateBlendColor(const float rgba[4]) {
        uint32_t bits[4];
        memcpy(bits, rgba, sizeof(bits));
        if (hasBlendColor && memcmp(lastBlendColor, bits, sizeof(bits)) == 0)
            return false;
        memcpy(lastBlendColor, bits, sizeof(bits));
        hasBlendColor = true;
        return true;
    }

    bool updateDepthBias(float bias, float slopeScale, float clamp) {
        const float vals[3] = {bias, slopeScale, clamp};
        uint32_t bits[3];
        memcpy(bits, vals, sizeof(bits));
        if (hasDepthBias && memcmp(lastDepthBias, bits, sizeof(bits)) == 0)
            return false;
        memcpy(lastDepthBias, bits, sizeof(bits));
        hasDepthBias = true;
        return true;
    }
};
