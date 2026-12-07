
#include "mmu_revimap_submmu.h"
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

	RevimapSubMemoryManagementUnit::RevimapSubMemoryManagementUnit(Core *_core, MemoryManager *_memory_manager, ShmemPerfModel *_shmem_perf_model, String _name, int physical_page_size_bits, bool is_guest)
	: RevimapSubMemoryManagementUnitBase(_core, _memory_manager, _shmem_perf_model, _name), memory_manager(_memory_manager), m_physical_page_size_bits(physical_page_size_bits), is_guest(is_guest)
	{
		std::cout << std::endl;
		std::cout << "[Revimap SubMMU] Initializing Revimap SubMMU for core " << core->getId() << std::endl;
		// mmu_N.log is the log file for the MMU of core N
		log_file = std::ofstream();
		log_file_name = "mmu_" + std::string(_name.c_str()) + ".log." + std::to_string(core->getId());
		if (is_guest)
			log_file_name += ".guest";
		log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
		log_file.open(log_file_name.c_str());

		if (is_guest) {
			mmu_name = "guest_" + std::string(_name.c_str());
		} else {
			mmu_name = std::string(_name.c_str());
		}

		instantiatePageTableWalker(); // This instantiates the page table walker
		instantiateTLBSubsystem(); // This instantiates the TLB hierarchy
		registerMMUStats(); // This instantiates the MMU stats
		std::cout << std::endl;
	}

	RevimapSubMemoryManagementUnit::~RevimapSubMemoryManagementUnit()
	{
		log_file.close();

		delete pt_walkers;
		delete[] translation_stats.tlb_latency_per_level;
		delete[] translation_stats.tlb_hit_page_sizes;
	}
	
	/* 
	 * The MMU might also be used to retrieve metadata information (protection bits, semantic information) about the corresponding memory address 
	 * This is done by walking a metadata table that is used to store metadata information about the memory address 
	*/

	void RevimapSubMemoryManagementUnit::instantiateMetadataTable()
	{
		std::cerr << "Metadata table is not implemented yet!" << std::endl;
		abort();
	}

	void RevimapSubMemoryManagementUnit::instantiatePageTableWalker()
	{
		String page_table_type = Sim()->getCfg()->getString("perf_model/revimap/" + name + "/page_table_type");
		String page_table_name = Sim()->getCfg()->getString("perf_model/revimap/" + name + "/page_table_name");

		if (page_table_type == "radix" || page_table_type == "radix_parametric")
		{
			max_pwc_level = Sim()->getCfg()->getInt("perf_model/revimap/" + name + "/pwc/levels");
			m_pwc_enabled = Sim()->getCfg()->getBool("perf_model/revimap/" + name + "/pwc/enabled");

			if (m_pwc_enabled)
			{
				std::cout << "[Revimap SubMMU] Page walk caches are enabled" << std::endl;

				UInt32 *entries = (UInt32 *)malloc(sizeof(UInt64) * max_pwc_level);
				UInt32 *associativities = (UInt32 *)malloc(sizeof(UInt64) * max_pwc_level);
				for (int i = 0; i < max_pwc_level; i++)
				{
					entries[i] = Sim()->getCfg()->getIntArray("perf_model/revimap/" + name + "/pwc/entries", i);
					associativities[i] = Sim()->getCfg()->getIntArray("perf_model/revimap/" + name + "/pwc/associativity", i);
				}

				ComponentLatency pwc_access_latency = ComponentLatency(core->getDvfsDomain(), Sim()->getCfg()->getInt("perf_model/revimap/" + name + "/pwc/access_penalty"));
				ComponentLatency pwc_miss_latency = ComponentLatency(core->getDvfsDomain(), Sim()->getCfg()->getInt("perf_model/revimap/" + name + "/pwc/miss_penalty"));
				if (is_guest) {
					pwc = new PWC("guest_" + name + "_pwc", "perf_model/revimap/" + name + "/pwc", core->getId(), associativities, entries, max_pwc_level, pwc_access_latency, pwc_miss_latency, false);
				} else {
					pwc = new PWC(name + "_pwc", "perf_model/revimap/" + name + "/pwc", core->getId(), associativities, entries, max_pwc_level, pwc_access_latency, pwc_miss_latency, false);
				}
			}
			else
			{
				pwc = nullptr;
				std::cout << "[Revimap SubMMU] Page walk caches are disabled" << std::endl;
			}
		}
		else if (page_table_type == "cuckoo_parametric")
		{
			std::cout << "[Revimap SubMMU] Cuckoo page table does not use PWC caches. Disabling." << std::endl;
		}
		else
		{
			std::cerr << "[Revimap SubMMU] Page table type is not supported!" << std::endl;
			abort();
		}

		pt_walkers = new MSHR(Sim()->getCfg()->getInt("perf_model/revimap/" + name + "/page_table_walkers"));
	}

	void RevimapSubMemoryManagementUnit::instantiateTLBSubsystem()
	{
        if (TLBHierarchy::matchedEnabled()) {
            String prefix = (is_guest ? "revimap_guest/" : "revimap/") + name;
            if (Sim()->getCfg()->getInt("perf_model/" + prefix + "/tlb_subsystem/number_of_levels") == 0)
                throw std::runtime_error("Matched TLB profile is incompatible with a no-TLB ablation");
            if (Sim()->getRevimapOS_VM() && !is_guest) {
                tlb_subsystem = std::make_shared<TLBHierarchy>("revimap_walk_only", core, memory_manager, shmem_perf_model, true);
            } else {
                tlb_subsystem = TLBHierarchy::sharedMatched(is_guest ? "revimap_nested_shared" : "revimap_shared",
                    core, memory_manager, shmem_perf_model);
            }
        } else {
            tlb_subsystem = std::make_shared<TLBHierarchy>((is_guest ? "revimap_guest/" : "revimap/") + name,
                core, memory_manager, shmem_perf_model);
        }
	}
	
	void RevimapSubMemoryManagementUnit::registerMMUStats()
	{
		bzero(&translation_stats, sizeof(translation_stats));

		if (is_guest) {
			// Statistics for the whole MMU
			registerStatsMetric("guest_" + name, core->getId(), name + "_num_translations", &translation_stats.num_translations);
			registerStatsMetric("guest_" + name, core->getId(), name + "_page_faults", &translation_stats.page_faults);
			registerStatsMetric("guest_" + name, core->getId(), name + "_total_table_walk_latency", &translation_stats.total_walk_latency);
			registerStatsMetric("guest_" + name, core->getId(), name + "_total_tlb_latency", &translation_stats.total_tlb_latency);
			registerStatsMetric("guest_" + name, core->getId(), name + "_total_translation_latency", &translation_stats.total_translation_latency);
			registerStatsMetric("guest_" + name, core->getId(), name + "_total_fault_latency", &translation_stats.total_fault_latency);
	
			// This statistic can be used to compare it against the *.active counter which is exposed through performance counters in a real system
			registerStatsMetric("guest_" + name, core->getId(), name + "_walker_is_active", &translation_stats.walker_is_active);
	
			// Statistics for TLB subsystem
			translation_stats.tlb_latency_per_level = new SubsecondTime[tlb_subsystem->getTLBSubsystem().size()];
	
			// Keep track of the tlb latency for each TLB level
			for (UInt32 i = 0; i < tlb_subsystem->getTLBSubsystem().size(); i++){
				registerStatsMetric("guest_" + name, core->getId(), name + "_tlb_latency_" + itostr(i), &translation_stats.tlb_latency_per_level[i]);
			}
		} else {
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

	IntPtr RevimapSubMemoryManagementUnit::performAddressTranslation(IntPtr eip, IntPtr address, bool instruction, Core::lock_signal_t lock, bool modeled, bool count)
	{
        if (tlb_subsystem->isMatched() && tlb_subsystem->getNumLevels() == 0)
            throw std::runtime_error("Walk-only REVIMAP MMU used for translation");
		// We keep track of the number of accesses to the DRAM during the translation process
		dram_accesses_during_last_walk = 0;

		SubsecondTime time = shmem_perf_model->getElapsedTime(ShmemPerfModel::_USER_THREAD); 

		// Cleanup so that we do not have any completed entries left inside the MSHRs of the PT walkers
		pt_walkers->removeCompletedEntries(time);

		if (count)
		{
			translation_stats.num_translations++;
		}

		TLBSubsystem tlbs = tlb_subsystem->getTLBSubsystem(); // Get the TLB hierarchy

		// This is the time we start the translation process 
		// If there is a metadata table, we need to walk it to get the metadata information
		bool hit = false; // Variables to keep track of TLB hits
		TLB *hit_tlb = NULL; // We need to keep track of the TLB that hit

		CacheBlockInfo *tlb_block_info_hit = NULL; // If there is a TLB hit, we need to keep track of the block info (which eventually contains the translation)
		CacheBlockInfo *tlb_block_info = NULL; // This is the block info that we get from the TLB lookup
		
		int hit_level = -1;
		int page_size = -1; // This variable will reflect if the virtual address is mapped to a 4KB page or a 2MB page

		IntPtr ppn_result = 0;
		// We iterate through the TLB hierarchy to find if there is a TLB hit
		for (UInt32 i = 0; i < tlbs.size(); i++)
		{
			for (UInt32 j = 0; j < tlbs[i].size(); j++)
			{
				bool tlb_stores_instructions = (tlbs[i][j]->getType() == TLBtype::Instruction) || (tlbs[i][j]->getType() == TLBtype::Unified);

				// If the TLB stores instructions, we need to check if the address is an instruction address
				if (tlb_stores_instructions && instruction)
				{
					// @kanellok: Passing the page table to the TLB lookup function is a legacy from the old TLB implementation. 
					// It is not used in the current implementation.
					tlb_block_info = tlbs[i][j]->lookup(address, time, count, lock, eip, modeled, count, NULL);

					if (tlb_block_info != NULL) // If we have a hit in TLB
					{
						tlb_block_info_hit = tlb_block_info;
						hit_tlb = tlbs[i][j]; // Keep track of the TLB that hit
						hit_level = i; // Keep track of the level of the TLB that hit
						hit = true; // We have a hit
					}
				}
				else if (!instruction)
				{
					bool tlb_stores_data = !(tlbs[i][j]->getType() == TLBtype::Instruction);
					if (tlb_stores_data)
					{
						tlb_block_info = tlbs[i][j]->lookup(address, time, count, lock, eip, modeled, count, NULL);
						if (tlb_block_info != NULL)
						{
							tlb_block_info_hit = tlb_block_info;
							hit_tlb = tlbs[i][j];
							hit_level = i;
							hit = true;
						}
					}
				}
			}
			if (hit) // We search every TLB in the level until we find a hit but we break if we find a hit in the level 
			{
				break;
			}
		}

		SubsecondTime charged_tlb_latency = SubsecondTime::Zero();
		
		//If we have a TLB hit, we need to charge the TLB hit latency
		if (hit)
		{
			ppn_result = tlb_block_info_hit->getPPN(); // We get the PPN from the block info
			page_size = tlb_block_info_hit->getPageSize(); // We get the page size from the block info
			
			if (instruction)
			{
				tlbs = tlb_subsystem->getInstructionPath(); // Get the TLB path for instructions
			}
			else
			{
				tlbs = tlb_subsystem->getDataPath(); // Get the TLB path for data
			}

			SubsecondTime tlb_latency[hit_level + 1]; // We need to keep track of the latency of the TLBs at each level of the hierarchy

			// We iterate through the TLBs to find the slowest component at each level of the hierarchy until the level where we had a hit
			for (int i = 0; i < hit_level; i++) 
			{
				for (UInt32 j = 0; j < tlbs[i].size(); j++) 
				{
					tlb_latency[i] = max(tlbs[i][j]->getLatency(), tlb_latency[i]);
				}

				translation_stats.total_tlb_latency += tlb_latency[i];
				translation_stats.tlb_latency_per_level[i] += tlb_latency[i];
				charged_tlb_latency += tlb_latency[i];
			}

			for (UInt32 j = 0; j < tlbs[hit_level].size(); j++) // We iterate through the TLBs in the level where we had a hit
			{ 
				if (tlbs[hit_level][j] == hit_tlb) // We find the TLB that hit
				{
					translation_stats.total_tlb_latency += hit_tlb->getLatency(); // We charge the latency of the TLB that hit
					charged_tlb_latency += hit_tlb->getLatency();
					translation_stats.tlb_latency_per_level[hit_level] += hit_tlb->getLatency();
				}
			}

			// Progress the clock to the time after the TLB latency
			// This is done so that the PTW starts after the TLB latency
			// @kanellok: Be very careful if you want to play around with the timing model
			shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD, time + charged_tlb_latency); 
		}

		// If we have a TLB miss, we need to charge the TLB latency based on the slowest component 
		// at each level of the hierarchy
		SubsecondTime tlb_latency[tlbs.size()];


		// If we have a TLB miss, we need to charge the TLB latency based on the slowest component	
		// at each level of the hierarchy, across all levels of the hierarchy
		if (!hit)
		{
			for (UInt32 i = 0; i < tlbs.size(); i++) 
			{
				for (UInt32 j = 0; j < tlbs[i].size(); j++)
				{
					tlb_latency[i] = max(tlbs[i][j]->getLatency(), tlb_latency[i]);
				}
				translation_stats.total_tlb_latency += tlb_latency[i];
				charged_tlb_latency += tlb_latency[i];
			}
			
			// We progress the time by the charged TLB latency so that the PTW starts after the TLB latency
			shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD, time + charged_tlb_latency);
		}

		// We need to keep track of the total walk latency and the total fault latency (if there was a fault)
		SubsecondTime total_walk_latency = SubsecondTime::Zero();
		SubsecondTime total_fault_latency = SubsecondTime::Zero();

		// We only trigger the PTW if there was a TLB miss
		if (!hit)
		{	
			// Keep track of the time before the PTW starts
			SubsecondTime time_for_pt = shmem_perf_model->getElapsedTime(ShmemPerfModel::_USER_THREAD);

			// We will occupy an entry in the MSHRs for the PT walker
			struct MSHREntry pt_walker_entry; 
			pt_walker_entry.request_time = time_for_pt;

			// The system has N walkers that can be used to perform page table walks in parallel
			// We need to find if there is any delay because of all the walkers being busy
			SubsecondTime delay = pt_walkers->getSlotAllocationDelay(pt_walker_entry.request_time);	

			// We switch the time to the time when the PT walker is allocated so that we start the PTW at that time
			shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD, time_for_pt + delay);

			// returns PTW latency, PF latency, Physical Address, Page Size as a tuple
			int app_id = core->getThread()->getAppId();
			std::string guest_name = "host";
			if (is_guest)
				guest_name = "guest";
#ifdef DEBUG_MMU
			std::cerr << "[Revimap SubMMU " + guest_name + "] Performing PTW for address " << std::hex << address << std::dec << " for app_id " << app_id << std::endl;
#endif
			PageTable* page_table = nullptr;
			if (is_guest)
				page_table = Sim()->getRevimapOS_VM()->getPageTable(app_id, name);
			else
				page_table = Sim()->getRevimapOS()->getPageTable(app_id, name);

			const bool restart_walk_upon_page_fault = false;
			
			auto ptw_result = performPTW(address, modeled, count, false, eip, lock, page_table, restart_walk_upon_page_fault);
			total_walk_latency = get<0>(ptw_result); // Total walk latency is only the time it takes to walk the page table (excluding page faults)
			
			if (count)
			{
				translation_stats.total_walk_latency += total_walk_latency;
				translation_stats.page_table_walks++;
			}

			// If the page fault latency is greater than zero, we need to charge the page fault latency
			bool caused_page_fault = get<1>(ptw_result);
			
			if (caused_page_fault)
			{
				RevimapOS *os;
				if (is_guest)
					os = Sim()->getRevimapOS_VM();
				else
					os = Sim()->getRevimapOS();

				int max_level = os->getPageTable(app_id, name)->getMaxLevel();
				os->handle_page_fault(address, core->getId(), max_level);
				
				SubsecondTime m_page_fault_latency = os->getPageFaultLatency();	
				if (count)
				{
					translation_stats.page_faults++;
					translation_stats.total_fault_latency += m_page_fault_latency;
				}
				total_fault_latency = m_page_fault_latency;

				auto restarted_ptw_result = performPTW(address, modeled, count, true, eip, lock, page_table, false);
			
				total_walk_latency += get<0>(restarted_ptw_result);
			
				page_size = get<3>(restarted_ptw_result);
				ppn_result = get<2>(restarted_ptw_result);
			}
			else
			{
				ppn_result = get<2>(ptw_result);
				page_size = get<3>(ptw_result);
			}


			/*
			We need to set the completion time:
			1) Time before PTW starts
			2) Delay because of all the walkers being busy
			3) Total walk latency
			4) Total fault latency
			*/
			pt_walker_entry.completion_time = time_for_pt + delay + total_walk_latency + total_fault_latency;
			pt_walkers->allocate(pt_walker_entry);

			/* 
			We need to set the time to the time after the PTW is completed. 
			This is done so that the memory manager sends the request to the cache hierarchy after the PTW is completed
			*/
			if (caused_page_fault)
			{
				PseudoInstruction *i = new PageFaultRoutineInstruction(total_fault_latency);
				getCore()->getPerformanceModel()->queuePseudoInstruction(i);
				shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD, pt_walker_entry.completion_time);
			}
			else
			{
				shmem_perf_model->setElapsedTime(ShmemPerfModel::_USER_THREAD, pt_walker_entry.completion_time);
			}
		}

		// instruction path: follows the instruction TLB path
		// data path: follows the data TLB path
		if (instruction)
			tlbs = tlb_subsystem->getInstructionPath();
		else
			tlbs = tlb_subsystem->getDataPath();

        if (tlb_subsystem->isMatched()) {
            tlb_subsystem->refillMatched(address, ppn_result, page_size, instruction, hit ? hit_level : -1, time, count, lock);
        } else {
		std::map<int, vector<tuple<IntPtr, int, IntPtr>>> evicted_translations;

		// We need to allocate the entry in every "allocate on miss" TLB
		int tlb_levels = tlbs.size();

		if (tlb_subsystem->isPrefetchEnabled())
		{
			tlb_levels = tlbs.size() - 1;
		}

		for (int i = 0; i < tlb_levels; i++)
		{
			// We will check where we need to allocate the page
			for (UInt32 j = 0; j < tlbs[i].size(); j++)
			{
				// We need to check if there are any evicted translations from the previous level and allocate them
				if ((i > 0) && (evicted_translations[i - 1].size() != 0))
				{
					tuple<bool, IntPtr, int, IntPtr> result;

					// iterate through the evicted translations and allocate them in the current TLB
					for (UInt32 k = 0; k < evicted_translations[i - 1].size(); k++)
					{
						// We need to check if the TLB supports the page size of the evicted translation
						if (tlbs[i][j]->supportsPageSize(get<1>(evicted_translations[i - 1][k])))
						{
							result = tlbs[i][j]->allocate(get<0>(evicted_translations[i - 1][k]), time, count, lock, get<1>(evicted_translations[i - 1][k]), get<2>(evicted_translations[i - 1][k]));

							// If the allocation was successful and we have an evicted translation, 
							// we need to add it to the evicted translations vector for
							if (get<0>(result) == true)
							{
								evicted_translations[i].push_back(make_tuple(get<1>(result), get<2>(result), get<3>(result)));
							}
						}
					}
				}

				// We need to allocate the current translation in the TLB if:
				// 1) The TLB supports the page size of the translation
				// 2) The TLB is an "allocate on miss" TLB
				// 3) There was a TLB miss or the TLB hit was at a higher level and you need to allocate the translation in the current level
				if (tlbs[i][j]->supportsPageSize(page_size) && tlbs[i][j]->getAllocateOnMiss() && (!hit || (hit && hit_level > i)))
				{
					tuple<bool, IntPtr, int, IntPtr> result;

					result = tlbs[i][j]->allocate(address, time, count, lock, page_size, ppn_result);
					if (get<0>(result) == true)
					{
						evicted_translations[i].push_back(make_tuple(get<1>(result), get<2>(result), get<3>(result)));
					}
				}
			}
		}

		
        }

		translation_stats.total_translation_latency += charged_tlb_latency + total_walk_latency;

		if (page_size == -1)
		{
			std::cerr << "[Revimap SubMMU " << mmu_name << "] Page size is not set! This should not happen!" << std::endl;
			std::cerr << "Segment: " << name << std::endl;
			std::cerr << "Address: " << std::hex << address << std::dec << std::endl;
			// Sim()->getRevimapOS()->executeTraceEndCallbacks();
			throw std::runtime_error("Page size is not set!");
		}

        // Allocator PPNs always use the allocator's base granule. Segment leaf
        // size controls only the VA offset, never the PPN-to-byte conversion.
        auto *os = is_guest ? Sim()->getRevimapOS_VM() : Sim()->getRevimapOS();
        const UInt64 base_page_size_in_bytes = os->getPhysicalMemoryAllocator().getPhysicalPageSize();
        const UInt64 page_size_in_bytes = UInt64(1) << page_size;
        IntPtr final_physical_address = ppn_result * base_page_size_in_bytes +
            (address & (page_size_in_bytes - 1));

		// We return the total translation latency and the physical address
		return final_physical_address;
	}

	PTWResult RevimapSubMemoryManagementUnit::filterPTWResult(PTWResult ptw_result, PageTable *page_table, bool count)
	{
		accessedAddresses ptw_accesses;

		if (m_pwc_enabled)
		{
			accessedAddresses original_ptw_accesses = get<1>(ptw_result);
			// We need to filter based on the page walk caches
			for (UInt32 i = 0; i < get<1>(ptw_result).size(); i++)
			{
				bool pwc_hit = false;

					// We need to check if the entry is in the PWC
					// If it is, we need to remove it from the PTW result
					// If it is not, we need to add it to the PTW result
					// Only check page walk caches if the level is not the first one
					int level = get<1>(original_ptw_accesses[i]);

					IntPtr pwc_address = get<2>(original_ptw_accesses[i]);

					if (level < max_pwc_level){
						pwc_hit = pwc->lookup(pwc_address, SubsecondTime::Zero(), true, level, count);
					}
					
					// If the entry is not in the cache, we need to access the memory
					if (!pwc_hit)
					{
						// The entry is stored in: current_frame->emulated_ppn * 4096 which is the physical address of the frame
						// The offset is the index of the entry in the frame
						// The size of the entry is 8 bytes
						// The physical address of the entry is: current_frame->emulated_ppn * 4096 + offset*8
						ptw_accesses.push_back(get<1>(ptw_result)[i]);
					}
			}
		} else {
			// If the PWC is not enabled, we need to add all the entries to the PTW result
			for (UInt32 i = 0; i < get<1>(ptw_result).size(); i++)
			{
				ptw_accesses.push_back(get<1>(ptw_result)[i]);
			}
		}

		return PTWResult(get<0>(ptw_result), ptw_accesses, get<2>(ptw_result), get<3>(ptw_result), get<4>(ptw_result));
	}

	void RevimapSubMemoryManagementUnit::setMaxPWCLevel(int max_pwc_level_)
	{
		max_pwc_level = max_pwc_level_;
	}

	int RevimapSubMemoryManagementUnit::getMaxPWCLevel()
	{
		return max_pwc_level;
	}

	/*
	We do not need to use VMAs in the current implementation of the MMU
	*/
	void RevimapSubMemoryManagementUnit::discoverVMAs()
	{
		std::cerr << "Not implemented yet: mmu_revimap_submmu::discoverVMAs" << std::endl;
		abort();
	}

	TranslationStats &RevimapSubMemoryManagementUnit::getTranslationStats()
	{
		return translation_stats;
	}

}
