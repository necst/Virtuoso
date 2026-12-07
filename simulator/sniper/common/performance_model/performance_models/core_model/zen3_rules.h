#ifndef ZEN3_RULES_H
#define ZEN3_RULES_H
#include <cstdint>
#include <string>
#include <initializer_list>

// Approximate Zen 3 scheduling rules. See docs/zen3-model.txt for provenance
// and explicit approximations. Independent of Sniper for directed unit tests.
namespace Zen3 {
enum Pipe : unsigned { ALU0=1, ALU1=2, ALU2=4, ALU3=8, BRU=16,
    FP0=32, FP1=64, FP2=128, FP3=256 };
enum Kind { Execute, Load, Store };
enum Divider { None, Integer, Floating, DividerCount };
struct Spec {
    unsigned ports=ALU0|ALU1|ALU2|ALU3, latency=1, occupancy=1;
    Divider divider=None;
    bool fallback=false;
    Kind kind=Execute;
    bool wide=false;
};
inline bool oneOf(const std::string& s, std::initializer_list<const char*> names) {
    for (auto n:names) if(s==n) return true;
    return false;
}
inline Spec classify(std::string n, unsigned bits=64) {
    Spec s;
    if(n.empty()) {s.latency=3;s.fallback=true;return s;}
    if(oneOf(n,{"MUL","IMUL","MULX","PDEP","PEXT","CRC32"})) {s.ports=ALU1;s.latency=3;return s;}
    if(oneOf(n,{"DIV","IDIV"})) {s.ports=ALU0;s.latency=8+(bits+8)/9;s.occupancy=8;s.divider=Integer;return s;}
    if(oneOf(n,{"SHLD","SHRD"})) {s.ports=ALU1|ALU2;s.latency=3;return s;}
    if(n.compare(0,4,"CMOV")==0 || n.compare(0,3,"SET")==0) {s.ports=ALU0|ALU3;return s;}
    if(oneOf(n,{"SHL","SHR","SAR","SAL","ROL","ROR","RCL","RCR","SHLX","SHRX","SARX","RORX","BT","BTS","BTR","BTC"})) {s.ports=ALU1|ALU2;return s;}
    if(oneOf(n,{"BSF","BSR","LZCNT","TZCNT","POPCNT"})) {s.ports=ALU1|ALU2;s.latency=3;return s;}
    if(oneOf(n,{"ADD","ADC","SUB","SBB","INC","DEC","AND","OR","XOR","NOT","NEG","CMP","TEST","MOV","MOVZX","MOVSX","MOVSXD","LEA","NOP","WIDENOP","PUSH","POP","XCHG","CDQE","CWDE","CDQ","CQO","CLD","STD","ENDBR64","ENDBR32"})) return s;
    // Scalar/vector FP families: approximate operand-independent latency.
    if(n.size()>1 && n[0]=='V') n.erase(0,1);
    const bool fpSuffix=n.size()>=2 && oneOf(n.substr(n.size()-2),{"PS","PD","SS","SD"});
    if(n.find("FMADD")==0 || n.find("FMSUB")==0 || n.find("FNMADD")==0 || n.find("FNMSUB")==0) {s.ports=FP0|FP1;s.latency=4;return s;}
    if(fpSuffix && (n.find("ADD")==0 || n.find("SUB")==0 || n.find("MUL")==0 || n.find("MAX")==0 || n.find("MIN")==0)) {s.ports=n.find("MUL")==0 ? FP0|FP1 : FP2|FP3;s.latency=3;return s;}
    if(fpSuffix && (n.find("DIV")==0 || n.find("SQRT")==0)) {
        s.ports=FP0;s.latency=(n.back()=='D'?20:13);s.occupancy=(n.back()=='D'?8:5);s.divider=Floating;return s;
    }
    if(fpSuffix && (n.find("AND")==0 || n.find("OR")==0 || n.find("XOR")==0 || n.find("MOV")==0)) {s.ports=FP0|FP1|FP2|FP3;return s;}
    // Explicit, counted approximations for other SIMD, x87 and rare operations.
    bool vector=fpSuffix || n[0]=='P' || n[0]=='F' || n.find("CVT")==0 || n.find("COMI")==0 || n.find("UCOMI")==0 || n.find("AES")==0 || n.find("MOVD")==0;
    s.ports=vector ? FP0|FP1|FP2|FP3 : ALU0|ALU1|ALU2|ALU3;
    s.latency=vector?4:3;s.fallback=true;
    return s;
}
inline Spec memory(Kind k, unsigned bytes, bool fp) {
    Spec s;s.kind=k;s.ports=0;s.latency=0;s.wide=bytes>=16 || fp;return s;
}
// Per-cycle resource reservation is atomic: rejected candidates consume nothing.
// Divider availability is supplied by the adapter in absolute simulated time.
struct Resources {
    unsigned used=0, memory_ops=0, loads=0, stores=0, wide_loads=0, wide_stores=0;
    void reset() { *this=Resources(); }
    bool reserve(const Spec& s, bool divider_ready=true) {
        if(!divider_ready) return false;
        if(s.kind!=Execute) {
            if(memory_ops>=3) return false;
            if(s.kind==Load && (loads>=3 || (s.wide && wide_loads>=2))) return false;
            if(s.kind==Store && (stores>=2 || (s.wide && wide_stores>=1))) return false;
            ++memory_ops;
            if(s.kind==Load) {++loads;if(s.wide)++wide_loads;}
            else {++stores;if(s.wide)++wide_stores;}
            return true;
        }
        unsigned free=s.ports & ~used;
        if(!free) return false;
        // Favor dedicated branch pipe, then less specialized integer ALUs.
        const unsigned order[]={BRU,ALU3,ALU2,ALU1,ALU0,FP3,FP2,FP1,FP0};
        for(auto p:order) if(free&p) {used|=p;return true;}
        return false;
    }
};
}
#endif
