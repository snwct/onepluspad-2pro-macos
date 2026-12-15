// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for kernel NativeAdrenoClientRoleFlags() + Turnip darwin_cache_default_mb()
// across all five aperture tables in NativeAdrenoPublish.h (2G, 4G, 16G, 64G, 256G).
#include <cassert>
#include <cstdint>
#include <cstdio>

#define ADRENO830_MACOS 1
#define ADRENO830_HOST_TEST 1
#include "NativeAdrenoPublish.h"

#define TU_DARWIN_SURFACE_BYTES (3392ull * 2400 * 4)

struct {
    NativeAdrenoAbiDeviceInfo info;
} dw;

#include "bo_cache_default.inc"

static void check_client(const NativeAdrenoClientWindow *windows, unsigned slot,
                         bool render_server, bool decoder,
                         uint64_t want_large_mb, uint64_t want_small_mb)
{
    dw.info = {};
    dw.info.va_start = windows ? windows[slot].start : 0;
    dw.info.va_size = windows ? windows[slot].bytes : 0;
    dw.info.flags = NativeAdrenoDeviceClientIova |
                    NativeAdrenoClientRoleFlags(render_server, decoder, windows, slot);
    assert(darwin_cache_default_mb(false) == want_large_mb);
    assert(darwin_cache_default_mb(true) == want_small_mb);
}

int main()
{
    // 3392 * 2400 * 4 = 32,563,200 B -> ceil_div(1 MiB) = 32 MiB.
    // Total budgets (large + small): render 192+16=208 MiB, large 96+8=104 MiB, ordinary 64+4=68 MiB.
    constexpr uint64_t surface_mb = (TU_DARWIN_SURFACE_BYTES + (1u << 20) - 1) >> 20;
    static_assert(surface_mb == 32);
    constexpr uint64_t kRenderLarge = 6 * surface_mb, kRenderSmall = 16;
    constexpr uint64_t kLargeLarge = 3 * surface_mb, kLargeSmall = 8;
    constexpr uint64_t kOrdinaryLarge = 2 * surface_mb, kOrdinarySmall = 4;

    // 1. VM / virtio-gpu (va_size == 0, no role flags): render server tier.
    check_client(nullptr, 0, false, false, kRenderLarge, kRenderSmall);

    // 2. 256 GiB aperture (macOS default, pagani-gpu-va=256):
    //    - WindowServer in slot 0 OR restarted in a fallback slot (e.g. slot 4 or slot 1): Render tier.
    //    - VideoToolbox decoder in slot 63 (or flagged decoder): Large tier.
    //    - Ordinary slots 4..62 (4 GiB) AND overflow slots 1..3 (2/1/1 GiB): Ordinary tier (no inversion).
    check_client(NativeAdrenoClientWindows256G, 0, true, false, kRenderLarge, kRenderSmall);
    check_client(NativeAdrenoClientWindows256G, 4, true, false, kRenderLarge, kRenderSmall);
    check_client(NativeAdrenoClientWindows256G, 1, true, false, kRenderLarge, kRenderSmall);
    check_client(NativeAdrenoClientWindows256G, NativeAdrenoDecoderSlot256G, false, true, kLargeLarge, kLargeSmall);
    for (unsigned s = 1; s < NativeAdrenoDecoderSlot256G; ++s) {
        check_client(NativeAdrenoClientWindows256G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }
    // Verify NativeAdrenoClientSlotFor() allocation sequence on 256G never promotes later overflow clients.
    bool taken[NativeAdrenoMaxClients]{};
    const unsigned wsSlot = NativeAdrenoClientSlotFor(true, NativeAdrenoClientWindows256G, taken, false);
    assert(wsSlot == 0);
    taken[wsSlot] = true;
    const unsigned decSlot = NativeAdrenoClientSlotFor(false, NativeAdrenoClientWindows256G, taken, true);
    assert(decSlot == NativeAdrenoDecoderSlot256G);
    taken[decSlot] = true;
    for (unsigned i = 0; i < 62; ++i) {
        const unsigned s = NativeAdrenoClientSlotFor(false, NativeAdrenoClientWindows256G, taken, false);
        assert(s < NativeAdrenoMaxClients);
        taken[s] = true;
        check_client(NativeAdrenoClientWindows256G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }

    // 3. 64 GiB aperture (pagani-gpu-va=64):
    //    slot 0 WindowServer (Render), slot 1 2 GiB (Large, > 1 GiB ordinary),
    //    slots 2-3 & 4-57 1 GiB (Ordinary), slot 58 decoder (Large).
    check_client(NativeAdrenoClientWindows64G, 0, true, false, kRenderLarge, kRenderSmall);
    check_client(NativeAdrenoClientWindows64G, 1, false, false, kLargeLarge, kLargeSmall);
    for (unsigned s = 2; s < NativeAdrenoDecoderSlot64G; ++s) {
        check_client(NativeAdrenoClientWindows64G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }
    check_client(NativeAdrenoClientWindows64G, NativeAdrenoDecoderSlot64G, false, true, kLargeLarge, kLargeSmall);

    // 4. 16 GiB aperture:
    //    slot 0 WindowServer (Render), slots 1-3 768 MiB (Large, > 320 MiB ordinary),
    //    slots 4-28 320 MiB (Ordinary), slot 29 decoder (Large).
    check_client(NativeAdrenoClientWindows16G, 0, true, false, kRenderLarge, kRenderSmall);
    for (unsigned s = 1; s <= NativeAdrenoLargeSlots; ++s) {
        check_client(NativeAdrenoClientWindows16G, s, false, false, kLargeLarge, kLargeSmall);
    }
    for (unsigned s = NativeAdrenoLargeSlots + 1; s < NativeAdrenoDecoderSlot; ++s) {
        check_client(NativeAdrenoClientWindows16G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }
    check_client(NativeAdrenoClientWindows16G, NativeAdrenoDecoderSlot, false, true, kLargeLarge, kLargeSmall);

    // 5. 4 GiB aperture:
    //    slot 0 render server (Render), slots 1-3 352 MiB (Large, > 124 MiB ordinary),
    //    slots 4-11 124 MiB (Ordinary).
    check_client(NativeAdrenoClientWindows4G, 0, true, false, kRenderLarge, kRenderSmall);
    for (unsigned s = 1; s <= NativeAdrenoLargeSlots; ++s) {
        check_client(NativeAdrenoClientWindows4G, s, false, false, kLargeLarge, kLargeSmall);
    }
    for (unsigned s = NativeAdrenoLargeSlots + 1; s < 12; ++s) {
        check_client(NativeAdrenoClientWindows4G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }

    // 6. 2 GiB fallback aperture:
    //    slot 0 render server (Render), slots 1-3 170 MiB (Ordinary).
    check_client(NativeAdrenoClientWindows2G, 0, true, false, kRenderLarge, kRenderSmall);
    for (unsigned s = 1; s <= NativeAdrenoLargeSlots; ++s) {
        check_client(NativeAdrenoClientWindows2G, s, false, false, kOrdinaryLarge, kOrdinarySmall);
    }

    std::printf("PASS turnip BO cache role budgets (surface=%llu MiB, totals=%llu/%llu/%llu MiB)\n",
                static_cast<unsigned long long>(surface_mb),
                static_cast<unsigned long long>(kRenderLarge + kRenderSmall),
                static_cast<unsigned long long>(kLargeLarge + kLargeSmall),
                static_cast<unsigned long long>(kOrdinaryLarge + kOrdinarySmall));
    return 0;
}
