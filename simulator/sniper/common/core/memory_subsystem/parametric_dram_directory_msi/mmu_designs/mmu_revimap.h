#pragma once

#include "../memory_manager.h"
#include "subsecond_time.h"
#include "fixed_types.h"
#include "core.h"
#include "shmem_perf_model.h"
#include "pagetable.h"
#include "mmu_base.h"
#include "pwc.h"
#include "mmu_revimap_submmu_base.h"
#include "mmu_revimap_translation_stats.h"

namespace ParametricDramDirectoryMSI
{
    struct SegmentInfo
    {
        int segment_width;
        int segment_physical_page_size_bits;
        struct stats
        {
            UInt64 num_translations;
        } translation_stats;
        IntPtr segment_mask;
        std::string segment_type;
        std::string segment_name;
        std::unique_ptr<RevimapSubMemoryManagementUnitBase> sub_mmu;

        SegmentInfo(int width, int physical_page_size_bits, struct stats stats, IntPtr mask, std::string type, std::string name, std::unique_ptr<RevimapSubMemoryManagementUnitBase> mmu)
            : segment_width(width), segment_physical_page_size_bits(physical_page_size_bits), translation_stats(stats), segment_mask(mask), segment_type(type), segment_name(name), sub_mmu(std::move(mmu)) {}
    };

    class MemoryManagementUnitRevimap : public MemoryManagementUnitBase
    {
    private:
        std::ofstream log_file;
        std::string log_file_name;

        int segment_count;
        std::vector<std::shared_ptr<SegmentInfo>> segments;

        TranslationStats translation_stats;

    public:
        MemoryManagementUnitRevimap(Core *, MemoryManager *, ShmemPerfModel *, String, MemoryManagementUnitBase*);
        ~MemoryManagementUnitRevimap();

        void instantiatePageTableWalker();
        void instantiateMetadataTable();
        void instantiateTLBSubsystem();
        void registerMMUStats();
        void discoverVMAs();

        void updateStats();

        PTWResult filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count);
        IntPtr performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count);
        PageTable *getPageTable();
        void setMaxPWCLevel(int level);
        void setMaxPWCLevel(int level, IntPtr address);
        int getMaxPWCLevel();
        int getMaxPWCLevel(IntPtr address);

        int getDramAccessesDuringLastWalk() override;
        int getDramAccessesDuringLastWalk(IntPtr address);
    };

}
