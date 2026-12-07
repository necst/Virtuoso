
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
#include "mmu_revimap_submmu_base.h"
#include "mmu_revimap_translation_stats.h"

namespace ParametricDramDirectoryMSI
{
	
	class TLBHierarchy;

	class RevimapSubMemoryManagementUnit : public RevimapSubMemoryManagementUnitBase
	{

	private:
		MemoryManager *memory_manager;
		std::shared_ptr<TLBHierarchy> tlb_subsystem;
		MSHR *pt_walkers; 
		PWC *pwc; // Only used for radix page tables
		bool m_pwc_enabled;
		int max_pwc_level;
		
		//For the log
		std::ofstream log_file;
		std::string log_file_name;
		
		TranslationStats translation_stats;
		
		int m_physical_page_size_bits;
		bool is_guest;

		std::string mmu_name;
		
		void instantiatePageTableWalker();
		void instantiateMetadataTable();
		void instantiateTLBSubsystem();
		void registerMMUStats();
		void discoverVMAs();
	public:
		RevimapSubMemoryManagementUnit(Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, String name, int physical_page_size_bits, bool is_guest);
		~RevimapSubMemoryManagementUnit();

		TranslationStats &getTranslationStats();

		PTWResult filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count);
		IntPtr performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count);
		PageTable* getPageTable();
		void setMaxPWCLevel(int max_pwc_level_);
		int getMaxPWCLevel();
	};

}
