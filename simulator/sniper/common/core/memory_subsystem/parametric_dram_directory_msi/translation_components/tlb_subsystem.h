#pragma once
#ifndef TLB_SUBSYSTEM_H
#define TLB_SUBSYSTEM_H

#include "tlb.h"
#include "tlb_prefetcher_base.h"
#include "pagesize_predictor_base.h"

namespace ParametricDramDirectoryMSI
{

	typedef std::vector<std::vector<TLB *>> TLBSubsystem;

	class TLBHierarchy
	{

	private:
		std::vector<std::vector<TLB *>> tlbLevels;
		std::vector<std::vector<TLB *>> data_path;
		std::vector<std::vector<TLB *>> instruction_path;
		PageSizePredictorBase *page_size_predictor;
		int numLevels;
		bool matched = false;
		// int *page_size_list;
		int page_sizes;
		int numTLBsPerLevel;

		std::vector<std::vector<ComponentLatency>> tlb_latencies;

	public:
		bool prefetch_enabled;
		TLBHierarchy(String mmu_name, Core *core, MemoryManager *memory_manager, ShmemPerfModel *shmem_perf_model, bool walk_only = false);
		~TLBHierarchy();
        static bool matchedEnabled();
        static std::shared_ptr<TLBHierarchy> sharedMatched(String domain, Core*, MemoryManager*, ShmemPerfModel*);
        bool isMatched() const { return matched; }
        void refillMatched(IntPtr address, IntPtr ppn, int bits, bool instruction,
                           int hit_level, SubsecondTime time, bool count, Core::lock_signal_t lock);
        void clearMatched();
        void checkEpoch();
        UInt64 epoch=0;
		TLBSubsystem getTLBSubsystem() { checkEpoch(); return tlbLevels; }
		TLBSubsystem getDataPath() { checkEpoch(); return data_path; }
		TLBSubsystem getInstructionPath() { checkEpoch(); return instruction_path; }
		bool isPrefetchEnabled() { return prefetch_enabled; }
		int getNumLevels() { return numLevels; }
		int predictPagesize(IntPtr eip);
		void predictionResult(IntPtr eip, bool success);
	};

}

#endif