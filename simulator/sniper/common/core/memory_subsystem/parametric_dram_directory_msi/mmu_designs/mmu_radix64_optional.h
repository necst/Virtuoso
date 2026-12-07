#pragma once
#include "mmu_base.h"
#include "optional_radix_model.h"
#include "tlb_subsystem.h"
namespace ParametricDramDirectoryMSI {
class MemoryManagementUnitRadix64Optional : public MemoryManagementUnitBase {
    std::shared_ptr<OptionalRadix::SharedState> shared;
    OptionalRadix::Model &model;
    std::shared_ptr<std::atomic<uint64_t>> epoch;
    uint64_t seen_epoch=0;
    std::unique_ptr<TLBHierarchy> matched_tlb;
    OptionalRadix::Cache dtlb{128,4}, itlb{64,4}, l2{2048,8}, pwc{128,4};
    std::array<SubsecondTime,4> walkers{};
    UInt64 translations=0, coverage64=0, coverage4=0, l1_misses=0, l2_misses=0;
    UInt64 pwc_accesses=0, pwc_misses=0, pte_reads=0, walks=0, invalidations=0, stale_retries=0, concurrent_faults=0;
    SubsecondTime walk_latency=SubsecondTime::Zero(), fault_latency=SubsecondTime::Zero();
    SubsecondTime translation_latency=SubsecondTime::Zero(), walker_wait=SubsecondTime::Zero(), fault_wait=SubsecondTime::Zero();
    SubsecondTime cycle(unsigned n);
    SubsecondTime timeWalk(const OptionalRadix::Walk&,SubsecondTime,IntPtr,Core::lock_signal_t,bool,bool);
public:
    MemoryManagementUnitRadix64Optional(Core*,MemoryManager*,ShmemPerfModel*,String,MemoryManagementUnitBase*);
    void registerMMUStats() override;
    void discoverVMAs() override {}
    PTWResult filterPTWResult(PTWResult p, PageTable*, bool) override {return p;}
    IntPtr performAddressTranslation(IntPtr,IntPtr,bool,Core::lock_signal_t,bool,bool) override;
};
}
