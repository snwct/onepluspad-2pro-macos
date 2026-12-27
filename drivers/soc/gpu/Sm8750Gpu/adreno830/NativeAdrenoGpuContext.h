/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_GPU_CONTEXT_H
#define NATIVE_ADRENO_GPU_CONTEXT_H
#include "NativeAdrenoGmuContext.h"

/* The GPU's own SMMU context (ARCHITECTURE 4.5.4 second half, 4.5.5, 4.6): its address space, an empty zeroed TTBR1 guard table (a CP that
 * clears TCR.EPD1 then walks nothing), one context bank programmed and routed through the board's programmer (CB0, ASID 1, SID 0 on slot
 * 0), the LPAC stream (SID 1 on slot 3) added once the bank is enabled, then the kernel buffers the command processor needs at fixed GPU
 * addresses below the 12 MiB GMEM window (UCHE_CCHE_GC_GMEM_RANGE_MIN 0x4000000), which nothing may be mapped over (ARCHITECTURE 4.6.2):
 *   null     0x0       0x100000 one page of zeros all over, read-only: a shader that reads a buffer nobody bound has address 0 and gets
 *                               zeros, as on Apple's GPUs; what it writes there is dropped and counted as a page fault
 *   sqe      0x100000  0x1C000  the SQE microcode (gen80000_sqe.fw without its first dword), read + execute, unprivileged readable
 *   aqe      0x180000  0x7000   the AQE microcode, the same attributes
 *   ring     0x200000  0x8000   ring buffer 0, aligned to its size, privileged read-only
 *   memptrs  0x300000  0x1000   msm_rbmemptrs layout: +0 rptr, +4 fence, +8 bv_rptr, +12 bv_fence; privileged read/write
 *   pwrup    0x301000  0x1000   the power-up register list; privileged read/write
 *   scratch  0x302000  0x1000   the first submissions' scratch; privileged read/write
 * Every buffer is GPU non-cacheable outer shareable and CPU write-combined (ARCHITECTURE 4.14.1). Nothing is torn down. */
enum : uint64_t {
    GpuSqeIova=0x100000, GpuAqeIova=0x180000, GpuRingIova=0x200000, GpuMemptrsIova=0x300000, GpuPwrupIova=0x301000,
    GpuScratchIova=0x302000, GpuNullBytes=0x100000, GpuGmemIova=0x4000000, GpuGmemBytes=0xC00000,
    /* A 39-bit input, the largest a level-1 root holds (one table page). */
    GpuApertureBytes=0x8000000000,
    /* A830_GPU_VA_CLIENT_BASE: the clients' addresses are [GpuPoolStart, GpuApertureBytes) */
    GpuPoolStart=0x20000000
};
enum : unsigned {GpuInputBits=39};
enum : size_t {GpuSqeBytes=0x1C000, GpuAqeBytes=0x7000, GpuRingBytes=0x8000};
enum NativeAdrenoGpuBufferIndex : unsigned {
    GpuBufferSqe,GpuBufferAqe,GpuBufferRing,GpuBufferMemptrs,GpuBufferPwrup,GpuBufferScratch,GpuBufferCount
};
struct NativeAdrenoGpuBuffer {uint64_t physical,bytes,iova;volatile void *cpu;};
struct NativeAdrenoGpuContextConfig {
    const NativeAdrenoSmmuProgrammer *programmer;
    unsigned bank,asid;             /* CB0, 1 */
    unsigned slot,lpac_slot;        /* the surveyed GPU and LPAC slots (preferred 0 and 3) */
    uint16_t sid,lpac_sid;          /* 0, 1 */
};
class NativeAdrenoGpuContext final {
    GpuMemory zeros_,prr_,buffers_[GpuBufferCount];    /* zeros_: TTBR1's table and null; prr_: sparse PRR/zero page */
    GpuRange ranges_[GpuBufferCount],null_,gmem_;
    NativeAdrenoSmmuContext smmu_;
    GpuSpace space_;
    unsigned output_bits_=0;
    bool used_=false;
    IOReturn allocateBuffers();
    IOReturn mapBuffers();
public:
    enum Step : uint32_t {Allocate=1,Prepare,Program,Attach,Lpac,VmAttach,Map,Ready};
    /* One attempt per object. The report's streams counts both routes. */
    IOReturn bringUp(const NativeAdrenoGpuContextConfig &config,NativeAdrenoGmuContextReport *report);
    /* physical, bytes, iova and the CPU (write-combined) view of every kernel buffer, only after Ready. */
    IOReturn buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const;
    GpuSpace &space() {return space_;}
    const GpuMemory &prrPage() const {return prr_;}
    uint64_t prrPhysical() const {return prr_.wired() && prr_.spanCount()?prr_.spans()[0].physical:0;}
    unsigned outputBits() const {return output_bits_;}
};
#endif
