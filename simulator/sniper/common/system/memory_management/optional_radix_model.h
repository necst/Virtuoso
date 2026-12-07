#pragma once
// Isolated functional model for radix64_optional. No simulator dependencies.
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <memory>
#include <atomic>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <vector>
#include "revimap_page_cache.h"
namespace OptionalRadix {
using U = uint64_t;
constexpr U BLOCK = U(1) << 16;
enum Reason { Eligible, Unknown, NotPrivateAnonymous, Alignment, Hole, Permissions, ExistingSmall, ReasonCount };
struct Eligibility { Reason reason = Unknown; unsigned permissions = 0; };
struct Translation { U physical = 0; unsigned bits = 0; };
struct Read { U address; bool nonleaf; };
struct Walk { Translation translation; std::vector<Read> reads; };
// Both page sizes compete for the same physical ways, probing VPN-indexed sets.
class Cache {
    struct Entry { U tag = 0, physical = 0, age = 0; unsigned bits = 0; };
    std::vector<std::vector<Entry>> sets;
    U clock = 0;
public:
    Cache(unsigned entries, unsigned ways): sets(ways ? entries / ways : 0, std::vector<Entry>(ways)) {
        if (!ways || !entries || entries % ways) throw std::runtime_error("invalid cache geometry");
    }
    bool lookup(U address, Translation &out, bool pte = false) {
        for (unsigned bits : (pte ? std::array<unsigned,2>{3,3} : std::array<unsigned,2>{16,12})) {
            U vpn = address >> bits;
            for (auto &e : sets[vpn % sets.size()]) if (e.bits == bits && e.tag == vpn) {
                e.age = ++clock; out = {e.physical + (address & ((U(1) << bits)-1)), bits}; return true;
            }
            if (pte) break;
        }
        return false;
    }
    void insert(U address, Translation t) {
        U vpn = address >> t.bits;
        auto &set = sets[vpn % sets.size()];
        auto victim = std::min_element(set.begin(), set.end(), [](const Entry &a, const Entry &b){return a.age < b.age;});
        for (auto it = set.begin(); it != set.end(); ++it) if (it->bits == t.bits && it->tag == vpn) { victim = it; break; }
        *victim = {vpn, t.physical & ~((U(1) << t.bits)-1), ++clock, t.bits};
    }
    void clear() { for (auto &s : sets) for (auto &e : s) e = {}; }
};
class Model {
    struct Leaf {
        bool large = false;
        U table = 0;
        uint16_t present = 0, zero = 0;
        std::array<U,16> physical{};
        std::array<unsigned,16> permissions{};
    };
    U limit, next = BLOCK, root;
    std::vector<U> free_blocks;
    std::map<U,uint16_t> data;
    std::set<U> partial;
    std::array<std::unordered_map<U,U>,3> nodes;
    std::map<U,Leaf> leaves;
    U current_core=UINT64_MAX;
    U raw_block() {
        if (!free_blocks.empty()) { U b = free_blocks.back(); free_blocks.pop_back(); return b; }
        if (next>limit || limit-next<BLOCK) return UINT64_MAX;
        U b = next; next += BLOCK; return b;
    }
    U block(bool cached=false) {
        auto release=[&](U b){free_blocks.push_back(b);};
        U b;
        if(cached && pcp.enabled())b=pcp.allocate(current_core,[&](){return raw_block();},release);
        else {
            b=raw_block();
            if(b==UINT64_MAX && pcp.enabled()) {pcp.drain(release);b=raw_block();}
        }
        if(b==UINT64_MAX) {++stats.exhaustions;throw std::runtime_error("radix64_optional: physical memory exhausted");}
        return b;
    }
    std::vector<U> *table_journal = nullptr;
    U table() { U b = block(); if(table_journal) table_journal->push_back(b); stats.table_bytes += BLOCK; ++stats.table_allocations; return b; }
    U allocate_data(bool large) {
        U b;
        if (large || partial.empty()) {
            b = block(true); data[b] = 0; stats.data_bytes += BLOCK; ++stats.data_allocations;
            if (!large) partial.insert(b);
        } else b = *partial.begin();
        unsigned i = 0;
        if (large) data[b] = 0xffff;
        else { while (data[b] & (1u << i)) ++i; data[b] |= 1u << i; if (data[b] == 0xffff) partial.erase(b); }
        stats.mapped_bytes += large ? BLOCK : 4096;
        return b + U(i)*4096;
    }
    void release(U pa) {
        U b = pa & ~(BLOCK-1); unsigned i = (pa >> 12) & 15;
        auto it = data.find(b);
        if (it == data.end() || !(it->second & (1u << i))) throw std::runtime_error("radix64_optional: inconsistent physical mapping");
        it->second &= ~(1u << i); stats.mapped_bytes -= 4096;
        if (!it->second) { partial.erase(b); data.erase(it);
            if(pcp.enabled())pcp.free(b,current_core,[&](U p){free_blocks.push_back(p);});else free_blocks.push_back(b);
            stats.data_bytes -= BLOCK; }
        else partial.insert(b);
    }
    void split(Leaf &l) {
        if (!l.large) return;
        l.table = table(); l.large = false; ++stats.splits;
        stats.large_mappings--; stats.small_mappings += 16; stats.pte_bytes += 16*8;
    }
public:
    RevimapFault::PageCache pcp;
    std::vector<U> metadata_bases;
    void enablePageCache(unsigned cores) {pcp.enable(cores,BLOCK);}
    struct Stats {
        U faults = 0, allocations64 = 0, allocations4 = 0, splits = 0, exhaustions = 0;
        U table_bytes = 0, data_bytes = 0, mapped_bytes = 0, pte_bytes = 0, metadata_bytes = 0, helper_code_bytes = 0;
        U zero_bytes = 0, zero_mapped_bytes = 0;
        U large_mappings = 0, small_mappings = 0, data_allocations = 0, table_allocations = 0;
        std::array<U,ReasonCount> fallback{};
    } stats;
    explicit Model(U bytes,unsigned metadata_cores=0): limit(bytes) {
        // Reserve through the same whole-block allocator, before even the root.
        for(unsigned c=0;c<metadata_cores;++c) {metadata_bases.push_back(block());stats.metadata_bytes+=BLOCK;}
        root = table();
    }
    U reserveHelperCode() {
        if (stats.helper_code_bytes) throw std::runtime_error("Duplicate helper code reservation");
        U address=block();stats.helper_code_bytes=BLOCK;return address;
    }
    Walk walk(U va) const {
        Walk w;
        static const unsigned shifts[] = {55,42,29,16};
        U node = root;
        for (unsigned level = 0; level < 4; ++level) {
            U index = (va >> shifts[level]) & (level ? 8191 : 511);
            w.reads.push_back({node + index*8, false});
            if (level < 3) {
                auto it = nodes[level].find(va >> shifts[level]);
                if (it == nodes[level].end()) return w;
                w.reads.back().nonleaf = true; node = it->second;
            }
        }
        auto it = leaves.find(va >> 16);
        if (it == leaves.end()) return w;
        auto &l = it->second;
        unsigned i = (va >> 12) & 15;
        if (!l.large) { w.reads.back().nonleaf = true; w.reads.push_back({l.table + i*8, false}); }
        if (l.present & (1u << i)) w.translation = {l.physical[i] + (va & 4095), l.large ? 16u : 12u};
        return w;
    }
    unsigned plannedBits(U va, Eligibility e) const {
        auto w=walk(va); if(w.translation.bits)return w.translation.bits;
        return e.reason==Eligible && !leaves.count(va>>16)?16:12;
    }
    U reserveZero(unsigned bits) {
        if(bits!=12 && bits!=16)throw std::runtime_error("Invalid optional zero page");
        U pa=block(); stats.zero_bytes+=BLOCK; return pa;
    }
    U reservePrivate(unsigned bits,U core) {
        current_core=core;
        struct Reset {Model*m;~Reset(){m->current_core=UINT64_MAX;}} reset{this};
        U pa=allocate_data(bits==16);
        stats.mapped_bytes-=U(1)<<bits; // reserved, not yet published
        return pa;
    }
    Translation publishPrivate(U va,U pa) {
        auto &l=leaves.at(va>>16); unsigned index=(va>>12)&15;
        if(!(l.zero&(1u<<index)))throw std::runtime_error("COW requires zero backing");
        stats.zero_mapped_bytes-=l.large?BLOCK:4096;
        if(l.large) {for(unsigned i=0;i<16;++i)l.physical[i]=pa+i*4096;l.zero=0;}
        else {l.physical[index]=pa;l.zero&=~(1u<<index);}
        return {pa,l.large?16u:12u};
    }
    Translation privatizeZero(U va,U core) {
        auto bits=walk(va).translation.bits;
        return publishPrivate(va,reservePrivate(bits,core));
    }
    void fault(U va, Eligibility e, std::vector<U> *journal = nullptr, U core=UINT64_MAX, U zero_pa=UINT64_MAX) {
        current_core=core;
        struct Reset { Model *m; ~Reset() {m->table_journal=nullptr;m->current_core=UINT64_MAX;} } reset{this};
        table_journal=journal;
        if (walk(va).translation.bits) throw std::runtime_error("radix64_optional: duplicate fault");
        ++stats.faults;
        static const unsigned shifts[] = {55,42,29};
        for (unsigned i=0; i<3; ++i) if (!nodes[i].count(va >> shifts[i])) {
            nodes[i][va >> shifts[i]] = table(); stats.pte_bytes += 8;
        }
        auto it = leaves.find(va >> 16);
        bool large = e.reason == Eligible && it == leaves.end();
        if (it == leaves.end()) {
            Leaf l; l.large = large; if (!large) l.table = table();
            it = leaves.emplace(va >> 16, l).first; stats.pte_bytes += 8;
        }
        auto &l = it->second;
        if (large) {
            U pa = zero_pa==UINT64_MAX ? allocate_data(true) : zero_pa; l.present = 0xffff;
            if(zero_pa!=UINT64_MAX){l.zero=0xffff;stats.mapped_bytes+=BLOCK;stats.zero_mapped_bytes+=BLOCK;}
            for (unsigned i=0;i<16;++i) { l.physical[i] = pa + i*4096; l.permissions[i] = e.permissions; }
            ++stats.allocations64; ++stats.large_mappings;
        } else {
            ++stats.fallback[e.reason == Eligible ? ExistingSmall : e.reason];
            unsigned i = (va >> 12)&15; l.physical[i] = zero_pa==UINT64_MAX ? allocate_data(false) : zero_pa; l.permissions[i] = e.permissions;
            if(zero_pa!=UINT64_MAX){l.zero|=1u<<i;stats.mapped_bytes+=4096;stats.zero_mapped_bytes+=4096;}
            l.present |= 1u << i; ++stats.allocations4; ++stats.small_mappings; stats.pte_bytes += 8;
        }
    }
    // Iterate allocated leaves rather than every virtual page in a huge hole.
    void change(U start, U end, bool unmap, unsigned permissions, bool release_backing = true) {
        if (end <= start || (start & 4095) || (end & 4095)) throw std::runtime_error("radix64_optional: invalid mapping change");
        auto it = leaves.lower_bound(start >> 16);
        while (it != leaves.end() && it->first <= ((end-1) >> 16)) {
            auto &l = it->second; U base = it->first << 16;
            bool whole = start <= base && end-1 >= (base | (BLOCK-1));
            if (l.large && !whole) split(l);
            bool was_large = l.large;
            for (unsigned i=0; i<16; ++i) if ((l.present & (1u<<i)) && base+i*4096 >= start && base+i*4096 < end) {
                if (unmap) { if(l.zero&(1u<<i))stats.zero_mapped_bytes-=4096; if (release_backing && !(l.zero&(1u<<i))) release(l.physical[i]); else stats.mapped_bytes -= 4096; l.present &= ~(1u<<i); l.zero &= ~(1u<<i); if (!was_large) { --stats.small_mappings; stats.pte_bytes -= 8; } }
                else l.permissions[i] = permissions;
            }
            if (!l.present) {
                if (was_large) --stats.large_mappings;
                else { free_blocks.push_back(l.table); stats.table_bytes -= BLOCK; }
                stats.pte_bytes -= 8; it = leaves.erase(it);
            }
            else ++it;
        }
    }
    // Relocate installed subpages without copying or reallocating data backing.
    void relocate(U from, U old_size, U to, U new_size) {
        if (!old_size || !new_size || ((from|to|old_size|new_size)&4095) ||
            from+old_size<from || to+new_size<to)
            throw std::runtime_error("invalid radix relocation");
        if (from == to) { if(new_size<old_size) change(from+new_size,from+old_size,true,0); return; }
        if (from < to+new_size && to < from+old_size)
            throw std::runtime_error("overlapping radix relocation");
        struct Saved { U offset, pa; unsigned permissions; bool zero; };
        std::vector<Saved> saved;
        U keep=std::min(old_size,new_size);
        for(auto it=leaves.lower_bound(from>>16);it!=leaves.end() && (it->first<<16)<from+keep;++it) {
            auto &l=it->second; U base=it->first<<16;
            for(unsigned i=0;i<16;++i) if((l.present&(1u<<i)) && base+i*4096>=from && base+i*4096<from+keep)
                saved.push_back({base+i*4096-from,l.physical[i],l.permissions[i],bool(l.zero&(1u<<i))});
            if(l.large && base>=from && base+BLOCK<=from+keep) ++stats.splits;
        }
        change(to,to+new_size,true,0);
        if(keep<old_size) change(from+keep,from+old_size,true,0);
        change(from,from+keep,true,0,false);
        for(const auto &item:saved) {
            U va=to+item.offset;
            const unsigned shifts[]={55,42,29};
            for(unsigned i=0;i<3;++i) if(!nodes[i].count(va>>shifts[i])) {nodes[i][va>>shifts[i]]=table();stats.pte_bytes+=8;}
            auto it=leaves.find(va>>16);
            if(it==leaves.end()) {Leaf l;l.table=table();it=leaves.emplace(va>>16,l).first;stats.pte_bytes+=8;}
            auto &l=it->second; unsigned i=(va>>12)&15;
            if(l.present&(1u<<i)) throw std::runtime_error("relocation destination occupied");
            l.present|=1u<<i;if(item.zero){l.zero|=1u<<i;stats.zero_mapped_bytes+=4096;}l.physical[i]=item.pa;l.permissions[i]=item.permissions;
            stats.mapped_bytes+=4096;stats.pte_bytes+=8;++stats.small_mappings;
        }
    }

};

// Owned by the application's OS, never by an individual core. The mutex only
// protects functional state; callers release it before modeled memory accesses.
struct SharedState {
    std::mutex mutex;
    Model model;
    U generation=0;
    std::map<U,U> ready_fs;
    std::vector<std::weak_ptr<std::atomic<U>>> listeners;
    explicit SharedState(U bytes,unsigned metadata_cores=0):model(bytes,metadata_cores) {}
    std::shared_ptr<std::atomic<U>> subscribe() {
        std::lock_guard<std::mutex> guard(mutex);
        auto listener=std::make_shared<std::atomic<U>>(generation);
        listeners.push_back(listener);return listener;
    }
    void invalidate() { // mutex held
        ++generation;ready_fs.clear();
        for(auto it=listeners.begin();it!=listeners.end();) {
            if(auto listener=it->lock()) {listener->store(generation);++it;}
            else it=listeners.erase(it);
        }
    }
};
}
