#include "reservation_allocator.h"

#include "config.hpp"
#include "simulator.h"
#include "stats.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <utility>

ReservationAllocator::ReservationAllocator(String name,
                                           int memory_size,
                                           int max_order,
                                           int kernel_size,
                                           int new_physical_page_size,
                                           int physical_large_page_size,
                                           String frag_type)
    : PhysicalMemoryAllocator(name, memory_size, kernel_size, new_physical_page_size)
{
    m_subpage_bytes = 4096;
    m_reservation_bytes = static_cast<UInt64>(physical_large_page_size);

    assert(m_reservation_bytes == 65536 && "ReservationAllocator expects a 64KB reservation size");
    assert(m_subpage_bytes == 4096 && "ReservationAllocator expects 4KB subpages");
    assert(m_reservation_bytes % m_subpage_bytes == 0);
    assert(m_subpage_bytes % physical_page_size == 0);
    assert(m_reservation_bytes % physical_page_size == 0);

    m_subpages_per_reservation = m_reservation_bytes / m_subpage_bytes;
    assert(m_subpages_per_reservation == kSplitSlots);

    m_ppn_per_subpage = m_subpage_bytes / physical_page_size;
    m_ppn_per_reservation = m_reservation_bytes / physical_page_size;

    log_file_name = "reservation_allocator.log";
    log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
    log_file.open(log_file_name.c_str(), std::ios::out | std::ios::app);

    buddy_allocator = new ParametricBuddy(memory_size, max_order, kernel_size, physical_page_size, physical_large_page_size, frag_type);

    stats.used_64k_pages = 0;
    stats.used_4k_pages = 0;
    stats.wasted_bytes_in_split_64k = 0;
    stats.total_64k_reservations_created = 0;
    stats.total_64k_reservations_released = 0;
    stats.total_split_allocations = 0;
    stats.total_large_allocations = 0;

    registerStatsMetric(name, 0, "used_64k_pages", &stats.used_64k_pages);
    registerStatsMetric(name, 0, "used_4k_pages", &stats.used_4k_pages);
    registerStatsMetric(name, 0, "wasted_bytes_in_split_64k", &stats.wasted_bytes_in_split_64k);
    registerStatsMetric(name, 0, "total_64k_reservations_created", &stats.total_64k_reservations_created);
    registerStatsMetric(name, 0, "total_64k_reservations_released", &stats.total_64k_reservations_released);
    registerStatsMetric(name, 0, "total_split_allocations", &stats.total_split_allocations);
    registerStatsMetric(name, 0, "total_large_allocations", &stats.total_large_allocations);
}

ReservationAllocator::~ReservationAllocator()
{
    delete buddy_allocator;
}

bool ReservationAllocator::findContiguousSlots(const std::bitset<kSplitSlots> &used_slots, UInt64 needed_slots, UInt64 &slot_start) const
{
    if (needed_slots == 0 || needed_slots > kSplitSlots)
        return false;

    for (UInt64 i = 0; i + needed_slots <= kSplitSlots; ++i)
    {
        bool all_free = true;
        for (UInt64 j = 0; j < needed_slots; ++j)
        {
            if (used_slots.test(i + j))
            {
                all_free = false;
                break;
            }
        }

        if (all_free)
        {
            slot_start = i;
            return true;
        }
    }

    return false;
}

UInt64 ReservationAllocator::roundUp(UInt64 value, UInt64 align) const
{
    if (align == 0)
        return value;
    return ((value + align - 1) / align) * align;
}

UInt64 ReservationAllocator::pageBits(UInt64 bytes) const
{
    UInt64 rounded = std::max<UInt64>(bytes, 1);
    return static_cast<UInt64>(std::ceil(std::log2(static_cast<double>(rounded))));
}

std::pair<UInt64, UInt64> ReservationAllocator::allocate(UInt64 bytes, UInt64 address, UInt64 core_id, bool is_pagetable_allocation)
{
    (void)is_pagetable_allocation;

    if (bytes == 0)
    {
        return std::make_pair(static_cast<UInt64>(-1), 0);
    }

    if (bytes < m_reservation_bytes)
    {
        UInt64 needed_slots = roundUp(bytes, m_subpage_bytes) / m_subpage_bytes;
        UInt64 chosen_base = static_cast<UInt64>(-1);
        UInt64 chosen_slot_start = 0;

        for (auto &entry : m_split_reservations)
        {
            if (findContiguousSlots(entry.second.used_slots, needed_slots, chosen_slot_start))
            {
                chosen_base = entry.first;
                break;
            }
        }

        if (chosen_base == static_cast<UInt64>(-1))
        {
            UInt64 new_base_ppn = buddy_allocator->allocate(m_reservation_bytes, address, core_id);
            if (new_base_ppn == static_cast<UInt64>(-1))
            {
                return std::make_pair(static_cast<UInt64>(-1), pageBits(bytes));
            }

            SplitReservation reservation;
            reservation.base_ppn = new_base_ppn;
            reservation.used_slots.reset();
            reservation.used_slot_count = 0;

            m_split_reservations[new_base_ppn] = reservation;
            chosen_base = new_base_ppn;
            chosen_slot_start = 0;

            stats.used_64k_pages += 1;
            stats.total_64k_reservations_created += 1;
            stats.wasted_bytes_in_split_64k += m_reservation_bytes;
        }

        SplitReservation &reservation = m_split_reservations[chosen_base];
        assert(chosen_slot_start + needed_slots <= kSplitSlots);

        for (UInt64 slot = chosen_slot_start; slot < chosen_slot_start + needed_slots; ++slot)
        {
            assert(!reservation.used_slots.test(slot));
            reservation.used_slots.set(slot);
        }

        reservation.used_slot_count += needed_slots;

        UInt64 start_ppn = reservation.base_ppn + chosen_slot_start * m_ppn_per_subpage;
        AllocationRecord record;
        record.is_split = true;
        record.split_base_ppn = reservation.base_ppn;
        record.split_slot_start = chosen_slot_start;
        record.split_slot_count = needed_slots;
        record.buddy_end_ppn = 0;
        record.buddy_64k_pages = 0;

        m_active_allocations[start_ppn] = record;

        stats.used_4k_pages += needed_slots;
        stats.total_split_allocations += 1;

        UInt64 newly_used_bytes = needed_slots * m_subpage_bytes;
        if (stats.wasted_bytes_in_split_64k >= newly_used_bytes)
            stats.wasted_bytes_in_split_64k -= newly_used_bytes;
        else
            stats.wasted_bytes_in_split_64k = 0;

        return std::make_pair(start_ppn, pageBits(needed_slots * m_subpage_bytes));
    }

    UInt64 rounded_bytes = roundUp(bytes, m_reservation_bytes);
    UInt64 base_ppn = buddy_allocator->allocate(rounded_bytes, address, core_id);
    if (base_ppn == static_cast<UInt64>(-1))
    {
        return std::make_pair(static_cast<UInt64>(-1), pageBits(bytes));
    }

    AllocationRecord record;
    record.is_split = false;
    record.split_base_ppn = 0;
    record.split_slot_start = 0;
    record.split_slot_count = 0;
    record.buddy_end_ppn = base_ppn + (rounded_bytes / physical_page_size) - 1;
    record.buddy_64k_pages = rounded_bytes / m_reservation_bytes;

    m_active_allocations[base_ppn] = record;

    stats.used_64k_pages += record.buddy_64k_pages;
    stats.total_large_allocations += 1;

    return std::make_pair(base_ppn, pageBits(bytes));
}

UInt64 ReservationAllocator::givePageFast(UInt64 bytes, UInt64 address, UInt64 core_id)
{
    return buddy_allocator->allocate(bytes, address, core_id);
}

void ReservationAllocator::deallocate(UInt64 region_begin, UInt64 core_id)
{
    (void)core_id;

    auto it = m_active_allocations.find(region_begin);
    if (it == m_active_allocations.end())
    {
        return;
    }

    AllocationRecord record = it->second;

    if (record.is_split)
    {
        auto split_it = m_split_reservations.find(record.split_base_ppn);
        assert(split_it != m_split_reservations.end());

        SplitReservation &reservation = split_it->second;

        for (UInt64 slot = record.split_slot_start; slot < record.split_slot_start + record.split_slot_count; ++slot)
        {
            assert(reservation.used_slots.test(slot));
            reservation.used_slots.reset(slot);
        }

        assert(reservation.used_slot_count >= record.split_slot_count);
        reservation.used_slot_count -= record.split_slot_count;

        assert(stats.used_4k_pages >= record.split_slot_count);
        stats.used_4k_pages -= record.split_slot_count;

        stats.wasted_bytes_in_split_64k += record.split_slot_count * m_subpage_bytes;

        if (reservation.used_slot_count == 0)
        {
            UInt64 reservation_end = reservation.base_ppn + m_ppn_per_reservation - 1;
            buddy_allocator->free(reservation.base_ppn, reservation_end);
            m_split_reservations.erase(split_it);

            assert(stats.used_64k_pages >= 1);
            stats.used_64k_pages -= 1;
            stats.total_64k_reservations_released += 1;

            if (stats.wasted_bytes_in_split_64k >= m_reservation_bytes)
                stats.wasted_bytes_in_split_64k -= m_reservation_bytes;
            else
                stats.wasted_bytes_in_split_64k = 0;
        }
    }
    else
    {
        buddy_allocator->free(region_begin, record.buddy_end_ppn);

        assert(stats.used_64k_pages >= record.buddy_64k_pages);
        stats.used_64k_pages -= record.buddy_64k_pages;
    }

    m_active_allocations.erase(it);
}

std::vector<Range> ReservationAllocator::allocate_ranges(IntPtr start_va, IntPtr end_va, int app_id)
{
    (void)start_va;
    (void)end_va;
    (void)app_id;
    std::vector<Range> ranges;
    return ranges;
}

void ReservationAllocator::fragment_memory()
{
    buddy_allocator->fragmentMemory(Sim()->getCfg()->getFloat("perf_model/" + m_name + "/target_fragmentation"));
}

UInt64 ReservationAllocator::getFreePages() const
{
    return buddy_allocator->getFreePages();
}

UInt64 ReservationAllocator::getTotalPages() const
{
    return buddy_allocator->getTotalPages();
}

double ReservationAllocator::getAverageSizeRatio()
{
    return buddy_allocator->getAverageSizeRatio();
}

double ReservationAllocator::getLargePageRatio()
{
    return buddy_allocator->getLargePageRatio();
}
