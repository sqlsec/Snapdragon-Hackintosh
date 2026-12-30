/* SPDX-License-Identifier: MIT */
#include "ArmSmmu4KProgram.h"
enum {TLBIASID=0x610,TLBIVAL=0x620,TLBSYNC=0x7f0,TLBSTATUS=0x7f4};

static int valid(const ArmSmmu4KIo *io,uint64_t context_offset,unsigned asid,unsigned budget)
{
    return io && io->write32 && io->write64 && io->read32 && io->barrier && budget && context_offset &&
        context_offset<=io->register_bytes && io->register_bytes-context_offset>=0x7f8 && asid<=0xffff;
}
static ArmSmmu4KStatus sync(const ArmSmmu4KIo *io,size_t cb,unsigned budget)
{
    if(io->write32(io->cookie,cb+TLBSYNC,UINT32_MAX) || io->barrier(io->cookie))return ArmSmmu4KIoError;
    for(unsigned i=0;i<budget;++i) {
        uint32_t status;
        if(io->read32(io->cookie,cb+TLBSTATUS,&status))return ArmSmmu4KIoError;
        /* The barrier orders the completed read before the caller recycles normal-memory tables or pages. */
        if(!(status&1))return io->barrier(io->cookie)?ArmSmmu4KIoError:ArmSmmu4KSuccess;
    }
    return ArmSmmu4KTimeout;
}
ArmSmmu4KStatus ArmSmmu4KSyncContextTlb(const ArmSmmu4KIo *io,uint64_t context_offset,unsigned asid,unsigned budget)
{
    if(!valid(io,context_offset,asid,budget))return ArmSmmu4KArgument;
    const size_t cb=(size_t)context_offset;
    if(io->barrier(io->cookie) || io->write32(io->cookie,cb+TLBIASID,asid))return ArmSmmu4KIoError;
    return sync(io,cb,budget);
}
ArmSmmu4KStatus ArmSmmu4KSyncContextTlbPages(const ArmSmmu4KIo *io,uint64_t context_offset,unsigned asid,uint64_t iova,uint64_t bytes,
    unsigned budget)
{
    if(!valid(io,context_offset,asid,budget) || ((iova|bytes)&4095) || !bytes || bytes/4096>ArmSmmu4KTlbPageLimit)return ArmSmmu4KArgument;
    const size_t cb=(size_t)context_offset;
    if(io->barrier(io->cookie))return ArmSmmu4KIoError;
    /* TLBIVAL, AArch64 format: VA[55:12] in bits 43:0, the ASID in bits 63:48. */
    for(uint64_t at=iova;at<iova+bytes;at+=4096)
        if(io->write64(io->cookie,cb+TLBIVAL,((at>>12)&((UINT64_C(1)<<44)-1))|((uint64_t)asid<<48)))return ArmSmmu4KIoError;
    return sync(io,cb,budget);
}
