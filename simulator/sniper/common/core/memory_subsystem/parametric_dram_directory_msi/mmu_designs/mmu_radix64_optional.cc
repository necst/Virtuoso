#include "mmu_radix64_optional.h"
#include "revimapos.h"
#include "config.hpp"
#include "instruction.h"
#include "performance_model.h"
namespace ParametricDramDirectoryMSI {
MemoryManagementUnitRadix64Optional::MemoryManagementUnitRadix64Optional(Core*c,MemoryManager*m,ShmemPerfModel*s,String n,MemoryManagementUnitBase*nested)
: MemoryManagementUnitBase(c,m,s,n,nested), shared(Sim()->getRevimapOS()->getOptionalRadix()), model(shared->model), epoch(shared->subscribe()) {
    if (nested) throw std::runtime_error("radix64_optional does not support virtualization");
    const std::pair<const char*,int> geometry[] = {
        {"block_bytes",65536},{"data_l1_entries",128},{"data_l1_ways",4},
        {"instruction_l1_entries",64},{"instruction_l1_ways",4},
        {"unified_l2_entries",2048},{"unified_l2_ways",8},
        {"l1_cycles",1},{"l2_cycles",12},{"pwc_entries",128},{"pwc_ways",4},{"walker_slots",4}
    };
    for (const auto &setting : geometry)
        if (Sim()->getCfg()->getInt(String("perf_model/radix64_optional/")+setting.first) != setting.second)
            throw std::runtime_error("radix64_optional: configuration differs from implemented geometry");
    const int bits[] = {9,13,13,13,4};
    for (int i=0;i<5;++i) if (Sim()->getCfg()->getIntArray("perf_model/radix64_optional/index_bits",i)!=bits[i])
        throw std::runtime_error("radix64_optional: incorrect radix index widths");
    if (TLBHierarchy::matchedEnabled()) matched_tlb.reset(new TLBHierarchy(n,c,m,s));
    for (auto &w : walkers) w=SubsecondTime::Zero();
    registerMMUStats();
}
SubsecondTime MemoryManagementUnitRadix64Optional::cycle(unsigned n) { return ComponentLatency(core->getDvfsDomain(),n).getLatency(); }
void MemoryManagementUnitRadix64Optional::registerMMUStats() {
#define STAT(x) registerStatsMetric("radix64_optional",core->getId(),#x,&x)
    STAT(translations); STAT(coverage64); STAT(coverage4); STAT(l1_misses); STAT(l2_misses);
    STAT(pwc_accesses); STAT(pwc_misses); STAT(pte_reads); STAT(walks); STAT(invalidations);
    STAT(stale_retries); STAT(concurrent_faults); STAT(fault_wait);
    STAT(walk_latency); STAT(fault_latency); STAT(translation_latency); STAT(walker_wait);
#undef STAT
    if (core->getId() == 0) {
#define STAT(x) registerStatsMetric("radix64_optional_shared",0,#x,&model.stats.x)
    STAT(faults); STAT(allocations64); STAT(allocations4); STAT(splits); STAT(exhaustions);
    STAT(zero_bytes); STAT(zero_mapped_bytes); STAT(table_bytes); STAT(metadata_bytes); STAT(helper_code_bytes); STAT(data_bytes); STAT(mapped_bytes); STAT(pte_bytes);
    STAT(large_mappings); STAT(small_mappings); STAT(data_allocations); STAT(table_allocations);
#undef STAT
    const char* reasons[]={"eligible","unknown","not_private_anonymous","alignment","hole","permissions","existing_small"};
    for(unsigned i=1;i<OptionalRadix::ReasonCount;++i) registerStatsMetric("radix64_optional_shared",0,String("fallback_")+reasons[i],&model.stats.fallback[i]);
    }
}
SubsecondTime MemoryManagementUnitRadix64Optional::timeWalk(const OptionalRadix::Walk&w,SubsecondTime now,IntPtr eip,Core::lock_signal_t lock,bool modeled,bool count) {
    SubsecondTime start=now;
    for(const auto&r:w.reads) {
        if(r.nonleaf) {
            OptionalRadix::Translation dummy;
            if(count) ++pwc_accesses;
            bool hit=pwc.lookup(r.address,dummy,true);
            now+=cycle(1);
            if(hit) continue;
            if(count) ++pwc_misses;
        }
        if(count) ++pte_reads;
        translationPacket packet(r.address,eip,false,lock,modeled,count,CacheBlockInfo::block_type_t::PAGE_TABLE);
        now+=accessCache(packet,now);
        if(r.nonleaf) pwc.insert(r.address,{r.address,3});
    }
    return now-start;
}
IntPtr MemoryManagementUnitRadix64Optional::performAddressTranslation(IntPtr eip,IntPtr address,bool instruction,Core::lock_signal_t lock,bool modeled,bool count) {
    dram_accesses_during_last_walk=0;
    SubsecondTime start=shmem_perf_model->getElapsedTime(ShmemPerfModel::_USER_THREAD), now=start+cycle(1);
    OptionalRadix::Translation t;
    auto &l1=instruction?itlb:dtlb;
    auto lookup = [&](unsigned level) {
        if (!matched_tlb) return level == 0 ? l1.lookup(address,t) : l2.lookup(address,t);
        auto path = instruction ? matched_tlb->getInstructionPath() : matched_tlb->getDataPath();
        auto *entry = path[level][0]->lookup(address,now,count,lock,eip,modeled,count,nullptr);
        if (!entry) return false;
        t.bits = entry->getPageSize();
        t.physical = (entry->getPPN() << 12) + (address & ((uint64_t(1)<<t.bits)-1));
        return true;
    };
    auto refill = [&](int hit_level) {
        if (matched_tlb) matched_tlb->refillMatched(address,
            (t.physical & ~((uint64_t(1)<<t.bits)-1)) >> 12,t.bits,instruction,hit_level,now,count,lock);
        else { if (hit_level < 0) l2.insert(address,t); l1.insert(address,t); }
    };
    if(count) ++translations;
    for (;;) {
        uint64_t generation=epoch->load();
        if(generation!=seen_epoch) {dtlb.clear();itlb.clear();l2.clear();if(matched_tlb) matched_tlb->clearMatched();pwc.clear();seen_epoch=generation;++invalidations;}
        if(lookup(0)) break;
        if(count) ++l1_misses;
        now+=cycle(12);
        if(lookup(1)) {refill(1);break;}
        if(count) {++l2_misses;++walks;}
        auto slot=std::min_element(walkers.begin(),walkers.end());
        if(*slot>now) {if(count) walker_wait+=*slot-now;now=*slot;}
        OptionalRadix::Walk w;
        {
            std::lock_guard<std::mutex> guard(shared->mutex);
            if(shared->generation!=generation) {++stale_retries;continue;}
            w=model.walk(address);
        }
        auto duration=timeWalk(w,now,eip,lock,modeled,count);now+=duration;
        if(count) walk_latency+=duration;
        if(!w.translation.bits) {
            auto eligibility=Sim()->getRevimapOS()->getVirtualMemoryRemapper().eligibility(address);
            bool installed=false;
            auto fault=Sim()->getRevimapOS()->getPageFaultLatency();
            {
                std::lock_guard<std::mutex> guard(shared->mutex);
                if(shared->generation!=generation) {++stale_retries;continue;}
                w=model.walk(address);
                if(!w.translation.bits) {
                    model.fault(address,eligibility);installed=true;w=model.walk(address);
                    uint64_t base=address & ~((uint64_t(1)<<w.translation.bits)-1);
                    for(uint64_t off=0;off<(uint64_t(1)<<w.translation.bits);off+=4096)
                        shared->ready_fs[(base+off)>>12]=(now+fault).getFS();
                } else if(count) ++concurrent_faults;
            }
            if(installed) {
                now+=fault;if(count) fault_latency+=fault;
                if(modeled) core->getPerformanceModel()->queuePseudoInstruction(new PageFaultRoutineInstruction(fault));
            }
            duration=timeWalk(w,now,eip,lock,modeled,count);now+=duration;
            if(count) walk_latency+=duration;
        }
        {
            std::lock_guard<std::mutex> guard(shared->mutex);
            if(shared->generation!=generation) {++stale_retries;continue;}
            auto ready=shared->ready_fs.find(address>>12);
            if(ready!=shared->ready_fs.end() && ready->second>now.getFS()) {
                auto wait=SubsecondTime::FS(ready->second)-now;now+=wait;if(count) fault_wait+=wait;
            }
            t=w.translation;
            if(!t.bits) throw std::runtime_error("radix fault failed");
            *slot=now;refill(-1);
        }
        break;
    }
    if(count) { (t.bits==16?coverage64:coverage4)++; translation_latency+=now-start; }
    shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD,now);
    return t.physical;
}
}
