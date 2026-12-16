// SPDX-License-Identifier: MIT
// Pure-C++ inline recent-pointer cache for NBCommandBuffer's -own: fast path.
#pragma once

#include <stdint.h>

struct OwnResourceCache {
    // 16 pointers = two 64-byte cache lines inline in NBCommandBuffer, covering the hot working
    // set of recurring vertex/index/uniform/texture binds across draw calls with a short linear scan.
    static constexpr uint32_t kCapacity = 16;
    static_assert((kCapacity & (kCapacity - 1u)) == 0, "kCapacity must be a power of two");

    const void *slots[kCapacity] = {};
    uint32_t count = 0;
    uint32_t cursor = 0;

    bool contains(const void *ptr) const {
        if (!ptr)
            return false;
        const uint32_t n = count;
        for (uint32_t i = 0; i < n; ++i) {
            if (slots[i] == ptr)
                return true;
        }
        return false;
    }

    // Record a pointer that _resourceOwners now strongly retains until clear().
    void remember(const void *ptr) {
        if (!ptr || contains(ptr))
            return;
        if (count < kCapacity) {
            slots[count++] = ptr;
        } else {
            slots[cursor] = ptr;
            cursor = (cursor + 1u) & (kCapacity - 1u);
        }
    }

    void clear() {
        count = 0;
        cursor = 0;
    }
};
