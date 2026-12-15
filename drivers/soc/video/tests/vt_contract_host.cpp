// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
#include "Sm8750VideoVTContract.h"
#include "HEVCFixture.h"
#include "../VideoZeroCopy.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include <vector>
using namespace sm8750video;
static int failures;
#define CHECK(x) do { if(!(x)){std::printf("FAIL line %d: %s\n",__LINE__,#x); ++failures;} } while(0)
// Our synthesized headers isolate each admission boundary; actual Apple wire
// serialization and every compressed packet are also checked by video-v6 --self-test.
struct BitWriter {
  std::vector<uint8_t> raw; unsigned bit = 0;
  void put(uint32_t value, unsigned n) {
    for (unsigned i = n; i; --i) { if (!bit) raw.push_back(0); raw.back() |= ((value >> (i - 1)) & 1) << (7 - bit); bit = (bit + 1) % 8; }
  }
  void ue(uint32_t n) { ++n; unsigned bits = 0; for (auto v = n; v; v >>= 1) ++bits; put(0,bits-1); put(n,bits); }
  void se(int n) { ue(n <= 0 ? uint32_t(-2*n) : uint32_t(2*n-1)); }
  std::vector<uint8_t> nal(uint8_t header) {
    put(1,1); while (bit) put(0,1);
    std::vector<uint8_t> out{header}; unsigned zeros = 0;
    for (auto b:raw) { if (zeros >= 2 && b <= 3) { out.push_back(3); zeros=0; } out.push_back(b); zeros=b?0:zeros+1; }
    return out;
  }
};
static std::vector<uint8_t> makeSps(unsigned profile=77,unsigned poc=0,unsigned refs=2,unsigned width=19,bool fields=false,bool crop=false,unsigned reorder=1,bool gaps=false) {
  BitWriter b; b.put(profile,8);b.put(profile==66?0xc0:0x40,8);b.put(13,8);b.ue(0);b.ue(0);b.ue(poc);if(!poc)b.ue(1);
  b.ue(refs);b.put(gaps,1);b.ue(width);b.ue(14);b.put(!fields,1);b.put(1,1);b.put(crop,1);
  b.put(1,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);
  b.put(1,1);b.put(1,1);b.ue(0);b.ue(0);b.ue(9);b.ue(9);b.ue(reorder);b.ue(refs);
  return b.nal(0x67);
}
static std::vector<uint8_t> makePps(bool entropy=true,unsigned groups=0,bool redundant=false,unsigned sps=0) {
  BitWriter b;b.ue(0);b.ue(sps);b.put(entropy,1);b.put(0,1);b.ue(groups);b.ue(1);b.ue(0);b.put(1,1);b.put(2,2);
  b.se(-2);b.se(0);b.se(-2);b.put(1,1);b.put(0,1);b.put(redundant,1);return b.nal(0x68);
}
static std::vector<uint8_t> avcc(const std::vector<uint8_t> &s,const std::vector<uint8_t> &p) {
  std::vector<uint8_t> out{1,s[1],s[2],s[3],0xff,0xe1,uint8_t(s.size()>>8),uint8_t(s.size())};
  out.insert(out.end(),s.begin(),s.end());out.push_back(1);out.push_back(uint8_t(p.size()>>8));out.push_back(uint8_t(p.size()));out.insert(out.end(),p.begin(),p.end());return out;
}
static std::vector<uint8_t> picture(const avc::Config &c,unsigned type,unsigned frame,unsigned poc,unsigned firstMb=0,bool idr=false,bool reference=true,unsigned pps=0) {
  BitWriter b;b.ue(firstMb);b.ue(type);b.ue(pps);b.put(frame,c.s.frameBits);if(idr)b.ue(0);if(!c.s.pocType)b.put(poc,c.s.pocBits);
  return b.nal(uint8_t((reference?0x60:0)|(idr?5:1)));
}
static void appendNal(std::vector<uint8_t> &out,const std::vector<uint8_t> &nal) {
  const auto at=out.size();out.resize(at+4);vtwire::put32(out.data()+at,uint32_t(nal.size()));out.insert(out.end(),nal.begin(),nal.end());
}
static void appendAtom(std::vector<uint8_t> &out,uint32_t kind,const void *p,uint32_t n) {
  const auto at=out.size();out.resize(at+8+n);vtwire::put32(out.data()+at,8+n);vtwire::put32(out.data()+at+4,kind);if(n)memcpy(out.data()+at+8,p,n);
}
static std::vector<uint8_t> frameRequest(const std::vector<uint8_t> &sample,uint32_t flags=1,unsigned count=1,unsigned sizeDelta=0,unsigned timingBytes=72,const std::vector<uint8_t> *format=nullptr) {
  using namespace vtwire;
  uint8_t uuid[16]={},head[256]={};Writer w(head,sizeof head);w.header(cc("dfrm"),FlagRequest,uuid,23);w.s64(cc(",frm"),124);w.u32(cc(",dfl"),flags);
  std::vector<uint8_t> body;uint32_t bytes=uint32_t(sample.size())+sizeDelta;uint8_t timing[80]={};
  uint32_t scale=90000,valid=1;memcpy(timing+24+8,&scale,4);memcpy(timing+24+12,&valid,4);
  appendAtom(body,cc("nsmp"),&count,4);appendAtom(body,cc("ssiz"),&bytes,4);appendAtom(body,cc("stia"),timing,timingBytes);if(format)appendAtom(body,cc("fdsc"),format->data(),uint32_t(format->size()));appendAtom(body,cc("sdat"),sample.data(),uint32_t(sample.size()));
  std::vector<uint8_t> sbuf;appendAtom(sbuf,cc("sbuf"),body.data(),uint32_t(body.size()));
  std::vector<uint8_t> request(head,head+w.size());const auto at=request.size();request.resize(at+16+sbuf.size());
  put32(request.data()+at,uint32_t(16+sbuf.size()));put32(request.data()+at+4,cc("para"));put32(request.data()+at+8,cc(",sbf"));put32(request.data()+at+12,cc("=sbf"));memcpy(request.data()+at+16,sbuf.data(),sbuf.size());return request;
}
static std::vector<uint8_t> entry(unsigned key,uint32_t type,const std::vector<uint8_t> &value) {
  std::vector<uint8_t> body;uint8_t idx[2]={uint8_t(key),uint8_t(key>>8)};
  appendAtom(body,vtwire::cc("idxk"),idx,2);appendAtom(body,type,value.data(),uint32_t(value.size()));
  std::vector<uint8_t> out;appendAtom(out,vtwire::cc("keyv"),body.data(),uint32_t(body.size()));return out;
}
static std::vector<uint8_t> sampleFormatBody(const std::vector<uint8_t> &conf,bool protection=false,bool duplicate=false,uint32_t codecType=vtwire::cc("avc1"),uint32_t width=320,uint32_t height=240,bool stringKey=false) {
  using namespace vtwire;uint8_t plist[1024];Plist pl;int top=pl.data(conf.data(),uint32_t(conf.size()));unsigned n=pl.write(top,plist,sizeof plist);
  auto e=entry(codecType==cc("hvc1")?112:105,cc("datv"),{plist,plist+n});
  if(stringKey){
    Plist key;uint8_t name[128];const unsigned bytes=key.write(key.string(codecType==cc("hvc1")?"hvcC":"avcC"),name,sizeof name);
    std::vector<uint8_t> body;appendAtom(body,cc("strk"),name,bytes);appendAtom(body,cc("datv"),plist,n);
    e.clear();appendAtom(e,cc("keyv"),body.data(),uint32_t(body.size()));
  }
  auto descriptions=e;if(duplicate)descriptions.insert(descriptions.end(),e.begin(),e.end());
  if(protection){auto sinf=entry(109,cc("datv"),{plist,plist+n});descriptions.insert(descriptions.end(),sinf.begin(),sinf.end());}
  auto dict=entry(49,cc("dict"),descriptions);std::vector<uint8_t> extn;appendAtom(extn,cc("dict"),dict.data(),uint32_t(dict.size()));
  std::vector<uint8_t> fdsc;uint32_t media=cc("vide"),codec=codecType,dims[2]={width,height};
  appendAtom(fdsc,cc("mdia"),&media,4);appendAtom(fdsc,cc("codc"),&codec,4);appendAtom(fdsc,cc("vdim"),dims,8);appendAtom(fdsc,cc("extn"),extn.data(),uint32_t(extn.size()));return fdsc;
}
static void streamTests() {
  const auto s=makeSps(), p=makePps();auto conf=avcc(s,p);avc::Config c;
  CHECK(avc::config(conf.data(),uint32_t(conf.size()),c));CHECK(c.valid()&&c.pocType==0&&c.hfiProfile()==2&&c.hfiLevel()==4&&c.s.maxReorder==1&&c.s.maxDpb==2);
  codec::Config wrapped;CHECK(codec::parseAvc(conf.data(),uint32_t(conf.size()),wrapped));
  auto formatBody=sampleFormatBody(conf);vtwire::Atom fdsc;fdsc.type=vtwire::cc("fdsc");fdsc.body=formatBody.data();fdsc.size=uint32_t(formatBody.size());
  CHECK(vtcontract::sampleFormat(fdsc,wrapped));
  for(auto bad:{sampleFormatBody(conf,true),sampleFormatBody(conf,false,true),sampleFormatBody(avcc(makeSps(77,2),p))}){
    fdsc.body=bad.data();fdsc.size=uint32_t(bad.size());CHECK(!vtcontract::sampleFormat(fdsc,wrapped));
  }
  auto invalidFormat=formatBody;invalidFormat[8]^=1;fdsc.body=invalidFormat.data();fdsc.size=uint32_t(invalidFormat.size());CHECK(!vtcontract::sampleFormat(fdsc,wrapped));
  fdsc.body=formatBody.data();for(unsigned n=0;n<formatBody.size();++n){fdsc.size=n;CHECK(!vtcontract::sampleFormat(fdsc,wrapped));}
  CHECK(c.same(c));avc::Config different=c;different.pps[2]^=1;CHECK(!c.same(different));
  CHECK(!avc::config(nullptr,0,different));
  for(auto invalid:{makeSps(100),makeSps(77,1),makeSps(77,0,17),makeSps(77,0,2,512),makeSps(77,0,2,19,true),makeSps(77,0,2,19,false,true),makeSps(77,0,2,19,false,false,17)}){
    auto bad=avcc(invalid,p);CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));
  }
  for(auto invalid:{makePps(true,1),makePps(true,0,true),makePps(true,0,false,1)}){
    auto bad=avcc(s,invalid);CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));
  }
  for(unsigned i:{0u,1u,2u,3u,4u,5u}){auto bad=conf;bad[i]^=1;CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));}
  for(unsigned n=0;n<conf.size();++n)CHECK(!avc::config(conf.data(),n,different));
  std::vector<uint8_t> samples[4];
  appendNal(samples[0],{0x09,0x10});appendNal(samples[0],{0x06,0x80});appendNal(samples[0],picture(c,2,0,0,0,true));
  appendNal(samples[1],picture(c,0,1,6));appendNal(samples[2],picture(c,1,2,2,0,false,false));appendNal(samples[3],picture(c,1,2,4,0,false,false));
  for(auto &sample:samples){
    avc::Picture pic;CHECK(avc::accessUnit(sample.data(),uint32_t(sample.size()),c,&pic));
    std::vector<uint8_t> normalized(sample.size()+c.parameterBytes());
    auto bytes=vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),uint32_t(normalized.size()),wrapped,true);
    CHECK(bytes==normalized.size()&&avc::normalized(normalized.data(),bytes,c));
    CHECK(!vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),bytes-1,wrapped,true));
    normalized[3]^=1;CHECK(!avc::normalized(normalized.data(),bytes,c));normalized[3]^=1;
    normalized[4]|=0x80;CHECK(!avc::normalized(normalized.data(),bytes,c));normalized[4]&=0x7f;
    vtcontract::InputReport report;
    for(unsigned flags:{0u,1u,2u,3u,4u,5u,6u,8u,9u,11u,15u,16u,17u,0x80000001u}) {auto request=frameRequest(sample,flags);CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&report.flags==flags&&report.hasToken&&report.token==124);}
    for(auto request:{frameRequest(sample,1,2),frameRequest(sample,1,1,1)})CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&!report.transportReject);
    for(auto request:{frameRequest(sample,1,1,0,71),frameRequest(sample,1,1,0,80),frameRequest(sample,1,1,0,0)})CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped));
    for(unsigned i=0;i<sample.size();++i)CHECK(!avc::accessUnit(sample.data(),i,c));
  }
  // Multi-slice and in-band parameter set / non-VCL NALUs pass through to firmware.
  auto multiple=samples[1];appendNal(multiple,picture(c,0,1,6,120));CHECK(avc::accessUnit(multiple.data(),uint32_t(multiple.size()),c));
  auto changed=s;changed.back()^=1;
  for(auto nal:{changed,makePps(false),std::vector<uint8_t>{0x6c,0x80}}){
    auto inband=std::vector<uint8_t>{};appendNal(inband,nal);appendNal(inband,picture(c,2,0,0,0,true,true,1));
    CHECK(avc::accessUnit(inband.data(),uint32_t(inband.size()),c));
  }
  auto badStart=samples[1];badStart.insert(badStart.end(),{0,0,0,1,0x65,0x88});vtwire::put32(badStart.data(),uint32_t(badStart.size()-4));
  CHECK(!avc::accessUnit(badStart.data(),uint32_t(badStart.size()),c));
  auto empty=std::vector<uint8_t>{};appendNal(empty,s);appendNal(empty,p);CHECK(!avc::accessUnit(empty.data(),uint32_t(empty.size()),c));
  auto protectedHeader=samples[1];protectedHeader[4]|=0x80;CHECK(!avc::accessUnit(protectedHeader.data(),uint32_t(protectedHeader.size()),c));
  auto badLength=samples[1];vtwire::put32(badLength.data(),uint32_t(badLength.size()));CHECK(!avc::accessUnit(badLength.data(),uint32_t(badLength.size()),c));
  // Every bit of the admitted parameter record is bounded even on malformed
  // input; sanitizer runs exercise this same parser used by the kernel.
  for(unsigned i=0;i<conf.size()*8;++i){auto mutated=conf;mutated[i/8]^=uint8_t(1u<<(i%8));avc::Config parsed;(void)avc::config(mutated.data(),uint32_t(mutated.size()),parsed);}
  uint8_t forbidden[]={0x61,0,0,1};CHECK(!avc::ebsp(forbidden,sizeof forbidden));forbidden[3]=3;CHECK(!avc::ebsp(forbidden,sizeof forbidden));
  uint8_t escaped[]={0x61,0,0,3,2};CHECK(avc::ebsp(escaped,sizeof escaped));escaped[4]=4;CHECK(!avc::ebsp(escaped,sizeof escaped));
}
static void avcGapTests() {
  using namespace vtwire;
  const auto sps = makeSps(77, 0, 2, 19, false, false, 1, true);
  avc::Sps gaps, control;
  CHECK(avc::sps(sps.data(), uint32_t(sps.size()), gaps));
  const auto noGaps = makeSps();
  CHECK(avc::sps(noGaps.data(), uint32_t(noGaps.size()), control));
  const auto fields = [](const avc::Sps &s) {
    return std::tie(s.id, s.profile, s.level, s.constraints, s.refs, s.pocType, s.frameBits, s.pocBits,
                    s.maxReorder, s.maxDpb, s.codedWidth, s.codedHeight, s.width, s.height,
                    s.left, s.top, s.right, s.bottom, s.color);
  };
  CHECK(fields(gaps) == fields(control));
  for (const auto &invalid : {makeSps(77, 0, 17, 19, false, false, 1, true),
                              makeSps(77, 0, 2, 512, false, false, 1, true),
                              makeSps(77, 0, 2, 19, false, false, 17, true)})
    CHECK(!avc::sps(invalid.data(), uint32_t(invalid.size()), gaps));

  // Decoder configuration from the public BV1sF1rzWERJ 296x640 AVC DASH track.
  const uint8_t record[] = {
    0x01,0x64,0x00,0x33,0xff,0xe1,0x00,0x23,0x27,0x64,0x00,0x33,0xac,0x13,0x1a,0x58,
    0x4c,0x14,0x79,0x7f,0xfd,0x51,0x81,0x51,0x0d,0xa8,0x08,0x08,0x0a,0x00,0x00,0x03,
    0x00,0x02,0x00,0x00,0x03,0x00,0x78,0x1e,0x2c,0x49,0x0b,0x01,0x00,0x05,0x28,0xee,
    0x02,0xbc,0xb0,0xfd,0xf8,0xf8,0x00,
  };
  const uint32_t spsBytes = record[7];
  for (uint32_t n = 0; n < spsBytes; ++n) {
    const std::vector<uint8_t> prefix(record + 8, record + 8 + n);
    CHECK(!avc::sps(prefix.data(), n, gaps));
  }
  avc::Config prefixCfg;
  for (uint32_t n = 0; n < sizeof record; ++n) {
    const std::vector<uint8_t> prefix(record, record + n);
    CHECK(avc::config(prefix.data(), n, prefixCfg) == (n == sizeof record - 4));
  }
  std::vector<uint8_t> badExt(record, record + sizeof record);
  badExt.back() ^= 1;
  CHECK(!avc::config(badExt.data(), uint32_t(badExt.size()), prefixCfg));

  const uint8_t colr[] = {'n','c','l','x',0,1,0,1,0,1,0};
  std::vector<uint8_t> fds(86);
  appendAtom(fds, cc("avcC"), record, sizeof record);
  appendAtom(fds, cc("colr"), colr, sizeof colr);
  fds.resize(fds.size() + 4); // QuickTime extension terminator
  put32(fds.data(), uint32_t(fds.size()));
  put32(fds.data() + 4, cc("avc1"));
  put32(fds.data() + 32, (296u << 16) | 640u);
  std::vector<uint8_t> request(HeaderBytes + 16 + fds.size());
  const uint8_t uuid[16] = {};
  Writer writer(request.data(), uint32_t(request.size()));
  writer.header(cc("dsta"), FlagRequest, uuid, 103);
  auto *param = request.data() + HeaderBytes;
  put32(param, uint32_t(16 + fds.size()));
  put32(param + 4, cc("para"));
  put32(param + 8, cc(",fds"));
  put32(param + 12, cc("=fds"));
  memcpy(param + 16, fds.data(), fds.size());
  codec::Config cfg;
  vtcontract::FormatReport report;
  for (auto type : {cc("dsta"), cc("dcan")}) {
    put32(request.data() + 8, type);
    CHECK(vtcontract::formatRequest(request.data(), uint32_t(request.size()), report, &cfg));
    CHECK(!strcmp(report.decision, "accept") && report.avcBytes == 55 &&
          report.width == 296 && report.height == 640 && report.terminalZero);
  }
  if (!cfg.avc.valid()) return; // The failed admission assertions already report the regression.
  CHECK(cfg.avc.s.profile == 100 && cfg.avc.s.level == 51 &&
        cfg.avc.s.codedWidth == 304 && cfg.avc.s.codedHeight == 640 &&
        cfg.avc.s.width == 296 && cfg.avc.s.height == 640 &&
        cfg.avc.s.frameBits == 12 && cfg.avc.s.pocType == 0 && cfg.avc.s.pocBits == 16 &&
        cfg.avc.s.refs == 4 && cfg.avc.s.maxReorder == 3 && cfg.avc.s.maxDpb == 4 &&
        cfg.avc.hfiProfile() == 4 && cfg.avc.hfiLevel() == 15);
  const auto fdsc = sampleFormatBody({record, record + sizeof record}, false, false, cc("avc1"), 296, 640);
  Atom fdscAtom{cc("fdsc"), fdsc.data(), uint32_t(fdsc.size())};
  CHECK(vtcontract::sampleFormat(fdscAtom, cfg));
  std::vector<uint8_t> clearedRecord(record, record + sizeof record);
  clearedRecord[15] ^= 0x08; // clear gaps_in_frame_num_value_allowed_flag
  const auto mismatchFdsc = sampleFormatBody(clearedRecord, false, false, cc("avc1"), 296, 640);
  Atom mismatchAtom{cc("fdsc"), mismatchFdsc.data(), uint32_t(mismatchFdsc.size())};
  CHECK(!vtcontract::sampleFormat(mismatchAtom, cfg));
  std::vector<uint8_t> sample;
  appendNal(sample, picture(cfg.avc, 2, 0, 0, 0, true));
  const auto frame = frameRequest(sample, 1, 1, 0, 72, &fdsc);
  vtcontract::InputReport input;
  CHECK(vtcontract::inputRequest(frame.data(), uint32_t(frame.size()), input, &cfg));
  std::vector<uint8_t> normalized(cfg.parameterBytes() + sample.size());
  CHECK(vtcontract::normalize(sample.data(), uint32_t(sample.size()), normalized.data(),
                              uint32_t(normalized.size()), cfg, true) == normalized.size());
  CHECK(avc::normalized(normalized.data(), uint32_t(normalized.size()), cfg.avc));
  CHECK(cfg.avc.spsBytes == spsBytes && !memcmp(normalized.data() + 4, record + 8, spsBytes));
}
static void hevcContractTests() {
  using namespace vtwire;
  for(unsigned depth:{8u,10u}){
    hevcfixture::Fixture fixture(depth);codec::Config cfg;
    CHECK(codec::parseHevc(fixture.hvcc.data(),uint32_t(fixture.hvcc.size()),cfg));
    std::vector<uint8_t> sample;hevcfixture::append(sample,fixture.slice());
    for(bool stringKey:{false,true}){
      auto body=sampleFormatBody(fixture.hvcc,false,false,cc("hvc1"),1920,1080,stringKey);
      Atom fdsc{cc("fdsc"),body.data(),uint32_t(body.size())};CHECK(vtcontract::sampleFormat(fdsc,cfg));
      for(unsigned flags:{0u,1u,2u,3u}){
        auto request=frameRequest(sample,flags,1,0,72,&body);vtcontract::InputReport report;
        CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&cfg)&&report.picture.idr&&report.flags==flags);
      }
    }
    for(auto body:{sampleFormatBody(fixture.hvcc,true,false,cc("hvc1"),1920,1080),
                   sampleFormatBody(fixture.hvcc,false,true,cc("hvc1"),1920,1080),
                   sampleFormatBody(fixture.hvcc,false,false,cc("hvc1"),1920,1072),
                   sampleFormatBody(fixture.hvcc,false,false,cc("avc1"),1920,1080)}){
      Atom fdsc{cc("fdsc"),body.data(),uint32_t(body.size())};CHECK(!vtcontract::sampleFormat(fdsc,cfg));
      auto request=frameRequest(sample,0,1,0,72,&body);vtcontract::InputReport report;
      CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&cfg)&&!strcmp(report.decision,"sample-format-change"));
    }
    hevcfixture::Fixture other(depth==8?10:8);auto changed=sampleFormatBody(other.hvcc,false,false,cc("hvc1"),1920,1080);
    Atom fdsc{cc("fdsc"),changed.data(),uint32_t(changed.size())};CHECK(!vtcontract::sampleFormat(fdsc,cfg));
    std::vector<uint8_t> extensions;appendAtom(extensions,cc("hvcC"),fixture.hvcc.data(),uint32_t(fixture.hvcc.size()));extensions.resize(extensions.size()+4);
    ImageDescription d;d.codec=cc("hvc1");d.width=1920;d.height=1080;d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
    codec::Config parsed;vtcontract::FormatReport report;CHECK(vtcontract::format(d,&report,&parsed)&&parsed.same(cfg)&&report.terminalZero);
    d.codec=cc("hev1");CHECK(!vtcontract::format(d,&report,&parsed));d.codec=cc("hvc1");
    --d.width;CHECK(!vtcontract::format(d,&report,&parsed));++d.width;
    const auto original=extensions;extensions.insert(extensions.end()-4,original.begin(),original.end()-4);
    d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());CHECK(!vtcontract::format(d,&report,&parsed));
    // 4K HEVC Level 6.1 (183) and Level 6.2 (186), plus 8K (8192x4352 = 139264 MBs) are now
    // ADMITTED matching SM8750 Iris capabilities; only exceeding 139264 MBs or invalid level/depth rejects.
    for(const auto &valid4k:{hevcfixture::Fixture(depth,true,3840,2160,183),
                               hevcfixture::Fixture(depth,true,3840,2160,120),
                               hevcfixture::Fixture(depth,true,1920,1080,186)}) {
      codec::Config wide;CHECK(codec::parseHevc(valid4k.hvcc.data(),uint32_t(valid4k.hvcc.size()),wide));
      CHECK(codec::nativeAdmitted(wide));
      std::vector<uint8_t> ext;appendAtom(ext,cc("hvcC"),valid4k.hvcc.data(),uint32_t(valid4k.hvcc.size()));
      ImageDescription large;large.codec=cc("hvc1");large.width=wide.s.width;large.height=wide.s.height;
      large.extensions=ext.data();large.extensionsSize=uint32_t(ext.size());
      CHECK(vtcontract::format(large,&report,&parsed)&&parsed.same(wide));
    }
    {
      // hvcC with a trailing SEI NAL array (numOfArrays = 4) is accepted without rejecting valid 4K HDR streams.
      auto hvccSei = fixture.hvcc;
      hvccSei[22] = 4;
      const uint8_t seiArr[] = {0x27, 0x00, 0x01, 0x00, 0x03, 0x4e, 0x01, 0x80};
      hvccSei.insert(hvccSei.end(), seiArr, seiArr + sizeof seiArr);
      codec::Config seiCfg;
      CHECK(codec::parseHevc(hvccSei.data(), uint32_t(hvccSei.size()), seiCfg));
    }
    CHECK(codec::nativeAdmitted(cfg));
  }
}
// Independent reader for the bplist object graph emitted to Apple. Check the
// actual nested capability dictionary and inventory, not string substrings.
struct PlistView {
  const uint8_t *p;uint32_t n;uint64_t count,top,table;unsigned offsetBytes,refBytes;
  PlistView(const uint8_t *bytes,uint32_t size):p(bytes),n(size){
    CHECK(n>=40&&!memcmp(p,"bplist00",8));const uint8_t *t=p+n-32;
    offsetBytes=t[6];refBytes=t[7];count=vtwire::be64(t+8);top=vtwire::be64(t+16);table=vtwire::be64(t+24);
    CHECK(offsetBytes&&offsetBytes<=8&&refBytes==1&&top<count&&table+count*offsetBytes<=n-32);
  }
  uint64_t offset(uint64_t id)const{CHECK(id<count);uint64_t at=0;for(unsigned i=0;i<offsetBytes;++i)at=(at<<8)|p[table+id*offsetBytes+i];CHECK(at<table);return at;}
  const uint8_t *body(uint64_t id,unsigned kind,uint64_t &length)const{
    uint64_t at=offset(id);const uint8_t tag=p[at++];CHECK((tag>>4)==kind);length=tag&15;
    if(length==15){const unsigned bytes=1u<<(p[at++]&15);length=0;for(unsigned i=0;i<bytes;++i)length=(length<<8)|p[at++];}
    CHECK(at+length<=table);return p+at;
  }
  bool string(uint64_t id,const char *value)const{uint64_t bytes;const uint8_t *b=body(id,5,bytes);return strlen(value)==bytes&&!memcmp(b,value,bytes);}
  uint64_t key(uint64_t dict,const char *name)const{uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return b[size+i];CHECK(false);return 0;}
  int64_t integer(uint64_t id)const{uint64_t at=offset(id);CHECK(p[at]==0x13);return int64_t(vtwire::be64(p+at+1));}
};
static void capabilitiesTests(){
  using namespace vtwire;uint8_t bytes[4096];Plist p;
  int items[caps::kCodecCount]={};
  for(unsigned i=0;i<caps::kCodecCount;++i)items[i]=vtcontract::inventoryEntry(p,caps::kCodecs[i]);
  const int top=p.array(items,caps::kCodecCount);const uint32_t size=p.write(top,bytes,sizeof bytes);CHECK(size);
  PlistView view(bytes,size);uint64_t count;const auto *entries=view.body(view.top,10,count);CHECK(count==caps::kCodecCount);
  for(unsigned i=0;i<caps::kCodecCount;++i){
    const auto &c=caps::kCodecs[i];
    const auto id=entries[i];CHECK(view.string(view.key(id,"CMClassImplementationID"),c.vtId));
    CHECK(view.integer(view.key(id,"VTRating"))==400&&bytes[view.offset(view.key(id,"IsPreferredInternalPlugin"))]==8);
    uint64_t codecs;const auto *types=view.body(view.key(id,"VTCodecType"),10,codecs);CHECK(codecs==1&&view.string(types[0],c.fourccStr));
    const auto cap=view.key(id,"VTDecoderCapabilities"),profiles=view.key(cap,"VTSupportedProfiles");
    uint64_t number;const auto *values=view.body(profiles,10,number);CHECK(number==c.profileCount);
    for(unsigned k=0;k<c.profileCount;++k)CHECK(view.integer(values[k])==c.profiles[k]);
    const auto per=view.key(cap,"VTPerProfileSupport");
    for(unsigned k=0;k<c.profileCount;++k){
      const auto support=view.key(per,c.profileStrs[k]);CHECK(bytes[view.offset(view.key(support,"VTIsHardwareAccelerated"))]==9);
      CHECK(view.integer(view.key(support,"VTMaxDecodeLevel"))==c.maxLevel);
      CHECK(view.integer(view.key(support,"VTMaxPlaybackLevel"))==c.maxLevel);
    }
  }
}
static void vp9AndAv1ContractTests() {
  using namespace vtwire;
  // VP9 vpcC Profile 0 (8-bit) and Profile 2 (10-bit) + superframe splitting + fdsc idxk fallback.
  for (unsigned prof : {0u, 2u}) {
    const uint8_t depth = prof == 2 ? 10u : 8u;
    const uint8_t vpcc[12] = {1, 0, 0, 0, uint8_t(prof), 51, uint8_t((depth << 4) | 0x02), 1, 1, 1, 0, 0};
    codec::Config vp9Cfg;
    CHECK(codec::parseVp9(vpcc, sizeof vpcc, 3840, 2160, vp9Cfg));
    CHECK(codec::nativeAdmitted(vp9Cfg) && vp9Cfg.format() == cc("vp09") && vp9Cfg.depth == depth);
    CHECK(vp9Cfg.hfiProfile() == prof && vp9Cfg.hfiLevel() == 9u);

    std::vector<uint8_t> ext; appendAtom(ext, cc("vpcC"), vpcc, sizeof vpcc);
    ImageDescription d{cc("vp09"), 3840, 2160, ext.data(), uint32_t(ext.size())};
    vtcontract::FormatReport r; codec::Config parsed;
    CHECK(vtcontract::format(d, &r, &parsed) && parsed.same(vp9Cfg));

    // Whole VP9 superframe [altref (show=0,kf=1)] [visible (show=1,inter)] [marker] passes accessUnit directly.
    const uint8_t kf0[6] = {uint8_t(0x80u | ((prof & 1u) << 5) | (((prof >> 1) & 1u) << 4)), 0x49, 0x83, 0x42, 0x00, 0x01};
    const uint8_t vf1[3] = {uint8_t(0x86u | ((prof & 1u) << 5) | (((prof >> 1) & 1u) << 4)), 0x11, 0x22};
    std::vector<uint8_t> sf;
    sf.insert(sf.end(), kf0, kf0 + sizeof kf0);
    sf.insert(sf.end(), vf1, vf1 + sizeof vf1);
    const uint8_t marker = 0xc1u; // mag=1 byte (0<<3), count=2 (1)
    sf.push_back(marker); sf.push_back(sizeof kf0); sf.push_back(sizeof vf1); sf.push_back(marker);
    CHECK(codec::accessUnit(sf.data(), uint32_t(sf.size()), vp9Cfg));
    CHECK(codec::normalized(sf.data(), uint32_t(sf.size()), vp9Cfg));

    // fdsc check with unknown idxk 115 + strk="vpcC"
    for (bool sk : {false, true}) {
      auto sampleBody = [&] {
        std::vector<uint8_t> pl;
        const uint8_t hd[8] = {0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30};
        pl.insert(pl.end(), hd, hd + 8); pl.push_back(0x40 + 12);
        pl.insert(pl.end(), vpcc, vpcc + 12); pl.push_back(8);
        uint8_t tr[32] = {}; tr[6] = 1; tr[7] = 1; tr[15] = 1; tr[31] = 8 + 1 + 12;
        pl.insert(pl.end(), tr, tr + 32);
        std::vector<uint8_t> val, kAtom, kv, sdea, sdeaKv, outer;
        appendAtom(val, cc("datv"), pl.data(), uint32_t(pl.size()));
        if (sk) {
          Plist pstr; pstr.string("vpcC"); uint8_t sb[128]; uint32_t sn = pstr.write(0, sb, sizeof sb);
          appendAtom(kAtom, cc("strk"), sb, sn);
        } else {
          const uint16_t idx = 115; appendAtom(kAtom, cc("idxk"), &idx, 2);
        }
        kv.insert(kv.end(), kAtom.begin(), kAtom.end()); kv.insert(kv.end(), val.begin(), val.end());
        appendAtom(sdea, cc("keyv"), kv.data(), uint32_t(kv.size()));
        std::vector<uint8_t> dAtom, sKey, sKv;
        appendAtom(dAtom, cc("dict"), sdea.data(), uint32_t(sdea.size()));
        const uint16_t sIdx = 49; appendAtom(sKey, cc("idxk"), &sIdx, 2);
        sKv.insert(sKv.end(), sKey.begin(), sKey.end()); sKv.insert(sKv.end(), dAtom.begin(), dAtom.end());
        appendAtom(outer, cc("keyv"), sKv.data(), uint32_t(sKv.size()));
        std::vector<uint8_t> topD, extn, fdsc;
        appendAtom(topD, cc("dict"), outer.data(), uint32_t(outer.size()));
        appendAtom(extn, cc("extn"), topD.data(), uint32_t(topD.size()));
        const uint32_t md = cc("vide"), cod = cc("vp09"), dims[2] = {3840, 2160};
        appendAtom(fdsc, cc("mdia"), &md, 4); appendAtom(fdsc, cc("codc"), &cod, 4);
        appendAtom(fdsc, cc("vdim"), dims, 8); fdsc.insert(fdsc.end(), extn.begin(), extn.end());
        return fdsc;
      }();
      Atom fdsc{cc("fdsc"), sampleBody.data(), uint32_t(sampleBody.size())};
      CHECK(vtcontract::sampleFormat(fdsc, vp9Cfg));
    }
  }
  // AV1 av1C + configOBUs prepend check + OBU walker.
  {
    const uint8_t seqObu[5] = {0x0a, 0x03, 0x11, 0x22, 0x33}; // OBU_SEQUENCE_HEADER (type=1), has_size=1, size=3
    const uint8_t av1c[9] = {0x81, 0x0d, 0x0c, 0x00, seqObu[0], seqObu[1], seqObu[2], seqObu[3], seqObu[4]}; // Main, level 13 (5.1), 8-bit 4:2:0
    codec::Config av1Cfg;
    CHECK(codec::parseAv1(av1c, sizeof av1c, 1920, 1080, av1Cfg));
    CHECK(codec::nativeAdmitted(av1Cfg) && av1Cfg.format() == cc("av01") && av1Cfg.depth == 8);
    CHECK(av1Cfg.parameterBytes() == sizeof seqObu);
    const uint8_t frameObu[4] = {0x32, 0x02, 0x00, 0x01}; // OBU_FRAME (type=6), has_size=1, size=2, keyframe bits
    uint8_t out[32] = {};
    const uint32_t w1 = codec::normalize(frameObu, sizeof frameObu, out, sizeof out, av1Cfg, true);
    CHECK(w1 == sizeof seqObu + sizeof frameObu && !memcmp(out, seqObu, sizeof seqObu));
    CHECK(codec::normalized(out, w1, av1Cfg));
    // Reject Main > level 17 (6.1) or 12-bit.
    uint8_t badAv1c[4] = {0x81, 18, 0x0c, 0x00};
    codec::Config bad; CHECK(!codec::parseAv1(badAv1c, 4, 1920, 1080, bad));
    badAv1c[1] = 13; badAv1c[2] = 0x6c; // 12-bit
    CHECK(!codec::parseAv1(badAv1c, 4, 1920, 1080, bad));
  }
}
static void chromiumAndSafariSampleTests() {
  using namespace vtwire;
  const auto s = makeSps(), p = makePps();
  const auto conf = avcc(s, p);
  codec::Config avcCfg;
  CHECK(codec::parseAvc(conf.data(), uint32_t(conf.size()), avcCfg));
  const auto avcFdsc = sampleFormatBody(conf);

  auto wrapDfrm = [](const std::vector<uint8_t> &sbufBody, uint32_t flags, bool includeDfl, bool includeFop) {
    uint8_t uuid[16] = {}, head[256] = {};
    Writer w(head, sizeof head);
    w.header(cc("dfrm"), FlagRequest, uuid, 106);
    w.s64(cc(",frm"), 501);
    if (includeDfl) w.u32(cc(",dfl"), flags);
    if (includeFop) {
      Plist pl;
      const int k = pl.string("EnableHardwareAcceleratedVideoDecoder"), v = pl.boolean(true);
      w.plist(cc(",fop"), pl, pl.dict(&k, &v, 1));
    }
    std::vector<uint8_t> sbuf;
    appendAtom(sbuf, cc("sbuf"), sbufBody.data(), uint32_t(sbufBody.size()));
    std::vector<uint8_t> req(head, head + w.size());
    const auto at = req.size();
    req.resize(at + 16 + sbuf.size());
    put32(req.data() + at, uint32_t(16 + sbuf.size()));
    put32(req.data() + at + 4, cc("para"));
    put32(req.data() + at + 8, cc(",sbf"));
    put32(req.data() + at + 12, cc("=sbf"));
    memcpy(req.data() + at + 16, sbuf.data(), sbuf.size());
    return req;
  };

  // Chromium H.264 sample shape: no stia (numSampleTimingEntries=0), nsmp=1,
  // ssiz=1, fdsc matching session avcC, attachment atom (ResetDecoderBeforeDecoding),
  // optional ,fop, dfl=1 (async), updated in-band PPS + non-IDR slice.
  {
    std::vector<uint8_t> au;
    auto updatedPps = makePps(false);
    appendNal(au, updatedPps);
    appendNal(au, picture(avcCfg.avc, 0, 1, 2, 0, false, true, 1));
    uint32_t count = 1, bytes = uint32_t(au.size());
    const uint8_t resetAttachment[] = {1, 0, 0, 0};
    std::vector<uint8_t> body;
    appendAtom(body, cc("nsmp"), &count, 4);
    appendAtom(body, cc("ssiz"), &bytes, 4);
    appendAtom(body, cc("fdsc"), avcFdsc.data(), uint32_t(avcFdsc.size()));
    appendAtom(body, cc("satt"), resetAttachment, sizeof resetAttachment);
    appendAtom(body, cc("sdat"), au.data(), uint32_t(au.size()));
    auto req = wrapDfrm(body, 1, true, true);
    vtcontract::InputReport r;
    CHECK(vtcontract::inputRequest(req.data(), uint32_t(req.size()), r, &avcCfg));
    CHECK(r.hasToken && r.token == 501 && r.flags == 1 && !r.picture.idr && r.bytes == au.size() && !strcmp(r.decision, "accept"));
    std::vector<uint8_t> out(au.size() + avcCfg.parameterBytes());
    const uint32_t written = vtcontract::normalize(r.data, r.bytes, out.data(), uint32_t(out.size()), avcCfg, true);
    CHECK(written == out.size() && codec::normalized(out.data(), written, avcCfg));
  }

  // Minimal VideoToolbox sample: sdat only (no nsmp, no ssiz, no stia, no fdsc, no ,dfl).
  {
    std::vector<uint8_t> au;
    appendNal(au, picture(avcCfg.avc, 2, 0, 0, 0, true));
    std::vector<uint8_t> body;
    appendAtom(body, cc("sdat"), au.data(), uint32_t(au.size()));
    auto req = wrapDfrm(body, 0, false, false);
    vtcontract::InputReport r;
    CHECK(vtcontract::inputRequest(req.data(), uint32_t(req.size()), r, &avcCfg));
    CHECK(r.flags == 0 && r.picture.idr && r.bytes == au.size());
  }

  // Chromium HEVC sample shape: no stia, in-band updated VPS/SPS/PPS ahead of non-IDR slice.
  {
    hevcfixture::Fixture f(8);
    codec::Config hevcCfg;
    CHECK(codec::parseHevc(f.hvcc.data(), uint32_t(f.hvcc.size()), hevcCfg));
    auto hevcFdsc = sampleFormatBody(f.hvcc, false, false, cc("hvc1"), 1920, 1080);
    auto updatedPps = f.pps;
    updatedPps.back() ^= 1;
    std::vector<uint8_t> au;
    hevcfixture::append(au, f.vps);
    hevcfixture::append(au, f.sps);
    hevcfixture::append(au, updatedPps);
    hevcfixture::append(au, f.slice(1, 0));
    uint32_t count = 1, bytes = uint32_t(au.size());
    std::vector<uint8_t> body;
    appendAtom(body, cc("nsmp"), &count, 4);
    appendAtom(body, cc("ssiz"), &bytes, 4);
    appendAtom(body, cc("fdsc"), hevcFdsc.data(), uint32_t(hevcFdsc.size()));
    appendAtom(body, cc("sdat"), au.data(), uint32_t(au.size()));
    auto req = wrapDfrm(body, 1, true, false);
    vtcontract::InputReport r;
    CHECK(vtcontract::inputRequest(req.data(), uint32_t(req.size()), r, &hevcCfg));
    CHECK(r.flags == 1 && !r.picture.idr && r.bytes == au.size());
    std::vector<uint8_t> out(au.size() + hevcCfg.parameterBytes());
    const uint32_t written = vtcontract::normalize(r.data, r.bytes, out.data(), uint32_t(out.size()), hevcCfg, true);
    CHECK(written == out.size() && codec::normalized(out.data(), written, hevcCfg));
  }

  // Safari H.264 sample shape: nsmp=1, ssiz, 72-byte stia, 24-byte opts, fdsc,
  // AUD+SEI+IDR sdat, dfl=9 (EnableAsynchronousDecompression | EnableTemporalProcessing).
  {
    std::vector<uint8_t> au;
    appendNal(au, {0x09, 0x10});
    appendNal(au, {0x06, 0x05, 0x01, 0x80});
    appendNal(au, picture(avcCfg.avc, 2, 0, 0, 0, true));
    uint32_t count = 1, bytes = uint32_t(au.size());
    uint8_t timing[72] = {}, opts[24] = {};
    uint32_t scale = 90000, valid = 1;
    memcpy(timing + 24 + 8, &scale, 4); memcpy(timing + 24 + 12, &valid, 4);
    memcpy(opts + 8, &scale, 4); memcpy(opts + 12, &valid, 4);
    std::vector<uint8_t> body;
    appendAtom(body, cc("nsmp"), &count, 4);
    appendAtom(body, cc("ssiz"), &bytes, 4);
    appendAtom(body, cc("stia"), timing, sizeof timing);
    appendAtom(body, cc("opts"), opts, sizeof opts);
    appendAtom(body, cc("fdsc"), avcFdsc.data(), uint32_t(avcFdsc.size()));
    appendAtom(body, cc("sdat"), au.data(), uint32_t(au.size()));
    auto req = wrapDfrm(body, 9, true, false);
    vtcontract::InputReport r;
    CHECK(vtcontract::inputRequest(req.data(), uint32_t(req.size()), r, &avcCfg));
    CHECK(r.flags == 9 && r.picture.idr && r.bytes == au.size() && !strcmp(r.decision, "accept"));
    std::vector<uint8_t> out(au.size() + avcCfg.parameterBytes());
    const uint32_t written = vtcontract::normalize(r.data, r.bytes, out.data(), uint32_t(out.size()), avcCfg, true);
    CHECK(written == out.size() && codec::normalized(out.data(), written, avcCfg));
  }

  // Truly unprocessable inputs remain rejected with specific decision reasons.
  {
    std::vector<uint8_t> au;
    appendNal(au, picture(avcCfg.avc, 2, 0, 0, 0, true));
    const uint8_t crpt[4] = {1, 2, 3, 4};
    std::vector<uint8_t> body;
    appendAtom(body, cc("crpt"), crpt, sizeof crpt);
    appendAtom(body, cc("sdat"), au.data(), uint32_t(au.size()));
    auto req = wrapDfrm(body, 1, true, false);
    vtcontract::InputReport r;
    CHECK(!vtcontract::inputRequest(req.data(), uint32_t(req.size()), r, &avcCfg) && !strcmp(r.decision, "protected-sample"));
  }
}
int main() {
  avcGapTests();
  streamTests();hevcContractTests();chromiumAndSafariSampleTests();capabilitiesTests();vp9AndAv1ContractTests();
  uint8_t sample[252], au[287];
  vtwire::put32(sample,248); memcpy(sample+4,session::kAccessUnit+38,248);
  CHECK(vtcontract::sample(sample,sizeof sample));
  CHECK(vtcontract::normalize(sample,sizeof sample,au,sizeof au)==287);
  CHECK(vtcontract::normalizedAu(au,sizeof au));
  CHECK(!vtcontract::sample(sample,251));
  sample[4]=0x61; CHECK(!vtcontract::sample(sample,252)); sample[4]=0x65;
  au[4]^=1; CHECK(!vtcontract::normalizedAu(au,287)); au[4]^=1;
  au[80]=0; au[81]=0; au[82]=1; CHECK(!vtcontract::normalizedAu(au,287));
  std::vector<uint8_t> huge(vtcontract::kMaxAuBytes+1); CHECK(!vtcontract::normalizedAu(huge.data(),uint32_t(huge.size())));
  native::Layout l; CHECK(vtcontract::layout(l,l.bytes)); l.uvOffset=92160; CHECK(!vtcontract::layout(l,l.bytes));
  CHECK(vtcontract::extent(0,384,240,320,92160)); CHECK(!vtcontract::extent(UINT64_MAX,384,240,320,92160));
  CHECK(!vtcontract::extent(0,UINT64_MAX,240,320,92160));
  vtcontract::Surface s; s.size=115200;s.id=1;s.format=vtwire::cc("420v");s.planes=2;
  s.plane[0]={320,240,0,320,0};s.plane[1]={160,120,76800,320,0}; CHECK(vtcontract::surface(s));
  const auto allocation=s.size;s.size=uint64_t(vtcontract::kMaxSurfaceBytes)+1;CHECK(!vtcontract::surface(s));s.size=allocation;
  s.plane[1].nonlinear=1;CHECK(!vtcontract::surface(s));s.plane[1].nonlinear=0;
  s.plane[1].offset=76801;CHECK(!vtcontract::surface(s));s.plane[1].offset=76800;
  s.plane[0].nonlinear=1;CHECK(!vtcontract::surface(s));s.plane[0].nonlinear=0;
  s.size=76800+320*119;CHECK(!vtcontract::surface(s));s.size=0;CHECK(!vtcontract::surface(s));s.size=allocation;
  CHECK(vtcontract::surface(s));
  // Zero-copy Dpba attributes (including ExtendedPixelsRight/Bottom), extended plane bounds, and zeroCopyPlan.
  {
    vtwire::Plist p8, p10;
    CHECK(vtcontract::pixelBufferAttributes(p8, 1920, 1080, vtwire::cc("420v"), 8) >= 0);
    CHECK(vtcontract::pixelBufferAttributes(p10, 3840, 2160, vtwire::cc("x420"), 10) >= 0);
    CHECK(vtcontract::pixelBufferAttributes(p8, 1280, 720, 1344, 736, vtwire::cc("420v"), 8) >= 0);
    const auto aPad = zerocopy::directAttributes(1280, 720, 1344, 736, 8);
    CHECK(aPad.bytesPerRowAlignment == 128 && aPad.planeAlignment == 4096 &&
          aPad.extendedPixelsBottom == 16 && aPad.extendedPixelsRight == 64);
    native::Layout nl;
    nl.width = 1920; nl.height = 1080; nl.codedWidth = 1920; nl.codedHeight = 1080;
    nl.cropLeft = 0; nl.cropTop = 0; nl.stride = 1920; nl.scanlines = 1088;
    nl.yOffset = 0; nl.uvOffset = 1920u * 1088u;
    nl.bytes = ((nl.uvOffset + 1920u * 544u) + 4095u) & ~4095u;
    nl.codec = vtwire::cc("hvc1"); nl.bitdepth = 8; nl.format = vtwire::cc("420v");
    vtcontract::Surface zs;
    zs.id = 99; zs.format = vtwire::cc("420v"); zs.planes = 2;
    zs.plane[0] = {1920, 1088, 4096, 1920, 0};
    zs.plane[1] = {960, 544, 4096 + nl.uvOffset, 1920, 0};
    zs.size = 4096 + nl.bytes;
    CHECK(vtcontract::zeroCopyCompatible(nl, zs, 0, vsmmu::kZeroCopyBytes));
    CHECK(!vtcontract::zeroCopyCompatible(nl, zs, 512, vsmmu::kZeroCopyBytes));
    CHECK(!strcmp(vtcontract::zeroCopyPlan(nl, zs, 512, vsmmu::kZeroCopyBytes).refused, "alloc-offset-unaligned"));
    zs.plane[0].offset = 256;
    CHECK(!vtcontract::zeroCopyCompatible(nl, zs, 0, vsmmu::kZeroCopyBytes));
    CHECK(!strcmp(vtcontract::zeroCopyPlan(nl, zs, 0, vsmmu::kZeroCopyBytes).refused, "plane-0-not-on-4KiB"));
    zs.plane[0].offset = 4096;
    zs.plane[1].stride = 2048;
    CHECK(!vtcontract::zeroCopyCompatible(nl, zs, 0, vsmmu::kZeroCopyBytes));
    CHECK(!strcmp(vtcontract::zeroCopyPlan(nl, zs, 0, vsmmu::kZeroCopyBytes).refused, "stride"));
    zs.plane[1].stride = 1920;
    nl.cropLeft = 2; nl.yOffset = 2;
    CHECK(!vtcontract::zeroCopyCompatible(nl, zs, 0, vsmmu::kZeroCopyBytes));
    CHECK(!strcmp(vtcontract::zeroCopyPlan(nl, zs, 0, vsmmu::kZeroCopyBytes).refused, "crop-origin"));

    // Coded-padded surface (1280x720 active, 1344x736 coded) fits surface() and zeroCopyPlan().
    native::Layout padL;
    padL.width = 1280; padL.height = 720; padL.codedWidth = 1344; padL.codedHeight = 736;
    padL.stride = 1408; padL.scanlines = 736; padL.uvOffset = 1408u * 736u;
    padL.bytes = ((padL.uvOffset + 1408u * 368u) + 4095u) & ~4095u;
    padL.codec = vtwire::cc("hvc1"); padL.bitdepth = 8; padL.format = vtwire::cc("420v");
    vtcontract::Surface padS;
    padS.id = 100; padS.format = vtwire::cc("420v"); padS.planes = 2;
    padS.plane[0] = {1344, 736, 4096, 1408, 0};
    padS.plane[1] = {672, 368, 4096 + padL.uvOffset, 1408, 0};
    padS.size = 4096 + padL.bytes;
    CHECK(vtcontract::zeroCopyCompatible(padL, padS, 0, vsmmu::kZeroCopyBytes));
  }
  vtcontract::State st; CHECK(!st.accept());st.started=true;CHECK(st.accept());CHECK(!st.accept());CHECK(st.success());
  st.cancel();CHECK(!st.success());CHECK(st.complete());CHECK(!st.complete());CHECK(!st.accept());
  vtcontract::State finished;finished.started=true;finished.finish();CHECK(!finished.terminal&&finished.accept());finished.finish();CHECK(finished.terminal&&!finished.accept());
  uint8_t ext[46]={};vtwire::put32(ext,46);vtwire::put32(ext+4,vtwire::cc("avcC"));
  const uint8_t prefix[]={1,66,0xc0,13,0xff,0xe1,0,22};memcpy(ext+8,prefix,8);memcpy(ext+16,session::kAccessUnit+4,22);
  ext[38]=1;ext[39]=0;ext[40]=5;memcpy(ext+41,session::kAccessUnit+30,5);
  vtwire::ImageDescription d;d.codec=vtwire::cc("avc1");d.width=320;d.height=240;d.extensions=ext;d.extensionsSize=46;
  CHECK(vtcontract::format(d));d.width=321;CHECK(!vtcontract::format(d));d.width=320;ext[9]=100;CHECK(!vtcontract::format(d));
  ext[9]=66;
  // QuickTime's zero-u32 is legal only at an extension boundary and at EOF.
  std::vector<uint8_t> extensions(ext,ext+sizeof ext);extensions.resize(50);
  d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
  vtcontract::FormatReport report;
  CHECK(vtcontract::format(d,&report)&&report.terminalZero&&report.atomBytes==46&&report.avcBytes==38);
  CHECK(!vtcontract::atoms(d.extensions,d.extensionsSize)); // not a global atoms relaxation
  for(unsigned n=1;n<=8;++n){
    extensions.resize(46+n);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
    CHECK(vtcontract::format(d)==(n==4));
  }
  extensions.resize(50);extensions.back()=1;d.extensions=extensions.data();d.extensionsSize=50;CHECK(!vtcontract::format(d));
  extensions.back()=0;
  // Reject hidden atoms after a terminator, duplicate avcC, protection and HEVC.
  extensions.insert(extensions.end(),ext,ext+46);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());CHECK(!vtcontract::format(d));
  extensions.assign(ext,ext+46);extensions.insert(extensions.end(),ext,ext+46);extensions.resize(96);
  d.extensions=extensions.data();d.extensionsSize=96;CHECK(!vtcontract::format(d));
  for(auto kind:{vtwire::cc("sinf"),vtwire::cc("hvcC")}){
    extensions.assign(ext,ext+46);extensions.resize(58);vtwire::put32(extensions.data()+46,8);vtwire::put32(extensions.data()+50,kind);
    d.extensions=extensions.data();d.extensionsSize=58;CHECK(!vtcontract::format(d));
  }
  // A valid atom body ending in zero4 is not mistaken for a terminator.
  extensions.assign(ext,ext+46);extensions.resize(62);vtwire::put32(extensions.data()+46,16);vtwire::put32(extensions.data()+50,vtwire::cc("free"));
  d.extensions=extensions.data();d.extensionsSize=62;CHECK(vtcontract::format(d,&report)&&!report.terminalZero&&report.atomBytes==62);
  uint8_t request[256]={},requestUuid[16]={};vtwire::Writer requestHeader(request,sizeof request);
  requestHeader.header(vtwire::cc("dsta"),vtwire::FlagRequest,requestUuid,103);
  auto *p=request+vtwire::HeaderBytes;vtwire::put32(p,16+136);vtwire::put32(p+4,vtwire::cc("para"));
  vtwire::put32(p+8,vtwire::cc(",fds"));vtwire::put32(p+12,vtwire::cc("=fds"));
  auto *fds=p+16;vtwire::put32(fds,136);vtwire::put32(fds+4,vtwire::cc("avc1"));fds[32]=1;fds[33]=64;fds[35]=240;
  memcpy(fds+86,ext,46);const uint32_t requestBytes=vtwire::HeaderBytes+16+136;
  CHECK(vtcontract::formatRequest(request,requestBytes,report)&&report.terminalZero&&!strcmp(report.decision,"accept"));
  vtwire::put32(request+8,vtwire::cc("dcan"));CHECK(vtcontract::formatRequest(request,requestBytes,report));
  fds[33]=65;CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"dimensions"));fds[33]=64;
  vtwire::put32(fds+4,vtwire::cc("hvc1"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"hvcC-missing-or-duplicate"));vtwire::put32(fds+4,vtwire::cc("avc1"));
  vtwire::put32(fds,135);CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"declared-size"));vtwire::put32(fds,136);
  vtwire::put32(p+12,vtwire::cc("=dat"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"fds-type"));vtwire::put32(p+12,vtwire::cc("=fds"));
  CHECK(!vtcontract::formatRequest(request,requestBytes-1,report));
  uint8_t wire[256]={},uuid[16]={};vtwire::Writer msg(wire,sizeof wire);msg.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,1);msg.s64(vtwire::cc(",frm"),0);
  CHECK(vtcontract::message(wire,msg.size()));msg.s64(vtwire::cc(",frm"),1);CHECK(!vtcontract::message(wire,msg.size()));
  CHECK(!vtcontract::message(wire,msg.size()-1));
  // The decoded PV envelope: ,frm=s64, ,dfl=u32, ,sbf=sbf containing
  // sbuf with sibling timing/format metadata and raw sdat. Never an HFI ring.
  std::vector<uint8_t> frame(1024);vtwire::Writer fh(frame.data(),uint32_t(frame.size()));
  fh.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,109);fh.s64(vtwire::cc(",frm"),0x123456789abcdefLL);fh.u32(vtwire::cc(",dfl"),1);
  auto *fp=frame.data()+fh.size();const uint32_t sampleEnvelope=8+8+24+8+sizeof sample;
  vtwire::put32(fp,16+sampleEnvelope);vtwire::put32(fp+4,vtwire::cc("para"));vtwire::put32(fp+8,vtwire::cc(",sbf"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  auto *sb=fp+16;vtwire::put32(sb,sampleEnvelope);vtwire::put32(sb+4,vtwire::cc("sbuf"));
  vtwire::put32(sb+8,32);vtwire::put32(sb+12,vtwire::cc("opts"));
  auto *sd=sb+40;vtwire::put32(sd,8+sizeof sample);vtwire::put32(sd+4,vtwire::cc("sdat"));memcpy(sd+8,sample,sizeof sample);
  const uint32_t fn=fh.size()+16+sampleEnvelope;vtcontract::InputReport input;
  CHECK(vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&input.token==0x123456789abcdefLL&&input.bytes==252&&!memcmp(input.data,sample,252));
  vtwire::put32(sd+8,512);CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&!strcmp(input.decision,"sample-not-qualified"));vtwire::put32(sd+8,248);
  CHECK(!vtcontract::inputRequest(frame.data(),fn-1,input));
  vtwire::put32(fp+12,vtwire::cc("=dat"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&!strcmp(input.decision,"sample-parameter"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  vtwire::put32(sd+4,vtwire::cc("free"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&!strcmp(input.decision,"sdat-layout"));vtwire::put32(sd+4,vtwire::cc("sdat"));
  vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=u32"));
  CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&!input.hasToken);vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=s64"));
  // Exactly the first tablet request's six bytes, not just a mutated valid AU.
  const uint8_t badSample[]={0,0,2,0,0x65,0x88};
  vtwire::put32(sd,14);memcpy(sd+8,badSample,sizeof badSample);vtwire::put32(sb,54);vtwire::put32(fp,70);
  CHECK(!vtcontract::inputRequest(frame.data(),fh.size()+70,input)&&input.hasToken&&input.bytes==6&&!strcmp(input.decision,"sample-not-qualified"));
  // Reproduce malformed -> Wait(empty finish) -> oversize -> Wait -> valid
  // -> repeat -> terminal drain. Reject completions retain their own tokens
  // and do not consume or overwrite the accepted AU's completion state.
  vtcontract::State life;life.started=true;vtcontract::RejectedFrames rejects;vtcontract::RejectedFrame rejected;
  CHECK(rejects.push(11,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==11&&rejected.error==-12909);CHECK(!rejects.pop(rejected));
  CHECK(rejects.push(12,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==12);CHECK(life.accept());CHECK(life.success());
  CHECK(!life.accept()&&rejects.push(14,-12903));CHECK(rejects.pop(rejected)&&rejected.token==14);CHECK(life.success());
  CHECK(life.complete()&&!life.complete());life.finish();CHECK(life.terminal&&!life.accept());
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.push(100+i,-12909));
  CHECK(!rejects.push(999,-12909)); // fail transport, never silently discard
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.pop(rejected)&&rejected.token==100+i);
  CHECK(!rejects.pop(rejected)&&!rejects.push(1,0));
  // Wraparound and cancellation settle each outstanding rejection separately.
  CHECK(rejects.push(21,-12909)&&rejects.push(22,-12903));life.cancel();
  CHECK(rejects.pop(rejected)&&rejected.token==21);CHECK(rejects.pop(rejected)&&rejected.token==22);CHECK(!rejects.pop(rejected));
  uint8_t plist[48]={};memcpy(plist,"bplist00",8);plist[8]=0x5f;plist[9]=0x1f;plist[16]=8;
  plist[22]=1;plist[23]=1;vtwire::put64(plist+24,1);vtwire::put64(plist+32,0);vtwire::put64(plist+40,16);
  char name[96];CHECK(!vtwire::plistString(plist,sizeof plist,name,sizeof name));

  // Bare strk (with/without NUL), bare datv, reject corrupt bplist00 / bad strk / unknown key atom,
  // plus AV1 Picture::showFrame propagation.
  {
    using namespace vtwire;
    const auto s2 = makeSps(), p2 = makePps();
    const auto conf2 = avcc(s2, p2);
    codec::Config avc2; CHECK(codec::parseAvc(conf2.data(), uint32_t(conf2.size()), avc2));
    auto buildBareFdsc = [](const char *strkBytes, uint32_t strkLen, uint32_t keyTag,
                            const uint8_t *datvBytes, uint32_t datvLen,
                            uint32_t fourcc = cc("avc1"), uint32_t w = 320, uint32_t h = 240) {
      std::vector<uint8_t> kvBody, keyv, sdeaDict, sdeaKv, outerDict, extn, fdsc;
      appendAtom(kvBody, keyTag, strkBytes, strkLen);
      appendAtom(kvBody, cc("datv"), datvBytes, datvLen);
      appendAtom(keyv, cc("keyv"), kvBody.data(), uint32_t(kvBody.size()));
      appendAtom(sdeaDict, cc("dict"), keyv.data(), uint32_t(keyv.size()));
      const uint16_t sIdx = 49;
      appendAtom(sdeaKv, cc("idxk"), &sIdx, 2);
      sdeaKv.insert(sdeaKv.end(), sdeaDict.begin(), sdeaDict.end());
      std::vector<uint8_t> topKeyv;
      appendAtom(topKeyv, cc("keyv"), sdeaKv.data(), uint32_t(sdeaKv.size()));
      appendAtom(outerDict, cc("dict"), topKeyv.data(), uint32_t(topKeyv.size()));
      appendAtom(extn, cc("extn"), outerDict.data(), uint32_t(outerDict.size()));
      const uint32_t md = cc("vide"), dims[2] = {w, h};
      appendAtom(fdsc, cc("mdia"), &md, 4);
      appendAtom(fdsc, cc("codc"), &fourcc, 4);
      appendAtom(fdsc, cc("vdim"), dims, 8);
      fdsc.insert(fdsc.end(), extn.begin(), extn.end());
      return fdsc;
    };
    // Bare strk without NUL + bare datv, plus an unrelated idxk=0xffffu entry that must not trip otherIdx
    {
      std::vector<uint8_t> kvBody, keyv, extraKv, sdeaDict, sdeaKv, outerDict, extn, fdsc;
      appendAtom(kvBody, cc("strk"), "avcC", 4);
      appendAtom(kvBody, cc("datv"), conf2.data(), uint32_t(conf2.size()));
      appendAtom(keyv, cc("keyv"), kvBody.data(), uint32_t(kvBody.size()));
      const uint16_t sentinelIdx = 0xffffu;
      const uint32_t sentinelVal = 1;
      appendAtom(extraKv, cc("idxk"), &sentinelIdx, 2);
      appendAtom(extraKv, cc("datv"), &sentinelVal, 4);
      std::vector<uint8_t> both = keyv;
      appendAtom(both, cc("keyv"), extraKv.data(), uint32_t(extraKv.size()));
      appendAtom(sdeaDict, cc("dict"), both.data(), uint32_t(both.size()));
      const uint16_t sIdx = 49;
      appendAtom(sdeaKv, cc("idxk"), &sIdx, 2);
      sdeaKv.insert(sdeaKv.end(), sdeaDict.begin(), sdeaDict.end());
      std::vector<uint8_t> topKeyv;
      appendAtom(topKeyv, cc("keyv"), sdeaKv.data(), uint32_t(sdeaKv.size()));
      appendAtom(outerDict, cc("dict"), topKeyv.data(), uint32_t(topKeyv.size()));
      appendAtom(extn, cc("extn"), outerDict.data(), uint32_t(outerDict.size()));
      const uint32_t md = cc("vide"), fourccAvc = cc("avc1"), dims[2] = {320, 240};
      appendAtom(fdsc, cc("mdia"), &md, 4);
      appendAtom(fdsc, cc("codc"), &fourccAvc, 4);
      appendAtom(fdsc, cc("vdim"), dims, 8);
      fdsc.insert(fdsc.end(), extn.begin(), extn.end());
      Atom a{cc("fdsc"), fdsc.data(), uint32_t(fdsc.size())};
      CHECK(vtcontract::sampleFormat(a, avc2));
    }
    // Bare strk with trailing NUL + bare datv
    {
      auto body = buildBareFdsc("avcC", 5, cc("strk"), conf2.data(), uint32_t(conf2.size()));
      Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      CHECK(vtcontract::sampleFormat(fdsc, avc2));
    }
    // Reject corrupt bplist00 datv
    {
      std::vector<uint8_t> badBplist = {'b', 'p', 'l', 'i', 's', 't', '0', '0', 1, 2, 3};
      auto body = buildBareFdsc("avcC", 4, cc("strk"), badBplist.data(), uint32_t(badBplist.size()));
      Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      CHECK(!vtcontract::sampleFormat(fdsc, avc2));
    }
    // Reject NUL-only strk, embedded-NUL strk, and unknown key atom type
    {
      const char nulOnly[1] = {0};
      const char embNul[6] = {'a', 0, 'v', 'c', 'C', 0};
      for (auto &bad : {buildBareFdsc(nulOnly, 1, cc("strk"), conf2.data(), uint32_t(conf2.size())),
                        buildBareFdsc(embNul, sizeof embNul, cc("strk"), conf2.data(), uint32_t(conf2.size())),
                        buildBareFdsc("avcC", 4, cc("badk"), conf2.data(), uint32_t(conf2.size()))}) {
        Atom fdsc{cc("fdsc"), bad.data(), uint32_t(bad.size())};
        CHECK(!vtcontract::sampleFormat(fdsc, avc2));
      }
    }
    // VP9 idxk fallback path with bare datv + non-matching idxk 0xffff check
    {
      const uint8_t vpcc[12] = {1, 0, 0, 0, 0, 51, 0x82, 1, 1, 1, 0, 0};
      codec::Config vp9Cfg; CHECK(codec::parseVp9(vpcc, sizeof vpcc, 1920, 1080, vp9Cfg));
      const uint16_t idx = 115;
      auto body = buildBareFdsc(reinterpret_cast<const char *>(&idx), 2, cc("idxk"), vpcc, sizeof vpcc, cc("vp09"), 1920, 1080);
      Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
      CHECK(vtcontract::sampleFormat(fdsc, vp9Cfg));
      const uint16_t idxMax = 0xffffu;
      auto bodyMax = buildBareFdsc(reinterpret_cast<const char *>(&idxMax), 2, cc("idxk"), vpcc, sizeof vpcc, cc("vp09"), 1920, 1080);
      // 0xffff idxk on primary lookup is ignored; idxk fallback loop still checks it as non-avc/hvc/sinf.
      Atom fdscMax{cc("fdsc"), bodyMax.data(), uint32_t(bodyMax.size())};
      CHECK(vtcontract::sampleFormat(fdscMax, vp9Cfg));
    }
    // AV1 Picture::showFrame cases
    {
      const uint8_t seqNorm[5] = {0x0a, 0x03, 0x00, 0x22, 0x33};
      const uint8_t av1cNorm[9] = {0x81, 0x0d, 0x0c, 0x00, seqNorm[0], seqNorm[1], seqNorm[2], seqNorm[3], seqNorm[4]};
      codec::Config av1Norm; CHECK(codec::parseAv1(av1cNorm, sizeof av1cNorm, 1920, 1080, av1Norm));
      codec::Picture p;
      const uint8_t hiddenObu[4] = {0x32, 0x02, 0x00, 0x00}; // show_existing=0, frame_type=0, show_frame=0
      CHECK(codec::accessUnit(hiddenObu, sizeof hiddenObu, av1Norm, &p) && p.idr && !p.showFrame);
      CHECK(codec::normalized(hiddenObu, sizeof hiddenObu, av1Norm, &p) && !p.showFrame);
      // Compound TU: hidden OBU + shown OBU -> showFrame=true
      const uint8_t shownObu[4] = {0x32, 0x02, 0x30, 0x00}; // frame_type=1, show_frame=1
      uint8_t compound[8]; memcpy(compound, hiddenObu, 4); memcpy(compound + 4, shownObu, 4);
      CHECK(codec::accessUnit(compound, sizeof compound, av1Norm, &p) && p.idr && p.showFrame);
      // show_existing_frame=1 -> showFrame=true
      const uint8_t showExist[4] = {0x1a, 0x02, 0x80, 0x00}; // OBU_FRAME_HEADER, b0=0x80
      CHECK(codec::accessUnit(showExist, sizeof showExist, av1Norm, &p) && p.showFrame);
      // reduced_still_picture_header=1 -> showFrame=true, idr=true even when b0 has 0xff
      const uint8_t seqStill[5] = {0x0a, 0x03, 0x18, 0x22, 0x33}; // bit 3 set (0x08)
      const uint8_t av1cStill[9] = {0x81, 0x0d, 0x0c, 0x00, seqStill[0], seqStill[1], seqStill[2], seqStill[3], seqStill[4]};
      codec::Config av1Still; CHECK(codec::parseAv1(av1cStill, sizeof av1cStill, 1920, 1080, av1Still));
      const uint8_t stillFrame[4] = {0x32, 0x02, 0xff, 0x00};
      CHECK(codec::accessUnit(stillFrame, sizeof stillFrame, av1Still, &p) && p.idr && p.showFrame);
      // OBU_TILE_GROUP (type=4) payload bytes must not be misparsed as a frame header.
      const uint8_t hiddenHdrPlusTile[8] = {0x1a, 0x02, 0x20, 0x00, 0x22, 0x02, 0x90, 0x00};
      CHECK(codec::accessUnit(hiddenHdrPlusTile, sizeof hiddenHdrPlusTile, av1Norm, &p) && !p.showFrame);
      // AV1 seq_level_idx == 31 (maximum parameters) maps to maxLevel (17) and passes nativeAdmitted().
      const uint8_t av1cLvl31[9] = {0x81, 0x1f, 0x0c, 0x00, seqNorm[0], seqNorm[1], seqNorm[2], seqNorm[3], seqNorm[4]};
      codec::Config av1Lvl31;
      CHECK(codec::parseAv1(av1cLvl31, sizeof av1cLvl31, 1920, 1080, av1Lvl31) &&
            av1Lvl31.hfiLevel() == 17 && codec::nativeAdmitted(av1Lvl31));
      // VP9 standalone invisible alt-ref (show_frame=0) vs Annex B superframe (invisible + visible).
      const uint8_t vpccTest[12] = {1, 0, 0, 0, 0, 40, 0x82, 1, 1, 1, 0, 0};
      codec::Config vp9T; CHECK(codec::parseVp9(vpccTest, sizeof vpccTest, 1920, 1080, vp9T));
      // frame_marker=2(10), profile=0(00), show_existing=0, frame_type=1(inter), show_frame=0, err_res=0 -> 0x84
      const uint8_t vp9Hidden[2] = {0x84, 0x00};
      CHECK(codec::accessUnit(vp9Hidden, sizeof vp9Hidden, vp9T, &p) && !p.showFrame);
      // Superframe: 2 frames (hidden 2B + visible 2B: 0x86), index = marker(0xc1), sz0(2), sz1(2), marker(0xc1).
      const uint8_t vp9Super[8] = {0x84, 0x00, 0x86, 0x00, 0xc1, 2, 2, 0xc1};
      CHECK(codec::accessUnit(vp9Super, sizeof vp9Super, vp9T, &p) && p.showFrame);
      // VP9 §6.2: 1-byte show_existing_frame (0x88: marker=2, profile=0, show_existing=1, idx=0)
      // accepted both standalone and as the second constituent of an Annex B superframe.
      const uint8_t vp9ShowExist1B[1] = {0x88};
      CHECK(codec::accessUnit(vp9ShowExist1B, sizeof vp9ShowExist1B, vp9T, &p) && p.showFrame);
      const uint8_t vp9SuperShowExist[7] = {0x84, 0x00, 0x88, 0xc1, 2, 1, 0xc1};
      CHECK(codec::accessUnit(vp9SuperShowExist, sizeof vp9SuperShowExist, vp9T, &p) && p.showFrame);
    }
    // Full-range color info, VP9 bit 25/29, AV1 Sequence Header color_config(), and 420f/xf20 zero-copy.
    {
      // VP9 limited vs fullRange: bit 29 (sigPresent) stays set in both; bit 25 (fullRange) tracks p[6]&1.
      const uint8_t vpccLim[12] = {1, 0, 0, 0, 0, 40, 0x82, 1, 1, 1, 0, 0};
      const uint8_t vpccFull[12] = {1, 0, 0, 0, 0, 40, 0x83, 1, 1, 1, 0, 0};
      const uint8_t vpccFull10[12] = {1, 0, 0, 0, 2, 40, 0xa3, 9, 16, 9, 0, 0};
      codec::Config cLim, cFull, cFull10;
      CHECK(codec::parseVp9(vpccLim, sizeof vpccLim, 1920, 1080, cLim));
      CHECK(codec::parseVp9(vpccFull, sizeof vpccFull, 1920, 1080, cFull));
      CHECK(codec::parseVp9(vpccFull10, sizeof vpccFull10, 1920, 1080, cFull10));
      CHECK((cLim.s.color & (1u << 29)) && !(cLim.s.color & (1u << 25)) && !cLim.fullRange() && cLim.pixelFormat() == cc("420v"));
      CHECK((cFull.s.color & (1u << 29)) && (cFull.s.color & (1u << 25)) && cFull.fullRange() && cFull.pixelFormat() == cc("420f"));
      CHECK((cFull10.s.color & (1u << 29)) && (cFull10.s.color & (1u << 25)) && cFull10.fullRange() && cFull10.pixelFormat() == cc("xf20"));

      // Real SVT-AV1 1080p full-range vs limited-range av1C sequence header OBUs.
      const uint8_t av1cLim[17] = {0x81,0x08,0x0c,0x00, 0x0a,0x0b,0x00,0x00,0x00,0x42,0xab,0xbf,0xc3,0x77,0x6b,0xe4,0x01};
      const uint8_t av1cFull[17] = {0x81,0x08,0x0c,0x00, 0x0a,0x0b,0x00,0x00,0x00,0x42,0xab,0xbf,0xc3,0x70,0x0b,0xe0,0x21};
      codec::Config aLim, aFull;
      CHECK(codec::parseAv1(av1cLim, sizeof av1cLim, 1920, 1080, aLim) && !aLim.fullRange() && aLim.pixelFormat() == cc("420v"));
      CHECK(codec::parseAv1(av1cFull, sizeof av1cFull, 1920, 1080, aFull) && aFull.fullRange() && aFull.pixelFormat() == cc("420f"));

      // AV1 parseSeqHdrColor() branches: reducedStill, timing+decModel+uvlc, colorDesc, sRGB 4:4:4 ignored, truncated.
      auto buildAv1Seq = [](bool reducedStill, bool timing, bool colorDesc, uint8_t pr, uint8_t tr, uint8_t mx, bool fullRange) {
        BitWriter b;
        b.put(0, 3); b.put(reducedStill ? 1 : 0, 1); b.put(reducedStill ? 1 : 0, 1);
        if (reducedStill) {
          b.put(8, 5);
        } else {
          b.put(timing ? 1 : 0, 1);
          if (timing) {
            b.put(1, 32); b.put(30, 32);
            b.put(1, 1); b.put(0, 2); b.put(5, 3); // equal_picture_interval=1 + uvlc(4)
            b.put(1, 1); b.put(7, 5); b.put(1, 32); b.put(1, 5); b.put(1, 5); // decModel bdl=8
          }
          b.put(0, 1); b.put(0, 5); // initDelay=0, opCnt=0
          b.put(0, 12); b.put(8, 5); b.put(0, 1); // op0: lvl=8 (>7) + tier=0
          if (timing) { b.put(1, 1); b.put(10, 8); b.put(10, 8); b.put(0, 1); }
        }
        b.put(3, 4); b.put(3, 4); b.put(15, 4); b.put(15, 4); // wBits=4, hBits=4
        if (!reducedStill) b.put(0, 1); // frame_id_numbers_present=0
        b.put(0, 3);
        if (!reducedStill) {
          b.put(0, 4); b.put(0, 1); // orderHint=0
          b.put(1, 1); b.put(1, 1); // choose_screen=1, choose_integer_mv=1
        }
        b.put(0, 3);
        // color_config(): highBitDepth=0, monoChrome=0, colorDesc, [prim,xfer,mat], fullRange
        b.put(0, 1); b.put(0, 1); b.put(colorDesc ? 1 : 0, 1);
        if (colorDesc) { b.put(pr, 8); b.put(tr, 8); b.put(mx, 8); }
        if (!(colorDesc && pr == 1 && tr == 13 && mx == 0)) b.put(fullRange ? 1 : 0, 1);
        b.put(1, 1); while (b.bit) b.put(0, 1);
        std::vector<uint8_t> av1c = {0x81, 0x08, 0x0c, 0x00, 0x0a, uint8_t(b.raw.size())};
        av1c.insert(av1c.end(), b.raw.begin(), b.raw.end());
        return av1c;
      };
      {
        codec::Config cStill, cTim, cSrgb, cTrunc;
        const auto sStill = buildAv1Seq(true, false, true, 1, 1, 1, true);
        CHECK(codec::parseAv1(sStill.data(), uint32_t(sStill.size()), 320, 240, cStill) &&
              cStill.fullRange() && cStill.pixelFormat() == cc("420f") && ((cStill.s.color >> 16) & 0xffu) == 1);
        const auto sTim = buildAv1Seq(false, true, true, 9, 16, 9, true);
        CHECK(codec::parseAv1(sTim.data(), uint32_t(sTim.size()), 320, 240, cTim) &&
              cTim.fullRange() && ((cTim.s.color >> 16) & 0xffu) == 9 && (cTim.s.color & 0xffu) == 9);
        const auto sSrgb = buildAv1Seq(true, false, true, 1, 13, 0, true);
        CHECK(codec::parseAv1(sSrgb.data(), uint32_t(sSrgb.size()), 320, 240, cSrgb) &&
              !cSrgb.fullRange() && cSrgb.s.color == 0x14000003u); // sRGB 4:4:4 ignored on 4:2:0 av1C
        std::vector<uint8_t> sTrunc(sStill.begin(), sStill.begin() + 10);
        sTrunc[5] = 4; // truncated sequence header leaves default color untouched
        CHECK(codec::parseAv1(sTrunc.data(), uint32_t(sTrunc.size()), 320, 240, cTrunc) && cTrunc.s.color == 0x14000003u);
      }

      // AVC SPS VUI video_full_range_flag = 1 vs limited (0) and VUI-over-colr precedence.
      auto makeAvcVuiSps = [](bool fullRange) {
        BitWriter b;
        b.put(77, 8); b.put(0x40, 8); b.put(13, 8); b.ue(0); b.ue(0); b.ue(0); b.ue(1);
        b.ue(2); b.put(0, 1); b.ue(19); b.ue(14); b.put(1, 1); b.put(1, 1); b.put(0, 1);
        b.put(1, 1); // vui_parameters_present=1
        b.put(0, 1); b.put(0, 1); // aspect=0, overscan=0
        b.put(1, 1); b.put(5, 3); b.put(fullRange ? 1 : 0, 1); // video_signal_type_present=1
        b.put(1, 1); b.put(1, 8); b.put(1, 8); b.put(1, 8); // colour_description=BT.709
        b.put(0, 1); b.put(0, 1); b.put(0, 1); b.put(0, 1); b.put(0, 1); b.put(0, 1);
        return b.nal(0x67);
      };
      {
        const auto pVui = makePps();
        const auto cFullAvc = avcc(makeAvcVuiSps(true), pVui);
        const auto cLimAvc = avcc(makeAvcVuiSps(false), pVui);
        codec::Config avcF, avcL;
        CHECK(codec::parseAvc(cFullAvc.data(), uint32_t(cFullAvc.size()), avcF) &&
              avcF.fullRange() && avcF.pixelFormat() == cc("420f"));
        CHECK(codec::parseAvc(cLimAvc.data(), uint32_t(cLimAvc.size()), avcL) &&
              !avcL.fullRange() && avcL.pixelFormat() == cc("420v") && (avcL.s.color & (1u << 29)));
        // VUI limited-range (bit 29 set) must take precedence over container colr nclx full_range=1.
        const uint8_t colrFullP[] = {'n','c','l','x',0,1,0,1,0,1,0x80};
        std::vector<uint8_t> fdsPrec(86);
        appendAtom(fdsPrec, cc("avcC"), cLimAvc.data(), uint32_t(cLimAvc.size()));
        appendAtom(fdsPrec, cc("colr"), colrFullP, sizeof colrFullP);
        put32(fdsPrec.data(), uint32_t(fdsPrec.size()));
        put32(fdsPrec.data() + 4, cc("avc1"));
        put32(fdsPrec.data() + 32, (320u << 16) | 240u);
        ImageDescription dPrec;
        codec::Config cfgPrec;
        CHECK(imageDescription(fdsPrec.data(), uint32_t(fdsPrec.size()), dPrec));
        CHECK(vtcontract::format(dPrec, nullptr, &cfgPrec) && !cfgPrec.fullRange() && cfgPrec.pixelFormat() == cc("420v"));
      }

      // HEVC SPS VUI video_full_range_flag = 1 (8-bit -> 420f, 10-bit -> xf20).
      for (unsigned depth : {8u, 10u}) {
        hevcfixture::Fixture hf(depth);
        hevcfixture::Writer hs;
        hs.put(0, 4); hs.put(0, 3); hs.put(1, 1); hevcfixture::ptl(hs, depth, 120);
        hs.ue(0); hs.ue(1); hs.ue(1920); hs.ue(1080); hs.put(0, 1);
        hs.ue(depth - 8); hs.ue(depth - 8); hs.ue(4); hevcfixture::ordering(hs);
        hs.ue(0); hs.ue(3); hs.ue(0); hs.ue(3); hs.ue(0); hs.ue(0);
        hs.put(0, 1); hs.put(1, 1); hs.put(0, 1); hs.put(0, 1); hs.ue(1); hs.ue(1); hs.ue(0); hs.ue(0); hs.put(1, 1);
        hs.put(0, 1); hs.put(0, 1); hs.put(1, 1);
        hs.put(1, 1); // vui_parameters_present=1
        hs.put(0, 1); hs.put(0, 1); // aspect=0, overscan=0
        hs.put(1, 1); hs.put(5, 3); hs.put(1, 1); // video_signal_type_present=1, full_range=1
        hs.put(1, 1); hs.put(1, 8); hs.put(1, 8); hs.put(1, 8);
        hs.put(0, 1); hs.put(0, 1); hs.put(0, 1); hs.put(0, 1); hs.put(0, 1); hs.put(0, 1); hs.put(0, 1);
        hs.put(0, 1); hs.end();
        const auto spsF = hs.nal(33);
        hevcfixture::Bytes hv(hf.hvcc.begin(), hf.hvcc.begin() + 23);
        for (const auto &nal : {hf.vps, spsF, hf.pps}) {
          hv.push_back(0x80 | (nal[0] >> 1)); hv.push_back(0); hv.push_back(1);
          hv.push_back(uint8_t(nal.size() >> 8)); hv.push_back(uint8_t(nal.size()));
          hv.insert(hv.end(), nal.begin(), nal.end());
        }
        codec::Config hcF;
        CHECK(codec::parseHevc(hv.data(), uint32_t(hv.size()), hcF) &&
              hcF.fullRange() && hcF.pixelFormat() == (depth == 10 ? cc("xf20") : cc("420f")));
      }

      // Full-range colr nclx accepted and propagated into pixelFormat() when bitstream omits VUI color;
      // dcan sameFormat() rejects limited-vs-full mismatch, and >255 16-bit codes clamp to 2 (Unspecified).
      const uint8_t colrFull[] = {'n','c','l','x',0,1,0,1,0,1,0x80};
      const uint8_t colrBadCode[] = {'n','c','l','x',1,1,1,1,1,1,0x80}; // 0x0101 > 255 -> must map to 2, not 1
      const auto sFull = makeSps(), pFull = makePps();
      const auto confFull = avcc(sFull, pFull);
      auto buildAvcDesc = [&](const uint8_t *colr, uint32_t colrLen) {
        std::vector<uint8_t> fds(86);
        appendAtom(fds, cc("avcC"), confFull.data(), uint32_t(confFull.size()));
        if (colr) appendAtom(fds, cc("colr"), colr, colrLen);
        put32(fds.data(), uint32_t(fds.size()));
        put32(fds.data() + 4, cc("avc1"));
        put32(fds.data() + 32, (320u << 16) | 240u);
        return fds;
      };
      const auto fdsL = buildAvcDesc(nullptr, 0);
      const auto fdsF = buildAvcDesc(colrFull, sizeof colrFull);
      const auto fdsBad = buildAvcDesc(colrBadCode, sizeof colrBadCode);
      ImageDescription descL, descF, descBad;
      CHECK(imageDescription(fdsL.data(), uint32_t(fdsL.size()), descL));
      CHECK(imageDescription(fdsF.data(), uint32_t(fdsF.size()), descF));
      CHECK(imageDescription(fdsBad.data(), uint32_t(fdsBad.size()), descBad));
      codec::Config cfgL, cfgF, cfgBad;
      CHECK(vtcontract::format(descL, nullptr, &cfgL) && !cfgL.fullRange() && cfgL.pixelFormat() == cc("420v"));
      CHECK(vtcontract::format(descF, nullptr, &cfgF) && cfgF.fullRange() && cfgF.pixelFormat() == cc("420f"));
      CHECK(cfgL.same(cfgF) && !cfgL.sameFormat(cfgF) && cfgF.sameFormat(cfgF));
      CHECK(vtcontract::format(descBad, nullptr, &cfgBad) && cfgBad.fullRange() &&
            (cfgBad.s.color & 0xffu) == 2u && ((cfgBad.s.color >> 8) & 0xffu) == 2u && ((cfgBad.s.color >> 16) & 0xffu) == 2u);

      // 420f and xf20 pass layout(), surface(), and zeroCopyPlan().
      for (unsigned depth : {8u, 10u}) {
        const uint32_t fmt = depth == 10 ? cc("xf20") : cc("420f");
        const uint32_t stride = depth == 10 ? 3840u : 1920u;
        native::Layout nl;
        nl.width = 1920; nl.height = 1080; nl.codedWidth = 1920; nl.codedHeight = 1080;
        nl.stride = stride; nl.scanlines = 1088; nl.uvOffset = stride * 1088u;
        nl.bytes = ((nl.uvOffset + stride * 544u) + 4095u) & ~4095u;
        nl.codec = cc("hvc1"); nl.bitdepth = depth; nl.format = fmt;
        vtcontract::Surface zs;
        zs.id = 101; zs.format = fmt; zs.planes = 2;
        zs.plane[0] = {1920, 1088, 4096, stride, 0};
        zs.plane[1] = {960, 544, 4096 + nl.uvOffset, stride, 0};
        zs.size = 4096 + nl.bytes;
        CHECK(vtcontract::layout(nl, nl.bytes));
        CHECK(vtcontract::surface(zs, 1920, 1080, fmt));
        CHECK(vtcontract::zeroCopyCompatible(nl, zs, 0, vsmmu::kZeroCopyBytes));
      }
    }
    // FlagFragment (0x10) guest dfrm reassembly (2-chunk, 3-chunk 3 MiB AV1, empty chunk-1 ,sbf, malformed/oversized).
    {
      auto allocFn = [](uint32_t sz) -> void * { return std::malloc(sz); };
      auto freeFn = [](void *p, uint32_t) { std::free(p); };
      const uint8_t uuid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
      auto makeChunk = [&](uint32_t flags, uint64_t req, bool meta, int64_t tok, uint32_t dfl, const uint8_t *sbf, uint32_t sbfLen) {
        std::vector<uint8_t> out(HeaderBytes + (meta ? 44u : 0u) + (sbfLen ? 16u + sbfLen : 0u));
        Writer w(out.data(), uint32_t(out.size()));
        w.header(cc("dfrm"), flags, uuid, req);
        if (meta) { w.s64(cc(",frm"), tok); w.u32(cc(",dfl"), dfl); }
        if (sbfLen) w.raw(cc(",sbf"), cc("=sbf"), sbf, sbfLen);
        CHECK(w.ok());
        out.resize(w.size());
        return out;
      };
      // Build a 3 MiB AV1 OBU_FRAME sample buffer (simulating 8K AV1 frame 1 > 2 MiB limit).
      const uint32_t av1PayloadLen = 3000000u;
      std::vector<uint8_t> av1Au(av1PayloadLen, 0x5au);
      // Valid OBU_FRAME (type=6, has_size=1) with 4-byte LEB128 size = av1PayloadLen - 5.
      const uint32_t obuBody = av1PayloadLen - 5u;
      av1Au[0] = 0x32;
      av1Au[1] = uint8_t((obuBody & 0x7fu) | 0x80u);
      av1Au[2] = uint8_t(((obuBody >> 7) & 0x7fu) | 0x80u);
      av1Au[3] = uint8_t(((obuBody >> 14) & 0x7fu) | 0x80u);
      av1Au[4] = uint8_t((obuBody >> 21) & 0x7fu);
      av1Au[5] = 0x10; // keyframe, show_frame=1
      std::vector<uint8_t> sbufBody, sbfVal;
      appendAtom(sbufBody, cc("sdat"), av1Au.data(), uint32_t(av1Au.size()));
      appendAtom(sbfVal, cc("sbuf"), sbufBody.data(), uint32_t(sbufBody.size()));

      const uint8_t av1c8k[4] = {0x81, 0x10, 0x4c, 0x00}; // Main, level 6.0 (16), 10-bit
      codec::Config av1Cfg;
      CHECK(codec::parseAv1(av1c8k, sizeof av1c8k, 7680, 4320, av1Cfg));

      // Split into 3 chunks (~1.2 MiB + ~1.2 MiB + remainder).
      const uint32_t c1Len = 1200000u, c2Len = 1200000u, c3Len = uint32_t(sbfVal.size()) - c1Len - c2Len;
      const auto ch1 = makeChunk(FlagFragment, 0, true, 42, 1, sbfVal.data(), c1Len);
      const auto ch2 = makeChunk(FlagFragment, 0, false, 0, 0, sbfVal.data() + c1Len, c2Len);
      const auto ch3 = makeChunk(FlagRequest, 777, false, 0, 0, sbfVal.data() + c1Len + c2Len, c3Len);

      vtcontract::FragmentAssembler fa;
      CHECK(!fa.active());
      CHECK(fa.push(ch1.data(), uint32_t(ch1.size()), false, allocFn, freeFn) == 0 && fa.active());
      CHECK(fa.push(ch2.data(), uint32_t(ch2.size()), false, allocFn, freeFn) == 0 && fa.active());
      CHECK(fa.push(ch3.data(), uint32_t(ch3.size()), true, allocFn, freeFn) == 0 && fa.active());
      Header fh; CHECK(header(fa.buf, fa.totalBytes(), fh) && fh.type == cc("dfrm") && fh.flags == FlagRequest && fh.request == 777);
      vtcontract::InputReport ir;
      CHECK(vtcontract::inputRequest(fa.buf, fa.totalBytes(), ir, &av1Cfg));
      CHECK(ir.token == 42 && ir.flags == 1 && ir.bytes == av1Au.size() && !memcmp(ir.data, av1Au.data(), av1Au.size()));
      fa.reset(freeFn);
      CHECK(!fa.active() && fa.buf == nullptr);

      // Chunk 1 with metadata only (no ,sbf) followed by final chunk carrying full ,sbf.
      const auto metaOnly = makeChunk(FlagFragment, 0, true, 99, 1, nullptr, 0);
      const auto allSbf = makeChunk(FlagRequest, 888, false, 0, 0, sbfVal.data(), uint32_t(sbfVal.size()));
      CHECK(fa.push(metaOnly.data(), uint32_t(metaOnly.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(allSbf.data(), uint32_t(allSbf.size()), true, allocFn, freeFn) == 0);
      CHECK(vtcontract::inputRequest(fa.buf, fa.totalBytes(), ir, &av1Cfg) && ir.token == 99 && ir.bytes == av1Au.size());
      fa.reset(freeFn);

      // Reject continuation chunk containing extra non-,sbf metadata atom and reset cleanly.
      const auto badCont = makeChunk(FlagRequest, 900, true, 43, 1, sbfVal.data() + c1Len, 64);
      CHECK(fa.push(ch1.data(), uint32_t(ch1.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(badCont.data(), uint32_t(badCont.size()), true, allocFn, freeFn) == -12909 && !fa.active());

      // Reject empty 48-byte chunk 1, mismatched UUID chunk 2, and OOM (-12904) cleanly;
      // allow final chunk without ,sbf when prior FlagFragment chunk already carried full =sbf.
      const auto emptyC1 = makeChunk(FlagFragment, 0, false, 0, 0, nullptr, 0);
      CHECK(fa.push(emptyC1.data(), uint32_t(emptyC1.size()), false, allocFn, freeFn) == -12909 && !fa.active());

      auto badUuidCh2 = ch2;
      badUuidCh2[16] ^= 0xffu;
      CHECK(fa.push(ch1.data(), uint32_t(ch1.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(badUuidCh2.data(), uint32_t(badUuidCh2.size()), false, allocFn, freeFn) == -12909 && !fa.active());

      const auto fullInC1 = makeChunk(FlagFragment, 0, true, 101, 1, sbfVal.data(), uint32_t(sbfVal.size()));
      const auto emptyFinal = makeChunk(FlagRequest, 901, false, 0, 0, nullptr, 0);
      CHECK(fa.push(fullInC1.data(), uint32_t(fullInC1.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(emptyFinal.data(), uint32_t(emptyFinal.size()), true, allocFn, freeFn) == 0);
      CHECK(vtcontract::inputRequest(fa.buf, fa.totalBytes(), ir, &av1Cfg) && ir.token == 101 && ir.bytes == av1Au.size());
      fa.reset(freeFn);

      auto failAlloc = [](uint32_t) -> void * { return nullptr; };
      CHECK(fa.push(ch1.data(), uint32_t(ch1.size()), false, failAlloc, freeFn) == -12904 && !fa.active() && !fa.buf);

      // Reject > kMaxChunks and > kMaxMessageBytes cleanly without leaks.
      const uint8_t tiny[4] = {1, 2, 3, 4};
      const auto tFirst = makeChunk(FlagFragment, 0, true, 5, 1, tiny, sizeof tiny);
      const auto tCont = makeChunk(FlagFragment, 0, false, 0, 0, tiny, sizeof tiny);
      CHECK(fa.push(tFirst.data(), uint32_t(tFirst.size()), false, allocFn, freeFn) == 0);
      for (unsigned k = 1; k < vtcontract::FragmentAssembler::kMaxChunks; ++k)
        CHECK(fa.push(tCont.data(), uint32_t(tCont.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(tCont.data(), uint32_t(tCont.size()), false, allocFn, freeFn) == -12909 && !fa.active());

      std::vector<uint8_t> bigSlice(4u << 20, 0xaa);
      const auto bFirst = makeChunk(FlagFragment, 0, true, 6, 1, bigSlice.data(), uint32_t(bigSlice.size()));
      const auto bCont = makeChunk(FlagFragment, 0, false, 0, 0, bigSlice.data(), uint32_t(bigSlice.size()));
      CHECK(fa.push(bFirst.data(), uint32_t(bFirst.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(bCont.data(), uint32_t(bCont.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(bCont.data(), uint32_t(bCont.size()), false, allocFn, freeFn) == 0);
      CHECK(fa.push(bCont.data(), uint32_t(bCont.size()), false, allocFn, freeFn) == -12909 && !fa.active());
    }
    // AVC ITU-T H.264 Table A-1 maxDpbMbs() (including Level 1b) and Annex E.2.1 maxDpbFrames() / Config::dpbFrames().
    {
      CHECK(avc::maxDpbMbs(10, 0) == 396u);
      CHECK(avc::maxDpbMbs(11, 0x10u) == 396u); // Level 1b
      CHECK(avc::maxDpbMbs(11, 0x00u) == 900u); // Level 1.1
      CHECK(avc::maxDpbMbs(40, 0) == 32768u);
      CHECK(avc::maxDpbMbs(51, 0) == 184320u);
      CHECK(avc::maxDpbMbs(62, 0) == 696320u);

      // Restricted SPS uses explicit max_dec_frame_buffering; unrestricted SPS (including Baseline / pocType=2)
      // uses Table A-1 MaxDpbMbs / macroblocks clamped to [explicitDpb, 16].
      avc::Sps s;
      s.profile = 66; s.pocType = 2; s.level = 40; s.constraints = 0;
      s.codedWidth = 1280; s.codedHeight = 720; s.maxDpb = 1;
      s.hasBitstreamRestriction = false;
      CHECK(avc::maxDpbFrames(s) == 9u); // 32768 / (80 * 45) = 9
      s.level = 51; s.codedWidth = 1920; s.codedHeight = 1088; s.maxDpb = 2;
      CHECK(avc::maxDpbFrames(s) == 16u); // 184320 / 8160 = 22 -> clamped to 16
      s.hasBitstreamRestriction = true;
      CHECK(avc::maxDpbFrames(s) == 2u);

      // End-to-end Config::dpbFrames() on restricted makeSps() (refs=2) vs unrestricted Baseline 720p Level 4.0 (-> 9).
      const auto pDpb = makePps();
      const auto cRestr = avcc(makeSps(77, 0, 2), pDpb);
      codec::Config cfgRestr;
      CHECK(codec::parseAvc(cRestr.data(), uint32_t(cRestr.size()), cfgRestr) && cfgRestr.dpbFrames() == 2u);
      BitWriter bUnr;
      bUnr.put(66, 8); bUnr.put(0xc0, 8); bUnr.put(40, 8); bUnr.ue(0); bUnr.ue(0); bUnr.ue(2);
      bUnr.ue(1); bUnr.put(0, 1); bUnr.ue(79); bUnr.ue(44); bUnr.put(1, 1); bUnr.put(1, 1); bUnr.put(0, 1);
      bUnr.put(0, 1); // no VUI -> unrestricted
      BitWriter pBase;
      pBase.ue(0); pBase.ue(0); pBase.put(0, 1); pBase.put(0, 1); pBase.ue(0); pBase.ue(0); pBase.ue(0);
      pBase.put(0, 1); pBase.put(0, 2); pBase.se(0); pBase.se(0); pBase.se(0);
      pBase.put(1, 1); pBase.put(0, 1); pBase.put(0, 1);
      const auto cUnr = avcc(bUnr.nal(0x67), pBase.nal(0x68));
      codec::Config cfgUnr;
      CHECK(codec::parseAvc(cUnr.data(), uint32_t(cUnr.size()), cfgUnr) && cfgUnr.dpbFrames() == 9u);
    }
  }
  if(failures)return 1;std::puts("Sm8750Video V9 contract: AVC regression HEVC fdsc index112/string profiles metadata sync flags protection DRC layout PASS");return 0;
}
