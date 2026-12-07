#pragma once

#include "physical_memory_allocator.h"
#include "parametric_buddy_allocator.h"
#include "rangelb.h"

#include <bitset>
#include <fstream>
#include <map>
#include <vector>

class ReservationAllocator : public PhysicalMemoryAllocator
{
public:
    ReservationAllocator(String name,
                         int memory_size,
                         int max_order,
                         int kernel_size,
                         int physical_page_size,
                         int physical_large_page_size,
                         String frag_type);
    ~ReservationAllocator();

    std::pair<UInt64, UInt64> allocate(UInt64 size, UInt64 address = 0, UInt64 core_id = -1, bool is_pagetable_allocation = false) override;
    UInt64 givePageFast(UInt64 size, UInt64 address = 0, UInt64 core_id = -1);
    std::vector<Range> allocate_ranges(IntPtr start_va, IntPtr end_va, int app_id) override;
    void deallocate(UInt64 address, UInt64 core_id) override;
    void fragment_memory() override;

    UInt64 getFreePages() const;
    UInt64 getTotalPages() const;
    double getAverageSizeRatio();
    double getLargePageRatio();

    struct
    {
        UInt64 used_64k_pages;
        UInt64 used_4k_pages;
        UInt64 wasted_bytes_in_split_64k;
        UInt64 total_64k_reservations_created;
        UInt64 total_64k_reservations_released;
        UInt64 total_split_allocations;
        UInt64 total_large_allocations;
    } stats;

    std::ofstream log_file;
    std::string log_file_name;

private:
    static constexpr UInt64 kSplitSlots = 16;

    struct SplitReservation
    {
        UInt64 base_ppn;
        std::bitset<kSplitSlots> used_slots;
        UInt64 used_slot_count;
    };

    struct AllocationRecord
    {
        bool is_split;
        UInt64 split_base_ppn;
        UInt64 split_slot_start;
        UInt64 split_slot_count;
        UInt64 buddy_end_ppn;
        UInt64 buddy_64k_pages;
    };

    bool findContiguousSlots(const std::bitset<kSplitSlots> &used_slots, UInt64 needed_slots, UInt64 &slot_start) const;
    UInt64 roundUp(UInt64 value, UInt64 align) const;
    UInt64 pageBits(UInt64 bytes) const;

    ParametricBuddy *buddy_allocator;

    UInt64 m_reservation_bytes;
    UInt64 m_subpage_bytes;
    UInt64 m_subpages_per_reservation;
    UInt64 m_ppn_per_subpage;
    UInt64 m_ppn_per_reservation;

    std::map<UInt64, SplitReservation> m_split_reservations;
    std::map<UInt64, AllocationRecord> m_active_allocations;
};
