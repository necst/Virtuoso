
#pragma once

#include "../memory_manager.h"
#include "cache_cntlr.h"
#include "subsecond_time.h"
#include "fixed_types.h"
#include "core.h"
#include "shmem_perf_model.h"
#include "pagetable.h"
#include "tlb_subsystem.h"
#include "mmu_base.h"
#include "ptmshrs.h"
#include "mmu_revimap_translation_stats.h"

namespace ParametricDramDirectoryMSI
{
    class RevimapSubMemoryManagementUnitBase : public MemoryManagementUnitBase
    {
    public:
        RevimapSubMemoryManagementUnitBase(Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, String name)
            : MemoryManagementUnitBase(core, memory_manager, shmem_perf_model, name, nullptr) {}

        virtual ~RevimapSubMemoryManagementUnitBase() = default;

        virtual TranslationStats &getTranslationStats() = 0;

        virtual PTWResult filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count) = 0;
        virtual IntPtr performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count) = 0;
    
        virtual int getMaxPWCLevel() = 0;
        virtual void setMaxPWCLevel(int max_pwc_level) = 0;
    };

}
