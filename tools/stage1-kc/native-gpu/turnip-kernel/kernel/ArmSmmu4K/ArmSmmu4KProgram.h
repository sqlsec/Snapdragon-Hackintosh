/* SPDX-License-Identifier: MIT */
#ifndef ARM_SMMU_4K_PROGRAM_H
#define ARM_SMMU_4K_PROGRAM_H
#include "ArmSmmu4KContext.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Byte offsets are relative to one real, owned SMMUv2 MMIO mapping. All I/O
 * callbacks return 0 on success. read/write64 must perform actual aligned
 * 64-bit TTBR accesses; barrier orders table visibility and device writes.
 * A barrier is NOT cache cleaning. No callback may silently fake success. */
typedef struct {
    void *cookie;
    size_t register_bytes;
    int (*read32)(void *,size_t,uint32_t *);
    int (*read64)(void *,size_t,uint64_t *);
    int (*write32)(void *,size_t,uint32_t);
    int (*write64)(void *,size_t,uint64_t);
    int (*barrier)(void *);
} ArmSmmu4KIo;
typedef struct {unsigned slot;uint16_t sid;} ArmSmmu4KStream;
/* TLBIASID and the bounded TLBSYNC (budget reads of TLBSTATUS) of the context bank at context_offset, which the caller owns: when it
 * returns Success no translation cached for the ASID is used any more. */
ArmSmmu4KStatus ArmSmmu4KSyncContextTlb(const ArmSmmu4KIo *,uint64_t context_offset,unsigned asid,unsigned budget);
/* As ArmSmmu4KSyncContextTlb, but TLBIVAL of every page of [iova, iova + bytes) (4K aligned, at most ArmSmmu4KTlbPageLimit pages): an
 * unmap drops the translations it removed and keeps every other cached one, as Linux's io-pgtable unmap does. For leaf changes only. */
enum {ArmSmmu4KTlbPageLimit=512};
ArmSmmu4KStatus ArmSmmu4KSyncContextTlbPages(const ArmSmmu4KIo *,uint64_t context_offset,unsigned asid,uint64_t iova,uint64_t bytes,
    unsigned budget);
#ifdef __cplusplus
}
#endif
#endif
