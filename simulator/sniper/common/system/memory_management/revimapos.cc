#include "revimap_clearing.h"
#include "revimap_phase_accounting.h"
#include "revimapos.h"
#include "mimicos.h"
#include "offline_translation_audit.h"
#include "thread.h"
#include "thread_manager.h"
#include "rob_performance_model.h"
#include "instruction.h"
#include <unistd.h>

#include "physical_memory_allocator.h"
#include "config.hpp"
#include "allocator_factory.h"
#include "pagetable_factory.h"
#include "handler_factory.h"
#include "dvfs_manager.h"
#include "page_fault_handler_base.h"

// #define DEBUG_REVIMAPOS

RevimapOS::RevimapOS(bool is_guest)
: is_guest(is_guest), m_page_fault_latency(NULL, 0)
{
    String backend = Sim()->getCfg()->hasKey("perf_model/revimap/fault_service") ?
        Sim()->getCfg()->getString("perf_model/revimap/fault_service") : "fixed";
    if(backend!="fixed" && backend!="revimap_detailed") throw std::runtime_error("Unknown ReviMAPOS fault_service");
    m_detailed_faults = backend=="revimap_detailed";
    m_policy_v2=Sim()->getCfg()->hasKey("perf_model/revimap/fault_policy") &&
        Sim()->getCfg()->getString("perf_model/revimap/fault_policy")=="revimap_v2";
    m_baseline=Sim()->getCfg()->getString("perf_model/mmu/type")=="default";
    if(m_baseline && !m_policy_v2) throw std::runtime_error("Baseline fault adapter requires revimap_v2");
    m_backed_metadata=(m_detailed_faults || m_policy_v2) && (!Sim()->getCfg()->hasKey("perf_model/revimap/fault_metadata_backing") ||
        Sim()->getCfg()->getBool("perf_model/revimap/fault_metadata_backing"));
    if(m_detailed_faults || m_policy_v2) {
        if(is_guest || Sim()->getCfg()->getBool("perf_model/revimap/virtualized_environment") ||
           !Sim()->getCfg()->hasKey("traceinput/offline_format") || Sim()->getCfg()->getInt("traceinput/offline_format")!=5 ||
           !Sim()->getCfg()->getBool("general/translation_enabled"))
            throw std::runtime_error("revimap_detailed requires native, translation-enabled offline v5 replay");
        auto mmu=Sim()->getCfg()->getString("perf_model/mmu/type");
        if(mmu!="revimap" && mmu!="radix64_optional" && !m_baseline) throw std::runtime_error("revimap_detailed supports REVIMAP and optional radix only");
        auto binary=Sim()->getCfg()->getString("perf_model/revimap/fault_helper");
        auto stream=Sim()->getCfg()->getString("perf_model/revimap/fault_helper_trace");
        if(access(binary.c_str(),X_OK) || access(stream.c_str(),R_OK))
            throw std::runtime_error("revimap_detailed helper executable/trace missing; run build_revimap_fault_helper.py");
        RevimapFault::PhaseAccounting::instance().registerMetrics([](const std::string &object,const std::string &metric,uint64_t *value) {
            registerStatsMetric(object.c_str(),0,metric.c_str(),value);
        });
        m_fault_stats.resize(Sim()->getConfig()->getApplicationCores());
        for(unsigned i=0;i<m_fault_stats.size();++i) {
#define FSTAT(field) registerStatsMetric("revimap_fault",i,#field,&m_fault_stats[i].field)
            FSTAT(faults); FSTAT(anonymous); FSTAT(fallback_unknown); FSTAT(fallback_file); FSTAT(fallback_shared); FSTAT(fallback_permission);
            FSTAT(zero_reads); FSTAT(zero_writes); FSTAT(unknown_no_vma); FSTAT(unknown_backing); FSTAT(unknown_metadata);
            FSTAT(data_bytes); FSTAT(table_bytes); FSTAT(metadata_bytes); FSTAT(coalesced); FSTAT(read_faults); FSTAT(write_faults); FSTAT(execute_faults);
            FSTAT(faults4k); FSTAT(faults64k); FSTAT(faults2m); FSTAT(prefetch_pending);FSTAT(prefetch_missing);FSTAT(prefetch_admitted);FSTAT(service);FSTAT(scheduler_wait); FSTAT(publication_wait); FSTAT(waiting);
#undef FSTAT
        }
    }
    if (is_guest)
    {
        name = "revimap_guest";
        std::cout << "[RevimapOS] Guest OS is enabled" << std::endl;
    }
    else
    {
        name = "revimap";
        std::cout << "[RevimapOS] Host OS is enabled" << std::endl;
    }

    if (Sim()->getCfg()->getString("perf_model/mmu/type") != "radix64_optional") {
    if(m_baseline) m_memory_allocator=Sim()->getMimicOS()->getMemoryAllocator();
    else {
        m_owned_allocator.reset(AllocatorFactory::createAllocator(name));
        m_memory_allocator=m_owned_allocator.get();
        m_memory_allocator->fragment_memory();
    }

    auto page_fault_handler = HandlerFactory::createHandler("parametric", m_memory_allocator, name, is_guest);
    auto parametric_page_fault_handler = dynamic_cast<ParametricPageFaultHandler*>(page_fault_handler);
    m_page_fault_handler = std::unique_ptr<ParametricPageFaultHandler>(parametric_page_fault_handler);
    }

    m_page_fault_latency = ComponentLatency(Sim()->getDvfsManager()->getGlobalDomain(), Sim()->getCfg()->getInt("perf_model/revimap/page_fault_latency"));

    std::cout << "[RevimapOS] Page fault latency is " << m_page_fault_latency.getLatency().getNS() << " ns" << std::endl;

    auto virtual_memory_bit_size = Sim()->getCfg()->getInt("perf_model/revimap/virtual_memory_bit_size");
    auto physical_page_bit_size = Sim()->getCfg()->getInt("perf_model/revimap/physical_page_bit_size");
    auto remapper_enabled = Sim()->getCfg()->getBool("perf_model/revimap/remap_enabled");
    String mmap_tracking_file_name = Sim()->getCfg()->getString("traceinput/thread_0");
    if (Sim()->getCfg()->hasKey("traceinput/offline_mapping_prefix"))
        mmap_tracking_file_name = Sim()->getCfg()->getString("traceinput/offline_mapping_prefix");
    // remove the .sift suffix
    size_t pos = mmap_tracking_file_name.find(".sift");
    if (pos != std::string::npos)
    {
        mmap_tracking_file_name = mmap_tracking_file_name.substr(0, pos);
    }
    // add the .mmap suffix
    mmap_tracking_file_name += ".mmap";
    std::string mmap_tracking_file_name_std = std::string(mmap_tracking_file_name.c_str());
    m_virtual_memory_remapper = std::make_unique<VirtualMemoryRemapper>(remapper_enabled, virtual_memory_bit_size, physical_page_bit_size, mmap_tracking_file_name_std);

    if (Sim()->getCfg()->getString("perf_model/mmu/type") == "radix64_optional") {
        optional_radix = std::make_shared<OptionalRadix::SharedState>(uint64_t(Sim()->getCfg()->getInt("perf_model/radix64_optional/memory_mib"))*1024*1024, m_backed_metadata?Sim()->getConfig()->getApplicationCores():0);
        m_virtual_memory_remapper->setChangeCallback([this](uint64_t a,uint64_t b,bool unmap,unsigned perms){
            std::lock_guard<std::mutex> guard(optional_radix->mutex);
            optional_radix->model.change(a,b,unmap,perms);optional_radix->invalidate();
        });
        m_virtual_memory_remapper->setMoveCallback([this](uint64_t a,uint64_t n,uint64_t b,uint64_t m){
            std::lock_guard<std::mutex> guard(optional_radix->mutex);
            optional_radix->model.relocate(a,n,b,m);optional_radix->invalidate();
        });
    }

    if(Sim()->getCfg()->hasKey("perf_model/revimap/pcp_enabled") && Sim()->getCfg()->getBool("perf_model/revimap/pcp_enabled")) {
        if(!m_detailed_faults && !m_policy_v2)throw std::runtime_error("PCP requires revimap_detailed");
        auto cores=Sim()->getConfig()->getApplicationCores();
        RevimapFault::PageCache::Stats *stats;
        if(optional_radix) {optional_radix->model.enablePageCache(cores);stats=&optional_radix->model.pcp.stats;}
        else {m_memory_allocator->enablePageCache(cores);stats=m_memory_allocator->pageCacheStats();}
        stats->report([](const char *name,uint64_t *v){registerStatsMetric("revimap_pcp",0,name,v);});
    }

    const bool helper_icache=(m_detailed_faults || m_policy_v2) && Sim()->getConfig()->getEnableICacheModeling();
    if(helper_icache) {
        m_helper_code_bytes=optional_radix?65536:m_memory_allocator->getPhysicalPageSize();
        m_helper_code_unused=m_helper_code_bytes-RevimapClearing::CodeBytes;
        if(optional_radix)m_helper_code_base=optional_radix->model.reserveHelperCode();
        else if(!m_backed_metadata)m_helper_code_base=m_memory_allocator->reserveKernelMetadata(m_helper_code_bytes);
        registerStatsMetric("revimap_helper_code",0,"allocated_bytes",&m_helper_code_bytes);
        registerStatsMetric("revimap_helper_code",0,"unused_bytes",&m_helper_code_unused);
        registerStatsMetric("revimap_helper_code",0,"physical_base",&m_helper_code_base);
    }
    if(m_backed_metadata) {
        auto cores=Sim()->getConfig()->getApplicationCores();
        if(optional_radix)m_metadata_bases=optional_radix->model.metadata_bases;
        else {
            auto first=m_memory_allocator->reserveKernelMetadata(uint64_t(cores)*65536+m_helper_code_bytes);
            if(helper_icache)m_helper_code_base=first+uint64_t(cores)*65536;
            for(unsigned c=0;c<cores;++c)m_metadata_bases.push_back(first+c*65536);
            m_memory_allocator->reportKernelBacking([](const char *name,UInt64 *v){registerStatsMetric("revimap_allocator",0,name,v);});
        }
        m_metadata_initialized.resize(cores,false);
        m_metadata_stats.allocated_bytes=uint64_t(cores)*65536;
        bool pcp=optional_radix?optional_radix->model.pcp.enabled():m_memory_allocator->pageCacheStats()!=nullptr;
        // Layout occupation includes cache-line-sized modeled slots, not sizeof(host objects).
        m_metadata_stats.occupied_bytes=uint64_t(cores)*(512+(pcp?4096:512));
        m_metadata_stats.unused_bytes=m_metadata_stats.allocated_bytes-m_metadata_stats.occupied_bytes;
#define META(f) registerStatsMetric("revimap_metadata",0,#f,&m_metadata_stats.f)
        META(allocated_bytes);META(occupied_bytes);META(unused_bytes);META(initialized_bytes);
#undef META
    }

    if(m_policy_v2) {
        if(!Sim()->getCfg()->hasKey("perf_model/matched_tlb/enabled") || !Sim()->getCfg()->getBool("perf_model/matched_tlb/enabled"))
            throw std::runtime_error("revimap_v2 requires matched TLB invalidation support");
        m_fault_log.open((std::string(Sim()->getConfig()->getOutputDirectory().c_str())+"/fault-diagnostics.csv").c_str());
        m_fault_log << "request,app,original,remapped,page_bits,kind,cause,unknown_reason,physical\n";
        registerStatsMetric("revimap_policy",0,"ignored_partial_operations",&m_ignored_operations);
        registerStatsMetric("revimap_policy",0,"ignored_partial_bytes",&m_ignored_bytes);
        registerStatsMetric("revimap_policy",0,"relaxed_permission_accesses",&m_relaxed_permission_accesses);
        registerStatsMetric("revimap_policy",0,"mapping_fault_waits",&m_mapping_fault_waits);
        registerStatsMetric("revimap_policy",0,"mapping_fault_wait",&m_mapping_fault_wait);
        registerStatsMetric("revimap_policy",0,"zero_backing_bytes",&m_zero_bytes);
        registerStatsMetric("revimap_policy",0,"peak_active_faults",&m_peak_faults);
        registerStatsMetric("revimap_policy",0,"live_mappings",&m_live_pages);
        registerStatsMetric("revimap_policy",0,"zero_mapped_bytes",&m_zero_mapped_bytes);
        registerTraceEndCallback([this](){m_live_pages=m_live.size();m_zero_mapped_bytes=0;
            for(auto &e:m_live)if(e.second.zero)m_zero_mapped_bytes+=uint64_t(1)<<e.second.bits;
            if(!m_pending.empty())throw std::runtime_error("Unfinished fault at trace completion");});
        m_virtual_memory_remapper->setChangeCallback([this](uint64_t a,uint64_t b,bool u,unsigned p){changeMappings(a,b,u,p);});
        m_virtual_memory_remapper->setMoveCallback([this](uint64_t a,uint64_t n,uint64_t b,uint64_t m){moveMappings(a,n,b,m);});
    }
    // Let's register the trace end callback to dump the memory maps
    registerTraceEndCallback([this]() {
        m_virtual_memory_remapper->dump_maps();
    });
}

RevimapOS::~RevimapOS()
{
    // Destructor will automatically clean up unique_ptr resources
}

VirtualMemoryRemapper& RevimapOS::getVirtualMemoryRemapper()
{
    return *m_virtual_memory_remapper;
}

void RevimapOS::createApplication(int app_id)
{
    if(m_baseline) { Sim()->getMimicOS()->createApplication(app_id); return; }
    if (optional_radix && app_id != 0) throw std::runtime_error("optional radix supports one shared application only");
    if (segments.find(app_id) != segments.end())
    {
        std::cout << "[RevimapOS " << name << "] Application " << app_id << " already exists" << std::endl;
        return;
    }

    std::cout << "[RevimapOS " << name << "] Creating application " << app_id << std::endl;

    // Initialize the segment info for the application
    segments[app_id] = std::vector<std::pair<std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo>, ParametricDramDirectoryMSI::PageTable*>>();
}

void RevimapOS::handle_page_fault(IntPtr address, IntPtr core_id, int frames, RevimapFault::Request *request)
{
    // We need to determine the page size based on the address
    uint64_t page_size_bits = m_baseline ? 12 : uint64_t(-1);
    for (const auto& segment : segment_infos)
    {
        if ((segment->segment_mask & address) == address)
        {
            page_size_bits = segment->segment_physical_page_size_bits;
            break;
        }
    }

    m_page_fault_handler->handleRevimapPageFault(address, page_size_bits, core_id, frames, request);
}

void RevimapOS::registerSegment(std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo> segment_info)
{
    if (!segment_info)
    {
        std::cerr << "[RevimapOS] Attempted to register a null segment info." << std::endl;
        return;
    }

    segment_infos.push_back(segment_info);
}

SubsecondTime RevimapOS::getPageFaultLatency()
{
    return m_page_fault_latency.getLatency();
}

ParametricDramDirectoryMSI::PageTable* RevimapOS::allocatePageTable(UInt64 app_id, const String& page_table_name)
{
    std::lock_guard<std::recursive_mutex> guard(ParametricDramDirectoryMSI::PageTable::modelLock());
    if (segments.find(app_id) == segments.end())
    {
        std::cerr << "[RevimapOS] Application " << app_id << " does not exist. Cannot allocate page table." << std::endl;
        return nullptr;
    }

    std::shared_ptr<ParametricDramDirectoryMSI::SegmentInfo> segment_info;

    for (const auto& segment : segment_infos)
    {
        if (segment->segment_name == page_table_name.c_str())
        {
            segment_info = segment;
            break;
        }
    }

    if (!segment_info)
    {
        std::cerr << "[RevimapOS] Segment info for page table " << page_table_name << " not found." << std::endl;
        return nullptr;
    }

    String segment_name = segment_info->segment_name.c_str(); 
    String segment_pagetable_type = Sim()->getCfg()->getString("perf_model/revimap/" + segment_name + "/page_table_type");
    auto *pt = ParametricDramDirectoryMSI::PageTableFactory::createPageTable(segment_pagetable_type, page_table_name, app_id, is_guest);

    if (!pt)
    {
        std::cerr << "[RevimapOS] Failed to create page table " << page_table_name << " for application " << app_id << std::endl;
        return nullptr;
    }

    std::cerr << "[RevimapOS " << name << "] Allocated new page table " << page_table_name << " for application " << app_id << std::endl;

    // Store the page table in the segments map, sorted by mask
    auto iterator = segments[app_id].begin();
    while (iterator != segments[app_id].end() && (iterator->first->segment_mask < segment_info->segment_mask))
    {
        ++iterator;
    }

    segments[app_id].insert(iterator, std::make_pair(segment_info, pt));

    return pt;
}

ParametricDramDirectoryMSI::PageTable* RevimapOS::getPageTable(UInt64 app_id, const String& page_table_name)
{
    std::lock_guard<std::recursive_mutex> guard(ParametricDramDirectoryMSI::PageTable::modelLock());
    std::string page_table_name_str = page_table_name.c_str();

    auto it = segments.find(app_id);
    if (it != segments.end())
    {
        // Iterate over the pairs
        for (const auto& segment : it->second)
        {
            if (segment.first->segment_name == page_table_name_str)
            {
#ifdef DEBUG_REVIMAPOS
                std::cerr << "[RevimapOS " + name + "] Returning existing page table " << page_table_name_str << " for application " << app_id << std::endl;
#endif
                return segment.second;
            }
        }
    }

    std::cerr << "[RevimapOS " << name << "] Page table " << page_table_name_str << " not found for application " << app_id << std::endl;

    return allocatePageTable(app_id, page_table_name);
}

ParametricDramDirectoryMSI::PageTable* RevimapOS::getPageTable(UInt64 app_id, IntPtr address)
{
    if(m_baseline) return Sim()->getMimicOS()->getPageTable(app_id);
    String pt_name = "";

#ifdef DEBUG_REVIMAPOS
    std::cerr << "[RevimapOS " << name << "] Searching for page table for application " << app_id << " and address " << std::hex << address << std::dec << std::endl;
#endif

    for (const auto& segment : segment_infos)
    {
#ifdef DEBUG_REVIMAPOS
        std::cerr << "[RevimapOS " << name << "] Checking segment " << segment->segment_name << " with mask " << std::hex << segment->segment_mask << std::dec << std::endl;
#endif

        if ((segment->segment_mask & address) == address)
        {
            pt_name = segment->segment_name.c_str();
            break;
        }
    }

    if (pt_name == "") {
        std::cerr << "[RevimapOS " << name << "] Page table not found for application " << app_id << " and address " << std::hex << address << std::dec << std::endl;
        abort();
    }

    return getPageTable(app_id, pt_name);
}

PhysicalMemoryAllocator& RevimapOS::getPhysicalMemoryAllocator()
{
    if (!m_memory_allocator)
    {
        std::cerr << "[RevimapOS] Physical memory allocator is not initialized." << std::endl;
        abort();
    }

    return *m_memory_allocator;
}

void RevimapOS::registerTraceEndCallback(std::function<void()> callback)
{
    trace_end_callbacks.push_back(callback);
}

void RevimapOS::executeTraceEndCallbacks()
{
    for (const auto& callback : trace_end_callbacks)
    {
        callback();
    }
    trace_end_callbacks.clear();
}

bool RevimapOS::faultResident(unsigned app, uint64_t address) {
    if(optional_radix) {
        std::lock_guard<std::mutex> guard(optional_radix->mutex);
        return optional_radix->model.walk(address).translation.bits!=0;
    }
    return getPageTable(app,address)->resident(address);
}

void RevimapOS::serviceFault(Thread *thread, uint64_t original, RevimapFault::Access access,
                            const std::function<SubsecondTime(const RevimapFault::Request&)> &execute) {
    if(m_policy_v2) {serviceFaultV2(thread,original,access,execute);return;}
    auto *tm=Sim()->getThreadManager();
    auto app=thread->getAppId(); auto tid=thread->getId();
    auto address=m_virtual_memory_remapper->remap_address(original);
    bool waited_for_mapping=false;
    {
        ScopedLock lock(tm->getLock());
        auto &gate=m_fault_gates[app];
        bool resident=faultResident(app,address);
        waited_for_mapping=!resident || (gate.owner>=0 && address>=gate.base && address-gate.base<gate.bytes);
        if(gate.owner<0 && gate.ready<=thread->getCore()->getPerformanceModel()->getElapsedTime() && resident) return;
    }
    auto *rob=dynamic_cast<RobPerformanceModel*>(thread->getCore()->getPerformanceModel());
    if(!rob) throw std::runtime_error("revimap_detailed requires ROB timing");
    rob->drainForMappingChange(false);
    const auto arrival=rob->getElapsedTime();
    auto ready=arrival;
    rob->synchronize();
    thread->reschedule(ready,rob->getCore());
    ready=std::max(ready,thread->getCore()->getPerformanceModel()->getElapsedTime());
    RevimapFault::Request request;
    bool waited=false;
    for(;;) {
        // A gate wakeup makes a thread runnable, not necessarily scheduled.
        // Complete scheduler admission outside the gate lock, then recheck it.
        thread->reschedule(ready,rob->getCore());
        ScopedLock lock(tm->getLock());
        auto &gate=m_fault_gates[app];
        if(gate.owner>=0) {
            if(std::find(gate.waiters.begin(),gate.waiters.end(),tid)==gate.waiters.end()) gate.waiters.push_back(tid);
            ready=std::max(ready,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,ready));
            waited=true;
            continue;
        }
        ready=std::max(ready,gate.ready);
        request.core=thread->getCore()->getId();
        auto &stats=m_fault_stats.at(request.core);
        stats.waiting+=ready-arrival;
        if(faultResident(app,address)) {
            if(waited && waited_for_mapping) ++stats.coalesced;
            request.id=0;
        } else {
            gate.owner=tid; request.id=++m_next_fault_id;
            request.app=app;request.thread=tid;request.original=original;request.remapped=address;request.access=access;
            auto metadata=m_virtual_memory_remapper->faultMetadata(address,access);
            request.generation=metadata.generation;request.kind=metadata.kind;request.permissions=metadata.permissions;
            auto *cache_stats=optional_radix ? (optional_radix->model.pcp.enabled()?&optional_radix->model.pcp.stats:nullptr) : m_memory_allocator->pageCacheStats();
            request.cached_allocator=cache_stats!=nullptr;
            auto operations=cache_stats?cache_stats->operations:0;
            if(optional_radix) {
                auto eligibility=m_virtual_memory_remapper->eligibility(address);
                std::lock_guard<std::mutex> guard(optional_radix->mutex);
                std::vector<uint64_t> tables;
                optional_radix->model.fault(address,eligibility,&tables,request.core);
                auto walk=optional_radix->model.walk(address);
                request.page_bits=walk.translation.bits;
                auto bytes=uint64_t(1)<<request.page_bits;
                request.clear.push_back({walk.translation.physical & ~(bytes-1),bytes,false});
                for(auto table:tables) request.clear.push_back({table,65536,true});
                for(auto read:walk.reads) request.ptes.push_back(read.address);
            } else {
                auto *pt=getPageTable(app,address);
                handle_page_fault(address,request.core,pt->getMaxLevel(),&request);
                auto walk=pt->faultProbe(address);
                if(std::get<4>(walk)) throw std::runtime_error("revimap_detailed allocation failed");
                for(auto entry:std::get<1>(walk)) if(pt->getMaxLevel()>0 || std::get<3>(entry)) request.ptes.push_back(std::get<2>(entry));
                const auto &backing=request.clear.front();
                if(std::get<2>(walk)*m_memory_allocator->getPhysicalPageSize()!=backing.physical)
                    throw std::runtime_error("revimap_detailed: installed PPN differs from reserved backing");
            }
            request.allocation_operations=cache_stats?cache_stats->operations-operations:0;
            request.validate();
            gate.bytes=uint64_t(1)<<request.page_bits;gate.base=address&~(gate.bytes-1);
            // Large allocations spanning unknown or incompatible metadata use fallback.
            if(request.kind==RevimapFault::Kind::Anonymous) {
                uint64_t bytes=uint64_t(1)<<request.page_bits, base=address&~(bytes-1);
                for(uint64_t off=0;off<bytes;off+=4096) {
                    auto m=m_virtual_memory_remapper->faultMetadata(base+off,access);
                    if(m.kind!=RevimapFault::Kind::Anonymous || m.permissions!=request.permissions) {
                        request.kind=m.kind==RevimapFault::Kind::Anonymous ? RevimapFault::Kind::Unknown : m.kind;
                        break;
                    }
                }
            }
            ++stats.faults;
            if(access==RevimapFault::Access::Read) ++stats.read_faults;
            else if(access==RevimapFault::Access::Write) ++stats.write_faults;
            else ++stats.execute_faults;
            if(request.page_bits==12) ++stats.faults4k;
            else if(request.page_bits==16) ++stats.faults64k;
            else ++stats.faults2m;
        }
        break;
    }
    thread->reschedule(ready,thread->getCore());
    auto *pm=thread->getCore()->getPerformanceModel();
    if(ready>pm->getElapsedTime()) pm->queuePseudoInstruction(new SyncInstruction(ready,SyncInstruction::UNSCHEDULED));
    if(!request.id) return;
    auto start=pm->getElapsedTime();
    auto &stats=m_fault_stats.at(request.core);
    request.backed_metadata=m_backed_metadata;
    if(m_backed_metadata) {
        request.metadata_physical=m_metadata_bases.at(request.core);
        if(request.kind==RevimapFault::Kind::Anonymous && !m_metadata_initialized.at(request.core))
            request.clear.push_back({request.metadata_physical,65536,false,true});
        request.validate();
    }
    switch(request.kind) {
    case RevimapFault::Kind::Anonymous:
        ++stats.anonymous;
        for(auto region:request.clear)
            (region.metadata?stats.metadata_bytes:region.table?stats.table_bytes:stats.data_bytes)+=region.bytes;
        stats.scheduler_wait+=execute(request);
        if(m_backed_metadata && !m_metadata_initialized.at(request.core)) {
            m_metadata_initialized[request.core]=true;m_metadata_stats.initialized_bytes+=65536;
        }
        break;
    case RevimapFault::Kind::File: ++stats.fallback_file; break;
    case RevimapFault::Kind::Shared: ++stats.fallback_shared; break;
    case RevimapFault::Kind::Permission: ++stats.fallback_permission; break;
    default: ++stats.fallback_unknown; break;
    }
    if(request.kind!=RevimapFault::Kind::Anonymous)
        pm->queuePseudoInstruction(new PageFaultRoutineInstruction(getPageFaultLatency()));
    pm=thread->getCore()->getPerformanceModel();
    dynamic_cast<RobPerformanceModel*>(pm)->drainForMappingChange(false);
    auto complete=pm->getElapsedTime(); stats.service+=complete-start;
    RevimapFault::PhaseAccounting::instance().service(request.page_bits,unsigned(request.kind),(complete-start).getFS());
    if(m_virtual_memory_remapper->faultMetadata(address,access).generation!=request.generation)
        throw std::runtime_error("revimap_detailed: mapping changed during service; run invalid");
    if(Sim()->getCfg()->hasKey("traceinput/offline_audit") && Sim()->getCfg()->getBool("traceinput/offline_audit")) {
        auto bytes=uint64_t(1)<<request.page_bits;
        OfflineTranslationAudit::instance().expect(address&~(bytes-1),request.clear.front().physical,bytes);
    }
    {
        ScopedLock lock(tm->getLock()); auto &gate=m_fault_gates[app];
        gate.ready=complete;gate.owner=-1;
        for(auto waiter:gate.waiters) tm->resumeThread(waiter,tid,complete);
        gate.waiters.clear();
    }
}

bool RevimapOS::prefetchMapped(unsigned app, unsigned core, uint64_t original, SubsecondTime now) {
    auto address=m_virtual_memory_remapper->remap_address(original);
    ScopedLock lock(Sim()->getThreadManager()->getLock());
    // Prefetches must not wait for service or create mappings.
    auto &stats=m_fault_stats.at(core);
    if(m_policy_v2) {
        if(faultDependency(app,address,faultPageBits(app,address),core,now)) {++stats.prefetch_pending;return false;}
        auto it=m_live.upper_bound({app,address});
        if(it!=m_live.begin()) {--it;if(it->first.first==app && address-it->first.second<(uint64_t(1)<<it->second.bits) && it->second.ready>now) {++stats.prefetch_pending;return false;}}
        if(!faultResident(app,address)){++stats.prefetch_missing;return false;}
        ++stats.prefetch_admitted;return true;
    }
    auto &gate=m_fault_gates[app];
    if(!RevimapFault::published(gate.owner,gate.ready.getFS(),now.getFS())) { ++stats.prefetch_pending;return false; }
    if(!faultResident(app,address)) { ++stats.prefetch_missing;return false; }
    ++stats.prefetch_admitted;return true;
}

unsigned RevimapOS::faultPageBits(unsigned app,uint64_t address) {
    if(optional_radix) {
        std::lock_guard<std::mutex> lock(optional_radix->mutex);
        return optional_radix->model.plannedBits(address,m_virtual_memory_remapper->eligibility(address));
    }
    auto walk=getPageTable(app,address)->faultProbe(address);
    if(!std::get<4>(walk))return std::get<0>(walk);
    if(m_baseline)return 12;
    for(auto &segment:segment_infos) if((address&segment->segment_mask)==address)
        return segment->segment_physical_page_size_bits;
    throw std::runtime_error("No page size for fault");
}

SubsecondTime RevimapOS::publishedAt(unsigned app,uint64_t address) const {
    auto it=m_live.upper_bound({app,address});
    if(it!=m_live.begin()) {
        --it;
        if(it->first.first==app && address-it->first.second<(uint64_t(1)<<it->second.bits))return it->second.ready;
    }
    return SubsecondTime::Zero();
}

bool RevimapOS::needsFault(unsigned app,uint64_t address,RevimapFault::Access access) {
    auto it=m_live.upper_bound({app,address});
    if(it!=m_live.begin()) {
        --it;
        if(it->first.first==app && address-it->first.second<(uint64_t(1)<<it->second.bits)) {
            // Performance-leaf permissions are intentionally not enforced in the
            // legacy-binary proof of concept. Fine-grained designs remain strict.
            if((optional_radix || m_baseline || it->second.bits==12) && it->second.known && !(it->second.permissions & RevimapFault::permission(access)))
                throw std::runtime_error("Access violates modeled page permissions: address="+std::to_string(address)+" base="+std::to_string(it->first.second)+" bits="+std::to_string(it->second.bits)+" permissions="+std::to_string(it->second.permissions)+" access="+std::to_string(unsigned(access)));
            return it->second.zero && access==RevimapFault::Access::Write;
        }
    }
    return !faultResident(app,address);
}

RevimapOS::Pending *RevimapOS::faultDependency(unsigned app,uint64_t address,unsigned bits,unsigned core,SubsecondTime now) {
    const uint64_t base=address&~((uint64_t(1)<<bits)-1),bytes=uint64_t(1)<<bits;
    // Only active requests are searched; completed mappings have their own ready time.
    for(auto &entry:m_pending) {
        auto &p=entry.second;
        if(p.app==app && base<p.base+p.bytes && p.base<base+bytes)return &p;
    }
    if(faultResident(app,address))return nullptr;
    std::vector<uint64_t> reads;
    if(optional_radix) {
        std::lock_guard<std::mutex> lock(optional_radix->mutex);
        for(auto r:optional_radix->model.walk(address).reads)reads.push_back(r.address);
    } else {auto probe=getPageTable(app,address)->faultProbe(address);for(auto r:std::get<1>(probe))reads.push_back(std::get<2>(r));}
    for(auto &entry:m_pending) {
        auto &p=entry.second;
        if(p.initializes_metadata && p.metadata_core==core)return &p;
        if(p.initializes_zero && p.zero_bits==bits)return &p;
        for(auto table:p.tables)for(auto read:reads)
            if(read>=table.physical && read-table.physical<table.bytes)return &p;
    }
    return nullptr;
}

void RevimapOS::serviceFaultV2(Thread *thread,uint64_t original,RevimapFault::Access access,
    const std::function<SubsecondTime(const RevimapFault::Request&)> &execute) {
    using namespace RevimapFault;
    auto *tm=Sim()->getThreadManager(); unsigned app=thread->getAppId();int tid=thread->getId();
    uint64_t address=m_virtual_memory_remapper->remap_address(original);
    auto *rob=dynamic_cast<RobPerformanceModel*>(thread->getCore()->getPerformanceModel());
    if(!rob)throw std::runtime_error("revimap_v2 requires ROB timing");
    {
        ScopedLock lock(tm->getLock());
        auto bits=faultPageBits(app,address);
        bool ready=true;
        auto it=m_live.upper_bound({app,address});
        bool resident=false;
        if(it!=m_live.begin()) {--it;resident=it->first.first==app && address-it->first.second<(uint64_t(1)<<it->second.bits);if(resident)ready=it->second.ready<=rob->getElapsedTime();}
        if(!optional_radix && !m_baseline && bits>12) {
            // Count once per frontend admission, including the first touch.
            auto meta=resident?Metadata{}:m_virtual_memory_remapper->faultMetadata(address,access);
            auto permissions=resident?it->second.permissions:meta.permissions;
            bool known=resident?it->second.known:meta.unknown==UnknownReason::None;
            if(known && !(permissions & permission(access)))++m_relaxed_permission_accesses;
        }
        if(ready && !faultDependency(app,address,bits,thread->getCore()->getId(),rob->getElapsedTime()) && !needsFault(app,address,access))return;
    }
    rob->drainForMappingChange(false);
    auto arrival=rob->getElapsedTime(),ready=arrival;
    rob->synchronize();
    Request request; Mapping mapping{}; bool waited=false;
    for(;;) {
        thread->reschedule(ready,thread->getCore());
        ready=std::max(ready,thread->getCore()->getPerformanceModel()->getElapsedTime());
        ScopedLock lock(tm->getLock());
        unsigned core=thread->getCore()->getId(),bits=faultPageBits(app,address);
        if(auto *p=faultDependency(app,address,bits,core,ready)) {
            if(std::find(p->waiters.begin(),p->waiters.end(),tid)==p->waiters.end())p->waiters.push_back(tid);
            ready=std::max(ready,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,ready));waited=true;continue;
        }
        auto existing=m_live.upper_bound({app,address});
        if(existing!=m_live.begin()) {
            --existing;
            if(existing->first.first==app && address-existing->first.second<(uint64_t(1)<<existing->second.bits))ready=std::max(ready,existing->second.ready);
        }
        auto &stats=m_fault_stats.at(core);
        if(!needsFault(app,address,access)) {
            stats.waiting+=ready-arrival;if(waited)++stats.coalesced;break;
        }
        request.id=++m_next_fault_id;request.app=app;request.thread=tid;request.core=core;
        request.original=original;request.remapped=address;request.access=access;request.page_bits=bits;
        auto meta=m_virtual_memory_remapper->faultMetadata(address,access);
        request.kind=meta.kind;request.permissions=meta.permissions;request.generation=meta.generation;
        const uint64_t bytes=uint64_t(1)<<bits,base=address&~(bytes-1);
        bool cow=access==Access::Write && faultResident(app,address);
        if(cow) {
            // The modeled large-page policy may intentionally retain permissions
            // across a recorded partial mprotect/munmap. Zero mappings originated
            // in private anonymous memory; use their modeled permissions here.
            if(existing==m_live.end() || !existing->second.zero)throw std::runtime_error("COW without zero mapping");
            meta.kind=Kind::Anonymous;meta.permissions=existing->second.permissions;
            request.kind=meta.kind;request.permissions=meta.permissions;
        }
        request.cause=cow?Cause::ZeroWrite:(meta.kind==Kind::Anonymous && access==Access::Read?Cause::ZeroRead:Cause::Demand);
        std::vector<uint64_t> prior_reads;
        if(optional_radix) {for(auto r:optional_radix->model.walk(address).reads)prior_reads.push_back(r.address);}
        else {auto probe=getPageTable(app,address)->faultProbe(address);for(auto r:std::get<1>(probe))prior_reads.push_back(std::get<2>(r));}
        for(auto read:prior_reads) {
            auto table=m_table_ready.upper_bound(read);
            if(table!=m_table_ready.begin()) {--table;if(read-table->first<table->second.first)ready=std::max(ready,table->second.second);}
        }
        ready=std::max(ready,m_metadata_ready[core]);
        ready=std::max(ready,m_zero_ready[bits]);
        Pending pending;pending.id=request.id;pending.app=app;pending.owner=tid;pending.base=base;pending.bytes=bytes;pending.metadata_core=core;
        auto *cache=optional_radix?(optional_radix->model.pcp.enabled()?&optional_radix->model.pcp.stats:nullptr):m_memory_allocator->pageCacheStats();
        request.cached_allocator=cache;auto before=cache?cache->operations:0;
        if(request.cause==Cause::ZeroRead) {
            auto zero=m_zero_backing.find(bits);
            if(zero==m_zero_backing.end()) {
                uint64_t physical;
                if(optional_radix)physical=optional_radix->model.reserveZero(bits);
                else {
                    auto allocation=m_memory_allocator->allocate(bytes,address,core,false);
                    if(allocation.first==UINT64_MAX)throw std::runtime_error("Zero backing exhausted");
                    physical=allocation.first*m_memory_allocator->getPhysicalPageSize();
                }
                zero=m_zero_backing.emplace(bits,physical).first;m_zero_bytes+=optional_radix?65536:bytes;
            }
            request.physical=zero->second;request.supplied_backing=true;
            if(!m_zero_initialized.count(bits)) {
                pending.initializes_zero=true;pending.zero_bits=bits;
                request.clear.push_back({request.physical,bytes,false});
            }
        }
        if(optional_radix) {
            std::lock_guard<std::mutex> guard(optional_radix->mutex);
            if(cow)request.physical=optional_radix->model.reservePrivate(bits,core);
            else {
                std::vector<uint64_t> tables;
                optional_radix->model.fault(address,m_virtual_memory_remapper->eligibility(address),&tables,core,
                    request.cause==Cause::ZeroRead?request.physical:UINT64_MAX);
                for(auto table:tables)request.clear.push_back({table,65536,true});
                request.physical=optional_radix->model.walk(address).translation.physical&~(bytes-1);
            }
            for(auto r:optional_radix->model.walk(address).reads)request.ptes.push_back(r.address);
            request.supplied_backing=true;
            if(request.cause!=Cause::ZeroRead)request.clear.push_back({request.physical,bytes,false});
        } else {
            auto *table=getPageTable(app,address);
            if(cow) {
                auto allocation=m_memory_allocator->allocate(bytes,address,core,false);
                if(allocation.first==UINT64_MAX)throw std::runtime_error("COW allocation exhausted");
                request.physical=allocation.first*m_memory_allocator->getPhysicalPageSize();request.supplied_backing=true;
                request.clear.push_back({request.physical,bytes,false});
                // Keep the zero PTE visible to already admitted readers until publication.
            } else m_page_fault_handler->handleRevimapPageFault(address,bits,core,table->getMaxLevel(),&request);
            auto probe=table->faultProbe(address);
            for(auto r:std::get<1>(probe))if(table->getMaxLevel()>0 || std::get<3>(r))request.ptes.push_back(std::get<2>(r));
        }
        request.allocation_operations=cache?cache->operations-before:0;
        mapping={request.physical,bits,request.permissions,request.cause==Cause::ZeroRead,SubsecondTime::Zero(),meta.unknown==UnknownReason::None};
        request.backed_metadata=m_backed_metadata;
        if(m_backed_metadata) {
            request.metadata_physical=m_metadata_bases.at(core);
            if(request.kind==Kind::Anonymous && !m_metadata_initialized.at(core)) {
                pending.initializes_metadata=true;
                request.clear.push_back({request.metadata_physical,65536,false,true});
            }
        }
        for(auto region:request.clear)if(region.table)pending.tables.push_back(region);
        // Only leaf and newly installed pointer entries are written.
        std::vector<uint64_t> writes;
        auto fresh=[&](uint64_t a){for(auto r:pending.tables)if(a>=r.physical && a-r.physical<r.bytes)return true;return false;};
        for(unsigned i=0;i<request.ptes.size();++i)
            if((!optional_radix && getPageTable(app,address)->getMaxLevel()==0) || i+1==request.ptes.size() || fresh(request.ptes[i]) || fresh(request.ptes[i+1]))writes.push_back(request.ptes[i]);
        request.ptes.swap(writes);
        request.validate();m_pending.emplace(request.id,std::move(pending));
        ++m_active_faults;m_peak_faults=std::max(m_peak_faults,m_active_faults);
        ++stats.faults;stats.waiting+=ready-arrival;
        if(access==Access::Read)++stats.read_faults;else if(access==Access::Write)++stats.write_faults;else ++stats.execute_faults;
        if(bits==12)++stats.faults4k;else if(bits==16)++stats.faults64k;else ++stats.faults2m;
        if(request.cause==Cause::ZeroRead)++stats.zero_reads;if(cow)++stats.zero_writes;
        if(request.id<=4096)m_fault_log<<request.id<<','<<app<<','<<original<<','<<address<<','<<bits<<','<<unsigned(meta.kind)<<','<<unsigned(request.cause)<<','<<unsigned(meta.unknown)<<','<<request.physical<<'\n';
        if(meta.kind==Kind::Unknown) {
            if(meta.unknown==UnknownReason::NoVma)++stats.unknown_no_vma;
            else if(meta.unknown==UnknownReason::UnclassifiedBacking)++stats.unknown_backing;
            else ++stats.unknown_metadata;
        }
        break;
    }
    auto *pm=thread->getCore()->getPerformanceModel();
    if(ready>pm->getElapsedTime())pm->queuePseudoInstruction(new SyncInstruction(ready,SyncInstruction::UNSCHEDULED));
    if(!request.id)return;
    auto start=pm->getElapsedTime();auto &stats=m_fault_stats.at(request.core);
    switch(request.kind) {
    case Kind::Anonymous:
        ++stats.anonymous;
        for(auto r:request.clear)(r.metadata?stats.metadata_bytes:r.table?stats.table_bytes:stats.data_bytes)+=r.bytes;
        if(m_detailed_faults)stats.scheduler_wait+=execute(request);
        else pm->queuePseudoInstruction(new PageFaultRoutineInstruction(getPageFaultLatency()));
        break;
    case Kind::File:++stats.fallback_file;break;
    case Kind::Shared:++stats.fallback_shared;break;
    case Kind::Permission:++stats.fallback_permission;break;
    default:++stats.fallback_unknown;break;
    }
    if(request.kind!=Kind::Anonymous)pm->queuePseudoInstruction(new PageFaultRoutineInstruction(getPageFaultLatency()));
    pm=thread->getCore()->getPerformanceModel();dynamic_cast<RobPerformanceModel*>(pm)->drainForMappingChange(false);
    auto complete=pm->getElapsedTime();stats.service+=complete-start;
    RevimapFault::PhaseAccounting::instance().service(request.page_bits,unsigned(request.kind),(complete-start).getFS());
    if(m_virtual_memory_remapper->faultMetadata(address,access).generation!=request.generation)
        throw std::runtime_error("Mapping changed during pending fault");
    {
        ScopedLock lock(tm->getLock());
        std::unique_lock<std::shared_mutex> publication(m_translation_publication);
        auto &pending=m_pending.at(request.id);
        for(auto table:pending.tables)m_table_ready[table.physical]={table.bytes,complete};
        if(pending.initializes_zero){m_zero_initialized.insert(request.page_bits);m_zero_ready[request.page_bits]=complete;}
        if(pending.initializes_metadata){m_metadata_initialized.at(request.core)=true;m_metadata_ready[request.core]=complete;m_metadata_stats.initialized_bytes+=65536;}
        if(request.cause==Cause::ZeroWrite) {
            if(optional_radix) {
                std::lock_guard<std::mutex> guard(optional_radix->mutex);
                optional_radix->model.publishPrivate(address,request.physical);
            } else getPageTable(app,address)->updatePageTableFrames(address,request.core,
                request.physical/m_memory_allocator->getPhysicalPageSize(),request.page_bits,{});
        }
        mapping.ready=complete;m_live[{app,pending.base}]=mapping;
        if(request.cause==Cause::ZeroWrite)invalidateTranslations();
        if(Sim()->getCfg()->hasKey("traceinput/offline_audit") && Sim()->getCfg()->getBool("traceinput/offline_audit")) {
            OfflineTranslationAudit::instance().invalidate(pending.base,pending.base+pending.bytes);
            OfflineTranslationAudit::instance().expect(pending.base,mapping.physical,pending.bytes);
        }
        for(int waiter:pending.waiters)tm->resumeThread(waiter,tid,complete);
        m_pending.erase(request.id);--m_active_faults;
    }
}

// Synthetic split-table publication locks. Allocation/zeroing can overlap;
// only PTE writes/fence serialize for the physical table blocks they touch.
SubsecondTime RevimapOS::beginPublication(Thread *thread,const RevimapFault::Request &request) {
    if(!m_policy_v2)return SubsecondTime::Zero();
    auto *tm=Sim()->getThreadManager();auto tid=thread->getId();
    auto start=thread->getCore()->getPerformanceModel()->getElapsedTime(),ready=start;
    const uint64_t mask=optional_radix?~uint64_t(65535):~uint64_t(4095);
    for(;;) {
        thread->reschedule(ready,thread->getCore());
        ready=std::max(ready,thread->getCore()->getPerformanceModel()->getElapsedTime());
        ScopedLock lock(tm->getLock());FaultGate *busy=nullptr;
        for(auto pte:request.ptes) {
            auto &gate=m_publication_gates[pte&mask];
            ready=std::max(ready,gate.ready);
            if(gate.owner>=0 && gate.owner!=tid){busy=&gate;break;}
        }
        if(busy) {
            if(std::find(busy->waiters.begin(),busy->waiters.end(),tid)==busy->waiters.end())busy->waiters.push_back(tid);
            ready=std::max(ready,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,ready));continue;
        }
        for(auto pte:request.ptes)m_publication_gates[pte&mask].owner=tid;
        break;
    }
    auto *pm=thread->getCore()->getPerformanceModel();
    if(ready>pm->getElapsedTime())pm->queuePseudoInstruction(new SyncInstruction(ready,SyncInstruction::UNSCHEDULED));
    m_fault_stats.at(request.core).publication_wait+=ready-start;
    return ready-start;
}
void RevimapOS::endPublication(Thread *thread,const RevimapFault::Request &request) {
    if(!m_policy_v2)return;
    auto *tm=Sim()->getThreadManager();ScopedLock lock(tm->getLock());
    auto ready=thread->getCore()->getPerformanceModel()->getElapsedTime();
    const uint64_t mask=optional_radix?~uint64_t(65535):~uint64_t(4095);
    for(auto pte:request.ptes) {
        auto &gate=m_publication_gates.at(pte&mask);
        if(gate.owner<0)continue; // several PTEs can reside in one table block
        if(gate.owner!=thread->getId())throw std::runtime_error("Publication lock owner mismatch");
        gate.owner=-1;gate.ready=ready;
        for(auto waiter:gate.waiters)tm->resumeThread(waiter,thread->getId(),ready);
        gate.waiters.clear();
    }
}

SubsecondTime RevimapOS::waitForFaultsAtMapping(Thread *thread,SubsecondTime time) {
    if(!m_policy_v2 || m_pending.empty())return time;
    ++m_mapping_fault_waits;
    auto start=time;auto *tm=Sim()->getThreadManager();auto tid=thread->getId();
    // Recorded cuts cover participating threads, not every concurrent helper.
    // Complete outstanding handlers before mutating mapping metadata/generations.
    // Waiting releases the scheduler lock, so owners can finish publication.
    while(!m_pending.empty()) {
        auto &pending=m_pending.begin()->second;
        if(pending.owner==tid)throw std::runtime_error("Mapping event inside its own fault handler");
        if(std::find(pending.waiters.begin(),pending.waiters.end(),tid)==pending.waiters.end())pending.waiters.push_back(tid);
        time=std::max(time,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,time));
    }
    m_mapping_fault_wait+=time-start;
    return time;
}

void RevimapOS::changeMappings(uint64_t start,uint64_t end,bool unmap,unsigned permissions) {
    m_virtual_memory_remapper->modeledLifecycle(start,end,unmap,permissions);
    if(!m_pending.empty())throw std::runtime_error("Mapping event crossed unfinished fault service");
    std::lock_guard<std::recursive_mutex> lock(ParametricDramDirectoryMSI::PageTable::modelLock());
    if(optional_radix) {
        std::lock_guard<std::mutex> guard(optional_radix->mutex);
        optional_radix->model.change(start,end,unmap,permissions);
    }
    if(!optional_radix && !m_baseline) {
        unsigned bits=12;
        for(auto &seg:segment_infos)if((start&seg->segment_mask)==start){bits=seg->segment_physical_page_size_bits;break;}
        if(bits>12) {
            uint64_t bytes=uint64_t(1)<<bits;
            auto first=start&~(bytes-1),last=(end-1)&~(bytes-1);
            if(start!=first){++m_ignored_operations;m_ignored_bytes+=std::min(end,first+bytes)-start;}
            if(end!=last+bytes && (last!=first || start==first)){++m_ignored_operations;m_ignored_bytes+=end-last;}
        }
    }
    bool changed=bool(optional_radix);
    std::vector<std::pair<std::pair<unsigned,uint64_t>,Mapping>> revised;
    for(auto it=m_live.begin();it!=m_live.end();) {
        auto base=it->first.second,bytes=uint64_t(1)<<it->second.bits;
        if(base>=end || start>=base+bytes){++it;continue;}
        auto key=it->first;auto mapping=it->second;
        bool whole=start<=base && end>=base+bytes;
        if(!optional_radix && mapping.bits>12 && !whole) {
            OfflineTranslationAudit::instance().expect(base,mapping.physical,bytes);
            ++it;continue;
        }
        if(optional_radix) {
            std::lock_guard<std::mutex> guard(optional_radix->mutex);
            for(uint64_t a=base;a<base+bytes;) {
                auto w=optional_radix->model.walk(a).translation;
                if(w.bits) {
                    auto copy=mapping;copy.bits=w.bits;copy.physical=w.physical;
                    if(a>=start && a<end){copy.permissions=permissions;copy.known=true;}
                    revised.push_back({{key.first,a},copy});a+=uint64_t(1)<<w.bits;
                }else a+=4096;
            }
            it=m_live.erase(it);continue;
        }
        changed=true;
        if(unmap) {
            getPageTable(key.first,base)->deletePage(base);
            if(!mapping.zero)m_memory_allocator->deallocate(mapping.physical/m_memory_allocator->getPhysicalPageSize(),0);
            it=m_live.erase(it);
            OfflineTranslationAudit::instance().invalidate(base,base+bytes);
        }else {it->second.permissions=permissions;it->second.known=true;++it;}
    }
    for(auto &entry:revised)m_live.insert(entry);
    if(changed)invalidateTranslations();
}

void RevimapOS::moveMappings(uint64_t from,uint64_t old_size,uint64_t to,uint64_t new_size) {
    if(!m_pending.empty())throw std::runtime_error("Remap crossed unfinished fault service");
    if(from==to){if(new_size<old_size)changeMappings(from+new_size,from+old_size,true,0);return;}
    if(optional_radix) {
        const uint64_t keep=std::min(old_size,new_size);
        std::vector<std::pair<std::pair<unsigned,uint64_t>,Mapping>> revised;
        for(auto it=m_live.begin();it!=m_live.end();) {
            uint64_t base=it->first.second,bytes=uint64_t(1)<<it->second.bits;
            if(base>=from+old_size || base+bytes<=from){++it;continue;}
            for(uint64_t off=0;off<bytes;off+=4096) {
                auto a=base+off;auto copy=it->second;copy.bits=12;copy.physical+=off;
                if(a>=from && a<from+old_size) {
                    if(a>=from+keep)continue;
                    a=to+a-from;
                }
                revised.push_back({{it->first.first,a},copy});
            }
            it=m_live.erase(it);
        }
        {
            std::lock_guard<std::mutex> guard(optional_radix->mutex);
            optional_radix->model.relocate(from,old_size,to,new_size);
        }
        OfflineTranslationAudit::instance().invalidate(from,from+old_size);
        OfflineTranslationAudit::instance().invalidate(to,to+new_size);
        for(auto entry:revised) {
            m_live[entry.first]=entry.second;
            OfflineTranslationAudit::instance().expect(entry.first.second,entry.second.physical,4096);
        }
        invalidateTranslations();return;
    }
    m_virtual_memory_remapper->modeledMove(from,old_size,to,new_size);
    const uint64_t keep=std::min(old_size,new_size);
    std::vector<std::pair<std::pair<unsigned,uint64_t>,Mapping>> saved;
    for(auto it=m_live.begin();it!=m_live.end();) {
        auto a=it->first.second,bytes=uint64_t(1)<<it->second.bits;
        if(a>=from && a+bytes<=from+keep) {
            auto target=to+a-from;
            if(!optional_radix && (target&(bytes-1))) {++m_ignored_operations;m_ignored_bytes+=bytes;++it;continue;}
            auto target_bits=faultPageBits(it->first.first,target);
            auto *target_table=getPageTable(it->first.first,target);
            if(it->second.bits<target_bits || (target_table->getMaxLevel()==0 && it->second.bits!=target_bits))
                throw std::runtime_error("mremap would change leaf granularity without preserving backing");
            saved.push_back({{it->first.first,target},it->second});
            if(!optional_radix)getPageTable(it->first.first,a)->deletePage(a);
            it=m_live.erase(it);
        }else ++it;
    }
    if(optional_radix) {
        std::lock_guard<std::mutex> guard(optional_radix->mutex);
        optional_radix->model.relocate(from,old_size,to,new_size);
    } else {
        for(auto &entry:saved) {
            RevimapFault::Request request;request.physical=entry.second.physical;request.supplied_backing=true;
            auto *table=getPageTable(entry.first.first,entry.first.second);
            m_page_fault_handler->allocatePagetableFrames(entry.first.second,0,request.physical/m_memory_allocator->getPhysicalPageSize(),entry.second.bits,table->getMaxLevel(),&request);
        }
        if(keep<old_size)changeMappings(from+keep,from+old_size,true,0);
    }
    for(auto &entry:saved)m_live.insert(entry);
    OfflineTranslationAudit::instance().invalidate(from,from+old_size);
    OfflineTranslationAudit::instance().invalidate(to,to+new_size);
    for(auto &entry:saved)OfflineTranslationAudit::instance().expect(entry.first.second,entry.second.physical,uint64_t(1)<<entry.second.bits);
    invalidateTranslations();
}
