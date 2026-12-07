
#pragma once
#include "pagetable.h"

namespace ParametricDramDirectoryMSI
{

	class PageTableRadixParametric : public PageTable
	{

	private:
		struct PTFrame;

		struct PTE
		{
			bool valid; // Valid bit
			IntPtr ppn; // Physical page number
		};

		struct PTEntry
		{
			bool is_pte; // Whether the entry is a PTE or a pointer to the next level of the page table
			union
			{
				PTE translation;
				PTFrame *next_level;
			} data; // Stores whether the entry is a PTE or a pointer to the next level of the page table
		};

		struct PTFrame
		{
			PTEntry *entries;	 // 512 entries, 4KB page table frames
			IntPtr emulated_ppn; // Address of the frame in the physical memory (this is emulated)
		};

		typedef struct PTFrame PT;

		PT *root;		                 // Root of the radix tree
		int levels;		                 // Number of levels in the radix tree
		std::vector<int> m_frame_sizes;  // Frame size for each level (512-512-512-512)
		std::vector<int> m_level_bits;   // Bit width of each level (9-9-9-9)
		std::vector<int> m_level_bases;  // Base of each level (12-21-30-39)
		int m_physical_page_size;        // Physical page size (4KB)

		std::ofstream log_file; // Log file for the page table
		std::string log_file_name;

		struct Stats
		{
			UInt64 page_table_walks;
			UInt64 ptw_num_cache_accesses; // Number of cache accesses for page table walks
			UInt64 pf_num_cache_accesses;  // Number of cache accesses for page faults
			UInt64 page_faults;
			UInt64 *page_size_discovery; // Number of times each page size is discovered
			UInt64 allocated_frames;	 // Number of frames allocated for the page table
		} stats;

		IntPtr getOffset(IntPtr address, int level);
		int getFrameSize(int level);
		int getPageSize(int level);

	public:
		PageTableRadixParametric(int core_id, String name, String type, int page_sizes, int *page_size_list, int levels, std::vector<int> frame_sizes, std::vector<int> level_bits, std::vector<int> level_bases, bool is_guest = false);
		unsigned faultTableFrameBytes() override { return 8 * *std::max_element(m_frame_sizes.begin(),m_frame_sizes.end()); }
		PTWResult faultProbe(IntPtr address) override;
		bool resident(IntPtr address) override;
		PTWResult initializeWalk(IntPtr address, bool count, bool is_prefetch = false, bool restart_walk = false);
		int updatePageTableFrames(IntPtr address, IntPtr core_id, IntPtr ppn, int page_size, std::vector<UInt64> frames);
		void deletePage(IntPtr address);
		IntPtr getPhysicalSpace(int size);
		String getType() { return "radix_parametric"; };
		int getMaxLevel() { return levels; };
	};
}
