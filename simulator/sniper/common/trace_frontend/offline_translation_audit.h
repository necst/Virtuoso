#pragma once
#include <mutex>
#include <vector>
#include "revimap_fault_protocol.h"
#include <unordered_map>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

// Optional test oracle: independent of page-table/TLB implementation. All
// threads of our one application must agree on the physical page for a VA.
class OfflineTranslationAudit {
   struct Mapping { uint64_t physical; unsigned core; bool shared; };
   std::mutex mutex;
   std::unordered_map<uint64_t, Mapping> pages;
   uint64_t accesses = 0, shared = 0, expected_checks=0;
   std::unordered_map<uint64_t,uint64_t> expected;
   struct Initialization {
      std::vector<RevimapFault::Region> regions;
      std::vector<std::vector<uint8_t>> seen;
      uint64_t remaining=0;
   };
   std::unordered_map<uint64_t,Initialization> initializing;
   uint64_t initialized_requests=0, initialized_stores=0, initialized_bytes=0, initialized_stores8=0, initialized_stores32=0;
public:
   void beginInitialization(uint64_t id,const std::vector<RevimapFault::Region> &regions) {
      std::lock_guard<std::mutex> guard(mutex);
      if(!id || initializing.count(id)) throw std::runtime_error("Duplicate initialization audit request");
      Initialization init; init.regions=regions;
      for(auto r:regions) { init.seen.emplace_back(r.bytes/8,0);init.remaining+=r.bytes/8; }
      initializing.emplace(id,std::move(init));
   }
   void observeInitialization(uint64_t id,uint64_t address,uint64_t bytes) {
      std::lock_guard<std::mutex> guard(mutex);
      auto it=initializing.find(id);
      if(it==initializing.end() || (bytes!=8 && bytes!=32) || (address&7)) throw std::runtime_error("Invalid initialization store");
      auto &init=it->second;
      for(unsigned i=0;i<init.regions.size();++i) {
         auto r=init.regions[i];
         if(address>=r.physical && address-r.physical<r.bytes) {
            if(bytes>r.bytes-(address-r.physical))throw std::runtime_error("Initialization store crosses journal boundary");
            auto start=(address-r.physical)/8;
            for(unsigned lane=0;lane<bytes/8;++lane)
                if(init.seen[i][start+lane])throw std::runtime_error("Duplicate initialization store");
            for(unsigned lane=0;lane<bytes/8;++lane)init.seen[i][start+lane]=1;
            init.remaining-=bytes/8;++initialized_stores;initialized_bytes+=bytes;
            if(bytes==8)++initialized_stores8;else ++initialized_stores32;
            return;
         }
      }
      throw std::runtime_error("Initialization store outside journal");
   }
   void finishInitialization(uint64_t id) {
      std::lock_guard<std::mutex> guard(mutex);
      auto it=initializing.find(id);
      if(it==initializing.end() || it->second.remaining) throw std::runtime_error("Missing initialization stores");
      initializing.erase(it);++initialized_requests;
   }
   static OfflineTranslationAudit &instance() { static OfflineTranslationAudit state; return state; }
   void expect(uint64_t va,uint64_t pa,uint64_t bytes) {
      std::lock_guard<std::mutex> guard(mutex);
      for(uint64_t off=0;off<bytes;off+=4096) expected[(va+off)>>12]=(pa+off)>>12;
   }
   void observe(unsigned core, uint64_t va, uint64_t pa) {
      std::lock_guard<std::mutex> guard(mutex);
      ++accesses;
      if ((va & 4095) != (pa & 4095))
         throw std::runtime_error("Offline translation audit: page offset was not preserved");
      auto intended=expected.find(va>>12);
      if(intended!=expected.end()) {
         ++expected_checks;
         if(intended->second!=(pa>>12)) {
            fprintf(stderr,"[OFFLINE_BACKING_MISMATCH] core=%u va=%llx expected_ppn=%llx actual_ppn=%llx\n",core,(unsigned long long)va,(unsigned long long)intended->second,(unsigned long long)(pa>>12));
            throw std::runtime_error("Allocator backing and application translation physical addresses differ");
         }
      }
      auto inserted = pages.emplace(va >> 12, Mapping{pa >> 12, core, false});
      auto &mapping = inserted.first->second;
      if (mapping.physical != (pa >> 12)) {
         fprintf(stderr, "[OFFLINE_TRANSLATION_MISMATCH] va=%llx old_ppn=%llx new_ppn=%llx old_core=%u new_core=%u\n",
                 (unsigned long long)va, (unsigned long long)mapping.physical,
                 (unsigned long long)(pa >> 12), mapping.core, core);
         throw std::runtime_error("Offline translation audit: inconsistent physical mapping across threads");
      }
      if (mapping.core != core && !mapping.shared) { mapping.shared = true; ++shared; }
   }
   void invalidate(uint64_t begin,uint64_t end) {
      std::lock_guard<std::mutex> guard(mutex);
      for(auto it=expected.begin();it!=expected.end();) {
         if(it->first>=begin/4096 && it->first<end/4096) it=expected.erase(it);else ++it;
      }
      for(auto it=pages.begin();it!=pages.end();) {
         if(it->first>=begin/4096 && it->first<end/4096) it=pages.erase(it);else ++it;
      }
   }
   void report() {
      std::lock_guard<std::mutex> guard(mutex);
      if(!initializing.empty()) throw std::runtime_error("Incomplete initialization audit");
      printf("[OFFLINE_FAULT_INITIALIZATION] requests=%llu stores=%llu\n",(unsigned long long)initialized_requests,(unsigned long long)initialized_stores);
      printf("[OFFLINE_FAULT_INITIALIZATION_BYTES] bytes=%llu stores8=%llu stores32=%llu\n",(unsigned long long)initialized_bytes,(unsigned long long)initialized_stores8,(unsigned long long)initialized_stores32);
      printf("[OFFLINE_FAULT_PHYSICAL] checks=%llu\n",(unsigned long long)expected_checks);
      printf("[OFFLINE_TRANSLATIONS] accesses=%llu pages=%zu shared_pages=%llu\n",
             (unsigned long long)accesses, pages.size(), (unsigned long long)shared);
   }
};
