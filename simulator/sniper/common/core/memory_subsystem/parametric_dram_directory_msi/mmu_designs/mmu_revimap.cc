#include "mmu_revimap.h"

#include "mmu.h"
#include "core.h"
#include "pagetable_factory.h"
#include "pagetable_radix.h"
#include "revimapos.h"

#include "revimap_submmu_factory.h"

// #define DEBUG_MMU_REVIMAP

namespace ParametricDramDirectoryMSI
{

    MemoryManagementUnitRevimap::MemoryManagementUnitRevimap(Core *_core, MemoryManager *_memory_manager, ShmemPerfModel *_shmem_perf_model, String _name, MemoryManagementUnitBase *_nested_mmu)
    : MemoryManagementUnitBase(_core, _memory_manager, _shmem_perf_model, _name, _nested_mmu)
    {
        log_file_name = "mmu_revimap.log." + std::to_string(core->getId());
        log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
        log_file.open(log_file_name.c_str());

        std::cout << "[Revimap MMU] Initializing Revimap MMU for core " << core->getId() << std::endl;

        // Initialize the number of segments and their properties
        segment_count = Sim()->getCfg()->getInt("perf_model/revimap/segment_count");
        for (int i = 0; i < segment_count; ++i)
        {
            int segment_width = Sim()->getCfg()->getIntArray("perf_model/revimap/segment_widths", i);
            IntPtr segment_mask;
            if (segment_width > 0 && segment_width < 64)
            {
                segment_mask = ((1ULL << segment_width) - 1ULL);
            }
            else if (segment_width == 64)
            {
                segment_mask = ~0ULL;
            }
            else
            {
                std::cerr << "[Revimap MMU] Segment width must be less than or equal to 64 bits!" << std::endl;
                abort();
            }
            String segment_type = Sim()->getCfg()->getStringArray("perf_model/revimap/segment_types", i);
            std::string segment_name = Sim()->getCfg()->getStringArray("perf_model/revimap/segment_names", i).c_str();

            int segment_physical_page_size_bits = Sim()->getCfg()->getIntArray("perf_model/revimap/segment_physical_page_sizes", i);
            
            log_file << "[Revimap MMU] Segment " << i << ": Width = " << segment_width << ", Mask = " << std::hex << segment_mask << ", Name = " << segment_name << std::dec << std::endl;

            RevimapSubMemoryManagementUnitBase *sub_mmu = ReviMapSubMMUFactory::createReviMapMemoryManagementUnit(segment_type, core, memory_manager, shmem_perf_model, segment_name, false);
            std::unique_ptr<RevimapSubMemoryManagementUnitBase> unique_ssub_mmu(sub_mmu);

            SegmentInfo info(segment_width, segment_physical_page_size_bits, {0}, segment_mask, std::string(segment_type.c_str()), segment_name, std::move(unique_ssub_mmu));

            auto segment_info = std::make_shared<SegmentInfo>(std::move(info));
            
            // We register the segments for both host and guest, if available
            Sim()->getRevimapOS()->registerSegment(segment_info);
            if (Sim()->getRevimapOS_VM()) {
                auto *sub_mmu_guest = ReviMapSubMMUFactory::createReviMapMemoryManagementUnit(segment_type, core, memory_manager, shmem_perf_model, segment_name, true);
                std::unique_ptr<RevimapSubMemoryManagementUnitBase> unique_sub_mmu_guest(sub_mmu_guest);
                SegmentInfo guest_info(segment_width, segment_physical_page_size_bits, {0}, segment_mask, std::string(segment_type.c_str()), segment_name, std::move(unique_sub_mmu_guest));

                auto guest_segment_info = std::make_shared<SegmentInfo>(std::move(guest_info));
                Sim()->getRevimapOS_VM()->registerSegment(guest_segment_info);
                segments.push_back(guest_segment_info); // Initialize with nullptr for the MMU
            } else {
                segments.push_back(segment_info); // Initialize with nullptr for the MMU
            }
        }

        // Sanity check on the segment, ensure proper order and no overlaps
        IntPtr prev_mask = 0;
        for (auto &segment : segments)
        {
            if (!prev_mask)
            {
                prev_mask = segment->segment_mask;
                continue;
            }

            if ((prev_mask & segment->segment_mask) != prev_mask)
            {
                std::cerr << "[Revimap MMU] Segment masks are not in the correct order or overlap!" << std::endl;
                abort();
            }
        }

        registerMMUStats(); // This instantiates the MMU stats

        RevimapOS *os;
        if (Sim()->getRevimapOS_VM() && is_guest)
            os = Sim()->getRevimapOS_VM();
        else
            os = Sim()->getRevimapOS();

        os->registerTraceEndCallback(
            [this]() {
                log_file << "[Revimap MMU] Trace end callback called, updating stats" << std::endl;
                updateStats();
            }
        );
    }

    MemoryManagementUnitRevimap::~MemoryManagementUnitRevimap()
    {
        log_file.close();
    }

    void MemoryManagementUnitRevimap::instantiatePageTableWalker()
    {
        std::cerr << "Not implemented yet: mmu_revimap::instantiatePageTableWalker" << std::endl;
        abort();
    }

    void MemoryManagementUnitRevimap::instantiateMetadataTable()
    {
        std::cerr << "Not implemented yet: mmu_revimap::instantiateMetadataTable" << std::endl;
        abort();
    }

    void MemoryManagementUnitRevimap::instantiateTLBSubsystem()
    {
        std::cerr << "Not implemented yet: mmu_revimap::instantiateTLBSubsystem" << std::endl;
        abort();
    }

    void MemoryManagementUnitRevimap::registerMMUStats()
    {
        log_file << "[Revimap MMU] Registering MMU stats" << std::endl;

        bzero(&translation_stats, sizeof(TranslationStats));

        registerStatsMetric(name, core->getId(), "num_translations", &translation_stats.num_translations);
		registerStatsMetric(name, core->getId(), "page_faults", &translation_stats.page_faults);
		registerStatsMetric(name, core->getId(), "total_table_walk_latency", &translation_stats.total_walk_latency);
		registerStatsMetric(name, core->getId(), "total_tlb_latency", &translation_stats.total_tlb_latency);
		registerStatsMetric(name, core->getId(), "total_translation_latency", &translation_stats.total_translation_latency);
		registerStatsMetric(name, core->getId(), "total_fault_latency", &translation_stats.total_fault_latency);
    }

    void MemoryManagementUnitRevimap::updateStats()
    {
        log_file << "[Revimap MMU] Updating stats" << std::endl;

        translation_stats.num_translations = 0;
        translation_stats.page_faults = 0;
        translation_stats.total_walk_latency = SubsecondTime::Zero();
        translation_stats.total_translation_latency = SubsecondTime::Zero();
        translation_stats.total_tlb_latency = SubsecondTime::Zero();
        translation_stats.total_fault_latency = SubsecondTime::Zero();

        for (auto &segment : segments)
        {
            translation_stats.num_translations += segment->translation_stats.num_translations;
            translation_stats.page_faults += segment->sub_mmu->getTranslationStats().page_faults;
            translation_stats.total_walk_latency += segment->sub_mmu->getTranslationStats().total_walk_latency;
            translation_stats.total_translation_latency += segment->sub_mmu->getTranslationStats().total_translation_latency;
            translation_stats.total_tlb_latency += segment->sub_mmu->getTranslationStats().total_tlb_latency;
            translation_stats.total_fault_latency += segment->sub_mmu->getTranslationStats().total_fault_latency;
        }
    }

    void MemoryManagementUnitRevimap::discoverVMAs()
    {
        std::cerr << "Not implemented yet: mmu_revimap::discoverVMAs" << std::endl;
        abort();
    }

    PTWResult MemoryManagementUnitRevimap::filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count)
    {
        for (auto &segment : segments)
        {
            if ((get<2>(ptw_result) & segment->segment_mask) == get<2>(ptw_result))
            {
                // We found the segment that can translate this address
                ++segment->translation_stats.num_translations;
                return segment->sub_mmu->filterPTWResult(ptw_result, page_table, count);
            }
        }

        std::cerr << "[Revimap MMU] No segment found for PTW result filtering!" << std::endl;
        abort();
    }

    IntPtr MemoryManagementUnitRevimap::performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count)
    {
#ifdef DEBUG_MMU_REVIMAP
        std::cerr << "[Revimap MMU] Performing address translation for address: " << std::hex << address << std::dec << std::endl;
#endif

        for (auto &segment : segments)
        {
            if ((address & segment->segment_mask) == address)
            {
                // We found the segment that can translate this address
                ++segment->translation_stats.num_translations;
                return segment->sub_mmu->performAddressTranslation(eip, address, instruction, lock, modeled, count);
            }
        }

        std::cerr << "[Revimap MMU] No segment found for address translation!" << std::endl;
        abort();
    }

    PageTable *MemoryManagementUnitRevimap::getPageTable()
    {
        std::cerr << "Not implemented yet: mmu_revimap::getPageTable" << std::endl;
        abort();
    }

    void MemoryManagementUnitRevimap::setMaxPWCLevel(int level)
    {
        std::cerr << "Not implemented yet: mmu_revimap::setMaxPWCLevel" << std::endl;
        abort();
    }

    void MemoryManagementUnitRevimap::setMaxPWCLevel(int max_pwc_level, IntPtr address)
    {
        for (auto &segment : segments)
        {
            if ((address & segment->segment_mask) == address)
            {
                segment->sub_mmu->setMaxPWCLevel(max_pwc_level);
                return;
            }
        }

        std::cerr << "[Revimap MMU] No segment found for address translation!" << std::endl;
        abort();
    }

    int MemoryManagementUnitRevimap::getMaxPWCLevel()
    {
        std::cerr << "Not implemented yet: mmu_revimap::getMaxPWCLevel" << std::endl;
        abort();
    }

    int MemoryManagementUnitRevimap::getMaxPWCLevel(IntPtr address)
    {
        for (auto &segment : segments)
        {
            if ((address & segment->segment_mask) == address)
            {
                return segment->sub_mmu->getMaxPWCLevel();
            }
        }

        std::cerr << "[Revimap MMU] No segment found for address translation!" << std::endl;
        abort();
    }

    int MemoryManagementUnitRevimap::getDramAccessesDuringLastWalk()
    {
        std::cerr << "Not implemented yet: mmu_revimap::getDramAccessesDuringLastWalk" << std::endl;
        abort();
    }

    int MemoryManagementUnitRevimap::getDramAccessesDuringLastWalk(IntPtr address)
    {
        for (auto &segment : segments)
        {
            if ((address & segment->segment_mask) == address)
            {
                return segment->sub_mmu->getDramAccessesDuringLastWalk();
            }
        }

        std::cerr << "[Revimap MMU] No segment found for address translation!" << std::endl;
        abort();
    }
}
