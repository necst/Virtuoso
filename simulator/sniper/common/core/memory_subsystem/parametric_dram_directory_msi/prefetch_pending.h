#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>

// Caller holds the cache master lock. Times are absolute femtoseconds.
// New predictions must not postpone already queued work or issue in the past.
class PrefetchPending {
    struct Entry { uint64_t address, ready; };
    std::deque<Entry> entries;
    uint64_t next_issue = 0;
public:
    bool enqueue(uint64_t address, uint64_t ready) {
        for (const auto &entry : entries) if (entry.address == address) return false;
        if (entries.size() >= 32) return false;
        entries.push_back({address, ready});
        return true;
    }
    template<class Resident>
    bool take(uint64_t now, uint64_t interval, Resident resident, uint64_t &address) {
        if (now < next_issue) return false;
        for (auto it = entries.begin(); it != entries.end();) {
            if (it->ready > now) { ++it; continue; }
            uint64_t candidate = it->address;
            it = entries.erase(it);
            if (resident(candidate)) continue;
            address = candidate;
            next_issue = now + interval;
            return true;
        }
        return false;
    }
    unsigned size() const { return entries.size(); }
};
