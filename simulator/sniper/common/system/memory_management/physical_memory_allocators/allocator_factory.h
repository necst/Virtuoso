#pragma once
#include "baseline_allocator.h"
#include "parametric_baseline_allocator.h"
#include "reservation_allocator.h"
#include "reserve_thp.h"
#include "simulator.h"
#include "config.hpp"
#include "physical_memory_allocator.h"
#include "utopia.h"

class AllocatorFactory
{
public:
    static PhysicalMemoryAllocator* createAllocator(String mimicos_name, bool is_guest = false){

        String allocator_name = Sim()->getCfg()->getString("perf_model/"+mimicos_name+"/memory_allocator_name");
        String allocator_type = Sim()->getCfg()->getString("perf_model/"+mimicos_name+"/memory_allocator_type");

        int memory_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/memory_size");
        int kernel_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/kernel_size");

        std::cout << "[MimicOS] Kernel size in MB: " << kernel_size << std::endl;

        if (allocator_type == "baseline"){ // Baseline allocator that uses a buddy system
 
            String frag_type = Sim()->getCfg()->getString("perf_model/"+allocator_name+"/frag_type");
            int max_order = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/max_order");
            return new BaselineAllocator(allocator_name, memory_size, max_order, kernel_size, frag_type);
        }
        else if (allocator_type == "parametric_baseline")
        {
            String frag_type = Sim()->getCfg()->getString("perf_model/"+allocator_name+"/frag_type");
            int max_order = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/max_order");
            int physical_page_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/physical_page_size");
            int physical_large_page_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/physical_large_page_size");
            return new ParametricBaselineAllocator(allocator_name, memory_size, max_order, kernel_size, physical_page_size, physical_large_page_size, frag_type);
        }
        else if (allocator_type == "reservation_allocator")
        {
            String frag_type = Sim()->getCfg()->getString("perf_model/"+allocator_name+"/frag_type");
            int max_order = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/max_order");
            int physical_page_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/physical_page_size");
            int physical_large_page_size = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/physical_large_page_size");
            return new ReservationAllocator(allocator_name, memory_size, max_order, kernel_size, physical_page_size, physical_large_page_size, frag_type);
        }
        else if (allocator_type == "reserve_thp"){ // Based on FreeBSD's reservation-based THP allocator

            String frag_type = Sim()->getCfg()->getString("perf_model/"+allocator_name+"/frag_type");
            int max_order = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/max_order");
            float threshold_for_promotion = Sim()->getCfg()->getFloat("perf_model/"+allocator_name+"/threshold_for_promotion");
            return new ReservationTHPAllocator(allocator_name, memory_size, max_order,kernel_size,frag_type, threshold_for_promotion);

        }
        else if (allocator_type == "utopia"){ // Based on [Kanellopoulos+  MICRO '23]

            String frag_type = Sim()->getCfg()->getString("perf_model/"+allocator_name+"/frag_type");
            int max_order = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/max_order");
            return new Utopia(allocator_name, memory_size, max_order, kernel_size, frag_type, is_guest);

        } else {
            std::cout << "[Sniper] Allocator not found" << std::endl;
            return nullptr;
        }
    }
};
