/* SPDX-License-Identifier: MIT */
#ifndef GPU_SPACE_H
#define GPU_SPACE_H
#include "ArmSmmu4KPaged.h"
#include "GpuMemory.h"
#include "GpuPlatform.h"
#include "NativeAdrenoSmmuContext.h"

/* A stretch of GPU addresses, owned by whoever embeds it. */
struct GpuRange {
    uint64_t iova=0,bytes=0;
    uint32_t owner=0;                                  /* the connection whose jobs may run it and whom a fault in it names */
    ArmSmmu4KPagedAttrs attrs{};
    bool mapped=false,sparse=false;
};
struct GpuAccess {unsigned permissions;bool cached;};  /* ArmSmmu4KRead...; cached: write-back, snooping the CPU's caches */

struct GpuSpaceConfig {
    unsigned input_bits,output_bits;
    uint64_t bytes;                                    /* the space is [0, bytes) */
    uint64_t pool_start,pool_end;                      /* where reserve() looks */
};
/* Registers of the SMMU answer only while the GPU is awake. */
struct GpuSpacePower {
    void *context;
    bool (*begin)(void *);                             /* false: they do not answer, though a job may still run */
    void (*end)(void *);
    bool (*still)(void *);                             /* after that, may wait: no job runs before settle(); false: ask begin again */
};

/* One SMMU context's address space: which ranges are taken, and the page tables, whose pages come as they are needed. */
class GpuSpace final {
public:
    GpuSpace()=default;
    GpuSpace(const GpuSpace &)=delete;
    GpuSpace &operator=(const GpuSpace &)=delete;
    IOReturn prepare(const GpuSpaceConfig &,uint64_t *root);
    IOReturn attach(const NativeAdrenoSmmuBinding &);
    void setPower(const GpuSpacePower &power) {power_=power;}

    /* The lowest free addresses of the pool, 64 KiB aligned and never across a 4 GiB line, which the firmware cannot fetch over. Refused
     * when less than kept would be left. */
    IOReturn reserve(GpuRange *,uint64_t bytes,uint64_t kept=0);
    IOReturn reserveAt(GpuRange *,uint64_t iova,uint64_t bytes);
    IOReturn map(GpuRange *,const GpuMemory &,GpuAccess);
    /* The one page of the object, all over the range. */
    IOReturn fill(GpuRange *,const GpuMemory &page,GpuAccess);
    /* Replace a page-aligned subrange of a mapped sparse range in place. When defer_flush is true, caller calls flushSubrange(). */
    IOReturn remap(GpuRange *,uint64_t dst_offset,uint64_t bytes,const GpuMemory &,uint64_t src_offset,GpuAccess,bool defer_flush=false);
    IOReturn remapZero(GpuRange *,uint64_t dst_offset,uint64_t bytes,const GpuMemory &page,GpuAccess,bool defer_flush=false);
    void flushSubrange(uint64_t iova,uint64_t bytes);
    /* When this returns the GPU no longer reaches the pages. It may wait for a recovery. */
    void unmap(GpuRange *);
    void release(GpuRange *);
    /* What was unmapped while the GPU slept leaves the TLB here, before the first job after the wake. */
    void settle();

    bool readable(uint32_t owner,uint64_t iova,uint64_t bytes);
    uint32_t ownerAt(uint64_t iova);
    uint64_t tableBytes() const {return uint64_t(space_.counters.table_pages)*GpuPageSize;}
    size_t rangeCount() const {return count_;}
    bool dead() const {return dead_;}

private:
    enum : size_t {MaxChunks=256};
    struct Chunk {uint64_t physical;unsigned char *cpu;size_t bytes;GpuMemory memory;};
    GpuMutex lock_,grow_;
    GpuSpaceConfig config_{};
    ArmSmmu4KPagedSpace space_{};
    GpuRange **ranges_=nullptr;                        /* by address */
    size_t count_=0,capacity_=0;
    uint64_t taken_=0;                                 /* bytes of the ranges */
    uint64_t hint_=0;                                  /* nothing free in the pool below it */
    Chunk *chunks_=nullptr;
    size_t chunk_count_=0,free_pages_=0;
    uint64_t free_head_=0;                             /* free table pages, linked through their first word */
    NativeAdrenoSmmuProgrammer programmer_{};
    ArmSmmu4KStream streams_[NativeAdrenoSmmuContext::MaxStreams]{};
    size_t stream_count_=0;
    unsigned bank_=0,asid_=0;
    uint64_t context_offset_=0;
    GpuSpacePower power_{};
    bool attached_=false,dead_=false,stale_=false;

    size_t after(uint64_t iova) const;
    IOReturn insert(GpuRange *,size_t at);
    IOReturn grow(size_t pages);
    IOReturn addChunk(size_t bytes);
    IOReturn mapRuns(GpuRange *,const ArmSmmu4KPagedRuns &,GpuAccess);
    IOReturn remapRuns(GpuRange *,uint64_t dst_offset,uint64_t bytes,const ArmSmmu4KPagedRuns &,GpuAccess,bool defer_flush);
    void invalidate(const GpuRange *);
    bool flush(const GpuRange *);
    void fail();
    static int tableAllocate(void *,uint64_t *,volatile uint64_t **);
    static void tableRelease(void *,uint64_t,volatile uint64_t *);
    static volatile uint64_t *tableCpu(void *,uint64_t);
    static int tablePublish(void *,volatile uint64_t *,size_t);
};
#endif
