// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
#include "EncHostFixture.h"
#include "Sm8750VideoVTSurface.h"
#include "Sm8750VideoVTCallerSurface.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace sm8750video::vtsurface;

// IOSurface with one 320x240 '420v' surface (ID 7) that only ownerTask may see, its pixels 8 KiB into
// its memory.
namespace fakeiosurface {
int ownerTag, otherTag;
task_t const ownerTask = &ownerTag, otherTask = &otherTag;
std::vector<uint8_t> backing(8192 + 115200);
uint64_t allocSize = 115200;
task_t lastTask = nullptr;
unsigned live = 0, locks = 0, unlocks = 0;
uint32_t lockOptions = ~0u, unlockOptions = ~0u;
struct Object : OSObject {
  IOMemoryDescriptor memory;
  Object() { memory.addr = backing.data(); memory.len = backing.size(); ++live; }
  ~Object() override { --live; }
};
}
namespace sm8750video { namespace vtsurface {
using namespace fakeiosurface;
OSObject *rootLookupSurface(OSObject *, uint32_t id, task_t task) {
  lastTask = task;
  return id == 7 && task == ownerTask ? new Object() : nullptr;
}
IOMemoryDescriptor *surfaceMemory(const OSObject *o) { return &static_cast<Object *>(const_cast<OSObject *>(o))->memory; }
uint64_t surfaceAllocOffset(const OSObject *) { return 8192; }
uint64_t surfaceAllocSize(const OSObject *) { return allocSize; }
uint32_t surfacePixelFormat(const OSObject *) { return vtwire::cc("420v"); }
uint32_t surfacePlaneCount(const OSObject *) { return 2; }
uint64_t surfacePlaneWidth(const OSObject *, uint32_t p) { return 320 >> p; }
uint64_t surfacePlaneHeight(const OSObject *, uint32_t p) { return 240 >> p; }
uint64_t surfacePlaneOffset(const OSObject *, uint32_t p) { return p ? 76800 : 0; }
uint64_t surfacePlaneBytesPerRow(const OSObject *, uint32_t) { return 320; }
uint8_t surfacePlaneCompression(const OSObject *, uint32_t) { return 0; }
IOReturn deviceLockSurface(OSObject *, uint32_t options) { ++locks; lockOptions = options; return kIOReturnSuccess; }
IOReturn deviceUnlockSurface(OSObject *, uint32_t options) { ++unlocks; unlockOptions = options; return kIOReturnSuccess; }
} }

// A surface is reached only with the caller's task, held until release(), and every device lock is
// undone exactly once with the options it was taken with.
static void callerTest() {
  using namespace fakeiosurface;
  Caller c;
  assert(!resolve(otherTask, 7, c));
  assert(lastTask == otherTask);
  assert(!c.surface);
  assert(!resolve(ownerTask, 0, c));
  assert(!resolve(nullptr, 7, c));
  assert(live == 0);
  assert(resolve(ownerTask, 7, c));
  assert(lastTask == ownerTask);
  assert(live == 1);
  assert(c.memory->getLength() == backing.size());
  assert(c.offset == 8192);
  assert(c.layout.id == 7 && c.layout.size == 115200);
  assert(sm8750video::vtcontract::surface(c.layout));
  lock(c, kLockWrite);
  lock(c, kLockReadOnly);
  assert(locks == 1);
  assert(lockOptions == kLockWrite);
  release(c);
  assert(unlocks == 1);
  assert(unlockOptions == kLockWrite);
  assert(!c.surface && !c.locked);
  assert(live == 0);
  assert(resolve(ownerTask, 7, c));
  lock(c, kLockReadOnly);
  unlock(c);
  unlock(c);
  assert(locks == 2 && unlocks == 2);
  assert(unlockOptions == kLockReadOnly);
  release(c);
  assert(unlocks == 2);
  assert(live == 0);
  allocSize = backing.size();
  assert(!resolve(ownerTask, 7, c));
  assert(!c.surface && live == 0);
  allocSize = 115200;
}

static void copyTest(bool ten) {
  using namespace sm8750video;
  native::Layout l;
  if(ten){
    l.codec=vtwire::cc("hvc1");l.width=l.codedWidth=3840;l.height=l.codedHeight=2160;
    l.bitdepth=10;l.format=vtwire::cc("x420");l.stride=7680;l.scanlines=2176;
    l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset+l.stride*((l.scanlines/2+15)&~15u);
  }
  const unsigned rowBytes=l.width*(ten?2:1);
  vtcontract::Surface s;s.id=7;s.format=l.format;s.planes=2;
  const uint64_t dstStride=ten?8000:352;
  s.plane[0]={l.width,l.height,256,dstStride,0};
  s.plane[1]={l.width/2,l.height/2,256+dstStride*l.height+512,dstStride,0};
  s.size=s.plane[1].offset+dstStride*(l.height/2)+512;
  std::vector<uint8_t> src(l.bytes,0xcd),dst(s.size,0xa5),touched(s.size);
  for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
    uint8_t *r=src.data()+(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride;
    for(unsigned x=0;x<l.width;++x){
      const uint16_t value=uint16_t(((x+3*y+211*p)&1023)<<6);
      if(ten)memcpy(r+2*x,&value,2);else r[x]=uint8_t(x+3*y+71*p);
    }
  }
  struct LinearWindow {
    std::vector<uint8_t> &buf;
    bool operator()(uint64_t offset,uint8_t *&va,uint64_t &len) const {
      if(offset>=buf.size())return false;
      va=buf.data()+offset;
      len=buf.size()-offset;
      return true;
    }
  } linear{dst};
  struct NoopPublisher {
    void clean(const uint8_t *,uint64_t) const {}
    void finish() const {}
  } noop;
  assert(vtsurface::copyAndPublishSegments(l,src.size(),src.data(),s,linear,noop));
  for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
    const auto out=s.plane[p].offset+uint64_t(y)*s.plane[p].stride;
    assert(!memcmp(dst.data()+out,src.data()+(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride,rowBytes));
    memset(touched.data()+out,1,rowBytes);
  }
  for(size_t i=0;i<dst.size();++i)if(!touched[i])assert(dst[i]==0xa5);

  // A noncoherent reader retains this backing across two producer rewrites.
  // memcpy/ordering alone leaves its RAM view stale; publication must cover
  // every active byte before the completion fence, without writing padding.
  struct Device {
    const std::vector<uint8_t> &cpu;
    std::vector<uint8_t> ram;
    unsigned cleans=0,completions=0;
    Device(const std::vector<uint8_t> &v):cpu(v),ram(v.size(),0){}
    void clean(const uint8_t *p,uint64_t bytes){
      const size_t offset=size_t(p-cpu.data());
      assert(offset<=cpu.size() && bytes<=cpu.size()-offset);
      memcpy(ram.data()+offset,p,size_t(bytes));++cleans;
    }
    void finish(){assert(cleans==2*(completions+1));++completions;}
  } device(dst);
  auto bad=s;bad.format=vtwire::cc(ten?"420v":"x420");assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));
  bad=s;bad.plane[1].offset=bad.plane[0].offset;assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));
  bad=s;bad.plane[1].nonlinear=1;assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));
  bad=s;bad.plane[1].offset=UINT64_MAX-8;assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));
  bad=s;bad.plane[0].stride=rowBytes-1;assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));
  assert(!vtsurface::copyAndPublishSegments(l,l.bytes-1,src.data(),s,linear,device));
  auto badLayout=l;badLayout.uvOffset+=2;assert(!vtsurface::copyAndPublishSegments(badLayout,src.size(),src.data(),s,linear,device));
  if(ten){bad=s;++bad.plane[0].offset;assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),bad,linear,device));}
  assert(device.cleans==0 && device.completions==0);
  for(unsigned epoch=0;epoch<2;++epoch){
    for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
      auto at=(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride;
      for(unsigned x=0;x<rowBytes;++x)src[at+x]^=0xff;
    }
    const auto old=device.ram;
    assert(vtsurface::copyAndPublishSegments(l,src.size(),src.data(),s,linear,noop));
    bool stale=false;
    for(size_t i=0;i<dst.size();++i)if(touched[i] && old[i]!=dst[i])stale=true;
    assert(stale && device.ram==old); // uncleaned writes leave a noncoherent reader stale
    assert(vtsurface::copyAndPublishSegments(l,src.size(),src.data(),s,linear,device));
    for(size_t i=0;i<dst.size();++i)if(touched[i])assert(device.ram[i]==dst[i]);
  }
  const auto cleanCalls=device.cleans;
  assert(!vtsurface::copyAndPublishSegments(l,l.bytes-1,src.data(),s,linear,device));
  assert(device.cleans==cleanCalls && device.completions==2);

  // Scattered 4 KiB physical segments (non-monotonic page order, sub-page offset,
  // rows straddling page boundaries, and inter-plane gap untouched/uncleaned).
  const size_t pageBytes=4096;
  const size_t pageCount=(s.size+pageBytes-1)/pageBytes;
  std::vector<uint8_t> physCpu(pageCount*pageBytes,0xa5),physRam(pageCount*pageBytes,0);
  std::vector<size_t> pageMap(pageCount);
  for(size_t i=0;i<pageCount;++i)pageMap[i]=pageCount-1-i;
  struct ScatteredWindow {
    std::vector<uint8_t> &backing;
    const std::vector<size_t> &map;
    uint64_t size;
    size_t failAt=~size_t(0);
    unsigned calls=0;
    bool operator()(uint64_t offset,uint8_t *&va,uint64_t &len){
      if(offset>=size)return false;
      const size_t pg=size_t(offset/4096),inPg=size_t(offset%4096);
      if(pg>=failAt)return false;
      ++calls;
      va=backing.data()+map[pg]*4096+inPg;
      uint64_t avail=4096-inPg;
      if(avail>size-offset)avail=size-offset;
      len=avail;
      return true;
    }
  } scattered{physCpu,pageMap,s.size};
  struct PhysPublisher {
    const std::vector<uint8_t> &cpu;
    std::vector<uint8_t> &ram;
    std::vector<uint8_t> cleaned;
    unsigned cleans=0,completions=0;
    PhysPublisher(const std::vector<uint8_t> &c,std::vector<uint8_t> &r):cpu(c),ram(r),cleaned(c.size(),0){}
    void clean(const uint8_t *p,uint64_t bytes){
      const size_t off=size_t(p-cpu.data());
      assert(off<=cpu.size()&&bytes<=cpu.size()-off);
      memcpy(ram.data()+off,p,size_t(bytes));
      memset(cleaned.data()+off,1,size_t(bytes));
      ++cleans;
    }
    void finish(){++completions;}
  } physPub(physCpu,physRam);
  assert(vtsurface::copyAndPublishSegments(l,src.size(),src.data(),s,scattered,physPub));
  assert(physPub.completions==1&&physPub.cleans>=2&&scattered.calls>=pageCount-1);
  const uint64_t p0End=s.plane[0].offset+(l.height-1)*s.plane[0].stride+rowBytes;
  const uint64_t p1End=s.plane[1].offset+(l.height/2-1)*s.plane[1].stride+rowBytes;
  for(size_t i=0;i<s.size;++i){
    const size_t physOff=pageMap[i/4096]*4096+(i%4096);
    if(touched[i]){
      assert(physCpu[physOff]==dst[i]&&physRam[physOff]==dst[i]&&physPub.cleaned[physOff]);
    }else{
      assert(physCpu[physOff]==0xa5);
      if(i<s.plane[0].offset||(i>=p0End&&i<s.plane[1].offset)||i>=p1End)
        assert(!physPub.cleaned[physOff]);
    }
  }
  // Contiguous-stride fast path (1080p NV12: l.stride == dstStride == rowBytes == 1920)
  // over mixed multi-page runs and single-page segments.
  if(!ten){
    native::Layout hd;
    hd.width=hd.codedWidth=1920;hd.height=hd.codedHeight=1080;
    hd.stride=1920;hd.scanlines=1088;hd.uvOffset=1920*1088;
    hd.bytes=hd.uvOffset+1920*544;
    vtcontract::Surface hs;hs.id=9;hs.format=hd.format;hs.planes=2;
    hs.plane[0]={1920,1080,256,1920,0};
    hs.plane[1]={960,540,256+1920ull*1080+256,1920,0};
    hs.size=hs.plane[1].offset+1920ull*540+256;
    std::vector<uint8_t> hsrc(hd.bytes,0x3c),hcpu(hs.size,0xa5),hram(hs.size,0);
    for(size_t i=0;i<hd.bytes;++i)hsrc[i]=uint8_t((i*37+11)&255);
    struct ChunkWindow {
      std::vector<uint8_t> &b;
      uint64_t size;
      bool operator()(uint64_t off,uint8_t *&va,uint64_t &len) const {
        if(off>=size)return false;
        const uint64_t chunk=((off/4096)%3==0)?12288:4096;
        va=b.data()+off;
        len=chunk-(off%4096);
        if(len>size-off)len=size-off;
        return true;
      }
    } chunkWin{hcpu,hs.size};
    PhysPublisher hpub(hcpu,hram);
    assert(vtsurface::copyAndPublishSegments(hd,hsrc.size(),hsrc.data(),hs,chunkWin,hpub));
    assert(hpub.completions==1);
    assert(!memcmp(hram.data()+hs.plane[0].offset,hsrc.data(),1920ull*1080));
    assert(!memcmp(hram.data()+hs.plane[1].offset,hsrc.data()+hd.uvOffset,1920ull*540));
    for(size_t i=0;i<256;++i)assert(hcpu[i]==0xa5&&!hpub.cleaned[i]);
    for(size_t i=hs.plane[0].offset+1920ull*1080;i<hs.plane[1].offset;++i)assert(hcpu[i]==0xa5&&!hpub.cleaned[i]);
  }
  // Mid-copy window failure returns false without calling finish().
  ScatteredWindow failWin{physCpu,pageMap,s.size,pageCount/2};
  PhysPublisher failPub(physCpu,physRam);
  assert(!vtsurface::copyAndPublishSegments(l,src.size(),src.data(),s,failWin,failPub));
  assert(failPub.completions==0);
}
int main() {
  copyTest(false);copyTest(true);
  callerTest();
  // cachedSurfaceRoot() reuses one retained instance and releaseSurfaceRoot() drops it cleanly.
  IOService *r1 = cachedSurfaceRoot();
  IOService *r2 = cachedSurfaceRoot();
  assert(r1 && r1 == r2);
  releaseSurfaceRoot();
  puts("Sm8750Video VT surface tests: NV12/P010 gradients arbitrary-stride/offset padding 4K/64MiB bounds reused-noncoherent-publication caller-task-only device-lock pass");
}
