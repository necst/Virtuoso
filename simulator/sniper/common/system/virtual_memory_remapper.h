#pragma once

#include <cstdint>
#include <array>
#include <string>
#include <vector>
#include <mutex>
#include <fstream>
#include <iostream>
#include <utility>
#include <functional>
#include <memory>
#include "optional_radix_model.h"
#include "revimap_fault_protocol.h"


class VirtualMemoryRemapper
{

    enum MapType
    {
        MAP_TYPE_NONE = 0,
        MAP_TYPE_EXE,
        MAP_TYPE_LIB,
        MAP_TYPE_STACK,
        MAP_TYPE_HEAP,
        MAP_TYPE_ANON,
        MAP_TYPE_SYSTEM, // [vsyscall] and similar
        MAP_TYPE_DEVICE,
        MAP_TYPE_FILE,
    };

    enum Perms
    {
        PROT_NONE = 0,
        PROT_READ = 1,
        PROT_WRITE = 2,
        PROT_EXEC = 4,
        PROT_SHARED = 8,
        PROT_PRIVATE = 16,
    };

    enum class Backing { Unknown, Anonymous, File };
    struct Reservation { uint64_t begin, end; };
    struct Map
    {
        MapType  type;
        uint32_t perms;
        uint64_t start;
        uint64_t end;
        uint64_t offset;
        std::string name;
        uint64_t remapped_start;
        bool fixed_address;
        Backing backing = Backing::Unknown;
        bool eligibility_known = true;
        uint64_t inode = 0;
        std::string device;
        std::shared_ptr<Reservation> reservation;

        void print() const
        {
            std::cout << std::hex << "Map: " << start << "-" << end << " " << (end - start) << " " << offset << " " << name << " remapped to " << remapped_start << std::dec << std::endl;
        } 
    };

private:
    uint64_t m_fault_generation = 0;
    bool m_enabled;
    uint64_t coarseGranule(uint64_t address) const;
    bool m_optional_mode;
    bool m_offline_mode;
    std::function<void(uint64_t,uint64_t,uint64_t,uint64_t)> m_move;
    std::function<void(uint64_t,uint64_t,bool,unsigned)> m_change;
    std::vector<std::pair<uint64_t,uint64_t>> m_holes;
    uint64_t effective_start(const Map &map) const;
    void optional_change(uint64_t start, uint64_t end, bool unmap, unsigned perms);
    void place_mmap(Map &map);
    void check_placement(uint64_t base, uint64_t size, const Map *ignore,
                         const std::shared_ptr<Reservation> &owner = {}) const;
    void extend_reservation(const Map &map, uint64_t end);
    void apply_brk(uint64_t request, uint64_t result, const std::string &details);
    bool m_break_known = false, m_heap_anchor_known = false;
    uint64_t m_program_break = 0, m_heap_origin = 0, m_heap_translation = 0;

    std::vector<Map> m_maps; // recorded VMAs / pointer placement
    std::vector<Map> m_coarse_placement_history; // translate lifecycle gaps after ignored partial unmap
    std::vector<Map> m_modeled_coarse_maps; // modeled permissions/backing, in remapped VA coordinates
    void rememberCoarseMetadata();
    std::recursive_mutex m_lock;

    std::string m_executable_name;

    uint64_t m_virtual_memory_bit_size;
    uint64_t m_physical_page_bit_size;

    std::string m_mmap_tracking_file_name;
    std::fstream m_mmap_tracking_file;

    
    // bit 55 must be set to 1
    uint64_t segment_57_base = (1ULL << 55);
    uint64_t segment_57_page_size = (1ULL << 21); // 2MB
    bool strategy_1_enabled = true; 

    // bit 62 must be set to 1
    uint64_t segment_64_base = (1ULL << 62);
    bool strategy_2_enabled = true;

    // remap heap to 57 bits
    bool strategy_3_enabled = false;

    // remap everything to 16k pages
    uint64_t segment_16k_base = (1ULL << 57);
    uint64_t segment_16k_page_size = (1ULL << 14); // 16KB
    bool strategy_4_enabled = false;

    // remap vm allocations to the 2mb segment
    bool strategy_5_enabled = false;
    uint64_t strategy_5_base = (1ULL << 55); // 2MB segment

    // remap large allocations to the 64KB segment
    uint64_t segment_64k_base = (1ULL << 53);
    uint64_t segment_64k_page_size = (1ULL << 16); // 64KB
    bool strategy_6_enabled = false;

    // remap heap to the 64KB segment
    bool strategy_7_enabled = false;

    // remap executable to the 64-bit segment
    bool strategy_8_enabled = false;

    // remap 64-bit-segment maps using randomized page-aligned bases
    bool strategy_9_enabled = false;
    uint64_t strategy_9_seed = 1;
    uint64_t strategy_9_rng_state = 1;
    uint32_t strategy_9_max_retries = 256;

    // Track allocated ranges in the 64-bit segment as [start, end)
    std::vector<std::weak_ptr<Reservation>> segment_64_reservations;
    uint64_t strategy_9_min_address = 0;
    uint64_t strategy_9_growth_reserve_bytes = 2ULL * 1024 * 1024;

    bool map_at_base_exists(uint64_t base);
    bool map_at_addr_exists(uint64_t addr);
    Map& get_map_at_addr(uint64_t addr);
    Map& get_map_at_base(uint64_t base);
    Map& get_first_map_of_file(const std::string& file_name);
    void insert_map(Map map);

    Map parse_vma_details(const std::string& line);
    void parse_brk(uint64_t expected_request);
    void parse_mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, uint32_t fd, uint64_t offset);
    void parse_munmap();
    void parse_mremap();

    void fixup_extended_map(Map &map, uint64_t requested_size);

    void remap_mmaped_map(Map &map);
    uint64_t next_strategy_9_random();
    std::shared_ptr<Reservation> get_random_64_segment_base(uint64_t used_bytes);
    bool is_64_segment_range_free(uint64_t start, uint64_t end,
                                 const std::shared_ptr<Reservation> &ignore = {}) const;

    uint64_t get_max_userland_address() const
    {
        // userland addresses have the highest bit set to 0
        return (1ULL << (m_virtual_memory_bit_size - 1)) - 1;
    }

    uint64_t get_physical_page_size() const
    {
        return 1ULL << m_physical_page_bit_size;
    }

public:
    void applyOfflineMapping(unsigned call, const std::array<uint64_t,6>& args, uint64_t result);
    void setMoveCallback(std::function<void(uint64_t,uint64_t,uint64_t,uint64_t)> fn) { m_move=fn; }
    VirtualMemoryRemapper(bool enabled, uint64_t virtual_memory_bit_size, uint64_t physical_page_bit_size, std::string mmap_tracking_file_name);
    ~VirtualMemoryRemapper();

    void mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, uint32_t fd, uint64_t offset);
    void munmap(uint64_t addr, uint64_t len);
    void mremap(uint64_t addr, uint64_t old_len, uint64_t new_len, uint32_t flags, uint64_t new_addr);
    void brk(uint64_t brk);
    uint64_t remap_simple_address(uint64_t address);

    uint64_t remap_address(uint64_t addr);
    
    void dump_maps();
    bool optionalMode() const { return m_optional_mode; }
    void setChangeCallback(std::function<void(uint64_t,uint64_t,bool,unsigned)> fn) { m_change = fn; }
    void modeledLifecycle(uint64_t start,uint64_t end,bool unmap,unsigned permissions);
    void modeledMove(uint64_t from,uint64_t old_size,uint64_t to,uint64_t new_size);
    RevimapFault::Metadata faultMetadata(uint64_t address, RevimapFault::Access access);
    OptionalRadix::Eligibility eligibility(uint64_t address);
    void mprotect(uint64_t addr, uint64_t len, uint32_t prot);


};
