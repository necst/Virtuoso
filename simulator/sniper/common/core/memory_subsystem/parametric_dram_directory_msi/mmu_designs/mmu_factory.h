#pragma once
#include "simulator.h"
#include "mimicos.h"
#include "revimapos.h"
#include "mmu.h"
#include "mmu_base.h"
#include "mmu_pomtlb.h"
#include "mmu_range.h"
#include "mmu_utopia.h"
#include "mmu_spec.h"
#include "mmu_virt.h"
#include "mmu_revimap.h"
#include "mmu_radix64_optional.h"
#include "config.hpp"


namespace ParametricDramDirectoryMSI
{
    class MMUFactory
    {
    public:
        static MemoryManagementUnitBase *createMemoryManagementUnit(String type, Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, String name, MemoryManagementUnitBase *nested_mmu = nullptr)
        {
            if (TLBHierarchy::matchedEnabled() && type != "default" && type != "virt" &&
                type != "revimap" && type != "radix64_optional")
                throw std::runtime_error("Matched TLB profile is unsupported for this MMU type");
            if (type == "radix64_optional") return new MemoryManagementUnitRadix64Optional(core,memory_manager,shmem_perf_model,name,nested_mmu);
			String os_name;
			if (Sim()->isRevimapRunning())
				os_name = Sim()->getRevimapOS()->getName();
			else
				os_name = Sim()->getMimicOS()->getName();

			String allocator_name = Sim()->getCfg()->getString("perf_model/"+os_name+"/memory_allocator_name");
            int physical_page_size_bits = Sim()->getCfg()->getInt("perf_model/"+allocator_name+"/physical_page_size_bits");	

			if (type == "default") // Baseline MMU design
			{
				return new MemoryManagementUnit(core, memory_manager, shmem_perf_model, name, nested_mmu, physical_page_size_bits);
			}
			else if (type == "utopia") // Kanellopoulos et al. MICRO 2023
			{
				return new MemoryManagementUnitUtopia(core, memory_manager, shmem_perf_model, name, nested_mmu);
			}
			else if (type == "pomtlb") // Zu et al. ISCA 2017
			{
				return new MemoryManagementUnitPOMTLB(core, memory_manager, shmem_perf_model, name, nested_mmu);
			}
			else if (type == "spec") // SpecTLB ISCA 2011
			{
				return new MemoryManagementUnitSpec(core, memory_manager, shmem_perf_model, name, nested_mmu);
			}
			else if (type == "range") // Karakostas et al. ISCA 2015
			{
				return new RangeMMU(core, memory_manager, shmem_perf_model, name, nested_mmu);
			}
			else if (type == "virt") // Baseline virtualized MMU design
			{
				return new MemoryManagementUnitVirt(core, memory_manager, shmem_perf_model, name, nested_mmu, physical_page_size_bits);
			}
			else if (type == "revimap")
			{
				return new MemoryManagementUnitRevimap(core, memory_manager, shmem_perf_model, name, nested_mmu);
			}
			else
			{
				std::cerr << "Invalid MMU type: " << type << std::endl;
				abort();
			}
		}
	};
}
