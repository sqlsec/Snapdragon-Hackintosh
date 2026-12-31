#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the actual idle import methods with deterministic IOKit doubles."""
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
import sys
src = Path(__file__).resolve().parent
s = (src/'X1EAdrenoService.cpp').read_text(encoding='utf8')
cp = (src/'X1EAdrenoCp.cpp').read_text(encoding='utf8')
def between(text, a, b):
    p = text.index(a)
    return text[p:text.index(b, p)]
assert s.index('reclaimableImports && beginSubmit()') < s.index('ClientBo *bo = findBoLocked(access.handle)') < s.index('IOReturn ret = x1eGpuSubmitIbs(')
assert s.count('finishSubmit(false);') == 2
assert s.count('rebuilt = buildImportMap(md, bytes, fRaw);') == 2
assert 'if (rebuilt) pinnedBo->rawMap = rebuilt;' in s
assert 'if (reclaimableImports) finishSubmit(ret == kIOReturnSuccess);' in s
assert s.index('noteFence(ringIdx, fence);') < s.index('if (reclaimableImports) finishSubmit(ret == kIOReturnSuccess);')
stop = between(s, 'void NativeAdrenoUserClient::stop(', 'void NativeAdrenoUserClient::releaseClientStorage(')
assert stop.index('unregisterIdleClient();') < stop.index('cleanupAllBos();') < stop.index('releaseClientStorage();')
code = r"""
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "NativeAdrenoABI.h"
#include "X1EAdrenoPreempt.h"
static int allocs;
void *IOMallocZero(size_t n) { ++allocs; return calloc(1,n); }
void IOFree(void *x,size_t) { --allocs; free(x); }
#include "X1ERingDeps.h"
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
bool IOLockTryLock(Lock *l) { if(l->held)return false; IOLockLock(l); return true; }
using IOInterruptState=int;
int IOSimpleLockLockDisableInterrupt(Lock *l){IOLockLock(l); return 0;}
void IOSimpleLockUnlockEnableInterrupt(Lock *l,int){IOLockUnlock(l);}
static bool track=true;
bool x1eGpuTracksRingDeps() { return track; }

Lock cpLock,statusLock;
struct CP {
    bool systemSleepBlocked=false, ready=true,preemptReady=true,slumbering=false,poisoned=false;
    struct { bool dead,armed; } preempt{};
    struct { uint32_t *cpu; } memptrs[2]{};
    uint32_t wptr[2]{};
    Lock *lock=&cpLock, *statusLock=&::statusLock;
    x1e_gpu::DualRingFenceState *dualRing=nullptr;
} gCp;
bool x1eGpuIsSlumbering(){ return gCp.slumbering; }
""" + between(cp,'static inline bool ringBusyLocked()', 'static inline uint64_t nowUs()') + between(cp, 'bool x1eGpuRawReclaimReady()', 'bool x1eGpuRingBusy()') + r"""
using IOByteCount=uint64_t;
using IOReturn=int;
enum { kIOReturnSuccess, kIOReturnNotReady, kIOReturnNoResources, kIOReturnNotFound,
       kIOMemoryMapperNone, kIODirectionOut, kIODirectionInOut };
uint64_t ticks=4000000000ULL,gRawReserve,gRawAllocErrors,gIdleUnpinTotal,gIdleUnpinBytes;
uint32_t gGpuIdleUnpinMs=2000;
uint64_t mach_absolute_time() {return ticks;}
void absolutetime_to_nanoseconds(uint64_t n,uint64_t *p){*p=n;}
struct IOMemoryDescriptor {
    uint64_t pa=4096;
    bool wire=true, mapped=true, failPrep=false,failMap=false,badPa=false,ro=false;
    int preps=0, releases=0;
    uint64_t getPhysicalSegment(uint64_t off,uint64_t *n,int){
        assert(wire); if(n)*n=4096; return badPa?0:pa+off;
    }
    int prepare(int dir) { assert(!wire && (dir==kIODirectionOut)==ro);
        if(failPrep)return kIOReturnNotReady;
        ++preps; wire=true; return 0;
    }
    void complete(int dir){assert(wire && !mapped && (dir==kIODirectionOut)==ro); wire=false;}
    void release(){assert(!wire && !mapped && !releases); ++releases;}
};
static constexpr int kMaxClientBos=70;
IOMemoryDescriptor mem[kMaxClientBos];
int x1eGpuMapClientPages(uint64_t iova,IOMemoryDescriptor *m,uint64_t,bool,uint32_t,bool ro){
    assert(&mem[iova>>12]==m && !m->mapped && m->wire && m->ro==ro);
    if(m->failMap)return kIOReturnNotReady;
    m->mapped=true;return 0;
}
void (*onUnmap)()=nullptr;
void x1eGpuUnmapClientPages(uint64_t iova,uint64_t) {
    auto &m=mem[iova>>12]; assert(m.mapped&&m.wire);m.mapped=false;
    if(onUnmap)onUnmap();
}
uint64_t gLiveAllocBytes, gContig2mLiveBytes;
static IOMemoryDescriptor *deferred=nullptr;
void x1eGpuUnmapClientPagesDeferred(uint64_t iova,uint64_t bytes,IOMemoryDescriptor *md,bool ro) {
    assert(!deferred && md->wire && md->ro==ro && md==&mem[iova>>12]);
    x1eGpuUnmapClientPages(iova,bytes);
    deferred=md;
}
""" + between(s,'struct ClientBo {','} // namespace') + r"""
struct IOService {};
struct IOUserClient { bool start(IOService *p) { return p != nullptr; } };
enum { kIOUserClientDefaultLockingKey=1, kIOUserClientDefaultLockingSetPropertiesKey=2,
       kIOUserClientDefaultLockingSingleThreadExternalMethodKey=4, kOSBooleanFalse=0 };
void IORWLockWrite(Lock *l) { IOLockLock(l); }
void IORWLockUnlock(Lock *l) { IOLockUnlock(l); }
struct NativeAdrenoUserClient : IOUserClient {
    static inline Lock registry;
    static inline Lock *sClientsLock=&registry;
    static inline NativeAdrenoUserClient *sClientsHead=nullptr;
    NativeAdrenoUserClient *fNextClient=nullptr;
    bool fRegistered=false, fClosing=false, drained=false, cleaned=false;
    Lock gate, *fGate=&gate;
    int policy=0;
    void setProperty(int key, int val) { assert(!fRegistered && !val); policy|=key; }
    void drainFences() { assert(fClosing && !fRegistered && !gate.held && !registry.held); drained=true; }
    void cleanupAllBos() { assert(drained && !fRegistered); cleaned=true; }
    void terminate() { assert(cleaned); }
    bool start(IOService *);
    IOReturn clientClose();
    static void sweepAllIdleClients(bool);
    Lock a,b,*fLock=&a,*fMemLock=&b;
    ClientBo bos[kMaxClientBos]{}, *fBos=bos;
    bool fNeedsRepin=false,fIsWindowServer=false;
    uint32_t fSubmitsInFlight=0;
    uint64_t fLastSubmitAbs=0,fMappedBytes=0,fMappedBos=0,fMappedImported=0,fMappedPeak=0,fPeakImported=0;
    x1e_raw::State *fRaw=x1e_raw::State::create();
    ClientBo *findBoLocked(uint64_t h){assert(a.held);return &fBos[h-1];}
    void publishVa(bool){}
""" + between(s,'    void accountUnmapLocked(ClientBo *bo);','    ClientBo *allocBoSlotLocked();') + '};\n'
code += between(s,'bool NativeAdrenoUserClient::start(', 'void NativeAdrenoUserClient::noteFence(')
code += between(s,'IOReturn NativeAdrenoUserClient::clientClose()', 'ClientBo *NativeAdrenoUserClient::findBoLocked(')
code += between(s,'void NativeAdrenoUserClient::accountUnmapLocked(ClientBo *bo)','// VA dump (2026-12-04):') + r"""
NativeAdrenoUserClient c;
void add(int i) {
    auto &m=mem[i];auto &bo=c.bos[i];
    m.ro=bool(i&1); m.pa=4096*(i+1);
    bo.inUse=bo.imported=bo.prepared=bo.pinned=bo.mapped=true;
    bo.bytes=4096;bo.md=&m;bo.handle=i+1;bo.iova=i*4096;bo.readOnly=m.ro;
    if(track)bo.rawMap=buildImportMap(&m,4096,c.fRaw);
    bo.lastUseAbs=1;c.accountPinLocked(&bo);
    assert(bo.writePage(0)==m.pa);
}
int main(){
    IOService provider;
    assert(!c.start(nullptr) && !c.fRegistered);
    assert(c.start(&provider) && c.fRegistered && c.policy==7 && c.sClientsHead==&c);
    c.registerIdleClient();
    assert(!c.fNextClient);
    x1e_gpu::DualRingFenceState d; d.reset(0);
    uint32_t r0[2]{},r1[2]{};gCp.dualRing=&d;
    gCp.memptrs[0].cpu=r0;gCp.memptrs[1].cpu=r1;
    add(0);auto &bo=c.bos[0];
    auto skip=[](){c.sweepIdleImports(true);assert(gIdleUnpinTotal==0 && c.bos[0].pinned);};
    for(bool *flag:{&gCp.systemSleepBlocked,&gCp.slumbering,&gCp.poisoned,&gCp.preempt.armed,&gCp.preempt.dead,&cpLock.held,&c.fIsWindowServer}){
        *flag=true;skip();*flag=false;
    }
    gGpuIdleUnpinMs=0;skip();gGpuIdleUnpinMs=2000;
    track=false;skip();track=true;
    gCp.preemptReady=false;skip();gCp.preemptReady=true;
    c.b.held=true;skip();c.b.held=false;
    bo.pendingFree=true;skip();bo.pendingFree=false;
    bo.submitPins=1;skip();bo.submitPins=0;
    bo.pinCount=1;skip();bo.pinCount=0;
    for(int i=0;i<2;++i){gCp.wptr[i]=4;skip();gCp.wptr[i]=0;}
    d.onSubmit(0,1);d.onSubmit(1,2);skip();r1[1]=2;skip();r0[1]=1;
    d.onSubmit(1,3);skip();r1[1]=3;
    assert(!c.beginSubmit());skip();c.finishSubmit(true);
    c.sweepIdleImports(false);assert(!gIdleUnpinTotal);ticks+=2000000000ULL;
    auto *old=bo.rawMap;
    x1e_raw::Access a{{old,0,1},0,true};
    x1e_raw::Batch batch{&a,1,&c.fRaw->ledger};
    batch.ledger->record(0,batch,1);
    add(1);
    c.sweepAllIdleClients(false);
    if (gIdleUnpinTotal != 2) {
        fprintf(stderr, "FAIL: two idle dual-ring imports must be reclaimed\n");
        return 2;
    }
    assert(gIdleUnpinTotal==2 && !bo.rawMap && !bo.cachedWritePa && old->refs==1);
    assert(!c.fMappedBytes && !c.fMappedBos && !c.fMappedImported);
    mem[0].pa=0x90000;
    assert(c.beginSubmit());mem[1].failPrep=true;
    assert(c.ensureImportsPinned()==kIOReturnNotReady);
    assert(c.fNeedsRepin && bo.pinned && !c.bos[1].pinned);
    mem[1].failPrep=false;mem[1].badPa=true;
    assert(c.ensureImportsPinned()==kIOReturnNoResources && !mem[1].wire);
    mem[1].badPa=false;mem[1].failMap=true;
    assert(c.ensureImportsPinned()==kIOReturnNotReady && !mem[1].wire);
    mem[1].failMap=false;
    assert(!c.ensureImportsPinned() && !c.fNeedsRepin && mem[0].preps==1);
    assert(bo.writePage(0)==0x90000 && bo.rawMap->runs[0].page==0x90 && old->runs[0].page==1);
    a.view.map=bo.rawMap;
    uint64_t fence=0;
    assert(batch.ledger->dependency(1,batch,fence)&&!fence);
    batch.ledger->record(0,batch,4);
    assert(batch.ledger->dependency(1,batch,fence)&&fence==4);
    c.finishSubmit(false); assert(!c.fSubmitsInFlight);
    for(int i=2;i<69;++i)add(i);
    onUnmap=[](){assert(c.beginSubmit());onUnmap=nullptr;};
    c.sweepIdleImports(true);
    assert(c.fMappedBos==69-32 && c.fNeedsRepin && c.fSubmitsInFlight==1);
    assert(!c.ensureImportsPinned() && c.fMappedBos==69);
    c.finishSubmit(true);c.sweepIdleImports(true);
    assert(!c.fMappedBos && !c.fMappedBytes);
    // A swept import still has a logical VA but no live pin. Final close
    // releases it once. Only an active mapping can transfer its pin to #224.
    DetachedBo retired{};
    retired.md=&mem[0]; retired.bytes=4096; retired.imported=retired.mapped=true;
    finalizeDetachedBo(retired);
    assert(!deferred && mem[0].releases==1);
    retired.md=&mem[69]; retired.iova=69*4096;
    retired.prepared=retired.pinned=true;
    finalizeDetachedBo(retired);
    assert(deferred==retired.md && deferred->wire && !deferred->releases);
    deferred->complete(kIODirectionInOut);
    deferred->release();
    deferred=nullptr;
    d.reset(0xfffffffe);d.onSubmit(0,0xffffffff);d.onSubmit(1,0);
    r0[1]=0xffffffff;r1[1]=0xfffffffe;assert(!x1eGpuRawReclaimReady());
    r1[1]=0;assert(x1eGpuRawReclaimReady());
    assert(c.clientClose()==kIOReturnSuccess && c.cleaned && !c.sClientsHead);
    c.fRaw->release();assert(!allocs);
    track=false;NativeAdrenoUserClient single;
    single.fMemLock=nullptr;
    assert(single.start(&provider) && single.policy==7 && !single.fRegistered && !single.sClientsHead);
    auto &x=single.bos[0];x.inUse=x.imported=x.prepared=x.pinned=x.mapped=true;
    IOMemoryDescriptor local;
    x.handle=1;x.bytes=4096;x.md=&local;
    single.accountPinLocked(&x);
    single.sweepIdleImports(true);assert(x.pinned);
    assert(single.clientClose()==kIOReturnSuccess && single.cleaned);
    single.fRaw->release();assert(!allocs);
    puts("PASS registry/close order, deferred release, dual-ring drain, wrap, sleep, delayed submit, retry, physical remap, RAW alias, batching and single ring");
}
"""
with TemporaryDirectory() as temp:
    path = Path(temp)/'idle.cpp'
    path.write_text('#include <initializer_list>\n' + code, encoding='utf8')
    binary=path.with_suffix('.exe')
    run([sys.argv[1] if len(sys.argv)>1 else 'clang++','-std=c++17','-O2',
         '-I'+str(src),'-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',str(path),'-o',str(binary)],check=True)
    run([str(binary)],check=True)
