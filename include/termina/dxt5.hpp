#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace bc3 {
struct Piece {
    std::string file;
    int x=0,y=0,w=0,h=0,pw=0,ph=0;
    std::vector<unsigned char> data;
    std::uint64_t offset=0; // Nonzero only in the optional test bundle.
};
struct Image {
    int w=0,h=0;
    std::vector<Piece> pieces;
    std::string bundleFile; // Owned by the image; safe across roots/loader threads.
    size_t bytes() const {
        size_t total=0;
        for (auto& p:pieces) total+=((p.pw*p.ph+4095)&~4095)+256;
        return total;
    }
};
using Index=std::unordered_map<std::string,Image>;
// Position is relative to the original source rectangle, not each individual
// piece. UVs address only the visible texels of the padded GPU surface.
struct Sample { float x,y,u,v; };
inline Sample sample(const Piece& p,int x,int y,int sx,int sy,int sw,int sh,
                     bool horizontal,bool vertical) {
    float dx=float(x-sx)/sw,dy=float(y-sy)/sh;
    return {horizontal?1-dx:dx, vertical?1-dy:dy,
            float(x-p.x)/p.pw,float(y-p.y)/p.ph};
}
inline int padded(int n) {
    int v=8;
    while (v<n && v<2048) v*=2;
    return v;
}
inline bool valid(const std::string& name,const Image& im) {
    if (im.w<=0 || im.h<=0 || im.w>32768 || im.h>32768 ||
        im.pieces.size()!=size_t(((im.w+2047)/2048)*((im.h+2047)/2048)) ||
        im.bytes()>64u*1024*1024) return false;
    size_t i=0;
    for (int y=0;y<im.h;y+=2048) for (int x=0;x<im.w;x+=2048) {
        const auto& p=im.pieces[i++];
        std::string file=name.substr(0,name.size()-4);
        if (im.pieces.size()>1) file+="."+std::to_string(x)+"-"+std::to_string(y);
        if (p.file!=file+".dds" || p.x!=x || p.y!=y ||
            p.w!=std::min(2048,im.w-x) || p.h!=std::min(2048,im.h-y) ||
            p.pw!=padded(p.w) || p.ph!=padded(p.h)) return false;
    }
    return true;
}
inline Index parse(std::istream& in,std::uint64_t offset=0) {
    Index index;
    std::string line;
    while (std::getline(in,line)) {
        auto a=line.find('\t'), b=line.find('\t',a+1);
        if (a==std::string::npos || b==std::string::npos || line.compare(0,4,"img/") ||
            line.find("../")!=std::string::npos || line.find('\\')!=std::string::npos) continue;
        auto name=line.substr(0,a);
        if (name.size()<9 || name.compare(name.size()-4,4,".png")!=0 ||
            name.find(':')!=std::string::npos || name.find('\0')!=std::string::npos) continue;
        Piece p;
        p.file=line.substr(a+1,b-a-1);
        std::istringstream fields(line.substr(b+1));
        char extra;
        if (!(fields>>p.x>>p.y>>p.w>>p.h>>p.pw>>p.ph) || fields>>extra ||
            p.x<0 || p.y<0 || p.x>=32768 || p.y>=32768 ||
            p.w<1 || p.w>2048 || p.h<1 || p.h>2048 ||
            p.pw!=padded(p.w) || p.ph!=padded(p.h)) continue;
        auto& im=index[name];
        if (offset) {
            p.offset=offset;
            offset+=128+p.pw*p.ph;
        }
        im.w=std::max(im.w,p.x+p.w); im.h=std::max(im.h,p.y+p.h);
        im.pieces.push_back(std::move(p));
    }
    for (auto it=index.begin();it!=index.end();)
        if (!valid(it->first,it->second)) it=index.erase(it); else ++it;
    return index;
}
// The optional pack uses the same manifest and DDS payloads as loose assets.
// Reject partial transfers or trailing data before exposing any indexed pieces.
inline Index bundleIndex(std::istream& input) {
    input.seekg(0,std::ios::end);
    const auto length=static_cast<std::streamoff>(input.tellg());
    if (length<4) return {};
    input.seekg(0);
    std::array<unsigned char,4> bytes{};
    if (!input.read(reinterpret_cast<char*>(bytes.data()),4)) return {};
    const std::uint32_t size=std::uint32_t(bytes[0]) | std::uint32_t(bytes[1])<<8 |
        std::uint32_t(bytes[2])<<16 | std::uint32_t(bytes[3])<<24;
    if (!size || size>4*1024*1024 || std::uint64_t(size)+4>std::uint64_t(length)) return {};
    std::string header(size,'\0');
    if (!input.read(header.data(),size)) return {};
    std::istringstream rows(header);
    auto index=parse(rows,4+size);
    std::uint64_t expected=4+size;
    for (const auto& item:index) for (const auto& p:item.second.pieces) expected+=128+p.pw*p.ph;
    if (index.empty() || expected!=std::uint64_t(length)) return {};
    return index;
}
inline bool read(std::istream& in,Piece& p) {
    std::array<unsigned char,128> h{};
    if (!in.read(reinterpret_cast<char*>(h.data()),128)) return false;
    auto word=[&](int i) {
        return uint32_t(h[i]) | uint32_t(h[i+1])<<8 | uint32_t(h[i+2])<<16 | uint32_t(h[i+3])<<24;
    };
    if (std::memcmp(h.data(),"DDS ",4) || word(4)!=124 || word(76)!=32 ||
        !(word(80)&4) || std::memcmp(h.data()+84,"DXT5",4) || word(24)>1 ||
        word(28)>1 || word(112) || word(12)!=unsigned(p.ph) || word(16)!=unsigned(p.pw) ||
        p.pw!=padded(p.pw) || p.ph!=padded(p.ph)) return false;
    p.data.resize(p.pw*p.ph);
    return in.read(reinterpret_cast<char*>(p.data.data()),p.data.size()) && (p.offset || in.peek()==EOF);
}

// CPU-only consumers (flash masks, animation atlases, etc.) need straight RGBA.
// Decode directly into the visible rectangle without allocating a padded bitmap.
inline void decode(const Piece& p,unsigned char* pixels,int pitch) {
    for (int y=0;y<p.h;y+=4) for (int x=0;x<p.w;x+=4) {
        const auto* block=p.data.data()+((y/4)*(p.pw/4)+x/4)*16;
        unsigned alpha[8]={block[0],block[1]};
        const int steps=alpha[0]>alpha[1]?7:5;
        for (int i=1;i<steps;++i)
            alpha[i+1]=((steps-i)*alpha[0]+i*alpha[1])/steps;
        if (steps==5) { alpha[6]=0; alpha[7]=255; }
        std::uint64_t selectors=0;
        for (int i=0;i<6;++i) selectors|=std::uint64_t(block[2+i])<<(8*i);
        unsigned colors[4][3]{};
        for (int i=0;i<2;++i) {
            unsigned c=block[8+i*2]|(block[9+i*2]<<8);
            unsigned r=c>>11,g=(c>>5)&63,b=c&31;
            colors[i][0]=(r<<3)|(r>>2);
            colors[i][1]=(g<<2)|(g>>4);
            colors[i][2]=(b<<3)|(b>>2);
        }
        for (int k=0;k<3;++k) {
            colors[2][k]=(2*colors[0][k]+colors[1][k])/3;
            colors[3][k]=(colors[0][k]+2*colors[1][k])/3;
        }
        for (int j=0;j<4 && y+j<p.h;++j) for (int i=0;i<4 && x+i<p.w;++i) {
            auto* dst=pixels+(p.y+y+j)*pitch+4*(p.x+x+i);
            unsigned ci=(block[12+j]>>(2*i))&3;
            for (int k=0;k<3;++k) dst[k]=colors[ci][k];
            dst[3]=alpha[(selectors>>(3*(4*j+i)))&7];
        }
    }
}
}
