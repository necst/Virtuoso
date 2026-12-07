#pragma once

#include "fixed_types.h"
#include <vector>
#include "semaphore.h"
#include "vma.h"
#include "revimap_page_cache.h"

class PhysicalMemoryAllocator
{
public:
    PhysicalMemoryAllocator(String name, UInt64 memory_size, UInt64 kernel_size, int physical_page_size = 4096) : m_name(name),
                                                                                   m_memory_size(memory_size),
                                                                                   m_kernel_size(kernel_size),
                                                                                      physical_page_size(physical_page_size)
    {
        kernel_start_address = 0;
        kernel_end_address = kernel_size * 1024 * 1024;
    };

    virtual ~PhysicalMemoryAllocator() {};
    // Returns <physical page, physical_page_size>
    virtual std::pair<UInt64,UInt64> allocate(UInt64 size, UInt64 address = 0, UInt64 core_id = -1, bool is_pagetable_allocation = false) = 0;
    virtual std::vector<Range> allocate_ranges(IntPtr start_va, IntPtr end_va, int app_id) = 0;
    virtual void deallocate(UInt64 address, UInt64 core_id) = 0;
    virtual void fragment_memory() = 0;
    virtual void enablePageCache(unsigned) { throw std::runtime_error("revimap_detailed PCP unsupported allocator"); }
    virtual RevimapFault::PageCache::Stats *pageCacheStats() { return nullptr; }


    UInt64 reserveKernelMetadata(UInt64 bytes) {
        if(kernel_start_address || !bytes || bytes%physical_page_size || bytes>kernel_end_address)
            throw std::runtime_error("revimap_detailed: metadata backing exhausted or reserved after tables");
        kernel_metadata_floor=bytes;kernel_start_address=bytes;return 0;
    }
    template<typename F> void reportKernelBacking(F f) {
        f("kernel_used_bytes",&kernel_start_address);f("kernel_reserved_bytes",&kernel_end_address);
    }
    virtual UInt64 handle_page_table_allocations(UInt64 bytes)
    {
        if(kernel_metadata_floor && (kernel_start_address>kernel_end_address || bytes>kernel_end_address-kernel_start_address))
            throw std::runtime_error("revimap_detailed: kernel backing exhausted");
        UInt64 temp = kernel_start_address;
        kernel_start_address += bytes; // This function is useful mainly for the page table allocation in the HDC, HT and Elastic Cuckoo Hash Table; For Radix we can invoke the conventional allocator directly
        return temp/physical_page_size;
    }

    virtual void handle_page_table_deallocations(UInt64 bytes)
    {
        if(kernel_metadata_floor && (kernel_start_address<kernel_metadata_floor || bytes>kernel_start_address-kernel_metadata_floor))
            throw std::runtime_error("revimap_detailed: table rollback overlaps metadata");
        kernel_start_address -= bytes;
    }


    virtual UInt64 handle_fine_grained_page_table_allocations(UInt64 bytes)
    {
        if(kernel_metadata_floor && (kernel_start_address>kernel_end_address || bytes>kernel_end_address-kernel_start_address))
            throw std::runtime_error("revimap_detailed: kernel backing exhausted");
        UInt64 temp = kernel_start_address;
        kernel_start_address += bytes; // This function is useful mainly for the page table allocation in the HDC, HT and Elastic Cuckoo Hash Table; For Radix we can invoke the conventional allocator directly
        return temp;
    }
    String getName() { return m_name; }

    UInt64 getKernelStartAddress() { return kernel_start_address; }
    UInt64 getKernelEndAddress() const { return kernel_end_address; }

    int getPhysicalPageSize() { return physical_page_size; }
    
protected:
    String m_name;
    UInt64 m_memory_size; // in mbytes
    UInt64 kernel_start_address;
    UInt64 kernel_metadata_floor=0;
    UInt64 kernel_end_address;
    UInt64 m_kernel_size; // in mbytes
    UInt64 physical_page_size;

    
};
