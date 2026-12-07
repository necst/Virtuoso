#pragma once
// ReviMAPOS instrumentation only: no timing work or serialization is injected.
#include <array>
#include <map>
#include <mutex>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
namespace RevimapFault {
enum Phase { Entry, Vma, TableAllocation, PhysicalAllocation, Initialization,
             PteInstallation, Synchronization, Bookkeeping, Exit, PhaseCount };
inline const char *phaseName(unsigned p) {
    static const char *names[]={"entry","vma","table_allocation","physical_allocation",
        "initialization","pte_installation","synchronization","bookkeeping","exit"};
    return names[p];
}
class PhaseAccounting {
public:
    using U=uint64_t;
    struct Histogram {
        U samples=0, total_fs=0;
        std::array<U,64> buckets{}; // bucket 0: [0,1] fs; k>0: [2^k,2^(k+1)-1] fs.
        void add(U fs) { unsigned b=0; for(U x=fs;x>1;x>>=1)++b; ++buckets[b];++samples;total_fs+=fs; }
    };
    struct Counters {
        U instructions=0, retired=0, loads=0, stores=0, bytes=0, memory_accesses=0, memory_latency_fs=0;
        Histogram span;
    };
    std::array<std::array<Counters,PhaseCount>,3> phases{};
    std::array<std::array<Histogram,5>,3> services{}; // anonymous/unknown/file/shared/permission
    static PhaseAccounting &instance() { static PhaseAccounting a;return a; }
    static unsigned pageClass(unsigned bits) {
        if(bits==12)return 0;if(bits==16)return 1;if(bits==21)return 2;
        throw std::runtime_error("Invalid phase page class");
    }
    template<typename Register> void registerMetrics(Register reg) {
        for(unsigned c=0;c<3;++c) {
            std::string page=c==0?"4k":c==1?"64k":"2m";
            for(unsigned p=0;p<PhaseCount;++p) {
                auto &s=phases[c][p];auto name="revimap_phase_"+page+"_"+phaseName(p);
#define FIELD(f) reg(name,#f,&s.f)
                FIELD(instructions);FIELD(retired);FIELD(loads);FIELD(stores);FIELD(bytes);FIELD(memory_accesses);FIELD(memory_latency_fs);
#undef FIELD
                registerHistogram(reg,name,s.span);
            }
            const char *kinds[]={"anonymous","unknown","file","shared","permission"};
            for(unsigned k=0;k<5;++k)registerHistogram(reg,"revimap_service_"+page+"_"+kinds[k],services[c][k]);
        }
    }
    void begin(U id,unsigned bits) {
        std::lock_guard<std::mutex> l(mutex);
        if(!id || active.count(id))throw std::runtime_error("Duplicate phase request");
        active[id].page=pageClass(bits);
    }
    void emit(U id,unsigned phase,unsigned op) {
        std::lock_guard<std::mutex> l(mutex);auto &r=active.at(id);auto &s=phases[r.page].at(phase);
        ++s.instructions;++r.issued[phase];
        if(op==1)++s.loads;if(op==2)++s.stores;if(op==1 || op==2)s.bytes+=8;
    }
    void transfer(U id,unsigned phase,unsigned bytes) {
        std::lock_guard<std::mutex> l(mutex);auto &s=phases[active.at(id).page].at(phase);
        ++s.stores;s.bytes+=bytes;
    }
    void retire(U id,unsigned phase,U dispatch,U completion,bool last) {
        std::lock_guard<std::mutex> l(mutex);auto &r=active.at(id);auto &s=phases[r.page].at(phase);
        r.first[phase]=std::min(r.first[phase],dispatch);r.last[phase]=std::max(r.last[phase],completion);
        if(last) {++s.retired;++r.retired[phase];}
    }
    void memory(U id,unsigned phase,U latency) {
        std::lock_guard<std::mutex> l(mutex);auto &s=phases[active.at(id).page].at(phase);
        ++s.memory_accesses;s.memory_latency_fs+=latency;
    }
    void finish(U id) {
        std::lock_guard<std::mutex> l(mutex);auto &r=active.at(id);
        for(unsigned p=0;p<PhaseCount;++p) {
            if(r.issued[p]!=r.retired[p])throw std::runtime_error("Fault phase retirement mismatch");
            if(r.issued[p]) {
                if(r.first[p]>r.last[p])throw std::runtime_error("Invalid fault phase span");
                phases[r.page][p].span.add(r.last[p]-r.first[p]);
            }
        }
        active.erase(id);
    }
    void service(unsigned bits,unsigned kind,U latency) {
        std::lock_guard<std::mutex> l(mutex);services.at(pageClass(bits)).at(kind).add(latency);
    }
private:
    template<typename Register> static void registerHistogram(Register reg,const std::string &name,Histogram &h) {
        reg(name,"samples",&h.samples);reg(name,"total_fs",&h.total_fs);
        for(unsigned b=0;b<64;++b)reg(name,"bucket_"+std::to_string(b),&h.buckets[b]);
    }
    struct Request {
        unsigned page=0;
        std::array<U,PhaseCount> issued{},retired{},first,last{};
        Request() {first.fill(UINT64_MAX);}
    };
    std::mutex mutex;
    std::map<U,Request> active;
};
}
