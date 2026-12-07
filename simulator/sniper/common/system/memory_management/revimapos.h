#pragma once

#include "buddy_allocator.h"
#include "physical_memory_allocator.h"
#include "pagetable.h"
#include "parametric_page_fault_handler.h"
#include "virtual_memory_remapper.h"
#include "mmu_revimap.h"
#include <memory>
#include <functional>
#include <shared_mutex>

class Thread;
class RevimapOS
{
private:
    bool is_guest;
    bool m_detailed_faults = false;
    bool m_policy_v2 = false, m_baseline = false;
    std::unique_ptr<PhysicalMemoryAllocator> m_owned_allocator;
    std::atomic<uint64_t> m_translation_epoch{0};
    std::shared_mutex m_translation_publication;
    bool m_backed_metadata=false;
    UInt64 m_helper_code_base=0, m_helper_code_bytes=0, m_helper_code_unused=0;
    std::vector<uint64_t> m_metadata_bases;
    std::vector<bool> m_metadata_initialized;
    struct MetadataStats { UInt64 allocated_bytes=0,occupied_bytes=0,unused_bytes=0,initialized_bytes=0; } m_metadata_stats;
    struct FaultGate { uint64_t base=0, bytes=0; int owner=-1; std::vector<int> waiters; SubsecondTime ready=SubsecondTime::Zero(); };
    std::map<uint64_t,FaultGate> m_publication_gates;
    std::map<unsigned,FaultGate> m_fault_gates; // protected by ThreadManager lock
    UInt64 m_next_fault_id=0;
    struct Mapping { uint64_t physical; unsigned bits, permissions; bool zero; SubsecondTime ready=SubsecondTime::Zero(); bool known=false; };
    std::map<std::pair<unsigned,uint64_t>,Mapping> m_live;
    struct Pending {
        uint64_t id=0, base=0, bytes=0; unsigned app=0, metadata_core=0;
        int owner=-1; bool initializes_metadata=false, initializes_zero=false;
        unsigned zero_bits=0;
        std::vector<RevimapFault::Region> tables;
        std::vector<int> waiters;
        SubsecondTime ready=SubsecondTime::Zero();
    };
    std::map<uint64_t,Pending> m_pending;
    std::map<unsigned,uint64_t> m_zero_backing;
    std::set<unsigned> m_zero_initialized;
    std::map<unsigned,SubsecondTime> m_zero_ready, m_metadata_ready;
    uint64_t m_live_pages=0,m_zero_mapped_bytes=0;
    std::map<uint64_t,std::pair<uint64_t,SubsecondTime>> m_table_ready;
    uint64_t m_ignored_operations=0,m_ignored_bytes=0,m_zero_bytes=0,m_active_faults=0,m_peak_faults=0,m_relaxed_permission_accesses=0,m_mapping_fault_waits=0;
    SubsecondTime m_mapping_fault_wait=SubsecondTime::Zero();
    std::ofstream m_fault_log;
    unsigned faultPageBits(unsigned app,uint64_t address);
    bool needsFault(unsigned app,uint64_t address,RevimapFault::Access access);
    Pending *faultDependency(unsigned app,uint64_t address,unsigned bits,unsigned core,SubsecondTime now);
    void serviceFaultV2(Thread*,uint64_t,RevimapFault::Access,const std::function<SubsecondTime(const RevimapFault::Request&)> &);
    void changeMappings(uint64_t,uint64_t,bool,unsigned);
    void moveMappings(uint64_t,uint64_t,uint64_t,uint64_t);
    struct FaultStats {
        UInt64 faults=0, anonymous=0, fallback_unknown=0, fallback_file=0, fallback_shared=0, fallback_permission=0;
        UInt64 zero_reads=0,zero_writes=0,unknown_no_vma=0,unknown_backing=0,unknown_metadata=0;
        UInt64 data_bytes=0, table_bytes=0, metadata_bytes=0, coalesced=0, read_faults=0, write_faults=0, execute_faults=0;
        UInt64 faults4k=0, faults64k=0, faults2m=0;
        UInt64 prefetch_pending=0, prefetch_missing=0, prefetch_admitted=0;
        SubsecondTime service=SubsecondTime::Zero(), waiting=SubsecondTime::Zero(), scheduler_wait=SubsecondTime::Zero(), publication_wait=SubsecondTime::Zero();
    };
    std::vector<FaultStats> m_fault_stats;
    bool faultResident(unsigned app, uint64_t address);

    std::shared_ptr<OptionalRadix::SharedState> optional_radix;

    ComponentLatency m_page_fault_latency;

    PhysicalMemoryAllocator *m_memory_allocator=nullptr; // This is the physical memory allocator
    std::unique_ptr<VirtualMemoryRemapper> m_virtual_memory_remapper;
    std::unique_ptr<ParametricPageFaultHandler> m_page_fault_handler;

    std::vector<std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo>> segment_infos;
    std::unordered_map<UInt64, std::vector<std::pair<std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo>, ParametricDramDirectoryMSI::PageTable*>>> segments;

    ParametricDramDirectoryMSI::PageTable* allocatePageTable(UInt64 app_id, const String& page_table_name);

    std::vector<std::function<void()>> trace_end_callbacks;

    String name;

public:
    // Caller holds ThreadManager lock; stallThread releases it while waiting.
    SubsecondTime waitForFaultsAtMapping(Thread*,SubsecondTime);
    std::shared_ptr<OptionalRadix::SharedState> getOptionalRadix() { return optional_radix; }
    RevimapOS(bool is_guest);
    ~RevimapOS();

    bool prefetchMapped(unsigned app, unsigned core, uint64_t original, SubsecondTime now);
    bool detailedFaults() const { return m_detailed_faults || m_policy_v2; }
    bool instructionFaultTiming() const { return m_detailed_faults; }
    bool revisedPolicy() const { return m_policy_v2; }
    bool baselineAdapter() const { return m_baseline; }
    uint64_t translationEpoch() const {return m_translation_epoch.load();}
    void invalidateTranslations() { ++m_translation_epoch; if(optional_radix){std::lock_guard<std::mutex> guard(optional_radix->mutex);optional_radix->invalidate();} }
    UInt64 helperCodeBase() const {
        if(!m_helper_code_bytes) throw std::runtime_error("Helper code backing was not reserved");
        return m_helper_code_base;
    }
    std::shared_mutex &translationPublicationMutex(){return m_translation_publication;}
    SubsecondTime publishedAt(unsigned app,uint64_t address) const;
    void serviceFault(Thread *thread, uint64_t original, RevimapFault::Access access,
                      const std::function<SubsecondTime(const RevimapFault::Request&)> &execute);
    SubsecondTime beginPublication(Thread*,const RevimapFault::Request&);
    void endPublication(Thread*,const RevimapFault::Request&);
    void handle_page_fault(IntPtr address, IntPtr core_id, int frames, RevimapFault::Request *request=nullptr);
    void createApplication(int app_id);
    void registerSegment(std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo> segment_info);

    PhysicalMemoryAllocator& getPhysicalMemoryAllocator();
    VirtualMemoryRemapper& getVirtualMemoryRemapper();
    ParametricPageFaultHandler& getPageFaultHandler();

    SubsecondTime getPageFaultLatency();

    void insertSegment(UInt64 app_id, std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo> segment);

    ParametricDramDirectoryMSI::PageTable* getPageTable(UInt64 app_id, const String& page_table_name);
    ParametricDramDirectoryMSI::PageTable* getPageTable(UInt64 app_id, IntPtr address);

    int getPageTableCount();

    String getName() const
    {
        return name;
    }

    void registerTraceEndCallback(std::function<void()>);
    void executeTraceEndCallbacks();

    static SInt64 __hook_roi_end(UInt64 user, UInt64 arg)
    {
        // Cast user to RevimapOS pointer
        RevimapOS* os = reinterpret_cast<RevimapOS*>(user);
        if (os)
        {
            os->executeTraceEndCallbacks();
        }
        return 0;
    }
};
