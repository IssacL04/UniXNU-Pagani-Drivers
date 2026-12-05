// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cassert>
#include <cstring>
#include <vector>
#include "../S3910.h"

struct Tcm {
    std::vector<std::vector<uint8_t>> reads,writes;
    size_t next=0;
    static int read(void *ctx,uint8_t *p,size_t n) {
        auto &m=*static_cast<Tcm *>(ctx);
        if (m.next>=m.reads.size()) return -110;
        const auto &r=m.reads[m.next++];assert(r.size()==n);memcpy(p,r.data(),n);return 0;
    }
    static int write(void *ctx,const uint8_t *p,size_t n) {
        static_cast<Tcm *>(ctx)->writes.emplace_back(p,p+n);return 0;
    }
    static void sleep(void *,unsigned) {}
    void message(uint8_t code,const std::vector<uint8_t> &body={}) {
        reads.push_back({0xa5,code,(uint8_t)body.size(),(uint8_t)(body.size()>>8)});
        if (body.empty()) return;
        std::vector<uint8_t> next{0xa5,3};next.insert(next.end(),body.begin(),body.end());
        next.insert(next.end(),5,0x5a);reads.push_back(next);
    }
    s3910 device() {s3910 d={};d.bus={this,read,write,sleep};return d;}
    void startup(bool corruptReadback=false) {
        std::vector<uint8_t> id(24),app(38);
        id[1]=1;id[23]=2;message(0x10,id);
        app[12]=16;app[32]=0;app[33]=0x4c;app[34]=0;app[35]=0xa5;app[36]=10;
        message(1);message(1,app);message(1);message(1);message(1,{2,0});message(1);
        std::vector<uint8_t> format={0x18,8,1,6,8,7,8,8,16,9,16,3,0,0,0,0};
        if (corruptReadback) format[0]=0;
        message(1,format);if (!corruptReadback) message(1);
    }
};

// Independent table CRC and fixed IDENTIFY bytes check the production bitwise encoder.
static uint8_t headerCrc(const uint8_t *p,unsigned bits) {
    static const uint16_t table[]={0,268,536,788,1072,1340,1576,1828,2144,2412,2680,2932,3152,3420,3656,3908};
    uint16_t r=0xfc;
    for (;bits>8;bits-=8) {
        r^=*p++;
        r=(uint16_t)((r<<4)^table[(r>>4)&15]);r=(uint16_t)((r<<4)^table[(r>>4)&15]);
    }
    unsigned x=*p;
    while (bits--) {if (x&0x80) r^=0x80;x<<=1;r<<=1;if (r&0x100) r^=12;}
    return (r>>2)&63;
}
static uint16_t packetCrc(const std::vector<uint8_t> &bytes) {
    uint16_t crc=0xffff;
    for (auto byte:bytes) {
        uint16_t x=(crc>>8)^byte;x^=x>>4;
        crc=(uint16_t)((crc<<8)^(x<<12)^(x<<5)^x);
    }
    return crc;
}
struct Tcm2 : Tcm {
    static std::vector<uint8_t> header(uint8_t code,unsigned length) {
        std::vector<uint8_t> h={code,(uint8_t)length,(uint8_t)(length>>8),0};
        h[3]=headerCrc(h.data(),26);return h;
    }
    void response(uint8_t code,const std::vector<uint8_t> &body={},unsigned cap=64) {
        reads.push_back(header(code,body.size()));
        for (size_t off=0;off<body.size();) {
            size_t n=body.size()-off;if (n>cap-6) n=cap-6;
            auto packet=header(code,n);packet.insert(packet.end(),body.begin()+off,body.begin()+off+n);
            uint16_t crc=packetCrc(packet);packet.push_back(crc>>8);packet.push_back(crc);
            reads.push_back(packet);off+=n;
        }
    }
    void startup(unsigned maxRead=64,unsigned maxWrite=64) {
        reads.push_back({4,0,0,0x3c});
        std::vector<uint8_t> id(26),app(38);
        id[1]=1;id[22]=(uint8_t)maxWrite;id[23]=(uint8_t)(maxWrite>>8);
        id[24]=(uint8_t)maxRead;id[25]=(uint8_t)(maxRead>>8);response(0x10,id,256);
        app[12]=16;app[33]=0x4c;app[35]=0xa5;app[36]=10;
        response(1);response(1,app,maxRead);response(1);response(1);response(1,{2,0},maxRead);
        for (unsigned off=0;off<16;) {off+=maxWrite-6;response(off<16?7:1);}
        response(1,{0x18,8,1,6,8,7,8,8,16,9,16,3,0,0,0,0},maxRead);response(1);
    }
    void checkPackets() const {
        for (const auto &p:writes) {
            assert(p.size()>=4 && !headerCrc(p.data(),32));
            unsigned length=p[1]+(p[2]<<8);assert(p.size()==length+4+(length?2:0));
            if (length) assert(!packetCrc(p));
        }
    }
};
