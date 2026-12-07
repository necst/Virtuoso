#pragma once
// ReviMAPOS-owned cache of exclusively owned physical blocks. Caller serializes.
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <vector>
#include <stdexcept>
namespace RevimapFault {
class PageCache {
public:
    using U=uint64_t;
    static constexpr U Invalid=UINT64_MAX;
    struct Stats {
        U hits=0,misses=0,refills=0,drains=0,shared_allocations=0,shared_frees=0;
        U cached_bytes=0,live_bytes=0,operations=0,pressure_drains=0;
        template<typename F> void report(F f) {
#define S(x) f(#x,&x)
            S(hits);S(misses);S(refills);S(drains);S(shared_allocations);S(shared_frees);
            S(cached_bytes);S(live_bytes);S(operations);S(pressure_drains);
#undef S
        }
    } stats;
    bool enabled()const{return !cache.empty();}
    void enable(unsigned cores,U block_bytes) {
        if(enabled() || !cores || !block_bytes)throw std::runtime_error("Invalid page cache setup");
        cache.resize(cores);bytes=block_bytes;
    }
    U allocate(U core,const std::function<U()> &take,const std::function<void(U)> &release) {
        if(core>=cache.size())throw std::runtime_error("Invalid page cache allocation core");
        auto &pages=cache[core];
        if(!pages.empty())++stats.hits;
        else {
            ++stats.misses;++stats.refills;
            for(unsigned i=0;i<32;++i) {
                U page=take();
                if(page==Invalid && pages.empty()) {drain(release);page=take();}
                if(page==Invalid)break;
                if(!owned.insert(page).second)throw std::runtime_error("Duplicate page cache backing");
                pages.push_back(page);++stats.shared_allocations;stats.operations+=2;stats.cached_bytes+=bytes;
            }
        }
        if(pages.empty())return Invalid;
        U p=pages.back();pages.pop_back();
        if(!live.insert(p).second)throw std::runtime_error("Page cache allocated a live block");
        stats.cached_bytes-=bytes;stats.live_bytes+=bytes;++stats.operations;return p;
    }
    void free(U page,U core,const std::function<void(U)> &release) {
        if(!live.erase(page))throw std::runtime_error("Unknown or duplicate page cache free");
        stats.live_bytes-=bytes;++stats.operations;
        if(core>=cache.size()) {owned.erase(page);release(page);++stats.shared_frees;return;}
        auto &pages=cache[core];pages.push_back(page);stats.cached_bytes+=bytes;
        if(pages.size()>64)drainCore(core,release,32);
    }
    void drain(const std::function<void(U)> &release) {
        if(!stats.cached_bytes)return;
        ++stats.pressure_drains;
        for(unsigned c=0;c<cache.size();++c)drainCore(c,release,0);
    }
private:
    void drainCore(unsigned core,const std::function<void(U)> &release,unsigned retain) {
        auto &pages=cache[core];if(pages.size()<=retain)return;++stats.drains;
        while(pages.size()>retain) {
            U p=pages.back();pages.pop_back();owned.erase(p);release(p);
            stats.cached_bytes-=bytes;++stats.shared_frees;stats.operations+=2;
        }
    }
    U bytes=0;
    std::vector<std::vector<U>> cache;
    std::set<U> live,owned;
};
}
