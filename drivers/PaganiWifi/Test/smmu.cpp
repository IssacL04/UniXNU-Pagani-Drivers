// SPDX-License-Identifier: BSD-2-Clause-Patent
// The real Peach IOVA tables and stream transition, beside live UFS and USB mappings.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../WifiSmmuWindow.h"
using namespace paganiwifi::iova;
static unsigned checks;
#define CHECK(x) do {if (!(x)) {std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::exit(1);}++checks;} while(0)
static uint32_t regs[kSmmuMapBytes / 4];
struct Write { unsigned off; uint32_t value; };
static std::vector<Write> writes;
static uint32_t &at(unsigned off) { CHECK(off < kSmmuMapBytes && !(off & 3)); return regs[off / 4]; }
static unsigned cb(unsigned bank) {return (128 + bank) * 4096;}
static uint32_t rd(unsigned off) {return at(off);}
static bool stuck, loseTtbr, losePasize;
static void wr(unsigned off, uint32_t value) {
    writes.push_back({off,value});
    if (loseTtbr && (off & 4095) == kCbTtbr0Lo) return;
    at(off) = value;
    if (off >= 128 * 4096 && (off & 4095) == kCbSctlr) at(off) &= ~kSctlrAsidpne;
    if (off >= 128 * 4096 && (off & 4095) == kCbTcr2) {
        at(off) |= 0x60u; // Qualcomm MMU-500 reads TBI0/TBI1 back as 1 when written 0.
        if (losePasize) at(off) &= ~7u;
    }
    if (off >= 128 * 4096 && (off & 4095) == kCbTlbSync && stuck) at(off + 4) = 1;
}
static void reset() {
    std::memset(regs,0,sizeof regs);writes.clear();stuck=loseTtbr=losePasize=false;
    at(kIdr0) = 1u << 30 | 128;
    at(kIdr1) = 6u << 28 | 32;
    at(kIdr2) = 1u << 12 | 1u | 1u << 4 | 1u << 8;
    at(smrOffset(3))=0x80000060u;at(s2crOffset(3))=31; // live UFS bypass
    at(smrOffset(4))=0x80000040u;at(s2crOffset(4))=30;at(cb(30))=0x27; // live USB
}
int main() {
    uint64_t tables[1024];Window w;
    const uint64_t tablePa=0x8c1000000ull, physical=0xc0000000ull;
    const uint32_t bytes=48u<<20;const uint16_t sid=0x1401;
    CHECK(buildWindow(w,tables,tables+512,tablePa,physical,bytes,kIovaWindowBase));
    for (uint32_t off=0;off<bytes;off+=4096) {
        CHECK(translate(w,kIovaWindowBase+off)==physical+off);
        CHECK(translate(w,kIovaWindowBase+off+4095)==physical+off+4095);
    }
    CHECK(!translate(w,kIovaWindowBase-1) && !translate(w,kIovaWindowBase+bytes));
    CHECK(!translate(w,physical) && !translate(w,tablePa) && !translate(w,0x100000000ull));
    uint64_t before[1024];std::memcpy(before,tables,sizeof before);
    CHECK(!buildWindow(w,tables,tables+512,tablePa,physical+4096,bytes,kIovaWindowBase));
    CHECK(!buildWindow(w,tables,tables+512,physical,physical,bytes,kIovaWindowBase));
    CHECK(!buildWindow(w,tables,tables+512,tablePa,physical,bytes-1,kIovaWindowBase));
    CHECK(!buildWindow(w,tables,tables+512,tablePa,physical,bytes,0x3f000000u));
    CHECK(!buildWindow(w,tables,tables+512,tablePa,1ull<<36,bytes,kIovaWindowBase));
    CHECK(!std::memcmp(before,tables,sizeof before));
    reset();auto p=plan(sid,kSmmuMapBytes,rd);
    CHECK(!p.error && p.bank==29 && !p.reuse && writes.empty());
    CHECK(!apply(p,sid,tablePa,rd,wr,[]{return false;}));
    CHECK(at(cb(29))==0x27 && at(cb(29)+kCbTtbr0Hi)==(uint32_t(tablePa>>32)|29u<<16));
    CHECK(at(smrOffset(3))==0x80000060u && at(s2crOffset(3))==31 && !at(cb(31)));
    CHECK(at(smrOffset(4))==0x80000040u && at(s2crOffset(4))==30 && at(cb(30))==0x27);
    CHECK(writes.front().off==s2crOffset(p.slot) && writes.front().value==(2u<<16));
    size_t enabled=0,attached=0;
    for(size_t i=0;i<writes.size();++i){
        if(writes[i].off==p.cb && (writes[i].value&1))enabled=i;
        if(writes[i].off==s2crOffset(p.slot) && writes[i].value==p.bank)attached=i;
        CHECK(writes[i].off!=smrOffset(3) && writes[i].off!=s2crOffset(3));
        CHECK(writes[i].off!=smrOffset(4) && writes[i].off!=s2crOffset(4));
    }
    CHECK(enabled<attached);
    // Warm restart: reuse only the exclusive exact route, after the caller quiesces the endpoint.
    writes.clear();p=plan(sid,kSmmuMapBytes,rd);
    CHECK(!p.error && p.reuse && p.bank==29 && !apply(p,sid,tablePa,rd,wr,[]{return false;}));
    reset();at(smrOffset(9))=0x80001401u;at(s2crOffset(9))=27;at(cb(27))=1;
    at(smrOffset(10))=0x80001402u;at(s2crOffset(10))=27;
    p=plan(sid,kSmmuMapBytes,rd);CHECK(!p.error && p.bank!=27);
    CHECK(!apply(p,sid,tablePa,rd,wr,[]{return false;}) && at(cb(27))==1 && at(s2crOffset(10))==27);
    reset();at(smrOffset(9))=0x80011400u;
    p=plan(sid,kSmmuMapBytes,rd);CHECK(p.error && writes.empty());
    reset();at(smrOffset(9))=at(smrOffset(10))=0x80001401u;
    p=plan(sid,kSmmuMapBytes,rd);CHECK(p.error && writes.empty());
    reset();at(kIdr2)=1u<<12|6u<<4;p=plan(sid,kSmmuMapBytes,rd);CHECK(p.error && writes.empty());
    reset();p=plan(sid,kSmmuMapBytes,rd);stuck=true;
    CHECK(apply(p,sid,tablePa,rd,wr,[]{return true;}) && at(s2crOffset(p.slot))==(2u<<16) && !(at(p.cb)&1));
    reset();p=plan(sid,kSmmuMapBytes,rd);loseTtbr=true;Readback rb={};
    CHECK(apply(p,sid,tablePa,rd,wr,[]{return false;},&rb) && at(s2crOffset(p.slot))==(2u<<16) && !(at(p.cb)&1) && rb.sctlr==0x27);
    reset();p=plan(sid,kSmmuMapBytes,rd);losePasize=true;rb={};
    CHECK(apply(p,sid,tablePa,rd,wr,[]{return false;},&rb) && at(s2crOffset(p.slot))==(2u<<16) && !(at(p.cb)&1) && (rb.tcr2&7u)==0);
    reset();p=plan(sid,kSmmuMapBytes,rd);rb={};
    CHECK(!apply(p,sid,tablePa,rd,wr,[]{return false;},&rb) && rb.tcr2==(tcr2Window(p.pasize)|0x60u) && rb.sctlr==0x27);
    std::printf("PASS SMMU IOVA window: %u checks\n",checks);
}
