#pragma once

#include "subsecond_time.h"
#include "fixed_types.h"

namespace ParametricDramDirectoryMSI
{
    struct TranslationStats
    {
        UInt64 num_translations;
        UInt64 page_faults;
        UInt64 page_table_walks;
        SubsecondTime total_walk_latency;
        SubsecondTime total_translation_latency;
        SubsecondTime total_tlb_latency;
        SubsecondTime total_fault_latency;
        SubsecondTime walker_is_active;
        SubsecondTime *tlb_latency_per_level;
        UInt64 *tlb_hit_page_sizes; 
    };
}