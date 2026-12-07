#pragma once
#include "simulator.h"
#include "mimicos.h"
#include "mmu_revimap_submmu_base.h"
#include "mmu_revimap_submmu.h"
#include "mmu_revimap_hashed_submmu.h"
#include "config.hpp"


namespace ParametricDramDirectoryMSI
{
    class ReviMapSubMMUFactory
    {
    public:
        static RevimapSubMemoryManagementUnitBase *createReviMapMemoryManagementUnit(String type, Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, std::string name, bool is_guest)
        {
            if (TLBHierarchy::matchedEnabled() && type != "default")
                throw std::runtime_error("Matched TLB profile requires the default REVIMAP sub-MMU");
            String _name(name.c_str());
            int physical_page_size_bits = Sim()->getCfg()->getInt("perf_model/revimap/" + _name + "/physical_page_size_bits");	

			if (type == "default") // Baseline MMU design
			{
				return new RevimapSubMemoryManagementUnit(core, memory_manager, shmem_perf_model, _name, physical_page_size_bits, is_guest);
			}
			else if (type == "hashed")
			{
				return new RevimapHashedSubMemoryManagementUnit(core, memory_manager, shmem_perf_model, _name, physical_page_size_bits);
			}
			else
			{
				std::cerr << "Invalid MMU type: " << type << std::endl;
				abort();
			}
		}
	};
}
