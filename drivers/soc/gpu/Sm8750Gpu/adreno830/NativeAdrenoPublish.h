/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PUBLISH_H
#define NATIVE_ADRENO_PUBLISH_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#include "NativeAdrenoABI.h"
#include "NativeAdrenoStatus.h"

/* The C entry points of the ABI shell (NativeAdrenoPublish.cpp, NativeAdrenoAccelerator.cpp), ARCHITECTURE 2.2, 3.3, 6. The
 * device-level fault hooks (page-fault attribution, global loss, recovery, retire) are in NativeAdrenoStatus.h. */
class NativeAdrenoVm;
class NativeAdrenoSubmit;
class NativeAdrenoRing;
class NativeAdrenoTimer;
struct NativeAdrenoRingClock;
struct NativeAdrenoAbiDeviceInfo;
struct Adreno830Status;
class IOService;
class IOUserClient;
class IOMemoryDescriptor;
class OSDictionary;

/* GPU windows of the client slots (ARCHITECTURE 6.2), chosen from the published DeviceInfo VA. Every connection maps into the one GPU
 * address space (one SMMU context), so the windows never overlap (a GPU page fault names its connection by the faulting address) and
 * together they are the aperture's client range, but for the gaps of the 16 GiB table; more slots means smaller windows. 4 GiB aperture (va_start + va_size up to 4 GiB,
 * pagani-gpu-va=4, and what the default falls back to): slot 0, the render server's (backboardd, 934 MiB reached in int-196), 0x20000000 + 0x60000000; slots
 * 1-3 large, 0x16000000 (352 MiB) each from 0x80000000; slots 4-11
 * small, 0x07C00000 (124 MiB) each from 0xC2000000, for every other process (the poster extensions, apps), the last one 8 KiB short
 * so the table ends at 0xFFFFE000 as before; slots 12-31 have no window there. 16 GiB aperture (pagani-gpu-va=16, 2026-10-30, the
 * default since 2026-10-31: every app and extension may be a Metal client, and eleven windows were all a 4 GiB space could cut: run
 * 20261031-223924 refused Maps, Spotlight, MobileSlideShow, FindMy and AegirPoster a device): slot 0 as before, slots 1-3 large
 * at 0x20000000 (512 MiB) each from 0x80000000, slots 4-31 small at 0x1C000000 (448 MiB) each from 0xE0000000, the last one (slot
 * 31, 0x1FFFE000, about 512 MiB) up to 0x3FFFFE000. No window crosses a multiple of 4 GiB: slot 4 ends at 0xFC000000, slots 5, 14 and 23
 * start at 4, 8 and 12 GiB, and the 64 MiB before each of those is nobody's. Addresses past 4 GiB are Linux's and upstream's everyday, a
 * single buffer across the line nobody could show running: a BO of a client that filled slot 5 of the first table would have been one, and
 * the first client past the line comes a minute after boot.
 * 2 GiB aperture (pagani-gpu-va=2): the old table, slot 0 0x20000000 + 0x40000000
 * and slots 1-3 0x60000000 / 0x6AAA9000 / 0x75552000, 0x0AAA9000 each; slots 4-31 have no window there (bytes 0) and are never handed
 * out.
 * Twelve slots instead of four (2026-10-30): with WidgetRenderer_Default, PosterBoard and iconservicesagent the four were full, so no
 * poster extension could be a client (none was listed either): its MTLCreateSystemDefaultDevice returned nil, and Metal or Core Image
 * (which then falls back to an OpenGL ES context that does not exist here) took it down: AegirPoster aborted 22 times and
 * KaleidoscopePoster faulted 17 times when the wallpaper gallery opened (run 20261030-144045-m8-full-1). Thirty-two (2026-10-30
 * evening): MobileSMS faulted five times in CI::GLContext::init (run 20261030-213341-island-apps-1), an app the list did not name.
 * Each slot is also a submit range (NativeAdrenoSubmitRanges) with its own reserved job.
 * UniXNU-piano (2026-11-22, private GPU-SLOTS.md): 64 slots on macOS. An installed session (v13.1y3) refused every app opened after 24
 * GPU connections (21 ordinary apps in small slots, 4 kept, large slots 2-3 empty all session: Dock and WallpaperAgent never open a
 * device on 27.3), and Maps ran out of its 320 MiB window: the 64 GiB table below gives 54 ordinary 1 GiB windows. */
#ifdef ADRENO830_MACOS
enum : unsigned {NativeAdrenoMaxClients=64,NativeAdrenoLargeSlots=3};
#else
enum : unsigned {NativeAdrenoMaxClients=32,NativeAdrenoLargeSlots=3};
#endif
struct NativeAdrenoClientWindow {uint64_t start,bytes;};
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows4G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x60000000ull},
    {0x80000000ull,0x16000000ull},{0x96000000ull,0x16000000ull},{0xAC000000ull,0x16000000ull},
    {0xC2000000ull,0x07C00000ull},{0xC9C00000ull,0x07C00000ull},{0xD1800000ull,0x07C00000ull},{0xD9400000ull,0x07C00000ull},
    {0xE1000000ull,0x07C00000ull},{0xE8C00000ull,0x07C00000ull},{0xF0800000ull,0x07C00000ull},{0xF8400000ull,0x07BFE000ull}};
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows2G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x40000000ull},{0x60000000ull,0x0AAA9000ull},{0x6AAA9000ull,0x0AAA9000ull},{0x75552000ull,0x0AAA9000ull}};
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12): macOS's 16 GiB table. The first macOS desktop (run attend4, 24 clients) had WindowServer at 1153 MiB of
 * its 1.5 GiB window and iconservicesagent at 490 MiB of its 512 MiB large one, while no small client passed 77 MiB of its 448: slot 0
 * is now 3.5 GiB (0x20000000 up to 4 GiB), slots 1-3 are 768 MiB, and slots 4-28 are 320 MiB. The tail slot is reserved for one
 * VideoToolbox decoder connection: 1536 MiB minus the 8 KiB aperture guard, sized for eight 4K RGhA/x420 frame pairs.
 * No window crosses a multiple of 4 GiB. */
inline constexpr unsigned NativeAdrenoDecoderSlot=29;
inline constexpr char NativeAdrenoDecoderSigningId[]="com.apple.coremedia.videodecoder";
static inline bool NativeAdrenoDecoderClient(bool platform_binary,const char *signing_id)
{
    if(!platform_binary || !signing_id)return false;
    for(unsigned i=0;i<sizeof NativeAdrenoDecoderSigningId;++i) {
        if(signing_id[i]!=NativeAdrenoDecoderSigningId[i])return false;
    }
    return true;
}
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows16G[NativeAdrenoMaxClients]={
    {0x20000000ull,0xE0000000ull},{0x100000000ull,0x30000000ull},{0x130000000ull,0x30000000ull},{0x160000000ull,0x30000000ull},
    {0x190000000ull,0x14000000ull},{0x1A4000000ull,0x14000000ull},{0x1B8000000ull,0x14000000ull},{0x1CC000000ull,0x14000000ull},
    {0x1E0000000ull,0x14000000ull},{0x200000000ull,0x14000000ull},{0x214000000ull,0x14000000ull},{0x228000000ull,0x14000000ull},
    {0x23C000000ull,0x14000000ull},{0x250000000ull,0x14000000ull},{0x264000000ull,0x14000000ull},{0x278000000ull,0x14000000ull},
    {0x28C000000ull,0x14000000ull},{0x2A0000000ull,0x14000000ull},{0x2B4000000ull,0x14000000ull},{0x2C8000000ull,0x14000000ull},
    {0x2DC000000ull,0x14000000ull},{0x300000000ull,0x14000000ull},{0x314000000ull,0x14000000ull},{0x328000000ull,0x14000000ull},
    {0x33C000000ull,0x14000000ull},{0x350000000ull,0x14000000ull},{0x364000000ull,0x14000000ull},{0x378000000ull,0x14000000ull},
    {0x38C000000ull,0x14000000ull},{0x3A0000000ull,0x5FFFE000ull}};
/* UniXNU-piano (2026-11-22, private GPU-SLOTS.md): the 64 GiB aperture's table (pagani-gpu-va=64, the macOS default: a 36-bit input, 32833
 * preallocated table pages; the context falls back to the 16 GiB table above when they cannot be had). Slot 0 WindowServer's 3.5 GiB as
 * in the 16 GiB table (2.41 GB reached on the installed v13.1y3, 2026-11-22); large slot 1 (the large list's first choice) 2 GiB
 * (iconservicesagent filled its 768 MiB), slots 2-3 1 GiB; slots 4-57 ordinary at 1 GiB each from 8 GiB (Maps exhausted 320 MiB; Siri AI
 * reached 316, Safari 293); slot 58 the decoder's 1536 MiB minus the 8 KiB aperture guard at the top; slots 59-63 no window (the
 * aperture is full). No window crosses a multiple of 4 GiB (1 GiB windows on 1 GiB lines). */
inline constexpr unsigned NativeAdrenoDecoderSlot64G=58;
struct NativeAdrenoClientTable64G {NativeAdrenoClientWindow w[NativeAdrenoMaxClients];};
constexpr NativeAdrenoClientTable64G NativeAdrenoMakeClientWindows64G()
{
    NativeAdrenoClientTable64G t{};
    t.w[0]={0x20000000ull,0xE0000000ull};
    t.w[1]={0x100000000ull,0x80000000ull};
    t.w[2]={0x180000000ull,0x40000000ull};
    t.w[3]={0x1C0000000ull,0x40000000ull};
    for(unsigned s=NativeAdrenoLargeSlots+1;s<NativeAdrenoDecoderSlot64G;++s)
        t.w[s]={0x200000000ull+uint64_t(s-NativeAdrenoLargeSlots-1)*0x40000000ull,0x40000000ull};
    t.w[NativeAdrenoDecoderSlot64G]={0xFA0000000ull,0x5FFFE000ull};
    return t;
}
inline constexpr NativeAdrenoClientTable64G NativeAdrenoClientTable64=NativeAdrenoMakeClientWindows64G();
inline constexpr const NativeAdrenoClientWindow *NativeAdrenoClientWindows64G=NativeAdrenoClientTable64.w;
constexpr unsigned NativeAdrenoClientWindowCount64G()
{
    unsigned count=0;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(NativeAdrenoClientTable64.w[s].bytes)++count;
    return count;
}
/* UniXNU-piano (2026-11-25, gpu/slots2, private 20261125-metal4032/ANALYSIS.md): the 256 GiB aperture's table (pagani-gpu-va=256, the macOS
 * default, paged mode only: a 38-bit input, tables on demand; the context falls back to the 64 GiB table above). The installed y12i/y12j
 * Metal image check refused Core Image's 4032 px renders in Turnip (no GPU address range of 100007936 bytes: 1026613248 of 1073741824 in
 * use) with the kernel far below its caps: a process's GPU VA was its 1 GiB window. Slots 0-3 as in the 64 GiB table (WindowServer 3.5
 * GiB, large 2/1/1 GiB); slots 4-62 ordinary at 4 GiB each on 4 GiB lines from 8 GiB (slot 62 ends at 244 GiB); slot 63 the decoder's
 * 1536 MiB minus the 8 KiB aperture guard at the top (from 0x3FA0000000 to 0x3FFFFFE000); 244-254.5 GiB is nobody's. The per-object
 * limit stays 1 GiB in every slot but 0 (NativeAdrenoClientObjectLimit: Metal's maxBufferLength as before), so only the room for
 * live objects grows. No window crosses a multiple of 4 GiB. */
inline constexpr unsigned NativeAdrenoDecoderSlot256G=63;
inline constexpr uint64_t NativeAdrenoOrdinaryWindow256G=UINT64_C(4)<<30,NativeAdrenoClientObjectLimit256G=UINT64_C(1)<<30;
constexpr NativeAdrenoClientTable64G NativeAdrenoMakeClientWindows256G()
{
    NativeAdrenoClientTable64G t{};
    t.w[0]={0x20000000ull,0xE0000000ull};
    t.w[1]={0x100000000ull,0x80000000ull};
    t.w[2]={0x180000000ull,0x40000000ull};
    t.w[3]={0x1C0000000ull,0x40000000ull};
    for(unsigned s=NativeAdrenoLargeSlots+1;s<NativeAdrenoDecoderSlot256G;++s)
        t.w[s]={0x200000000ull+uint64_t(s-NativeAdrenoLargeSlots-1)*NativeAdrenoOrdinaryWindow256G,NativeAdrenoOrdinaryWindow256G};
    t.w[NativeAdrenoDecoderSlot256G]={0x3FA0000000ull,0x5FFFE000ull};
    return t;
}
inline constexpr NativeAdrenoClientTable64G NativeAdrenoClientTable256=NativeAdrenoMakeClientWindows256G();
inline constexpr const NativeAdrenoClientWindow *NativeAdrenoClientWindows256G=NativeAdrenoClientTable256.w;
constexpr unsigned NativeAdrenoClientWindowCount256G()
{
    unsigned count=0;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)if(NativeAdrenoClientTable256.w[s].bytes)++count;
    return count;
}
#else
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows16G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x60000000ull},
    {0x80000000ull,0x20000000ull},{0xA0000000ull,0x20000000ull},{0xC0000000ull,0x20000000ull},
    {0xE0000000ull,0x1C000000ull},
    {0x100000000ull,0x1C000000ull},{0x11C000000ull,0x1C000000ull},{0x138000000ull,0x1C000000ull},{0x154000000ull,0x1C000000ull},
    {0x170000000ull,0x1C000000ull},{0x18C000000ull,0x1C000000ull},{0x1A8000000ull,0x1C000000ull},{0x1C4000000ull,0x1C000000ull},
    {0x1E0000000ull,0x1C000000ull},
    {0x200000000ull,0x1C000000ull},{0x21C000000ull,0x1C000000ull},{0x238000000ull,0x1C000000ull},{0x254000000ull,0x1C000000ull},
    {0x270000000ull,0x1C000000ull},{0x28C000000ull,0x1C000000ull},{0x2A8000000ull,0x1C000000ull},{0x2C4000000ull,0x1C000000ull},
    {0x2E0000000ull,0x1C000000ull},
    {0x300000000ull,0x1C000000ull},{0x31C000000ull,0x1C000000ull},{0x338000000ull,0x1C000000ull},{0x354000000ull,0x1C000000ull},
    {0x370000000ull,0x1C000000ull},{0x38C000000ull,0x1C000000ull},{0x3A8000000ull,0x1C000000ull},{0x3C4000000ull,0x1C000000ull},
    {0x3E0000000ull,0x1FFFE000ull}};
#endif
/* Whether a table is page aligned, ordered and without overlap inside [base, end), and its slots without a window come after the
 * last one with a window. */
constexpr bool NativeAdrenoClientWindowsValid(const NativeAdrenoClientWindow *windows,uint64_t base,uint64_t end)
{
    uint64_t at=base;
    bool closed=false;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s) {
        if(!windows[s].bytes) {closed=true;continue;}
        if(closed || windows[s].start<at || ((windows[s].start|windows[s].bytes)&0xFFFull) || windows[s].start+windows[s].bytes>end)
            return false;
        at=windows[s].start+windows[s].bytes;
    }
    return true;
}
static_assert(NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows4G,0x20000000ull,0xFFFFE000ull) &&
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows2G,0x20000000ull,0x80000000ull) &&
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows16G,0x20000000ull,0x3FFFFE000ull) &&
              NativeAdrenoClientWindows4G[11].start+NativeAdrenoClientWindows4G[11].bytes==0xFFFFE000ull &&
              NativeAdrenoClientWindows4G[0].bytes==0x60000000ull && !NativeAdrenoClientWindows4G[12].bytes &&
#ifdef ADRENO830_MACOS
              NativeAdrenoClientWindows16G[0].bytes==0xE0000000ull &&   /* UniXNU-piano */
              NativeAdrenoClientWindows16G[NativeAdrenoDecoderSlot].bytes==(1536ull<<20)-8192 &&
              !NativeAdrenoClientWindows16G[NativeAdrenoDecoderSlot+1].bytes &&
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows64G,0x20000000ull,0xFFFFFE000ull) &&
              NativeAdrenoClientWindows64G[0].start==0x20000000ull && NativeAdrenoClientWindows64G[0].bytes==0xE0000000ull &&
              NativeAdrenoClientWindows64G[NativeAdrenoLargeSlots].start+NativeAdrenoClientWindows64G[NativeAdrenoLargeSlots].bytes==
              0x200000000ull && NativeAdrenoClientWindowCount64G()==59 &&
              NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G-1].start+NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G-1].bytes
              <=NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G].start &&
              NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G].bytes==(1536ull<<20)-8192 &&
              NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G].start+NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G].bytes==
              0xFFFFFE000ull && !NativeAdrenoClientWindows64G[NativeAdrenoDecoderSlot64G+1].bytes &&
              /* gpu/slots2 */
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows256G,0x20000000ull,0x3FFFFFE000ull) &&
              NativeAdrenoClientWindowCount256G()==NativeAdrenoMaxClients &&
              NativeAdrenoClientWindows256G[NativeAdrenoLargeSlots].start+NativeAdrenoClientWindows256G[NativeAdrenoLargeSlots].bytes==
              0x200000000ull &&
              NativeAdrenoClientWindows256G[NativeAdrenoLargeSlots+1].start==0x200000000ull &&
              NativeAdrenoClientWindows256G[NativeAdrenoDecoderSlot256G-1].start==0x3C00000000ull &&
              NativeAdrenoClientWindows256G[NativeAdrenoDecoderSlot256G-1].bytes==NativeAdrenoOrdinaryWindow256G &&
              NativeAdrenoClientWindows256G[NativeAdrenoDecoderSlot256G].bytes==(1536ull<<20)-8192 &&
              NativeAdrenoClientWindows256G[NativeAdrenoDecoderSlot256G].start+NativeAdrenoClientWindows256G[NativeAdrenoDecoderSlot256G].bytes==
              0x3FFFFFE000ull && NativeAdrenoDecoderSlot256G==NativeAdrenoMaxClients-1 &&
#else
              NativeAdrenoClientWindows16G[NativeAdrenoMaxClients-1].start+NativeAdrenoClientWindows16G[NativeAdrenoMaxClients-1].bytes==
              0x3FFFFE000ull &&
              NativeAdrenoClientWindows16G[0].bytes==0x60000000ull &&
#endif
              NativeAdrenoLargeSlots<NativeAdrenoMaxClients && NativeAdrenoMaxClients<=sizeof(NativeAdrenoRangeMask)*8,"client windows");
#ifdef ADRENO830_MACOS
/* UniXNU-piano: no window of a table crosses a multiple of 4 GiB (a BO across the line nobody could show running). */
constexpr bool NativeAdrenoClientWindowsStayBelowLines(const NativeAdrenoClientWindow *windows)
{
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s)
        if(windows[s].bytes && windows[s].start>>32!=(windows[s].start+windows[s].bytes-1)>>32)return false;
    return true;
}
static_assert(NativeAdrenoClientWindowsStayBelowLines(NativeAdrenoClientWindows16G) &&
              NativeAdrenoClientWindowsStayBelowLines(NativeAdrenoClientWindows4G) &&
              NativeAdrenoClientWindowsStayBelowLines(NativeAdrenoClientWindows64G) &&
              NativeAdrenoClientWindowsStayBelowLines(NativeAdrenoClientWindows256G),"client windows across 4 GiB");
/* UniXNU-piano (gpu/slots2): the per-object limit of a slot (NativeAdrenoUserClient::setObjectLimit; 0: the window's, as before): 1 GiB in
 * every slot of the 256 GiB table but slot 0's, so a 4 GiB window does not raise Query's max_bo_bytes (Metal's maxBufferLength) past
 * the 1024 MiB of the 64 GiB table's ordinary windows. */
static inline uint64_t NativeAdrenoClientObjectLimit(const NativeAdrenoClientWindow *windows,unsigned slot)
{
    return windows==NativeAdrenoClientWindows256G && slot && slot<NativeAdrenoMaxClients?NativeAdrenoClientObjectLimit256G:0;
}
#endif
/* The table for the aperture the published DeviceInfo describes (va_start + va_size; 0 = none: the 4 GiB one): above 4 GiB the 16 GiB
 * table, above 2 GiB the 4 GiB one, else the 2 GiB one. UniXNU-piano: above 16 GiB the 64 GiB table, above 64 GiB the 256 GiB one. */
static inline const NativeAdrenoClientWindow *NativeAdrenoClientWindowsFor(uint64_t va_end)
{
    if(!va_end)return NativeAdrenoClientWindows4G;
#ifdef ADRENO830_MACOS
    if(va_end>0x1000000000ull)return NativeAdrenoClientWindows256G;   /* gpu/slots2 */
    if(va_end>0x400000000ull)return NativeAdrenoClientWindows64G;
#endif
    return va_end>0x100000000ull?NativeAdrenoClientWindows16G:va_end>0x80000000ull?NativeAdrenoClientWindows4G:NativeAdrenoClientWindows2G;
}
/* The windows a table has (the slots that can ever be handed out). */
static inline unsigned NativeAdrenoClientWindowCount(const NativeAdrenoClientWindow *windows)
{
    unsigned count=0;
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)if(windows[s].bytes)++count;
    return count;
}
/* The end (exclusive) of the highest window of a table: it must lie inside the GPU's input range. */
static inline uint64_t NativeAdrenoClientWindowsEnd(const NativeAdrenoClientWindow *windows)
{
    uint64_t end=0;
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)
        if(windows[s].bytes && windows[s].start+windows[s].bytes>end)end=windows[s].start+windows[s].bytes;
    return end;
}
/* The slot whose window holds a GPU address (the page-fault attribution of ARCHITECTURE 4.12.3); NativeAdrenoMaxClients for an
 * address no window holds (the kernel range below 0x20000000 among them). */
static inline unsigned NativeAdrenoClientSlotAt(const NativeAdrenoClientWindow *windows,uint64_t address)
{
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)
        if(address>=windows[s].start && address-windows[s].start<windows[s].bytes)return s;
    return NativeAdrenoMaxClients;
}
/* What the jobs in flight at a CB0 page fault say next to its FAR window (M14 P0, ARCHITECTURE 4.12.3): a verdict that is counted
 * (native_adreno_fault_attribution, the meter line's pf), never charged. ranges: the client ranges of the fences in (completed, issued]
 * the interrupt's top half read (NativeAdrenoSubmit::rangesInFlight; known: that answer exists). Every client switch drains the ring, so
 * one connection alone in flight is normally the one whose job made the access: alike, it is the connection whose window holds FAR
 * (far_slot); apart, it is another one, or FAR lies in no window (far_slot NativeAdrenoMaxClients: the kernel range, a free window);
 * undecided, nothing or several connections were in flight or the history cannot say; polled, the poll found the fault (no fences at
 * the fault). Apart is no proof against anybody: the faulting job may complete in the microseconds
 * before the top half reads the fences (terminate mode with HUPCF runs it to its end) and leave another connection's job alone in
 * flight, an SQE prefetch into the kernel range is nobody's (R2 cp-zap), and the kernel's own client shares range 0 with slot 0. */
enum NativeAdrenoFaultVerdict : uint32_t {NativeAdrenoFaultAlike,NativeAdrenoFaultApart,NativeAdrenoFaultUndecided,NativeAdrenoFaultPolled,
                                          NativeAdrenoFaultVerdicts};
static inline NativeAdrenoFaultVerdict NativeAdrenoFaultVerdictFor(unsigned far_slot,bool sampled,bool known,uint64_t ranges)
{
    if(!sampled)return NativeAdrenoFaultPolled;
    if(!known || !ranges || (ranges&(ranges-1)))return NativeAdrenoFaultUndecided;
    return unsigned(__builtin_ctzll(ranges))==far_slot?NativeAdrenoFaultAlike:NativeAdrenoFaultApart;
}
/* native_adreno_note_page_fault's attribution: the slot whose window holds far (windows null before the shell published: none) is the
 * one charged, as before M14; the verdict above, from the submit object's fence history (null: no answer), goes to
 * counts[NativeAdrenoFaultVerdicts]. Returns that slot, NativeAdrenoMaxClients for nobody. Thread context (the history takes the Ring
 * lock). */
template<class Submit>
static inline unsigned NativeAdrenoFaultNote(const NativeAdrenoClientWindow *windows,const Submit *submit,uint64_t far,uint32_t completed,
    uint32_t issued,bool sampled,volatile uint32_t *counts)
{
    const unsigned slot=NativeAdrenoClientSlotAt(windows,far);
    NativeAdrenoRangeMask ranges=0;
    const bool known=sampled && submit && submit->rangesInFlight(completed,issued,&ranges)==kIOReturnSuccess;
    const NativeAdrenoFaultVerdict verdict=NativeAdrenoFaultVerdictFor(slot,sampled,known,ranges);
    counts[verdict]=counts[verdict]+1;
    return slot;
}
/* The accelerator's NativeSandboxGrantAll (2026-10-30): with the optional XNU patch zzwc-native-adreno-sandbox-grant-all.patch every
 * process's open of this accelerator's user client is granted in place of its sandbox's verdict (setting its properties is not), so
 * an app or extension the plugin's NativeAdrenoMetal.clients names by class (@apps, @extensions) is never refused by a profile that
 * does not name AGXDeviceUserClient. Without that patch the property is inert. Which
 * processes get a device stays the plugin's rule. */
inline constexpr bool NativeAdrenoSandboxGrantAll=true;
static inline bool NativeAdrenoIsDecoderSlot(const NativeAdrenoClientWindow *windows,unsigned slot)
{
#ifdef ADRENO830_MACOS
    return (windows==NativeAdrenoClientWindows16G && slot==NativeAdrenoDecoderSlot) ||
           (windows==NativeAdrenoClientWindows64G && slot==NativeAdrenoDecoderSlot64G) ||
           (windows==NativeAdrenoClientWindows256G && slot==NativeAdrenoDecoderSlot256G);
#else
    (void)windows;(void)slot;
    return false;
#endif
}
/* The slot a new GPU connection takes (ARCHITECTURE 6.2): slot 0 (the render server's window) for the render server when free, the
 * decoder's slot for the decoder; anyone else (the render server's second connection included) the largest free window, the lowest
 * slot among equals. No process gets a window by its name. NativeAdrenoMaxClients when nothing is free. */
static inline unsigned NativeAdrenoClientSlotFor(bool render_server,const NativeAdrenoClientWindow *windows,
    const bool taken[NativeAdrenoMaxClients],bool decoder=false)
{
    if(!windows || !taken)return NativeAdrenoMaxClients;
    if(render_server && windows[0].bytes && !taken[0])return 0;
    unsigned best=NativeAdrenoMaxClients;
    for(unsigned s=1;s<NativeAdrenoMaxClients;++s) {
        if(!windows[s].bytes || taken[s])continue;
        if(NativeAdrenoIsDecoderSlot(windows,s)) {
            if(decoder)return s;
            continue;
        }
        if(best==NativeAdrenoMaxClients || windows[s].bytes>windows[best].bytes)best=s;
    }
    return best;
}
/* Why an open found no slot, in one log line (adreno830_status_diag_lines, ARCHITECTURE 6.2): the process, r for the render server or a,
 * the free small windows (the second number is 0), then every holder as <slot>:<name>/<seconds without a
 * call into the driver>, "~" before the name of an orphan, the name cut to 10 characters. That table is what the choice between more
 * windows and giving an idle connection's back needs: run 20261031-223924 knew only that the opens were refused. "+<n>" counts the
 * lines the rate limit dropped since the last one. At most 26 + 19 + 21 x 32 characters: BootProgress continues it in '+' records.
 * NativeAdrenoSlotLogDue is the rate limit: one line per 5 s, 40 a boot, so a crash loop's opens cannot fill the events ring. */
enum : unsigned {NativeAdrenoSlotLineBytes=26+19+21*NativeAdrenoMaxClients+16,NativeAdrenoSlotLogLines=40,NativeAdrenoSlotNameChars=10};
enum : uint64_t {NativeAdrenoSlotLogUs=5000000};
struct NativeAdrenoSlotHolder {const char *name;uint32_t quiet_s;bool orphan;};
struct NativeAdrenoSlotLog {uint64_t next_us;uint32_t lines,skipped;};
static inline bool NativeAdrenoSlotLogDue(NativeAdrenoSlotLog *log,uint64_t now_us)
{
    if(log->lines>=NativeAdrenoSlotLogLines || now_us<log->next_us) {++log->skipped;return false;}
    ++log->lines;log->next_us=now_us+NativeAdrenoSlotLogUs;
    return true;
}
static inline unsigned NativeAdrenoClientSmallFree(const NativeAdrenoClientWindow *windows,const bool taken[NativeAdrenoMaxClients])
{
    unsigned free=0;
    for(unsigned s=NativeAdrenoLargeSlots+1;windows && taken && s<NativeAdrenoMaxClients;++s)
        if(windows[s].bytes && !taken[s] && !NativeAdrenoIsDecoderSlot(windows,s))++free;
    return free;
}
static inline void NativeAdrenoSlotLine(char *line,const char *name,char kind,unsigned small_free,unsigned keep,uint32_t skipped,
    const NativeAdrenoSlotHolder holders[NativeAdrenoMaxClients])
{
    size_t at=0;
    const auto put=[&](char c) {if(at+1<NativeAdrenoSlotLineBytes)line[at++]=c;};
    const auto text=[&](const char *s,size_t limit) {for(size_t i=0;s && i<limit && s[i];++i)put(s[i]);};
    const auto number=[&](uint32_t value) {
        char digits[10];
        unsigned n=0;
        do {digits[n++]=char('0'+value%10);value/=10;} while(value);
        while(n)put(digits[--n]);
    };
    text("gpu noslot ",11);
    text(name,19);
    put(' ');put(kind);
    text(" small ",7);
    number(small_free);put('/');number(keep);
    if(skipped) {text(" +",2);number(skipped);}
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s) {
        if(!holders[s].name)continue;
        put(' ');number(s);put(':');
        if(holders[s].orphan)put('~');
        text(holders[s].name,NativeAdrenoSlotNameChars);
        put('/');number(holders[s].quiet_s<9999?holders[s].quiet_s:9999);
    }
    line[at]=0;
}
/* The first mapping of a boot that reaches past 4 GiB (end, the connection's windowPeak(), is exclusive): the line a page fault or a broken
 * picture has to be read against, since no run has logged a GPU address past 4 GiB yet. Slot 5 of the 16 GiB table starts on that line, so it is the
 * first mapping of the first client there; the address still decides, not the slot: a mapping that ends at 4 GiB is below it, and one that crosses
 * it, which no window lets happen any more, would count. "gpu va past 4 GiB: <process> slot <n> iova 0x<mapping> end 0x<end>", at most 93 characters. */
enum : uint64_t {NativeAdrenoVa4G=UINT64_C(0x100000000)};
enum : unsigned {NativeAdrenoPast4GLineBytes=100};
static inline bool NativeAdrenoPast4G(uint64_t end) {return end>NativeAdrenoVa4G;}
static inline void NativeAdrenoPast4GLine(char *line,const char *name,unsigned slot,uint64_t iova,uint64_t end)
{
    size_t at=0;
    const auto put=[&](char c) {if(at+1<NativeAdrenoPast4GLineBytes)line[at++]=c;};
    const auto text=[&](const char *s,size_t limit) {for(size_t i=0;s && i<limit && s[i];++i)put(s[i]);};
    const auto hex=[&](uint64_t value) {
        text("0x",2);
        unsigned shift=60;
        while(shift && !(value>>shift))shift-=4;
        for(;;shift-=4) {
            put("0123456789abcdef"[(value>>shift)&15]);
            if(!shift)break;
        }
    };
    text("gpu va past 4 GiB: ",19);
    text(name,19);
    text(" slot ",6);
    if(slot>=10)put(char('0'+slot/10));
    put(char('0'+slot%10));
    text(" iova ",6);hex(iova);
    text(" end ",5);hex(end);
    line[at]=0;
}
/* The objects a connection can hold (NativeAdrenoUserClient::open's capacity, a power of two): the render server's (and the kernel
 * client's) 16384, a large client's 8192, everyone else's 4096. Each object costs its connection 200 bytes of record, 32 of index
 * and 16 of CPU-view cache up front: 32 connections at 16384 would pin 128 MiB. */
static inline size_t NativeAdrenoClientObjectsFor(bool render_server,bool large)
{
    return render_server?16384u:large?8192u:4096u;
}
/* What mount() gives a connection besides its slot: objects, the objects it can hold (NativeAdrenoClientObjectsFor); reserve, whether it
 * leaves the render server its reserve of the shared VM tables and the BO pool (NativeAdrenoUserClient::setReserve); mailbox, whether it
 * serves the mailbox page. The render server's share goes with the process, whatever slot it got: a backboardd restarted while its
 * dead predecessor's orphan still held slot 0 lands in a large slot and must not get a large client's 8192 objects and the reserves
 * meant for the others (its own BoMap could be refused). The mailbox stays with the render server's slot 0. The kernel's own client
 * (a board self-test) holds 16384 objects and keeps no reserve. */
struct NativeAdrenoClientTerms {size_t objects;bool reserve,mailbox;};
static inline NativeAdrenoClientTerms NativeAdrenoClientTermsFor(bool kernel,bool render_server,unsigned slot)
{
    const bool own=kernel || render_server;
    return {NativeAdrenoClientObjectsFor(own,slot>=1 && slot<=NativeAdrenoLargeSlots),!own,!kernel && render_server && slot==0};
}
/* Client role bits added to NativeAdrenoAbiDeviceInfo::flags for this connection (NativeAdrenoUserClient::deviceInfo):
 * - Render server (in whatever slot, including a restart outside slot 0) or kernel client: NativeAdrenoDeviceRenderServer.
 * - VideoToolbox decoder (by role or dedicated decoder slot): NativeAdrenoDeviceLargeClient.
 * - Slots 1..NativeAdrenoLargeSlots only when that aperture table sizes them strictly larger than an ordinary slot
 *   (4G 352 vs 124 MiB, 16G 768 vs 320 MiB, 64G slot 1 2 GiB vs 1 GiB; not 256G where ordinary slots 4..62 are 4 GiB
 *   and slots 1..3 are smaller overflow windows): NativeAdrenoDeviceLargeClient.
 * - Everyone else (ordinary apps, including 256G 4 GiB ordinary slots and 2/1/1 GiB overflow slots): 0. */
static inline uint32_t NativeAdrenoClientRoleFlags(bool render_server,bool decoder,
    const NativeAdrenoClientWindow *windows,unsigned slot)
{
    if(render_server)return NativeAdrenoDeviceRenderServer;
    if(decoder || (windows && NativeAdrenoIsDecoderSlot(windows,slot)))return NativeAdrenoDeviceLargeClient;
    if(windows && slot>=1 && slot<=NativeAdrenoLargeSlots) {
        const uint64_t ord=windows[NativeAdrenoLargeSlots+1].bytes;
        if(ord && windows[slot].bytes>ord)return NativeAdrenoDeviceLargeClient;
    }
    return 0u;
}
/* Called under the registry lock. With zero recoveries this matches existing mount order:
 * wait out an active close/reset, check admission, then sweep once and refuse a pinned slot 0.
 * Only a slot-0 orphan that actually survived a reset may need another wait for VM teardown. */
template<class Blocked,class Refusal,class Reap,class RenderOrphan,class Sleep>
static inline IOReturn NativeAdrenoPrepareMount(Blocked blocked,Refusal refusal,Reap reap,
    RenderOrphan renderOrphan,Sleep sleep,const char *&why,bool &orphanBusy)
{
    bool expired=false;
    for(;;) {
        while(!expired && blocked())expired=!sleep();
        if(IOReturn status=refusal())return status;
        if(blocked()) {why="GPU recovery is still in progress";return kIOReturnBusy;}
        reap();
        const NativeAdrenoStatus *orphan=renderOrphan();
        if(!orphan)return kIOReturnSuccess;
        if(!orphan->suspends() || expired) {
            orphanBusy=true;
            why="render-server slot still holds an orphan";
            return kIOReturnBusy;
        }
        expired=!sleep();
    }
}
/* The share of the BO pool the render server keeps (pagani-gpu-pool / NativeAdrenoPoolRenderShare): every other client allocates from
 * the pool only while that much of it stays free, else from contiguous or scattered pages as when the pool is full
 * (NativeAdrenoUserClient::setReserve). */
enum : size_t {NativeAdrenoPoolRenderShare=4};
/* The open policy for a GPU connection: only a global device loss refuses it; a hang skips one job and costs no connection. Beyond that,
 * the NativeAdrenoMaxClients slots at a time. */
static inline IOReturn NativeAdrenoOpenRefusal(bool device_lost)
{
    return device_lost?NativeAdrenoReturnNotResponding:kIOReturnSuccess;
}
/* One row of the publish shell's per-name table (native_adreno_client_log, NativeAdrenoPublish.cpp): the process name as the shell's
 * 20-byte buffer holds it, opens granted, refused, closes, the slot of its live connection (0xff none), the highest GPU address its
 * mappings reached (MiB), its last refusal, and the GPU hangs its jobs caused (counted only). */
struct NativeAdrenoClientRecord {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal, hangs;};
/* Whether a row holds name (compared as strncmp over the row's 20 bytes). */
static inline bool NativeAdrenoClientRecordIs(const NativeAdrenoClientRecord &row,const char *name)
{
    for(size_t i=0;i<sizeof row.name;++i) {
        if(row.name[i]!=name[i])return false;
        if(!name[i])return true;
    }
    return true;
}
/* The row of a process name among count rows: its own, else the first unused one, else (every row used: every app may be a client
 * since 2026-10-30) the row of a name with no live connection (live(name) false: no connection or orphan holds a slot) and no hang,
 * the one with the fewest opens first, cleared for name. A row charged with hangs is never given up, so a name refused for its hangs
 * stays refused however many other names opened since (with no row at all its hangs were neither counted nor refused), nor is a row
 * of a live name. live() (the shell walks its 32 slots) is asked only with every row used: a name's own row, which every BoMap
 * looks up under g.lock, and an unused one are found without it. *fresh: the row was (re)initialised, the caller restarts its open
 * streak. Null only when every row is live or charged. The caller serialises the table (the shell's g.lock). */
template<class Live>
static inline NativeAdrenoClientRecord *NativeAdrenoClientRecordFor(NativeAdrenoClientRecord *rows,size_t count,const char *name,Live live,
    bool *fresh)
{
    if(fresh)*fresh=false;
    if(!rows || !name)return nullptr;
    NativeAdrenoClientRecord *unused=nullptr,*idle=nullptr;
    for(size_t i=0;i<count;++i) {
        NativeAdrenoClientRecord &row=rows[i];
        if(!row.name[0]) {if(!unused)unused=&row;continue;}
        if(NativeAdrenoClientRecordIs(row,name))return &row;
    }
    for(size_t i=0;!unused && i<count;++i) {
        NativeAdrenoClientRecord &row=rows[i];
        if(!row.hangs && (!idle || row.opens<idle->opens) && !live(row.name))idle=&row;
    }
    NativeAdrenoClientRecord *row=unused?unused:idle;
    if(!row)return nullptr;
    *row=NativeAdrenoClientRecord{};
    for(size_t n=0;n+1<sizeof row->name && name[n];++n)row->name[n]=name[n];
    row->slot=0xff;
    if(fresh)*fresh=true;
    return row;
}

/* The display hand-off methods forwarded unchanged to the presenter (NGP_METHOD 0..5 = MODE, PRESENT, WAIT_SWAP, COMPLETE_SWAP,
 * BAND (M9), WAIT_SWAP2 (M12)), without any GPU lock; memory type NativeAdrenoScanoutType is the scanout. */
enum : uint32_t {NativeAdrenoHandoffBase=0x7000,NativeAdrenoHandoffLast=0x7005,NativeAdrenoScanoutType=0x5343,
                 NativeAdrenoPluginOpenType=0x4147,NativeAdrenoHandoffOpenType=0x4148};
/* The frontend's second (2026-11-01): the render server's record for the per-second line (Adreno830StatusFrontend, AdrenoMetal's
 * FrontendSecond.h), a tunnelled method on any of its connections. Only from the render server; kIOReturnUnsupported without the line, which
 * ends the plugin's sender for good. */
enum : uint32_t {NativeAdrenoFrontendMethod=0x7101};
/* Whether a tunnelled method number is forwarded to the presenter (0x7000..0x7005; M9 widened the range from 0x7003). */
static inline bool NativeAdrenoIsHandoffMethod(uint32_t method)
{
    return method>=NativeAdrenoHandoffBase && method<=NativeAdrenoHandoffLast;
}

#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the GPU events of a session on the console (NativeAdrenoPublish.cpp through boot_progress_gpu_event, which
 * the board prints whatever the trace and status settings are): a call that failed, an open refused, a recovery, a page fault, the
 * device lost, the clients. The status rows and the minute's meter line carry counters; these lines name the process, the ABI method and
 * the IOReturn. */
/* The ABI method's name (NativeAdrenoABI.h), null for a number it has not got. */
static inline const char *NativeAdrenoMethodName(uint32_t method)
{
    static const char *const names[]={nullptr,"Query","BoAlloc","BoMap","BoFree","Submit","WaitFence","GetTimestamp","GetStatus",
                                      "SetMetadata","GetMetadata","CreateQueue","CloseQueue","BoCpuMap","BoCpuUnmap","GetDeviceInfo",
                                      "BoImport"};
    return method<sizeof names/sizeof names[0]?names[method]:nullptr;
}
/* IOReturn.h's name of the codes the shell and its core answer, null for another. */
static inline const char *NativeAdrenoReturnName(IOReturn status)
{
    switch(uint32_t(status)) {
    case 0xe00002bdu: return "NoMemory";
    case 0xe00002beu: return "NoResources";
    case 0xe00002c1u: return "NotPrivileged";
    case 0xe00002c2u: return "BadArgument";
    case 0xe00002c5u: return "ExclusiveAccess";
    case 0xe00002c7u: return "Unsupported";
    case 0xe00002c8u: return "VMError";
    case 0xe00002c9u: return "InternalError";
    case 0xe00002cau: return "IOError";
    case 0xe00002d5u: return "Busy";
    case 0xe00002d6u: return "Timeout";
    case 0xe00002d8u: return "NotReady";
    case 0xe00002dbu: return "NoSpace";
    case 0xe00002e2u: return "NotPermitted";
    case 0xe00002ebu: return "Aborted";
    case 0xe00002edu: return "NotResponding";
    case 0xe00002f0u: return "NotFound";
    default: return nullptr;
    }
}
/* The answers Turnip's darwin backend expects and handles (a fence wait's slice that timed out, a full ring and a BO still in use, both
 * tried again, no status counters): not events. Everything else a method answers but success is one. */
static inline bool NativeAdrenoCallRoutine(uint32_t method,IOReturn status)
{
    return !status || (method==6 /* WaitFence */ && uint32_t(status)==0xe00002d6u) ||
           ((method==5 /* Submit */ || method==4 /* BoFree */) && uint32_t(status)==0xe00002d5u) ||
           (method==8 /* GetStatus */ && uint32_t(status)==0xe00002c7u);
}
/* How often a repeated event is written: its first time, then at its 10th, 100th, 1000th, ... occurrence with the count, so a failure
 * that repeats every frame stays visible at the cost of a line per decade. The keys are (process name, kind, status); with every key
 * used, a new one is counted in the table's overflow and written by the same rule. Under the caller's lock.
 * UniXNU-piano (2026-11-12): a key also holds the process id of its last occurrence, and another process of the same name starts its
 * count again: WindowServer's second instance (desk-dev, 17:33:58) failed every BoAlloc unseen, its predecessor's count being past
 * 10000 already. `pid` 0 (an event of no process) never restarts. */
enum : unsigned {NativeAdrenoEventKeys=64};
struct NativeAdrenoEventKey {char name[20];uint32_t kind,status,count;int32_t pid;};
struct NativeAdrenoEventTable {NativeAdrenoEventKey keys[NativeAdrenoEventKeys];uint32_t others;};
static inline bool NativeAdrenoEventDecade(uint64_t count)
{
    uint64_t mark=1;
    while(mark<count)mark*=10;
    return count && mark==count;
}
/* Counts one occurrence of (name, kind, status); returns its count when its line is due, else 0. */
static inline uint32_t NativeAdrenoEventNote(NativeAdrenoEventTable *table,const char *name,uint32_t kind,uint32_t status,
    int32_t pid=0)
{
    if(!table)return 0;
    if(!name)name="";
    const auto same=[&](const NativeAdrenoEventKey &key) {   /* over the 19 characters a key keeps */
        for(size_t i=0;i+1<sizeof key.name;++i) {
            if(key.name[i]!=name[i])return false;
            if(!name[i])return true;
        }
        return true;
    };
    unsigned i=0;
    while(i<NativeAdrenoEventKeys && table->keys[i].count && !(table->keys[i].kind==kind && table->keys[i].status==status && same(table->keys[i])))
        ++i;
    uint32_t count;
    if(i<NativeAdrenoEventKeys) {
        NativeAdrenoEventKey &key=table->keys[i];
        if(!key.count) {
            size_t n=0;
            for(;n+1<sizeof key.name && name[n];++n)key.name[n]=name[n];
            key.name[n]=0;
            key.kind=kind;key.status=status;key.pid=pid;
        } else if(pid && key.pid!=pid) {key.count=0;key.pid=pid;}   /* another process of this name: its own first time */
        count=++key.count;
    } else count=++table->others;
    return NativeAdrenoEventDecade(count)?count:0;
}
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* S9 (ARCHITECTURE 3.3): publishes NativeAdrenoGpuPublished ("NativeAdrenoGpu") once. Everything passed in must outlive the system
 * and be attached to the live GPU context; output_bits is IDR2.OAS (36), input_bits the GPU context's input size (32, or 34 for the
 * 16 GiB aperture: NativeAdrenoGpuContext::inputBits()), which the client windows of the DeviceInfo VA must fit. The shared submit
 * object gets the shell's Ring/Memory locks here (M10), so nothing may use it concurrently from now on except through the shell or
 * with those locks.
 * Fence waits (WaitFence, and the submit retry of a caller with nothing in flight) sleep in the ring's completion wait without
 * any lock of the shell (NativeAdrenoRing::observeFence): A830Fence::wait once the orchestrator installed it as the ring's waiter
 * (NativeAdrenoRing::setWaiter, ARCHITECTURE 4.13.3), else polling with the clock's idle hook. */
IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,
    const NativeAdrenoRingClock *clock,const NativeAdrenoTimer *timer,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits);
/* The two hooks Adreno830Status.cpp calls (weak empty defaults there, the definitions here; thread context, never a hot path):
 * the status block as the OSData property "Adreno830Status" of NativeAdrenoGpuPublished whenever its rows changed (a no-op
 * before S9; ARCHITECTURE 8.2), and rows 1-3 of the pagani-gpu-status=3 page (ARCHITECTURE 8.4): the plugin's latest report
 * line, its Turnip-phase line, and "CLI o<opens> c<calls> s<last status> NGP <offers>/<done>/<fail>"; returns the rows
 * filled (3), or 0 while no plugin reached the driver (the diagnostic page stays). Each row NUL-terminated, <= 66 characters. */
void native_adreno_publish_status(const Adreno830Status *status);
unsigned native_adreno_report_rows(char rows[3][68]);
#ifdef ADRENO830_MACOS
/* UniXNU-piano (docs/power.md "Idle wakeups by driver"): the render server's mailbox server's pace (board/Sm8750GpuIdle.h): poll keeps
 * the 1 ms / 16 ms poll of before; dark_ms the wait while the display is off (0: none). And the display's state, from the board's
 * follower of NativeGopDisplay's sm8750-display-power (any context). */
void native_adreno_mailbox_pace(bool poll,uint32_t dark_ms);
void native_adreno_mailbox_display(bool dark);
#endif
/* The coherence level the plugin may rely on (NativeAdrenoCoherentImports, user-space patch M8, ARCHITECTURE 4.14.1): the VM's
 * effective level (NativeAdrenoVm::coherence(): 0 none, 1 GPU-read-only imports coherent after V9a, 2 also GPU-written imports after
 * V9b/V9c with pagani-gpu-coherent=2), never above 1 unless the published DeviceInfo carries NativeAdrenoDeviceCachedCoherent. */
uint32_t native_adreno_coherent_imports(void);
/* The promise behind the plugin's seed rule (AdrenoMetal SurfaceMaintenance.h, METAL2VULKAN_SURFACE_CLEAN=seed), a property of the accelerator and
 * the published service, value 1: NativeAdrenoVm::mapLocked cleans and invalidates an import's pages through their physical addresses, once,
 * after the pin and before the GPU can see them, so lines the zero fill or the pages' last owner left dirty are gone before the first GPU
 * write (ARCHITECTURE 4.14.1). A change of that order must take this property away. */
#define NativeAdrenoImportCleanKey "NativeAdrenoImportClean"
/* Immutable first capacity refusal for each slot and method (BoAlloc/BoImport/BoMap), independent of unified-log decoding.
 * entry is slot*3 + method index, row is 0..9. Returns 0 for an empty entry; no driver locks are taken by the reader. */
enum : unsigned {NativeAdrenoFailureEntries=NativeAdrenoMaxClients*3,NativeAdrenoFailureRows=10};
int native_adreno_failure_line(unsigned entry,unsigned row,char *line,size_t size);
/* Active/orphan connection or the last completed connection in each slot. Byte counts are in bytes, including the VM hole. */
enum : unsigned {NativeAdrenoResidencyLineBytes=384};
int native_adreno_residency_line(unsigned slot,bool closed,char *line,size_t size);
/* Connections opened and closed so far, and the published service (null before S9). */
uint32_t native_adreno_publish_stats(uint32_t *closed);
IOService *native_adreno_published_service(void);
struct DisplayHoldSnapshot;
struct DisplayHoldWaitResult;
bool native_adreno_display_hold_snapshot(DisplayHoldSnapshot *out);
IOReturn native_adreno_display_hold_wait(uint64_t watermark,uint32_t timeoutMs,DisplayHoldWaitResult *out);
/* IOService::newUserClient of both services (provider = the service). */
IOReturn native_adreno_new_user_client(IOService *provider,task_t owningTask,void *securityID,uint32_t type,OSDictionary *properties,
    IOUserClient **handler);
void native_adreno_note_property_read(const char *key);
/* Weak defaults for boards without the provider (the statically linked kernel refuses undefined weak references): the display
 * hand-off (PD NativeGOPPresenter) answers kIOReturnUnsupported and has no scanout; the UFS log export refuses (-1). */
IOReturn native_gop_handoff_call(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize);
IOMemoryDescriptor *native_gop_handoff_memory(void);
/* The connection through which task reached the hand-off methods closed (weak no-op default): the presenter abandons a frame it
 * delivered to that task and drops its mappings there, as for the end of its own user client. */
void native_gop_handoff_closed(task_t task);
int boot_log_export_put(uint32_t generation,uint32_t total,uint32_t offset,const void *data,uint32_t size);
/* NativeAdrenoAccelerator.cpp: the staged AGXAccelerator (IOAcceleratorES, 136 bytes). publishMetal allocates, init()s, sets the
 * three discovery properties, attaches and registers it; registerService also publishes NativeAdrenoCoherentImports (unless it was
 * set before), and native_adreno_accelerator_set_coherent_imports sets or changes it explicitly. */
IOService *native_adreno_accelerator_allocate(void);
unsigned native_adreno_accelerator_instance_size(void);
void native_adreno_accelerator_set_coherent_imports(IOService *accelerator,uint32_t level);
#ifdef __cplusplus
}
#endif
#endif
