// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../StylusHid.h"
#include <cassert>
#include <cstdio>
using namespace pianotouch::stylus;
int main(){
    assert(validatePenDescriptor(kPenDescriptor.bytes,kPenDescriptor.length));
    uint8_t frame[120]={};auto *p=frame+65;p[0]=1;p[1]=0x42;p[2]=0x40;p[3]=0x2e;p[4]=0xe0;
    p[5]=0x40;p[7]=uint8_t(-30);p[8]=45;p[11]=3;
    for(unsigned i=0;i<13;++i)p[13]-=p[i];
    NtPen codec;PenSample sample;
    assert(checksum(frame,65) && codec.decodeFrame(frame,120,sample)==PenDecode::Sample);
    assert(sample.point.x==16960 && sample.point.y==12000 && sample.axes.pressure==16384);
    for(unsigned angle=0;angle<360;angle+=90){
        uint8_t report[10];assert(packPenReport(sample,angle,report,10));PenSample decoded;
        assert(decodePenReport(report,10,decoded));assert(decoded.axes.pressure==16384);
        int tx[]={-30,-45,30,45},ty[]={45,-30,-45,30};
        assert(decoded.axes.tiltX==tx[angle/90] && decoded.axes.tiltY==ty[angle/90]);
        auto expected=pat_rotate(angle,16960,12000,33920,24000);
        assert(decoded.point.x==(int64_t(expected.x)*33919+(expected.width-1)/2)/(expected.width-1));
    }
    for(unsigned angle=0;angle<360;angle+=90){
        PenSample corner{{0,0},{kInRange|kTip,10,20,-30}};
        auto mapped=mapSensorPen(corner,angle);
        int x[]={0,0,33919,33919},y[]={23999,0,0,23999};
        int tx[]={-30,20,30,-20},ty[]={-20,-30,20,30};
        assert(mapped.point.x==x[angle/90] && mapped.point.y==y[angle/90]);
        assert(mapped.axes.tiltX==tx[angle/90] && mapped.axes.tiltY==ty[angle/90]);
    }
    auto opposite=mapSensorPen({{23999,33919},{kInRange,0,0,0}},0);
    assert(opposite.point.x==33919 && opposite.point.y==0);
    // NtPen::decodeFrame validates only the 14-byte pen block; ErhaiTouchHID::report gates the full
    // frame on checksum(frame, 65) first (linux-sm8750 nt36536.c:892-898).
    frame[0]=1;assert(!checksum(frame,65) && codec.decodeFrame(frame,120,sample)==PenDecode::Sample);
    p[13]^=1;assert(codec.decodeFrame(frame,120,sample)==PenDecode::Ignore);p[13]^=1;
    // 0xf0 Pen-ID, 0x00 finger-only and unknown IDs with valid 14-byte checksums must be ignored
    // without releasing or clearing last coordinates.
    auto setPenId = [&](uint8_t id) {
        p[0] = id;
        p[13] = 0;
        for (unsigned i = 0; i < 13; ++i) p[13] -= p[i];
        assert(checksum(p, 14));
    };
    setPenId(0xf0);assert(codec.decodeFrame(frame,120,sample)==PenDecode::Ignore);
    setPenId(0x00);assert(codec.decodeFrame(frame,120,sample)==PenDecode::Ignore);
    setPenId(0x02);assert(codec.decodeFrame(frame,120,sample)==PenDecode::Ignore);
    // 0xff explicitly releases while preserving last point coordinates.
    p[0]=0xff;assert(codec.decodeFrame(frame,120,sample)==PenDecode::Release);
    assert(!sample.axes.flags && sample.point.x==16960 && sample.point.y==12000);
    assert(codec.decodeFrame(frame,119,sample)==PenDecode::Ignore);

    auto makePenFrame=[&](uint16_t x,uint16_t y,uint16_t press,uint16_t dist){
        for(unsigned i=0;i<14;++i)p[i]=0;
        p[0]=1;p[1]=uint8_t(x>>8);p[2]=uint8_t(x);p[3]=uint8_t(y>>8);p[4]=uint8_t(y);
        p[5]=uint8_t(press>>8);p[6]=uint8_t(press);p[9]=uint8_t(dist>>8);p[10]=uint8_t(dist);
        for(unsigned i=0;i<13;++i)p[13]-=p[i];
    };
    // Hover frame (pressure == 0, distance > 0) lifts tip immediately while staying in range.
    makePenFrame(1000,2000,120,5);
    assert(codec.decodeFrame(frame,120,sample)==PenDecode::Sample && sample.axes.pressure==120 && (sample.axes.flags&kTip));
    makePenFrame(1010,2010,0,5);
    assert(codec.decodeFrame(frame,120,sample)==PenDecode::Sample && sample.axes.pressure==0 &&
           (sample.axes.flags&kInRange) && !(sample.axes.flags&kTip));
    // Zero distance + zero pressure releases immediately with last coordinates preserved.
    makePenFrame(1025,2025,0,0);
    assert(codec.decodeFrame(frame,120,sample)==PenDecode::Release && !sample.axes.flags &&
           sample.point.x==1010 && sample.point.y==2010);

    const uint16_t expectedCmds[]={0x117f,0x107f,0x127f,0x137f,0x157f,0x187f,0x197f};
    for(uint8_t mode=0;mode<=kPenTypeMax;++mode){unsigned writes=0,reads=0;
        assert(scanModeCommand(mode,[&](uint16_t c){assert(c==expectedCmds[mode]);++writes;},
                               [&](){return ++reads==2?0:0x7f;},[](unsigned ms){assert(ms==20);}));
        assert(writes==1 && reads==2);
    }
    assert(!scanModeCommand(kPenTypeMax+1,[](uint16_t){assert(false);},[](){return uint8_t(0);},[](unsigned){}));
    {
        // Rewrite when firmware has not latched 0x7f yet (read returns non-0, non-0x7f).
        unsigned writes=0,reads=0;
        const uint8_t seq[]={0x01,0x7f,0x00};
        assert(scanModeCommand(3,[&](uint16_t c){assert(c==0x137f);++writes;},
                               [&](){return seq[reads++];},[](unsigned ms){assert(ms==20);}));
        assert(writes==2 && reads==3);
    }
    unsigned polls=0;assert(!scanModeCommand(1,[](uint16_t){},[&](){++polls;return 0x7f;},[](unsigned){}));assert(polls==5);
    puts("stylus descriptor, frame, rotation and scan command PASS");
}
