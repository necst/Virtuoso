#pragma once

#include <vector>
#include <tuple>
#include <string>
#include <fstream>
#include <iostream>
#include "fixed_types.h"
#include "vma.h"

class ParametricBuddy{

public:

    ParametricBuddy(int memory_size, int max_order, int kernel_size, int physical_page_size, int physical_large_page_size, String frag_type);
    void fragmentMemory(double target_fragmentation);
    UInt64 allocate(UInt64 size, UInt64 address, UInt64 core_id);
    std::pair<IntPtr,int> allocate_contiguous(UInt64 size, UInt64 core_id);
    std::tuple<UInt64, UInt64, bool, UInt64> reserve_2mb_page(UInt64 address, UInt64 core_id);
    void free(UInt64 start, UInt64 end);
    void freeCoalesced(UInt64 start, UInt64 pages); // Used only by opt-in ReviMAPOS PCP.

    double getAverageSizeRatio();
    double getLargePageRatio();
    int getFreePages() { return m_free_pages; }
    int getTotalPages() { return m_total_pages; }

    


private: 
    int m_memory_size;
    int m_max_order;
    int m_kernel_size;
    int m_physical_page_size;
    int m_physical_large_page_size;
    int m_large_to_small_ratio;
    String m_frag_type;
    double m_frag_factor;

    UInt64 m_total_pages;
    UInt64 m_free_pages;
    std::ofstream log_file;
    std::string log_file_name;

    std::vector<std::vector<std::tuple<UInt64, UInt64, bool, UInt64>>> free_list;

    double (ParametricBuddy::*frag_fun)();

};
