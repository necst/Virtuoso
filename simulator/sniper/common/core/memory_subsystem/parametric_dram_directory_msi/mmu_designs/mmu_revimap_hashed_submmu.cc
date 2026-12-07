
#include "mmu_revimap_hashed_submmu.h"
#include "mmu_base.h"
#include "memory_manager.h"
#include "cache_cntlr.h"
#include "subsecond_time.h"
#include "fixed_types.h"
#include "pagetable_factory.h"
#include "pagetable_radix.h"
#include "revimapos.h"
#include "instruction.h"
#include "core.h"
#include "thread.h"
#include <iostream>
#include <fstream>
#include <algorithm>


/* If you enable this flag, you will see debug messages that will help you understand the address translation process
 * This is useful for debugging purposes 
*/

// #define DEBUG_MMU 

using namespace std;

namespace ParametricDramDirectoryMSI
{

	RevimapHashedSubMemoryManagementUnit::RevimapHashedSubMemoryManagementUnit(Core *_core, MemoryManager *_memory_manager, ShmemPerfModel *_shmem_perf_model, String _name, int physical_page_size_bits)
	: RevimapSubMemoryManagementUnitBase(_core, _memory_manager, _shmem_perf_model, _name), memory_manager(_memory_manager), m_physical_page_size_bits(physical_page_size_bits)
	{
		std::cout << std::endl;
		std::cout << "[Revimap SubMMU] Initializing Revimap SubMMU for core " << core->getId() << std::endl;
		// mmu_N.log is the log file for the MMU of core N
		log_file = std::ofstream();
		log_file_name = "mmu_" + std::string(_name.c_str()) + ".log." + std::to_string(core->getId());
		log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
		log_file.open(log_file_name.c_str());

		// instantiatePageTableWalker(); // This instantiates the page table walker
		// instantiateTLBSubsystem(); // This instantiates the TLB hierarchy
		// registerMMUStats(); // This instantiates the MMU stats
		std::cout << std::endl;
	}

	RevimapHashedSubMemoryManagementUnit::~RevimapHashedSubMemoryManagementUnit()
	{
		log_file.close();
		delete tlb_subsystem;
		delete pt_walkers;
		delete[] translation_stats.tlb_latency_per_level;
		delete[] translation_stats.tlb_hit_page_sizes;
	}
	
	/* 
	 * The MMU might also be used to retrieve metadata information (protection bits, semantic information) about the corresponding memory address 
	 * This is done by walking a metadata table that is used to store metadata information about the memory address 
	*/

	void RevimapHashedSubMemoryManagementUnit::instantiateMetadataTable()
	{
		std::cerr << "Metadata table is not implemented yet!" << std::endl;
		abort();
	}

	void RevimapHashedSubMemoryManagementUnit::instantiatePageTableWalker()
	{
		std::cerr << "Page Table Walker is not implemented yet!" << std::endl;
        abort();
	}

	void RevimapHashedSubMemoryManagementUnit::instantiateTLBSubsystem()
	{
		std::cerr << "TLB Subsystem is not implemented yet!" << std::endl;
        abort();
	}
	
	void RevimapHashedSubMemoryManagementUnit::registerMMUStats()
	{
		bzero(&translation_stats, sizeof(translation_stats));

		// Statistics for the whole MMU
		registerStatsMetric(name, core->getId(), name + "_num_translations", &translation_stats.num_translations);
		registerStatsMetric(name, core->getId(), name + "_page_faults", &translation_stats.page_faults);
		registerStatsMetric(name, core->getId(), name + "_total_table_walk_latency", &translation_stats.total_walk_latency);
		registerStatsMetric(name, core->getId(), name + "_total_tlb_latency", &translation_stats.total_tlb_latency);
		registerStatsMetric(name, core->getId(), name + "_total_translation_latency", &translation_stats.total_translation_latency);
		registerStatsMetric(name, core->getId(), name + "_total_fault_latency", &translation_stats.total_fault_latency);

		// This statistic can be used to compare it against the *.active counter which is exposed through performance counters in a real system
		registerStatsMetric(name, core->getId(), name + "_walker_is_active", &translation_stats.walker_is_active);

		// Statistics for TLB subsystem
		translation_stats.tlb_latency_per_level = new SubsecondTime[tlb_subsystem->getTLBSubsystem().size()];

		// Keep track of the tlb latency for each TLB level
		for (UInt32 i = 0; i < tlb_subsystem->getTLBSubsystem().size(); i++){
			registerStatsMetric(name, core->getId(), name + "_tlb_latency_" + itostr(i), &translation_stats.tlb_latency_per_level[i]);
		}
	}

	/**
	 * @brief Perform address translation from virtual to physical address.
	 *
	 * This function performs address translation for a given virtual address.
	 * It also updates various translation statistics and
	 * performance models.
	 *
	 * @param eip The instruction pointer.
	 * @param address The virtual address to be translated.
	 * @param instruction A flag indicating if the address is for an instruction.
	 * @param lock The lock signal (this is used across Sniper)
	 * @param modeled A flag indicating if the translation should be modeled (only true if detailed memory modeling is enabled). 
	 * @param count A flag indicating if the translation should be counted in statistics (usually modeled & count are true when detailed memory modeling is enabled).
	 * @return A pair containing the total latency of the translation and the translated physical address.
	 */

	IntPtr RevimapHashedSubMemoryManagementUnit::performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count)
	{
		
        std::cerr << "performAddressTranslation is not implemented yet!" << std::endl;
        abort();
	}

	PTWResult RevimapHashedSubMemoryManagementUnit::filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count)
	{
		std::cerr << "filterPTWResult is not implemented yet!" << std::endl;
        abort();
	}

	void RevimapHashedSubMemoryManagementUnit::setMaxPWCLevel(int max_pwc_level_)
	{
		std::cerr << "Not implemented yet: mmu_revimap_submmu::setMaxPWCLevel" << std::endl;
		abort();
	}

	int RevimapHashedSubMemoryManagementUnit::getMaxPWCLevel()
	{
		std::cerr << "Not implemented yet: mmu_revimap_submmu::getMaxPWCLevel" << std::endl;
		abort();
	}

	void RevimapHashedSubMemoryManagementUnit::discoverVMAs()
	{
		std::cerr << "Not implemented yet: mmu_revimap_submmu::discoverVMAs" << std::endl;
		abort();
	}

	TranslationStats &RevimapHashedSubMemoryManagementUnit::getTranslationStats()
	{
		return translation_stats;
	}

}
