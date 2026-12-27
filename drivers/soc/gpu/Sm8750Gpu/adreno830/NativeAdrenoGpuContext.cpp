/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoGpuContext.h"
#include <IOKit/IOLib.h>

static const uint64_t kIovas[GpuBufferCount]={GpuSqeIova,GpuAqeIova,GpuRingIova,GpuMemptrsIova,GpuPwrupIova,GpuScratchIova};
static const size_t kBytes[GpuBufferCount]={GpuSqeBytes,GpuAqeBytes,GpuRingBytes,GpuPageSize,GpuPageSize,GpuPageSize};
/* ARCHITECTURE 4.6.2/4.6.3: the microcode is read and executed by the CP and readable without privilege (adreno_fw_create_bo maps
 * it MSM_BO_GPU_READONLY without NOEXEC; PTE 0x...EC3); the ring is privileged read-only (0x0060...E83); memptrs, pwrup and
 * scratch privileged read/write (0x0060...E03): CP fetches of the ring, the RPTR shadow and in-ring packets run with APRIV,
 * user IBs without it, so a user IB can reach neither. */
static const unsigned kPermissions[GpuBufferCount]={
    ArmSmmu4KRead|ArmSmmu4KExecute,ArmSmmu4KRead|ArmSmmu4KExecute,ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged};
/* The input size a stage-1 context can take, from IDR2.UBS (bits 11:8, {32,36,40,42,44,48}): the bound the kit's encoder checks the
 * context's input bits against (ArmSmmu4KEncodeContext). IDR2.IAS (bits 3:0) is the stage-2 input size and bounds nothing here. 0 for
 * an encoding the kit cannot use. SM8750 reports UBS 48 bits, IAS 36 (A830_SMMU_IDR2_SM8750 0x5511). */
static unsigned smmuInputBits(uint32_t idr2)
{
    static const uint8_t bits[6]={32,36,40,42,44,48};
    const unsigned code=(idr2>>8)&15;
    return code>5?0u:bits[code];
}

IOReturn NativeAdrenoGpuContext::allocateBuffers()
{
    /* A zeroed table page translates nothing: zero descriptors are invalid at every level. */
    IOReturn status=zeros_.allocate(GpuPageSize,output_bits_,true);
    if(!status)status=prr_.allocate(GpuPageSize,output_bits_,true);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        status=buffers_[i].allocate(kBytes[i],output_bits_,true);
        if(!status)status=buffers_[i].makeWriteCombined();
    }
    return status;
}
IOReturn NativeAdrenoGpuContext::mapBuffers()
{
    IOReturn status=space_.reserveAt(&null_,0,GpuNullBytes);
    if(!status)status=space_.fill(&null_,zeros_,{ArmSmmu4KRead,false});
    if(!status)status=space_.reserveAt(&gmem_,GpuGmemIova,GpuGmemBytes);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        status=space_.reserveAt(&ranges_[i],kIovas[i],kBytes[i]);
        if(!status)status=space_.map(&ranges_[i],buffers_[i],{kPermissions[i],false});
    }
    return status;
}
IOReturn NativeAdrenoGpuContext::bringUp(const NativeAdrenoGpuContextConfig &config,NativeAdrenoGmuContextReport *report)
{
    *report={};
    if(used_)return kIOReturnBusy;
    const NativeAdrenoSmmuProgrammer *programmer=config.programmer;
    if(!programmer || config.slot>127 || config.lpac_slot>127 || config.slot==config.lpac_slot || config.sid==config.lpac_sid ||
        config.sid>0x7fff || config.lpac_sid>0x7fff)return kIOReturnBadArgument;
    used_=true;
    output_bits_=report->output_bits=NativeAdrenoSmmuOutputBits(programmer->id2);
    if(!output_bits_ || smmuInputBits(programmer->id2)<GpuInputBits)return report->status=kIOReturnUnsupported;
    uint64_t root=0;
    IOReturn status=kIOReturnSuccess;
    const auto run=[&](Step step,auto action) {if(!status) {report->step=step;status=action();}};
    run(Allocate,[&] {return allocateBuffers();});
    run(Prepare,[&] {
        IOReturn prepared=space_.prepare({GpuInputBits,output_bits_,GpuApertureBytes,GpuPoolStart,GpuApertureBytes},&root);
        if(!prepared)prepared=smmu_.prepare(root,config.bank,config.asid,output_bits_,GpuInputBits);
        return prepared?prepared:smmu_.setUpperGuard(zeros_.spans()[0].physical);
    });
    run(Program,[&] {
        const ArmSmmu4KStream route{config.slot,config.sid};
        const IOReturn programmed=smmu_.program(programmer,&route,1);
        report->program=*smmu_.programReport();
        return programmed;
    });
    run(Attach,[&] {return smmu_.attach();});
    /* ARCHITECTURE 4.5.5: SID1 -> slot 3 -> CB0 once CB0 is enabled and before the SQE starts; without it BR/BV stop at THREAD_SYNC
     * (PC 0xE3/0x4A) and the RPTR never moves. */
    run(Lpac,[&] {return smmu_.addStream({config.lpac_slot,config.lpac_sid});});
    report->streams=uint32_t(smmu_.streamCount());
    run(VmAttach,[&] {return space_.attach(smmu_.binding());});
    run(Map,[&] {return mapBuffers();});
    if(!status)report->step=Ready;
    return report->status=status;
}
IOReturn NativeAdrenoGpuContext::buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const
{
    for(unsigned i=0;i<GpuBufferCount;++i) {
        const GpuMemory &m=buffers_[i];
        if(!ranges_[i].mapped)return kIOReturnNotReady;
        out[i]={m.spans()[0].physical,m.bytes(),kIovas[i],m.mapping()};
    }
    return kIOReturnSuccess;
}
