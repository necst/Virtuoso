#include "parametric_baseline_allocator.h"
#include "physical_memory_allocator.h"
#include "simulator.h"
#include "stats.h"
#include "config.hpp"

#include <utility>
#include <cmath>
#include <iostream>
#include <fstream>
#include <list>
#include <vector>
#include <algorithm>
#include <cmath>
#include <random>
#include <tuple>
#include <cassert>

//#define DEBUG

using namespace std;

ParametricBaselineAllocator::ParametricBaselineAllocator(String name, int memory_size, int max_order, int kernel_size, int new_physical_page_size, int physical_large_page_size, String frag_type) :
	PhysicalMemoryAllocator(name, memory_size, kernel_size, new_physical_page_size)
{
	log_file_name = "parametric_baseline_allocator.log";
	log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
	log_file.open(log_file_name.c_str(), ios::out | ios::app);
		
	buddy_allocator = new ParametricBuddy(memory_size, max_order, kernel_size, physical_page_size, physical_large_page_size, frag_type);
}

/**
 * @brief Allocates a block of physical memory.
 *
 * This function allocates a block of physical memory of the specified size.
 *
 * @param bytes The number of bytes to allocate.
 * @param address The address hint for the allocation.
 * @param core_id The ID of the core requesting the allocation.
 * @param is_pagetable_allocation A flag indicating if the allocation is for a page table.
 * @return The physical address of the allocated memory block.
 */
std::pair<UInt64,UInt64> ParametricBaselineAllocator::allocate(UInt64 bytes, UInt64 address, UInt64 core_id, bool is_pagetable_allocation)
{
#ifdef DEBUG
	std::cout << "ParametricBaselineAllocator::allocate(" << bytes << ", " << address << ", " << core_id << ", " << is_pagetable_allocation << ")" << endl;
#endif
	// If the allocation is for a page table, handle it separately
	if (is_pagetable_allocation)
	{
		UInt64 physical_page = handle_page_table_allocations(bytes);
		return make_pair(physical_page, ceil(log2(physical_page_size))); // Return the physical address and the page size
	}
	else
	{
		// Simply allocate the memory block using the buddy allocator
        UInt64 physical_page;
        if(pcp.enabled()) {
            auto release=[&](uint64_t p){buddy_allocator->freeCoalesced(p,1);};
            if(bytes==physical_page_size) {
                physical_page=pcp.allocate(core_id,[&](){return buddy_allocator->allocate(bytes,address,core_id);},release);
            } else {
                physical_page=buddy_allocator->allocate(bytes,address,core_id);
                if(physical_page==UINT64_MAX) {pcp.drain(release);physical_page=buddy_allocator->allocate(bytes,address,core_id);}
                ++pcp.stats.operations;
            }
            if(physical_page==UINT64_MAX)throw std::runtime_error("revimap_detailed: physical data exhausted");
            if(!allocated_map.emplace(physical_page,bytes/physical_page_size).second)
                throw std::runtime_error("Duplicate detailed allocator ownership");
            live_data_bytes+=bytes;
        } else physical_page=buddy_allocator->allocate(bytes,address,core_id);
		return make_pair(physical_page, ceil(log2(physical_page_size))); // Return the physical address and the page size
	}

}


UInt64 ParametricBaselineAllocator::givePageFast(UInt64 bytes, UInt64 address, UInt64 core_id)
{
	// Just for the sake of testing the buddy allocator
	UInt64 physical_page = buddy_allocator->allocate(bytes, address, core_id);
	return physical_page;
}

void ParametricBaselineAllocator::deallocate(UInt64 region_begin, UInt64 core_id)
{
    if(!pcp.enabled())return; // Preserve historical fixed allocator semantics.
    auto it=allocated_map.find(region_begin);
    if(it==allocated_map.end())throw std::runtime_error("Unknown detailed physical allocation free");
    UInt64 pages=it->second;allocated_map.erase(it);live_data_bytes-=pages*physical_page_size;
    if(pages==1)pcp.free(region_begin,core_id,[&](uint64_t p){buddy_allocator->freeCoalesced(p,1);});
    else buddy_allocator->freeCoalesced(region_begin,pages);
}

void ParametricBaselineAllocator::enablePageCache(unsigned cores)
{
    if(physical_page_size!=4096)throw std::runtime_error("revimap_detailed PCP requires 4 KiB buddy granules");
    pcp.enable(cores,physical_page_size);
    registerStatsMetric("revimap_allocator",0,"live_data_bytes",&live_data_bytes);
}


std::vector<Range> ParametricBaselineAllocator::allocate_ranges(IntPtr start_va, IntPtr end_va, int app_id)
{
	// Not implemented - just return an empty vector
	std::vector<Range> ranges;
	return ranges;
}

void ParametricBaselineAllocator::fragment_memory()
{
	buddy_allocator->fragmentMemory(Sim()->getCfg()->getFloat("perf_model/" + m_name + "/target_fragmentation"));
	return;
}



