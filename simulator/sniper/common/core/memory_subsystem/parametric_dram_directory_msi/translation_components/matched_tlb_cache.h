#pragma once
// Functional storage shared by the matched-TLB experiment. No simulator dependencies.
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>
namespace ParametricDramDirectoryMSI {
class MatchedTLBCache {
public:
    struct Entry {
        uint64_t vpn = 0, ppn = 0, age = 0;
        unsigned bits = 0;
    };
private:
    std::vector<std::vector<Entry>> sets;
    std::vector<unsigned> sizes;
    uint64_t clock = 0;
public:
    MatchedTLBCache(unsigned entries, unsigned ways, std::vector<unsigned> page_sizes)
      : sets(ways ? entries / ways : 0, std::vector<Entry>(ways)), sizes(page_sizes) {
        if (!ways || !entries || entries % ways || sizes.empty())
            throw std::runtime_error("Invalid matched TLB geometry");
        for (auto bits : sizes) if (bits < 12 || bits > 63)
            throw std::runtime_error("Invalid matched TLB page size");
    }
    bool lookup(uint64_t address, Entry &out) {
        for (unsigned bits : sizes) {
            const uint64_t vpn = address >> bits;
            for (auto &e : sets[vpn % sets.size()]) {
                if (e.bits == bits && e.vpn == vpn) {
                    e.age = ++clock; out = e; return true;
                }
            }
        }
        return false;
    }
    Entry insert(uint64_t address, unsigned bits, uint64_t ppn) {
        if (std::find(sizes.begin(), sizes.end(), bits) == sizes.end())
            throw std::runtime_error("Unsupported matched TLB page size");
        const uint64_t vpn = address >> bits;
        auto &set = sets[vpn % sets.size()];
        auto victim = std::min_element(set.begin(), set.end(),
            [](const Entry &a, const Entry &b) { return a.age < b.age; });
        for (auto it = set.begin(); it != set.end(); ++it) {
            if (it->bits == bits && it->vpn == vpn) {
                *it = {vpn, ppn, ++clock, bits}; return {};
            }
        }
        Entry old = *victim;
        *victim = {vpn, ppn, ++clock, bits};
        return old;
    }
    void clear() { for (auto &s : sets) for (auto &e : s) e = {}; clock = 0; }
};
}
