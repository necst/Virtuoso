

#include "tlb_subsystem.h"
#include "revimapos.h"
#include "tlb.h"
#include <boost/algorithm/string.hpp>
#include "config.hpp"
#include "stride_prefetcher.h"
#include "tlb_prefetcher_factory.h"
#include "pagesize_predictor_factory.h"
#include "dvfs_manager.h"
#include <map>
#include <mutex>

using namespace boost::algorithm;
using namespace std;

namespace ParametricDramDirectoryMSI
{

    bool TLBHierarchy::matchedEnabled() {
        auto *cfg = Sim()->getCfg();
        return cfg->hasKey("perf_model/matched_tlb/enabled") && cfg->getBool("perf_model/matched_tlb/enabled");
    }

    std::shared_ptr<TLBHierarchy> TLBHierarchy::sharedMatched(String domain, Core *core,
            MemoryManager *manager, ShmemPerfModel *perf) {
        static std::mutex mutex;
        static std::map<std::pair<MemoryManager*, std::string>, std::weak_ptr<TLBHierarchy>> registry;
        std::lock_guard<std::mutex> guard(mutex);
        auto &weak = registry[{manager, std::string(domain.c_str())}];
        auto hierarchy = weak.lock();
        if (!hierarchy) {
            hierarchy = std::make_shared<TLBHierarchy>(domain, core, manager, perf);
            weak = hierarchy;
        }
        return hierarchy;
    }

    void TLBHierarchy::refillMatched(IntPtr address, IntPtr ppn, int bits, bool instruction,
            int hit_level, SubsecondTime time, bool count, Core::lock_signal_t lock) {
        if (!matched || numLevels != 2) throw std::runtime_error("Invalid matched TLB refill");
        auto &path = instruction ? instruction_path : data_path;
        // Walk: fill both levels. L2 hit: refill L1. No victim reinsertion or
        // forced inclusion; an L2 eviction need not invalidate an L1 entry.
        for (int level = 0; level < 2; ++level)
            if (hit_level < 0 || level < hit_level)
                path[level][0]->allocate(address, time, count, lock, bits, ppn);
    }

    void TLBHierarchy::checkEpoch() {
        auto *os=Sim()->getRevimapOS();
        if(os && os->revisedPolicy() && epoch!=os->translationEpoch()) {clearMatched();epoch=os->translationEpoch();}
    }
    void TLBHierarchy::clearMatched() {
        for (auto &level : tlbLevels) for (auto *tlb : level) tlb->clearMatched();
    }

	TLBHierarchy::TLBHierarchy(String mmu_name, Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, bool walk_only)
        : page_size_predictor(nullptr), numLevels(0), page_sizes(0), numTLBsPerLevel(0), prefetch_enabled(false)
    {
        matched = matchedEnabled();
        if (walk_only) return;
        if (matched) {
            const String old_levels = "perf_model/" + mmu_name + "/tlb_subsystem/number_of_levels";
            if (Sim()->getCfg()->hasKey(old_levels) && Sim()->getCfg()->getInt(old_levels) == 0)
                throw std::runtime_error("Matched TLB profile is incompatible with a no-TLB ablation");
            numLevels = 2; page_sizes = 6;
            tlbLevels.resize(2); data_path.resize(2); instruction_path.resize(2);
            int sizes[] = {12,14,16,21,24,25};
            auto add = [&](unsigned level, unsigned index, String type, unsigned entries, unsigned ways, unsigned cycles) {
                String stat = mmu_name + "_TLB_L" + String(std::to_string(level + 1).c_str()) + "_" + String(std::to_string(index).c_str());
                TLB *tlb = new TLB(stat, "perf_model/matched_tlb", core->getId(),
                    ComponentLatency(core->getDvfsDomain(), cycles), entries, ways,
                    sizes, 6, type, true, 64, false, nullptr, 0, 1000, true);
                tlbLevels[level].push_back(tlb);
                if (type != "Instruction") data_path[level].push_back(tlb);
                if (type != "Data") instruction_path[level].push_back(tlb);
            };
            add(0, 1, "Data", 128, 4, 1);
            add(0, 2, "Instruction", 64, 4, 1);
            add(1, 1, "Unified", 2048, 8, 12);
            return;
        }
		
            std::cout << "[MMU] Instantiating TLB Hierarchy" << std::endl;
            numLevels = Sim()->getCfg()->getInt("perf_model/"+mmu_name+"/tlb_subsystem/number_of_levels");
            
            prefetch_enabled = Sim()->getCfg()->getBool("perf_model/"+mmu_name+"/tlb_subsystem/prefetch_enabled");
            int add_extra_level = 0;

            if (prefetch_enabled)
                add_extra_level = 1;

        
            tlbLevels.resize(numLevels + add_extra_level);
            data_path.resize(numLevels + add_extra_level);
            instruction_path.resize(numLevels + add_extra_level);
            tlb_latencies.resize(numLevels + add_extra_level);

        for (int level = 1; level <= numLevels; ++level)
        {
            std::string level_str = std::to_string(level);
            String levelString = String(level_str.begin(), level_str.end());

            int numTLBs = (Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/number_of_tlbs"));

            tlbLevels[level - 1].reserve(numTLBs);
            data_path[level - 1].reserve(numTLBs);
            instruction_path[level - 1].reserve(numTLBs);
            tlb_latencies[level - 1].reserve(numTLBs);

            for (int tlbIndex = 1; tlbIndex <= numTLBs; ++tlbIndex)
            {

                std::string tlbIndex_str = std::to_string(tlbIndex);

                String tlbIndexString = String(tlbIndex_str.begin(), tlbIndex_str.end());
                String tlbconfigstring = "perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString;
                String type = Sim()->getCfg()->getString("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/type");
                int size = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/size");
                int assoc = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/assoc");
                page_sizes = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/page_size");
                int *page_size_list = (int *)malloc(sizeof(int) * (page_sizes));
                bool allocate_on_miss = Sim()->getCfg()->getBool("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/allocate_on_miss");
                int va_space_bit_length = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/va_space_bit_length");

                ComponentLatency latency = ComponentLatency(core ? core->getDvfsDomain() : Sim()->getDvfsManager()->getGlobalDomain(DvfsManager::DvfsGlobalDomain::DOMAIN_GLOBAL_DEFAULT), Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/access_latency"));

                for (int i = 0; i < page_sizes; i++)
                    page_size_list[i] = Sim()->getCfg()->getIntArray("perf_model/" + mmu_name + "/tlb_level_" + levelString + "/tlb" + tlbIndexString + "/page_size_list", i);

                std::string tlbName = "TLB_L" + std::to_string(level) + "_" + std::to_string(tlbIndex);
                String tlbname = String(tlbName.begin(), tlbName.end());
                String full_name = mmu_name + "_" + tlbname;

                TLB *tlb = new TLB(full_name, tlbconfigstring, core ? core->getId() : 0, latency, size, assoc, page_size_list, page_sizes, type, allocate_on_miss, va_space_bit_length);

                tlbLevels[level - 1].push_back(tlb);

                if (type == "Data")
                    data_path[level - 1].push_back(tlb);
                else if (type == "Instruction")
                    instruction_path[level - 1].push_back(tlb);
                else
                {
                    data_path[level - 1].push_back(tlb);
                    instruction_path[level - 1].push_back(tlb);
                }
            }
        
            if (prefetch_enabled)
            {
                std::cout << "Prefetch Enabled" << std::endl;
                int numpqs = (Sim()->getCfg()->getInt("perf_model/tlb_prefetch/number_of_pqs"));
                tlbLevels[numLevels].reserve(numpqs);
                data_path[numLevels].reserve(numpqs);
                instruction_path[numLevels].reserve(numpqs);
                tlb_latencies[numLevels].reserve(numpqs);
                for (int pqIndex = 1; pqIndex <= numpqs; pqIndex++)
                {
                    std::string pqIndex_str = std::to_string(pqIndex);
                    String pqIndexString = String(pqIndex_str.begin(), pqIndex_str.end());
                    String pqconfigstring = "perf_model/" + mmu_name + "/tlb_prefetch/pq" + pqIndexString;
                    String type = Sim()->getCfg()->getString("perf_model/tlb_prefetch/pq" + pqIndexString + "/type");
                    int va_space_bit_length = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/va_space_bit_length");

                    int *page_size_list = (int *)malloc(sizeof(int) * 2);
                    for (int i = 0; i < 2; i++)
                    {
                        page_size_list[i] = Sim()->getCfg()->getIntArray("perf_model/tlb_prefetch/pq" + pqIndexString + "/page_size_list", i);
                    }

                    int size = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_prefetch/pq" + pqIndexString + "/size");
                    std::string pqName = "PQ_" + std::to_string(pqIndex);
                    String pqname = String(pqName.begin(), pqName.end());
                    int number_of_prefetchers = Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_prefetch/pq" + pqIndexString + "/number_of_prefetchers");
                    TLBPrefetcherBase **prefetchers = (TLBPrefetcherBase **)malloc(sizeof(TLBPrefetcherBase *) * number_of_prefetchers);
                    std::cout << "TLB Prefetchers: " << number_of_prefetchers << std::endl;

                    for (int i = 0; i < number_of_prefetchers; i++)
                    {
                        String name = Sim()->getCfg()->getStringArray("perf_model/" + mmu_name + "/tlb_prefetch/pq" + pqIndexString + "/prefetcher_list", i);
                        prefetchers[i] = TLBprefetcherFactory::createTLBPrefetcher(name, pqIndexString, core, memory_manager, shmem_perf_model);
                    }

                    ComponentLatency latency = ComponentLatency(core->getDvfsDomain(), Sim()->getCfg()->getInt("perf_model/" + mmu_name + "/tlb_prefetch/pq" + pqIndexString + "/access_latency"));

                    TLB *pq = new TLB(pqname, pqconfigstring, core->getId(), latency, size, 1, page_size_list, 2, type, false, va_space_bit_length, true, prefetchers, number_of_prefetchers);

                    tlbLevels[numLevels].push_back(pq);
                    if (type == "Data")
                        data_path[numLevels].push_back(pq);
                    else if (type == "Instruction")
                        instruction_path[numLevels].push_back(pq);
                    else
                    {
                        data_path[numLevels].push_back(pq);
                        instruction_path[numLevels].push_back(pq);
                    }
                }
                numLevels++;
            }
        }

    }

    int TLBHierarchy::predictPagesize(IntPtr eip)
    {
        if (page_size_predictor == NULL)
        {
            if (page_sizes == 0)
            {
                return 0;
            }
            return 12;
        }
        return page_size_predictor->predictPageSize(eip);
    }

    void TLBHierarchy::predictionResult(IntPtr eip, bool success)
    {
        if (page_size_predictor == NULL)
        {
            return;
        }
        return page_size_predictor->predictionResult(eip, success);
    }
    TLBHierarchy::~TLBHierarchy()
    {
    }

}
