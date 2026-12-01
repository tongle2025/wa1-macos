#pragma once
#include "winrecomp/integer.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
namespace wr {
inline unsigned xmm_offset(unsigned index) {
    if(index>=8)throw std::runtime_error("invalid guest XMM register");
    return 160+index*16;
}
inline U32 xmm_dword(const Cpu& s,unsigned index) {return s.fp.get32(xmm_offset(index));}
inline U32 xmm_word(const Cpu& s,unsigned index,unsigned lane) {return s.fp.get16(xmm_offset(index)+(lane&7u)*2);}
inline void xmm_insert_word(Cpu& s,unsigned index,U32 value,unsigned lane) {s.fp.put16(xmm_offset(index)+(lane&7u)*2,std::uint16_t(value));}
inline void xmm_from_dword(Cpu& s,unsigned index,U32 value) {
    const auto at=xmm_offset(index);s.fp.put64(at,value);s.fp.put64(at+8,0);
}
inline U32 xmm_byte_mask(const Cpu& s,unsigned index) {
    const auto at=xmm_offset(index);U32 value=0;
    for(unsigned i=0;i<16;++i)value|=U32(s.fp.bytes[at+i]>>7)<<i;
    return value;
}
inline void xmm_shift_qwords(Cpu& s,unsigned index,unsigned count,bool left) {
    const auto at=xmm_offset(index);
    for(unsigned lane=0;lane<2;++lane) {
        auto value=s.fp.get64(at+lane*8);
        value=count>=64?0:left?value<<count:value>>count;s.fp.put64(at+lane*8,value);
    }
}
inline void xmm_shuffle(Cpu& s,unsigned destination,const std::array<U32,4>& source,unsigned control) {
    const auto at=xmm_offset(destination);
    for(unsigned lane=0;lane<4;++lane)s.fp.put32(at+lane*4,source[(control>>(lane*2))&3u]);
}
inline void xmm_shuffle_reg(Cpu& s,unsigned destination,unsigned source,unsigned control) {
    const auto at=xmm_offset(source);
    const std::array<U32,4> value{s.fp.get32(at),s.fp.get32(at+4),s.fp.get32(at+8),s.fp.get32(at+12)};
    xmm_shuffle(s,destination,value,control);
}
inline void xmm_shuffle_memory(Cpu& s,Memory& m,unsigned destination,U32 address,unsigned control) {
    if(address%16)throw GuestFault(FaultKind::memory,address,"PSHUFD memory is misaligned");
    auto lock=m.lock();m.check(address,16,Memory::Read);
    const std::array<U32,4> value{m.load(address,32),m.load(address+4,32),m.load(address+8,32),m.load(address+12,32)};
    xmm_shuffle(s,destination,value,control);
}
inline void xmm_shuffle_pd_reg(Cpu& s,unsigned destination,unsigned source,unsigned control) {
    const auto at=xmm_offset(destination),from=xmm_offset(source);
    // Capture both lanes before committing; source and destination may alias.
    const auto low=s.fp.get64(at+(control&1u)*8),high=s.fp.get64(from+((control>>1)&1u)*8);
    s.fp.put64(at,low);s.fp.put64(at+8,high);
}
inline void xmm_shuffle_pd_memory(Cpu& s,Memory& m,unsigned destination,U32 address,unsigned control) {
    if(address%16)throw GuestFault(FaultKind::memory,address,"SHUFPD memory is misaligned");
    auto lock=m.lock();m.check(address,16,Memory::Read);
    const auto from=address+((control>>1)&1u)*8;
    const std::uint64_t high=std::uint64_t(m.load(from,32))|(std::uint64_t(m.load(from+4,32))<<32);
    const auto at=xmm_offset(destination);const auto low=s.fp.get64(at+(control&1u)*8);
    s.fp.put64(at,low);s.fp.put64(at+8,high);
}
// --- WA1 extended SSE / SSE2 / SSSE3 / SSE4.1 helpers ---
inline std::array<std::uint8_t,16> xmm_read_mem16(Memory& m,U32 address) {
    auto lock=m.lock();m.check(address,16,Memory::Read);
    std::array<std::uint8_t,16> buf{};m.copy_out(address,buf);return buf;
}
inline std::array<std::uint8_t,16> xmm_read_reg(const Cpu& s,unsigned idx) {
    const auto at=xmm_offset(idx);std::array<std::uint8_t,16> buf{};
    std::copy_n(s.fp.bytes.data()+at,16,buf.data());return buf;
}
inline void xmm_write_reg(Cpu& s,unsigned idx,const std::array<std::uint8_t,16>& buf) {
    const auto at=xmm_offset(idx);std::copy_n(buf.data(),16,s.fp.bytes.data()+at);
}
inline void xmm_shufps(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src,unsigned imm) {
    auto a=xmm_read_reg(s,dst),r=a;
    auto rd=[](const std::array<std::uint8_t,16>& v,unsigned i){U32 x;std::memcpy(&x,v.data()+i*4,4);return x;};
    auto wr32=[](std::array<std::uint8_t,16>& v,unsigned i,U32 x){std::memcpy(v.data()+i*4,&x,4);};
    wr32(r,0,rd(a,(imm>>0)&3));wr32(r,1,rd(a,(imm>>2)&3));
    wr32(r,2,rd(src,(imm>>4)&3));wr32(r,3,rd(src,(imm>>6)&3));
    xmm_write_reg(s,dst,r);
}
inline void xmm_unpcklps(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src) {
    auto a=xmm_read_reg(s,dst),r=a;
    std::memcpy(r.data()+0,a.data()+0,4);std::memcpy(r.data()+4,src.data()+0,4);
    std::memcpy(r.data()+8,a.data()+4,4);std::memcpy(r.data()+12,src.data()+4,4);
    xmm_write_reg(s,dst,r);
}
inline void xmm_movhlps(Cpu& s,unsigned dst,unsigned src) {
    const auto d=xmm_offset(dst),f=xmm_offset(src);s.fp.put64(d,s.fp.get64(f+8));
}
inline void xmm_movlhps(Cpu& s,unsigned dst,unsigned src) {
    const auto d=xmm_offset(dst),f=xmm_offset(src);s.fp.put64(d+8,s.fp.get64(f));
}
inline U32 xmm_movmskpd(const Cpu& s,unsigned src) {
    const auto f=xmm_offset(src);
    return ((s.fp.bytes[f+7]>>7)&1u)|(((s.fp.bytes[f+15]>>7)&1u)<<1);
}
inline void xmm_pshuf_words(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src,unsigned imm,bool high) {
    auto r=src;const unsigned base=high?8:0;
    for(unsigned i=0;i<4;++i){
        const unsigned sel=(imm>>(i*2))&3u;
        std::memcpy(r.data()+base+i*2,src.data()+base+sel*2,2);
    }
    xmm_write_reg(s,dst,r);
}
inline void xmm_psrldq(Cpu& s,unsigned dst,unsigned count) {
    auto a=xmm_read_reg(s,dst);std::array<std::uint8_t,16> r{};
    if(count<16)std::copy(a.begin()+count,a.end(),r.begin());
    xmm_write_reg(s,dst,r);
}
inline void xmm_psra_imm(Cpu& s,unsigned dst,unsigned count,bool dwords) {
    auto a=xmm_read_reg(s,dst);
    if(dwords){
        const unsigned sh=std::min(count,31u);
        for(int i=0;i<4;++i){std::int32_t v;std::memcpy(&v,a.data()+i*4,4);v>>=sh;std::memcpy(a.data()+i*4,&v,4);}
    }else{
        const unsigned sh=std::min(count,15u);
        for(int i=0;i<8;++i){std::int16_t v;std::memcpy(&v,a.data()+i*2,2);v=std::int16_t(v>>sh);std::memcpy(a.data()+i*2,&v,2);}
    }
    xmm_write_reg(s,dst,a);
}
inline void xmm_cvtsi2ss(Cpu& s,unsigned dst,U32 val) {
    const float f=static_cast<float>(static_cast<std::int32_t>(val));
    U32 bits;std::memcpy(&bits,&f,4);s.fp.put32(xmm_offset(dst),bits);
}
inline U32 xmm_cvtss2si(const Cpu& s,U32 bits,bool trunc) {
    float f;std::memcpy(&f,&bits,4);
    if(!std::isfinite(f))return 0x80000000u;
    double r=trunc?std::trunc(double(f)):std::nearbyint(double(f));
    if(r<-2147483648.0 || r>2147483647.0)return 0x80000000u;
    return static_cast<U32>(static_cast<std::int32_t>(r));
}
inline void xmm_cmpps(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src,unsigned imm) {
    auto a=xmm_read_reg(s,dst),r=a;
    for(int i=0;i<4;++i){
        float x,y;std::memcpy(&x,a.data()+i*4,4);std::memcpy(&y,src.data()+i*4,4);
        const bool u=std::isnan(x)||std::isnan(y);bool res=false;
        switch(imm&7u){
            case 0:res=!u&&x==y;break;case 1:res=!u&&x<y;break;case 2:res=!u&&x<=y;break;case 3:res=u;break;
            case 4:res=u||x!=y;break;case 5:res=u||!(x<y);break;case 6:res=u||!(x<=y);break;case 7:res=!u;break;
        }
        const U32 m=res?0xffffffffu:0u;std::memcpy(r.data()+i*4,&m,4);
    }
    xmm_write_reg(s,dst,r);
}
inline void xmm_pabsd(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src) {
    std::array<std::uint8_t,16> r{};
    for(int i=0;i<4;++i){std::int32_t v;std::memcpy(&v,src.data()+i*4,4);U32 a=v<0?U32(0)-U32(v):U32(v);std::memcpy(r.data()+i*4,&a,4);}
    xmm_write_reg(s,dst,r);
}
inline void xmm_palignr(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src,unsigned imm) {
    auto a=xmm_read_reg(s,dst);std::array<std::uint8_t,32> cat{};
    std::copy_n(src.data(),16,cat.data());std::copy_n(a.data(),16,cat.data()+16);
    std::array<std::uint8_t,16> r{};
    for(unsigned i=0;i<16;++i)r[i]=(imm+i<32)?cat[imm+i]:0;
    xmm_write_reg(s,dst,r);
}
inline void xmm_pmaxsd(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src) {
    auto a=xmm_read_reg(s,dst);
    for(int i=0;i<4;++i){std::int32_t x,y;std::memcpy(&x,a.data()+i*4,4);std::memcpy(&y,src.data()+i*4,4);std::int32_t m=std::max(x,y);std::memcpy(a.data()+i*4,&m,4);}
    xmm_write_reg(s,dst,a);
}
inline void xmm_pmovsxwd(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src) {
    std::array<std::uint8_t,16> r{};
    for(int i=0;i<4;++i){std::int16_t v;std::memcpy(&v,src.data()+i*2,2);std::int32_t w=v;std::memcpy(r.data()+i*4,&w,4);}
    xmm_write_reg(s,dst,r);
}
inline void xmm_pmulld(Cpu& s,unsigned dst,const std::array<std::uint8_t,16>& src) {
    auto a=xmm_read_reg(s,dst);
    for(int i=0;i<4;++i){U32 x,y;std::memcpy(&x,a.data()+i*4,4);std::memcpy(&y,src.data()+i*4,4);U32 p=x*y;std::memcpy(a.data()+i*4,&p,4);}
    xmm_write_reg(s,dst,a);
}
}
