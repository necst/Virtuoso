#pragma once
// ReviMAPOS-owned, bounded Linux-style page clearing. No general REP emulation.
#include <cstdint>
#include <stdexcept>
#include <string>
namespace RevimapClearing {
constexpr unsigned Templates=22, CodeBytes=Templates*16, ChunkBytes=32;
constexpr uint64_t Code=(uint64_t(1)<<62)+4096;
enum Mode { Scalar, RepStosq, RepStosb };
inline Mode mode(const std::string &s) {
    if(s=="scalar")return Scalar;
    if(s=="rep_stosq")return RepStosq;
    if(s=="rep_stosb")return RepStosb;
    throw std::runtime_error("Unknown revimap_detailed fault_clearing");
}
inline void validateTiming(int startup,int interval) {
    if(startup<0 || startup>4096 || interval<1 || interval>64)
        throw std::runtime_error("Invalid REP clearing timing");
}
inline bool memory(unsigned op) { return op==1 || op==2 || (op>=10 && op<18) || op==19 || op==21; }
static const unsigned char ops[22][5]={
 {0x48,0x8d,0x47,0x01}, {0x48,0x8b,0x07}, {0x48,0x89,0x07}, {0x0f,0xae,0xf0},
 {0x31,0xc0}, {0xb9,0x40,0,0,0}, {0xff,0xc9}, {0x48,0x8d,0x7f,0x40}, {0x75,0xde}, {0x90},
 {0x48,0x89,0x07}, {0x48,0x89,0x47,0x08}, {0x48,0x89,0x47,0x10}, {0x48,0x89,0x47,0x18},
 {0x48,0x89,0x47,0x20}, {0x48,0x89,0x47,0x28}, {0x48,0x89,0x47,0x30}, {0x48,0x89,0x47,0x38},
 {0xb9,0,0x02,0,0}, {0xf3,0x48,0xab}, {0xb9,0,0x10,0,0}, {0xf3,0xaa}
};
static const unsigned sizes[]={4,3,3,3,2,5,2,4,2,1,3,4,4,4,4,4,4,4,5,3,5,2};

// Enumerate exact, nonoverlapping transfers, never crossing a cache-line boundary.
template<class Emit> void transfers(uint64_t base,uint64_t bytes,Emit emit) {
    if(!bytes || (bytes&4095) || (base&63) || base+bytes<base)
        throw std::runtime_error("Invalid REP clearing extent");
    for(uint64_t page=0;page<bytes;page+=4096)
        for(unsigned off=0;off<4096;off+=ChunkBytes)
            emit(base+page+off,off==0,off+ChunkBytes==4096);
}
}
