#include "virtual_memory_remapper.h"
#include <exception>
#include <stdexcept>
#include <sstream>
#include <sys/syscall.h>
#include "offline_translation_audit.h"
#include <algorithm>
#include <iostream>
#include <sys/mman.h>
#include "simulator.h"
#include "config.hpp"
#include <limits>
#include <cctype>

namespace {
uint64_t checked_end(uint64_t start, uint64_t size) {
    if (size > std::numeric_limits<uint64_t>::max()-start)
        throw std::runtime_error("Remapper address range overflow");
    return start+size;
}
uint64_t page_up(uint64_t value) { return checked_end(value,4095)&~uint64_t(4095); }
bool fixed_mapping(uint64_t flags) { return (flags & (MAP_FIXED | 0x100000 /* MAP_FIXED_NOREPLACE */)) != 0; }
}



VirtualMemoryRemapper::VirtualMemoryRemapper(bool enabled, uint64_t virtual_memory_bit_size, uint64_t physical_page_bit_size, std::string mmap_tracking_file_name):
    m_enabled(enabled),
    m_optional_mode(Sim()->getCfg()->getString("perf_model/mmu/type") == "radix64_optional"),
    m_offline_mode(Sim()->getCfg()->hasKey("traceinput/offline_threads")),
    m_virtual_memory_bit_size(virtual_memory_bit_size),
    m_physical_page_bit_size(physical_page_bit_size),
    m_mmap_tracking_file_name(mmap_tracking_file_name)
{
    m_mmap_tracking_file.open(m_mmap_tracking_file_name, std::ios::in | std::ios::app);
    if (!m_mmap_tracking_file.is_open())
    {
        throw std::runtime_error("Failed to open mmap tracking file");
    }

    // Read the initial state of the mmap tracking file
    std::ifstream mmap_initial_file(m_mmap_tracking_file_name + "_initial");
    if (!mmap_initial_file.is_open())
    {
        throw std::runtime_error("Failed to open mmap initial file");
    }

    std::string line;

    // First line is the executable name
    if (!std::getline(mmap_initial_file, line))
    {
        throw std::runtime_error("Failed to read from mmap initial file");
    }
    m_executable_name = line;

    // Read the rest of the lines
    while (std::getline(mmap_initial_file, line))
    {
        // std::cerr << line << std::endl;
        Map map = parse_vma_details(line);
        map.print();
        m_maps.push_back(map);
    }

    strategy_1_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_1_enabled");
    strategy_2_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_2_enabled");
    strategy_3_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_3_enabled");
    strategy_4_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_4_enabled");
    strategy_5_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_5_enabled");
    strategy_6_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_6_enabled");
    strategy_7_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_7_enabled");
    strategy_8_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_8_enabled");
    strategy_9_enabled = Sim()->getCfg()->getBool("virtual_memory_remapper/strategy_9_enabled");
    strategy_9_seed = static_cast<uint64_t>(Sim()->getCfg()->getInt("virtual_memory_remapper/strategy_9_seed"));
    strategy_9_max_retries = static_cast<uint32_t>(Sim()->getCfg()->getInt("virtual_memory_remapper/strategy_9_max_retries"));

    if (strategy_9_seed == 0)
    {
        strategy_9_seed = 1;
    }
    if (strategy_9_max_retries == 0)
    {
        strategy_9_max_retries = 1;
    }
    strategy_9_rng_state = strategy_9_seed;
    if (m_virtual_memory_bit_size < 1 || m_virtual_memory_bit_size > 64 ||
        m_physical_page_bit_size < 12 || m_physical_page_bit_size >= 63)
        throw std::runtime_error("Invalid remapper address/page width");
    if (Sim()->getCfg()->hasKey("virtual_memory_remapper/strategy_9_growth_reserve_bytes")) {
        auto reserve = Sim()->getCfg()->getInt("virtual_memory_remapper/strategy_9_growth_reserve_bytes");
        if (reserve < 0 || uint64_t(reserve)%get_physical_page_size())
            throw std::runtime_error("S9 growth reserve must be nonnegative and page aligned");
        strategy_9_growth_reserve_bytes = uint64_t(reserve);
    }
    if (strategy_9_enabled) {
        if (m_virtual_memory_bit_size != 64) throw std::runtime_error("S9 requires a 64-bit VA configuration");
        unsigned lower = (strategy_1_enabled || strategy_3_enabled) ? 57 :
                         (strategy_6_enabled || strategy_7_enabled) ? 55 : 48;
        if (!m_optional_mode && Sim()->getCfg()->hasKey("perf_model/revimap/segment_count")) {
            lower=0;bool security=false;
            int count=Sim()->getCfg()->getInt("perf_model/revimap/segment_count");
            for (int i=0;i<count;++i) {
                int width=Sim()->getCfg()->getIntArray("perf_model/revimap/segment_widths",i);
                if (width==64) {security=true;break;}
                if (width<1 || unsigned(width)<=lower || width>=63)
                    throw std::runtime_error("S9 requires ordered lower segments below the user Security range");
                lower=unsigned(width);
            }
            if (!security || !lower) throw std::runtime_error("S9 requires a 64-bit Security segment after lower segments");
        }
        strategy_9_min_address=uint64_t(1)<<lower;
    }
    std::sort(m_maps.begin(),m_maps.end(),[](const Map &a,const Map &b){return a.start<b.start;});
    for (size_t i=1;i<m_maps.size();++i) if(m_maps[i-1].end>m_maps[i].start)
        throw std::runtime_error("Overlapping initial VMA metadata");


    // STRATEGIES:
    // 1: remap large maps to 57-bit 2MB segment
    // 2: remap shared objects to 64-bit segment
    // 3: remap heap to the 57-bit segment
    // 4: remap everything to 16k pages
    // 5: remap everything to the 2mb segment, this is for virtual machines where we have more control over the memory layout
    // 6: remap large maps to 64KB segment
    // 7: remap heap to the 64KB segment
    // 8: move executable to 64-bit segment
    // 9: randomize base address for each map in the 64-bit segment

    // if strategy 3 is enabled, strategy 1 must be enabled, check
    if (strategy_3_enabled && !strategy_1_enabled)
    {
        throw std::runtime_error("VirtualMemoryRemapper: If strategy 3 is enabled, strategy 1 must be enabled");
    }

    // if strategy 5 is enabled, all other strategies must be disabled, check
    // if (strategy_5_enabled)
    // {
    //     if (strategy_1_enabled || strategy_2_enabled || strategy_3_enabled || strategy_4_enabled)
    //     {
    //         throw std::runtime_error("VirtualMemoryRemapper: If strategy 5 is enabled, all other strategies must be disabled");
    //     }
    // }

    // if strategy 6 is enabled, strategy 1 and 3 must be disabled, check
    if (strategy_6_enabled)
    {
        if (strategy_1_enabled || strategy_3_enabled)
        {
            throw std::runtime_error("VirtualMemoryRemapper: If strategy 6 is enabled, strategy 1 and 3 must be disabled");
        }
    }

    // if strategy 7 is enabled, strategy 6 must be enabled, check
    if (strategy_7_enabled && !strategy_6_enabled)
    {
        throw std::runtime_error("VirtualMemoryRemapper: If strategy 7 is enabled, strategy 6 must be enabled");
    }
}

uint64_t VirtualMemoryRemapper::next_strategy_9_random()
{
    // Deterministic 64-bit LCG state step.
    strategy_9_rng_state = strategy_9_rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return strategy_9_rng_state;
}

bool VirtualMemoryRemapper::is_64_segment_range_free(uint64_t start, uint64_t end,
                                                               const std::shared_ptr<Reservation> &ignore) const
{
    for (const auto &weak : segment_64_reservations) if (auto range=weak.lock()) {
        if (range!=ignore && start<range->end && range->begin<end) return false;
    }
    return true;
}

void VirtualMemoryRemapper::check_placement(uint64_t base,uint64_t size,const Map *ignore,
                                            const std::shared_ptr<Reservation> &owner) const
{
    uint64_t end=checked_end(base,size);
    if ((base|size)&4095) throw std::runtime_error("Unaligned remapper placement");
    if (owner && (base<strategy_9_min_address || end>get_max_userland_address()+1))
        throw std::runtime_error("S9 placement outside user Security segment");
    if (!is_64_segment_range_free(base,end,owner)) throw std::runtime_error("Remapped reservation collision");
    for (const auto &v:m_maps) if (&v!=ignore) {
        uint64_t other=effective_start(v),other_end=checked_end(other,v.end-v.start);
        if (base<other_end && other<end) throw std::runtime_error("Remapped VMA collision");
    }
}

void VirtualMemoryRemapper::extend_reservation(const Map &map,uint64_t end)
{
    if (!map.reservation || end<=map.reservation->end) return;
    if (end>get_max_userland_address()+1) throw std::runtime_error("S9 growth crosses user boundary");
    check_placement(map.reservation->end,end-map.reservation->end,nullptr,map.reservation);
    map.reservation->end=end; // Consume headroom; do not silently relocate or replenish it.
}

std::shared_ptr<VirtualMemoryRemapper::Reservation>
VirtualMemoryRemapper::get_random_64_segment_base(uint64_t used_bytes)
{
    const uint64_t page_size=get_physical_page_size();
    const uint64_t limit=get_max_userland_address()+1; // exclusive, leaves bit 63 clear
    const uint64_t reserved=checked_end(used_bytes,strategy_9_growth_reserve_bytes);
    if (!used_bytes || reserved>limit-strategy_9_min_address)
        throw std::runtime_error("S9 mapping and growth reserve do not fit in user Security segment");
    segment_64_reservations.erase(std::remove_if(segment_64_reservations.begin(),segment_64_reservations.end(),
        [](const std::weak_ptr<Reservation>&r){return r.expired();}),segment_64_reservations.end());
    const uint64_t slots=(limit-reserved-strategy_9_min_address)/page_size+1;
    for(uint32_t attempt=0;attempt<strategy_9_max_retries;++attempt) {
        uint64_t base=strategy_9_min_address+(next_strategy_9_random()%slots)*page_size;
        uint64_t end=base+reserved;
        if(!is_64_segment_range_free(base,end)) continue;
        bool collision=false;
        for(const auto &v:m_maps) {
            uint64_t other=effective_start(v);
            if(base<checked_end(other,v.end-v.start) && other<end) {collision=true;break;}
        }
        if(collision) continue;
        auto reservation=std::make_shared<Reservation>(Reservation{base,end});
        segment_64_reservations.push_back(reservation);
        return reservation;
    }
    throw std::runtime_error("S9 could not find a free user Security range");
}

VirtualMemoryRemapper::~VirtualMemoryRemapper()
{
    if (m_mmap_tracking_file.is_open())
    {
        m_mmap_tracking_file.close();
    }
}

VirtualMemoryRemapper::Map VirtualMemoryRemapper::parse_vma_details(const std::string& line)
{
    std::istringstream input(line);
    std::string label,range,permissions,offset,inode;
    Map map{};
    if (!(input>>label>>range>>permissions>>offset>>map.device>>inode) || label!="VMA_DETAILS:")
        throw std::runtime_error("Malformed VMA metadata");
    auto number=[](const std::string &text,int base) {
        if(text.empty() || text[0]=='-' || text[0]=='+') throw std::runtime_error("Malformed VMA number");
        size_t consumed=0;uint64_t n=std::stoull(text,&consumed,base);
        if(consumed!=text.size()) throw std::runtime_error("Malformed VMA number");
        return n;
    };
    auto dash=range.find('-');
    if(dash==std::string::npos) throw std::runtime_error("Malformed VMA range");
    map.start=number(range.substr(0,dash),16);map.end=number(range.substr(dash+1),16);
    map.offset=number(offset,16);map.inode=number(inode,10);
    auto colon=map.device.find(':');
    if(colon==std::string::npos) throw std::runtime_error("Malformed VMA device");
    bool zero_device=number(map.device.substr(0,colon),16)==0;
    zero_device=(number(map.device.substr(colon+1),16)==0) && zero_device;
    if(map.start>=map.end || ((map.start|map.end|map.offset)&4095)) throw std::runtime_error("Malformed VMA extent");
    if(permissions.size()!=4 || (permissions[0]!='r' && permissions[0]!='-') ||
       (permissions[1]!='w' && permissions[1]!='-') || (permissions[2]!='x' && permissions[2]!='-') ||
       (permissions[3]!='p' && permissions[3]!='s')) throw std::runtime_error("Malformed VMA permissions");
    map.perms=(permissions[0]=='r'?PROT_READ:0)|(permissions[1]=='w'?PROT_WRITE:0)|
              (permissions[2]=='x'?PROT_EXEC:0)|(permissions[3]=='p'?PROT_PRIVATE:PROT_SHARED);
    std::getline(input,map.name);
    map.name.erase(0,map.name.find_first_not_of(" \t"));
    if(!map.name.empty()) map.name.erase(map.name.find_last_not_of(" \t\r")+1);
    bool stack=map.name=="[stack]";
    if(map.name.size()>8 && map.name.compare(0,7,"[stack:")==0 && map.name.back()==']')
        stack=std::all_of(map.name.begin()+7,map.name.end()-1,[](unsigned char c){return std::isdigit(c);});
    bool heap=map.name=="[heap]";
    bool named_anon=map.name.compare(0,6,"[anon:")==0 && map.name.back()==']';
    map.backing=(map.inode || !zero_device) ? Backing::File :
        (map.name.empty() || heap || stack || named_anon) ? Backing::Anonymous : Backing::Unknown;
    if(map.name==m_executable_name) map.type=MAP_TYPE_EXE;
    else if(heap && map.backing==Backing::Anonymous) map.type=MAP_TYPE_HEAP;
    else if(stack && map.backing==Backing::Anonymous) map.type=MAP_TYPE_STACK;
    else if(map.name=="[vsyscall]" || map.name=="[vvar]" || map.name=="[vvar_vclock]" || map.name=="[vdso]") map.type=MAP_TYPE_SYSTEM;
    else if(map.backing==Backing::File && (map.name.find(".so")!=std::string::npos || map.name.find("/usr/lib")==0)) map.type=MAP_TYPE_LIB;
    else if(map.name.find("/dev/")==0) map.type=MAP_TYPE_DEVICE;
    else if(map.backing==Backing::Anonymous) map.type=MAP_TYPE_ANON;
    else if(map.backing==Backing::File) map.type=MAP_TYPE_FILE;
    else map.type=MAP_TYPE_NONE;
    return map;
}

bool VirtualMemoryRemapper::map_at_base_exists(uint64_t base)
{
    for (auto& map : m_maps)
    {
        if (base == map.start)
        {
            return true;
        }
    }
    return false;
}

bool VirtualMemoryRemapper::map_at_addr_exists(uint64_t addr)
{
    for (auto& map : m_maps)
    {
        if (addr >= map.start && addr < map.end)
        {
            return true;
        }
    }
    return false;
}

VirtualMemoryRemapper::Map& VirtualMemoryRemapper::get_map_at_addr(uint64_t addr)
{
    for (auto& map : m_maps)
    {
        if (addr >= map.start && addr < map.end)
        {
            return map;
        }
    }

    // std::cerr << "get_map_at_addr: Address " << std::hex << addr << " not found in any map" << std::endl;

    throw std::runtime_error("get_map_at_addr: Address not found in any map");
}

VirtualMemoryRemapper::Map& VirtualMemoryRemapper::get_map_at_base(uint64_t base)
{
    for (auto& map : m_maps)
    {
        if (base == map.start)
        {
            return map;
        }
    }

    throw std::runtime_error("get_map_at_base: Address not found in any map");
}

VirtualMemoryRemapper::Map& VirtualMemoryRemapper::get_first_map_of_file(const std::string& file_name)
{
    for (auto& map : m_maps)
    {
        if (map.name == file_name)
        {
            return map;
        }
    }

    throw std::runtime_error("get_first_map_of_file: Address not found in any map");
}

void VirtualMemoryRemapper::insert_map(VirtualMemoryRemapper::Map map)
{
    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        if (map.end <= map.start || (map.start & 4095) || (map.end & 4095))
            throw std::runtime_error("radix64_optional: malformed VMA");
        // Preserve both surviving fragments and their translated bases.
        optional_change(map.start, map.end, true, 0);
        uint64_t base = effective_start(map);
        check_placement(base,map.end-map.start,nullptr,map.reservation);
        extend_reservation(map,checked_end(base,map.end-map.start));
        m_maps.push_back(map);
        std::sort(m_maps.begin(),m_maps.end(),[](const Map&a,const Map&b){return a.start<b.start;});
        return;
    }
    // we keep the maps sorted by start address
    // mmap allocation on Linux works like this:
    // 1. first, a large region is mmapped
    // 2. then, the mmap syscall is used to further split the region
    // 3. each mmap syscall after the first one specifies a fixed address to do so
    // we must be able to handle this, so for insertion, is the map is at a fixed address,
    // we must check for collisions with existing maps, and if so, we must split the existing map
    // if the map is not at a fixed address, we must check for collisions with existing maps
    // and abort if there is a collision

    // mmap behavior on linux is destructive
    std::vector<Map> overlaps;

    // we find any map that overlaps with the new insertion, temporarily remove it
    for (auto it = m_maps.begin(); it != m_maps.end();)
    {
        // range overlap check
        if (it->start < map.end && it->end > map.start)
        {
            overlaps.push_back(*it);
            it = m_maps.erase(it);
        }
        else
        {
            ++it;
        }
    }

    // we insert this map, sorted by start address
    bool inserted = false;
    for (auto it = m_maps.begin(); it != m_maps.end(); ++it)
    {
        if (map.start < it->start)
        {
            m_maps.insert(it, map);
            inserted = true;
            break;
        }
    }

    if (!inserted)
    {
        m_maps.push_back(map);
    }

    // now we need to handle the overlaps
    for (auto& overlap : overlaps)
    {
        // if the overlap is covered by the new map, we don't need to do anything
        if (overlap.start >= map.start && overlap.end <= map.end)
        {
            continue;
        }

        // if the overlap starts before the new map and ends in the new map, we need to terminate it
        else if (overlap.start < map.start && overlap.end > map.start)
        {
            overlap.end = map.start;
            insert_map(overlap);
            continue;
        }

        // if the overlap start in the new map and ends after the new map, we need to chop it
        else if (overlap.start >= map.start && overlap.start < map.end)
        {
            overlap.start = map.end;
            insert_map(overlap);
            continue;
        }

        // if the overlap starts before the new map and ends after the new map, we need to split it
        else if (overlap.start < map.start && overlap.end > map.end)
        {
            Map new_map = overlap;
            new_map.end = map.start;
            insert_map(new_map);
            new_map.start = map.end;
            new_map.end = overlap.end;
            insert_map(new_map);
            continue;
        }

        else 
        {
            // this should never happen
            std::cerr << "Error: Overlap not handled: " << overlap.start << "-" << overlap.end << std::endl;
            throw std::runtime_error("Error: Overlap not handled");
        }
    }
}

void VirtualMemoryRemapper::parse_brk(uint64_t expected_request)
{
    std::string request_line,result_line,details,label;uint64_t request,result;
    if(!std::getline(m_mmap_tracking_file,request_line) || !std::getline(m_mmap_tracking_file,result_line) ||
       !std::getline(m_mmap_tracking_file,details)) throw std::runtime_error("Truncated brk metadata");
    std::istringstream req(request_line),ret(result_line);
    if(!(req>>label>>request) || label!="BRK:" || request!=expected_request) throw std::runtime_error("brk request disagrees with trace");
    if(!(ret>>label>>result) || label!="BRK_RESULT:") throw std::runtime_error("Malformed brk result");
    apply_brk(request,result,details);
}

void VirtualMemoryRemapper::apply_brk(uint64_t request,uint64_t result,const std::string &details)
{
    if(!result || result>get_max_userland_address()) throw std::runtime_error("Invalid recorded program break");
    if(!m_break_known) {
        if(request) throw std::runtime_error("brk mutation precedes initial break query");
        m_break_known=true;m_program_break=result;
        for(const auto &v:m_maps) if(v.type==MAP_TYPE_HEAP) {
            m_heap_anchor_known=true;m_heap_origin=v.start;m_heap_translation=effective_start(v);break;
        }
        return;
    }
    if(!request) {
        if(result!=m_program_break) throw std::runtime_error("Program break changed without a recorded mutation");
        return;
    }
    if(result!=request) {
        if(result!=m_program_break) throw std::runtime_error("Inconsistent failed brk result");
        return;
    }
    uint64_t old_end=page_up(m_program_break),new_end=page_up(result);
    if(new_end<old_end) {
        optional_change(new_end,old_end,true,0);
        m_holes.emplace_back(new_end,old_end);
    } else if(new_end>old_end) {
        Map observed=parse_vma_details(details);
        if(observed.type!=MAP_TYPE_HEAP || observed.start>old_end || observed.end<new_end)
            throw std::runtime_error("Heap growth lacks covering recorded metadata");
        if(!m_heap_anchor_known) {
            Map anchor=observed;remap_mmaped_map(anchor);
            m_heap_origin=anchor.start;m_heap_translation=effective_start(anchor);m_heap_anchor_known=true;
        }
        if(old_end<m_heap_origin) throw std::runtime_error("Heap growth precedes known origin");
        for(const auto &v:m_maps) if(old_end<v.end && v.start<new_end) throw std::runtime_error("Heap growth overlaps recorded VMA");
        Map growth=observed;growth.start=old_end;growth.end=new_end;growth.offset=0;
        growth.remapped_start=checked_end(m_heap_translation,old_end-m_heap_origin);
        check_placement(growth.remapped_start,new_end-old_end,nullptr);
        insert_map(growth);
    }
    m_program_break=result;
}

void VirtualMemoryRemapper::place_mmap(Map &map)
{
    // ELF MAP_FIXED fragments inherit the container's affine placement. Do not
    // allocate an unused random reservation before resolving this relationship.
    if(map.backing==Backing::File && map.offset && !map.name.empty()) {
        for(const auto &old:m_maps) if(old.name==map.name && old.inode==map.inode && old.device==map.device &&
            !old.offset && map.start>=old.start && map.offset==map.start-old.start) {
            map.remapped_start=checked_end(effective_start(old),map.start-old.start);
            map.reservation=old.reservation;
            return;
        }
    }
    remap_mmaped_map(map);
}

void VirtualMemoryRemapper::remap_mmaped_map(Map &map)
{
    if(!m_enabled)return;
    // STRATEGY 1:
    // 1. If the map is not at a fixed address and has no offset
    // 2. If the map is of size > 2MB
    // 3. If the map is not a stack or heap
    // 4. If the map is not a shared object
    // 5. If the map is not the executable
    if (strategy_1_enabled && !map.fixed_address && map.type != MAP_TYPE_LIB && map.type != MAP_TYPE_HEAP && map.type != MAP_TYPE_STACK && map.type != MAP_TYPE_EXE)
    {
        if (map.end - map.start > (1ULL << 21))
        {
            uint64_t map_size = map.end - map.start;

            // Physical page sizes are 2MB in this segment
            uint64_t used_pages = (map_size + segment_57_page_size - 1) / segment_57_page_size;
            uint64_t used_bytes = used_pages * segment_57_page_size;

            // Update the map with the new address
            map.remapped_start = segment_57_base - used_bytes;

            // Move the base address to the next available page
            segment_57_base = map.remapped_start;
        }
    }

    // STRATEGY 2:
    // 1. if the map is a shared object
    else if (strategy_2_enabled && map.type == MAP_TYPE_LIB) 
    {
        uint64_t map_size = map.end - map.start;

        // Physical page sizes are 4K in this segment
        uint64_t used_pages = (map_size + get_physical_page_size() - 1) / get_physical_page_size();
        uint64_t used_bytes = used_pages * get_physical_page_size();

        if (strategy_9_enabled)
        {
            // Randomize base while preserving page alignment.
            map.reservation = get_random_64_segment_base(used_bytes);
            map.remapped_start = map.reservation->begin;
        }
        else
        {
            // Update the map with the new address
            map.remapped_start = segment_64_base - used_bytes;

            // Move the base address to the next available page
            segment_64_base = map.remapped_start;
        }
    }

    // STRATEGY 3:
    // 1. If the map is a heap and the strategy is enabled
    else if (strategy_3_enabled && map.type == MAP_TYPE_HEAP)
    {
        // set the heap at a fixed address
        map.remapped_start = (segment_57_base >> 1) & ~(segment_57_page_size); // should never overlap with other pages in the segment
    }

    // STRATEGY 4:
    else if (strategy_4_enabled)
    {

    }

    // STRATEGY 5:
    // 1. Any allocation is remapped to the 2MB segment
    // All allocations come from a virtual machine
    else if (strategy_5_enabled)
    {
        
    }

    // STRATEGY 6:
    // 1. If the map is not at a fixed address and has no offset
    // 2. If the map is of size > 64k
    // 3. If the map is not a stack or heap
    // 4. If the map is not a shared object
    // 5. If the map is not the executable
    else if (strategy_6_enabled && !map.fixed_address && map.type != MAP_TYPE_LIB && map.type != MAP_TYPE_HEAP && map.type != MAP_TYPE_STACK && map.type != MAP_TYPE_EXE)
    {
        if (map.end - map.start > (1ULL << 16))
        {
            uint64_t map_size = map.end - map.start;

            // Physical page sizes are 64k in this segment
            uint64_t used_pages = (map_size + segment_64k_page_size - 1) / segment_64k_page_size;
            uint64_t used_bytes = used_pages * segment_64k_page_size;

            // Update the map with the new address
            map.remapped_start = segment_64k_base - used_bytes;

            // Move the base address to the next available page
            segment_64k_base = map.remapped_start;
        }
    }

    // STRATEGY 7:
    // 1. If the map is a heap and the strategy is enabled
    else if (strategy_7_enabled && map.type == MAP_TYPE_HEAP)
    {
        // set the heap at a fixed address
        map.remapped_start = (segment_64k_base >> 1) & ~(segment_64k_page_size); // should never overlap with other pages in the segment
    }

    // STRATEGY 8:
    // 1. If the map is the executable and the strategy is enabled
    else if (strategy_8_enabled && map.type == MAP_TYPE_EXE)
    {
        uint64_t map_size = map.end - map.start;
        uint64_t used_pages = (map_size + get_physical_page_size() - 1) / get_physical_page_size();
        uint64_t used_bytes = used_pages * get_physical_page_size();

        if (strategy_9_enabled)
        {
            // Randomize executable base when 64-bit random strategy is enabled.
            map.reservation = get_random_64_segment_base(used_bytes);
            map.remapped_start = map.reservation->begin;
        }
        else
        {
            // set the executable at a fixed address
            map.remapped_start = (segment_64_base >> 4) & ~(get_physical_page_size()); // should never overlap with other pages in the segment
        }
    }
}

void VirtualMemoryRemapper::fixup_extended_map(Map &map, uint64_t requested_size)
{
    // When mmap is called, the kernel might poision maps close to each other
    // In a way that it makes a single contiguous map of all the individual maps
    requested_size = (requested_size + get_physical_page_size() - 1) & ~(get_physical_page_size() - 1);

    if (map.end - map.start > requested_size)
    {
        uint64_t addr = map.start + requested_size;
        bool found = false;
        uint64_t overlap_start = 0;

        for (auto& overlap_map : m_maps)
        {
            if (addr >= overlap_map.start && addr < overlap_map.end)
            {
                found = true;
                overlap_start = overlap_map.start;
                break;
            }
        }

        if (found)
        {
            map.end = overlap_start;
        }
        else
        {
            // No overlap = isolated allocation with kernel page rounding/padding.
            // Trust the requested size and trim; do not mark as fixed (which would
            // disable all remapping strategies for this map).
            map.end = map.start + requested_size;
        }
    }
}

void VirtualMemoryRemapper::parse_mmap(uint64_t expected_addr, uint64_t expected_len, uint32_t expected_prot, uint32_t expected_flags, uint32_t expected_fd, uint64_t expected_offset)
{
    // throw away three lines
    std::string line;
    if (!std::getline(m_mmap_tracking_file, line))
    {
        throw std::runtime_error("Failed to read from mmap tracking file");
    }

    // MMAP: 0 8192 3 34 4294967295 0
    if (line.find("MMAP:") == std::string::npos)
    {
        throw std::runtime_error("Invalid mmap tracking file state");
    }

    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        std::string label; uint64_t a,n,p,f,d,o; std::istringstream in(line);
        in >> label >> a >> n >> p >> f >> d >> o;
        if (!in || a!=expected_addr || n!=expected_len || p!=expected_prot || f!=expected_flags || uint32_t(d)!=expected_fd || o!=expected_offset)
            throw std::runtime_error("radix64_optional: mmap metadata desynchronized");
    }
    size_t pos = line.find("MMAP: ") + 6;
    size_t end_pos = line.find(" ", pos);
    uint64_t req_addr = std::stoull(line.substr(pos, end_pos - pos), nullptr, 10);
    uint64_t len = std::stoull(line.substr(end_pos + 1, line.find(" ", end_pos + 1) - end_pos - 1), nullptr, 10);

    if (!std::getline(m_mmap_tracking_file, line))
    {
        throw std::runtime_error("Failed to read from mmap tracking file");
    }

    // MMAP_RESULT: 140737297920000
    if (line.find("MMAP_RESULT:") == std::string::npos)
    {
        throw std::runtime_error("Invalid mmap tracking file state");
    }
    pos = line.find("MMAP_RESULT: ") + 13;

    uint64_t mmap_result = std::stoull(line.substr(pos), nullptr, 10);

    if (!std::getline(m_mmap_tracking_file, line))
    {
        throw std::runtime_error("Failed to read from mmap tracking file");
    }
    if (m_optional_mode && mmap_result == ~uint64_t(0)) return;
    Map map = parse_vma_details(line);

    if ((void*) mmap_result == MAP_FAILED)
        return;

    map.fixed_address = fixed_mapping(expected_flags);
    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        uint64_t rounded = (len+4095) & ~uint64_t(4095);
        if (!rounded || mmap_result + rounded < mmap_result || mmap_result < map.start || mmap_result + rounded > map.end)
            throw std::runtime_error("radix64_optional: mmap result disagrees with VMA");
        if(map.backing==Backing::File) map.offset += mmap_result - map.start;
        map.start = mmap_result; map.end = mmap_result + rounded;
    }

    if (!map.fixed_address)
    {
        fixup_extended_map(map, len);
    }

    place_mmap(map);
    // insert the new map
    insert_map(map);
}

void VirtualMemoryRemapper::parse_munmap()
{
    // throw away two lines
    std::string line;
    std::getline(m_mmap_tracking_file, line);
    std::getline(m_mmap_tracking_file, line);
}

void VirtualMemoryRemapper::parse_mremap()
{
    // throw away three lines
    std::string line;
    std::getline(m_mmap_tracking_file, line);
    std::getline(m_mmap_tracking_file, line);
    std::getline(m_mmap_tracking_file, line);
}

void VirtualMemoryRemapper::mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, uint32_t fd, uint64_t offset)
{
    if (!m_enabled)
        return;
    
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    parse_mmap(addr,len,prot,flags,fd,offset);
}

void VirtualMemoryRemapper::munmap(uint64_t addr, uint64_t len)
{
    if (!m_enabled)
        return;
        
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        std::string line, details, label; uint64_t recorded_addr, recorded_len;
        if (!std::getline(m_mmap_tracking_file,line) || !std::getline(m_mmap_tracking_file,details))
            throw std::runtime_error("radix64_optional: truncated munmap metadata");
        std::istringstream in(line); in >> label >> recorded_addr >> recorded_len;
        if (!in || label != "MUNMAP:" || recorded_addr != addr || recorded_len != len)
            throw std::runtime_error("radix64_optional: munmap metadata desynchronized");
        uint64_t end = addr + ((len+4095)&~uint64_t(4095));
        optional_change(addr,end,true,0);
        m_holes.emplace_back(addr,end);
    } else parse_munmap();
}

void VirtualMemoryRemapper::mremap(uint64_t addr, uint64_t old_len, uint64_t new_len, uint32_t flags, uint64_t new_addr)
{
    if (!m_enabled)
        return;
        
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        // Existing traces omit reliable detail for arbitrary mremap subranges.
        // Fail closed rather than copy data or silently lose physical mappings.
        throw std::runtime_error("radix64_optional: unsupported recorded mremap; run invalid");
    } else parse_mremap();
}

void VirtualMemoryRemapper::brk(uint64_t brk)
{
    if (!m_enabled)
        return;
        
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    parse_brk(brk);
}

uint64_t VirtualMemoryRemapper::remap_address(uint64_t addr)
{
    if (!m_enabled)
        return addr;

    std::lock_guard<std::recursive_mutex> lock(m_lock);
    
    if (m_optional_mode || m_offline_mode || strategy_9_enabled) {
        for (const auto &map : m_maps) if (addr >= map.start && addr < map.end)
            return effective_start(map) + addr-map.start;
        for (const auto &hole : m_holes) if (addr >= hole.first && addr < hole.second)
            throw std::runtime_error("radix64_optional: access to recorded unmapped range");
        return addr; // Unknown initial metadata is conservatively mapped at 4 KiB.
    }
    try {
        Map& map = get_map_at_addr(addr);
        if (!map.offset)
        {
            if (map.remapped_start != 0)
            {
                return map.remapped_start + (addr - map.start);
            }
            else
            {
                return addr;
            }
        }
    
        Map &map_base = get_first_map_of_file(map.name);
    
        if (map_base.remapped_start != 0)
        {
            return map_base.remapped_start + (map.start - map_base.start) + (addr - map.start);
        }
        else
        {
            return addr;
        }
    } catch (const std::runtime_error& e) {
        // std::cerr << "remap_address: " << e.what() << " for address " << std::hex << addr << std::dec << std::endl;
        // This is a page fault, we return the address as is
        return addr;
    }
}

void VirtualMemoryRemapper::dump_maps()
{
    if (!m_enabled)
        return;

    std::lock_guard<std::recursive_mutex> lock(m_lock);
    
    for (auto& map : m_maps)
    {
        map.print();
    }
}

uint64_t VirtualMemoryRemapper::remap_simple_address(uint64_t address)
{
    if (strategy_5_enabled)
    {
        // remap all addresses to the 2MB segment
        // Simply add the base address of the segment
        return strategy_5_base + (address & ((1ULL << 55) - 1));
    }

    return address;
}
uint64_t VirtualMemoryRemapper::effective_start(const Map &map) const
{
    return map.remapped_start ? map.remapped_start : map.start;
}

uint64_t VirtualMemoryRemapper::coarseGranule(uint64_t address) const
{
    auto *cfg=Sim()->getCfg();
    if(m_optional_mode || !cfg->hasKey("perf_model/revimap/fault_policy") ||
       cfg->getString("perf_model/revimap/fault_policy")!="revimap_v2" ||
       cfg->getString("perf_model/mmu/type")!="revimap")return 0;
    // Translation geometry, independent of whether address-placement strategies
    // are enabled (directed tests can already supply a segment address).
    for(int i=0;i<cfg->getInt("perf_model/revimap/segment_count");++i) {
        auto width=cfg->getIntArray("perf_model/revimap/segment_widths",i);
        if(width==64 || address<(uint64_t(1)<<width)) {
            auto bits=cfg->getIntArray("perf_model/revimap/segment_physical_page_sizes",i);
            return bits>12?uint64_t(1)<<bits:0;
        }
    }
    return 0;
}

void VirtualMemoryRemapper::rememberCoarseMetadata() {
    // Capture backing/permissions before recorded lifecycle mutations. Never
    // overwrite retained modeled metadata with the raw post-syscall VMA view.
    for(const auto &map:m_maps) {
        auto base=effective_start(map);
        if(!coarseGranule(base))continue;
        if(std::none_of(m_coarse_placement_history.begin(),m_coarse_placement_history.end(),[&](const Map &old){return old.start==map.start && old.end==map.end && effective_start(old)==base;}))
            m_coarse_placement_history.push_back(map);
        std::vector<std::pair<uint64_t,uint64_t>> gaps{{base,checked_end(base,map.end-map.start)}};
        for(const auto &known:m_modeled_coarse_maps) {
            std::vector<std::pair<uint64_t,uint64_t>> next;
            for(auto gap:gaps) {
                if(gap.second<=known.start || gap.first>=known.end){next.push_back(gap);continue;}
                if(gap.first<known.start)next.emplace_back(gap.first,known.start);
                if(gap.second>known.end)next.emplace_back(known.end,gap.second);
            }
            gaps.swap(next);
        }
        for(auto gap:gaps) {Map copy=map;copy.start=gap.first;copy.end=gap.second;copy.remapped_start=0;m_modeled_coarse_maps.push_back(copy);}
    }
}

void VirtualMemoryRemapper::modeledLifecycle(uint64_t start,uint64_t end,bool unmap,unsigned permissions) {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    std::vector<Map> updated;
    for(const auto &map:m_modeled_coarse_maps) {
        auto granule=coarseGranule(map.start);
        if(!granule){updated.push_back(map);continue;}
        auto first=start&~(granule-1);
        if(first!=start)first=checked_end(first,granule);
        auto last=end&~(granule-1);
        auto lo=std::max(first,map.start),hi=std::min(last,map.end);
        if(lo>=hi){updated.push_back(map);continue;}
        if(map.start<lo){Map left=map;left.end=lo;updated.push_back(left);}
        if(!unmap){Map mid=map;mid.start=lo;mid.end=hi;mid.perms=(map.perms&24)|(permissions&7);updated.push_back(mid);}
        if(hi<map.end){Map right=map;right.start=hi;updated.push_back(right);}
    }
    m_modeled_coarse_maps.swap(updated);
    if(unmap) {
        std::vector<Map> kept;
        for(const auto &map:m_coarse_placement_history) {
            auto base=effective_start(map),granule=coarseGranule(base);
            if(!granule){kept.push_back(map);continue;}
            auto first=start&~(granule-1);
            if(first!=start)first=checked_end(first,granule);
            auto lo=std::max(first,base),hi=std::min(end&~(granule-1),base+map.end-map.start);
            if(lo>=hi){kept.push_back(map);continue;}
            if(base<lo){Map left=map;left.end=map.start+lo-base;kept.push_back(left);}
            if(hi<base+map.end-map.start){Map right=map;right.start=map.start+hi-base;right.remapped_start=hi;kept.push_back(right);}
        }
        m_coarse_placement_history.swap(kept);
    }
}

void VirtualMemoryRemapper::modeledMove(uint64_t from,uint64_t old_size,uint64_t to,uint64_t new_size) {
    if(from==to)return;
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    const auto keep=std::min(old_size,new_size);
    std::vector<Map> moved;
    for(const auto &map:m_modeled_coarse_maps) {
        auto lo=std::max(from,map.start),hi=std::min(from+keep,map.end);
        if(lo<hi && coarseGranule(to+lo-from)) {Map copy=map;copy.start=to+lo-from;copy.end=to+hi-from;moved.push_back(copy);}
    }
    modeledLifecycle(from,from+old_size,true,0);
    m_modeled_coarse_maps.insert(m_modeled_coarse_maps.end(),moved.begin(),moved.end());
}

void VirtualMemoryRemapper::optional_change(uint64_t start, uint64_t end, bool unmap, unsigned perms)
{
    if (end <= start || (start & 4095) || (end & 4095))
        throw std::runtime_error("radix64_optional: invalid VMA change");
    std::vector<Map> updated;
    uint64_t cursor=start;
    auto identity=[&](uint64_t lo,uint64_t hi) {
        if(lo>=hi) return;
        // Unknown initial ranges are translated identically at 4 KiB. Their
        // installed pages still need lifecycle updates even without a VMA.
        if(m_change) {
            for(const auto &map:m_maps) {
                uint64_t base=effective_start(map);
                if(lo<base+map.end-map.start && base<hi)
                    throw std::runtime_error("Unknown lifecycle range aliases remapped VMA");
            }
            m_change(lo,hi,unmap,perms);
        }
        if(unmap && m_offline_mode) OfflineTranslationAudit::instance().invalidate(lo,hi);
    };
    auto unknown=[&](uint64_t lo,uint64_t hi) {
        while(lo<hi) {
            const Map *prior=nullptr;uint64_t stop=hi;
            // Latest recorded placement owns an original-address hole. Retained
            // coarse PTEs still need a later whole-range unmap/protection update.
            for(auto it=m_coarse_placement_history.rbegin();it!=m_coarse_placement_history.rend();++it) {
                if(lo>=it->start && lo<it->end){prior=&*it;break;}
                if(it->start>lo)stop=std::min(stop,it->start);
            }
            if(!prior){identity(lo,stop);lo=stop;continue;}
            stop=std::min(stop,prior->end);
            auto a=effective_start(*prior)+lo-prior->start,b=a+stop-lo;
            if(m_change)m_change(a,b,unmap,perms);
            if(unmap && m_offline_mode)OfflineTranslationAudit::instance().invalidate(a,b);
            lo=stop;
        }
    };
    for (const auto &map : m_maps) {
        uint64_t lo = std::max(start,map.start), hi = std::min(end,map.end);
        if (lo >= hi) { updated.push_back(map); continue; }
        unknown(cursor,lo);cursor=hi;
        uint64_t base = effective_start(map);
        if (m_change) m_change(base+lo-map.start,base+hi-map.start,unmap,perms);
        if (unmap && m_offline_mode) OfflineTranslationAudit::instance().invalidate(base+lo-map.start,base+hi-map.start);
        if (map.start < lo) { Map left=map; left.end=lo; updated.push_back(left); }
        if (!unmap) { Map mid=map; mid.start=lo; mid.end=hi; mid.remapped_start=base+lo-map.start; if(mid.backing==Backing::File) mid.offset+=lo-map.start; mid.perms=perms; updated.push_back(mid); }
        if (hi < map.end) { Map right=map; right.start=hi; right.remapped_start=base+hi-map.start; if(right.backing==Backing::File) right.offset+=hi-map.start; updated.push_back(right); }
    }
    unknown(cursor,end);
    m_maps.swap(updated);
}

void VirtualMemoryRemapper::mprotect(uint64_t addr, uint64_t len, uint32_t prot)
{
    if (!m_optional_mode) return;
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    // SIFT records the request but not its result. Preserve PA and split; mark
    // permissions unknown, disallowing any future 64 KiB eligibility here.
    uint64_t end=checked_end(addr,page_up(len));
    auto previous=m_maps;
    optional_change(addr,end,false,prot&7);
    for(auto &map:m_maps) if(addr<map.end && map.start<end) {
        map.eligibility_known=false;
        for(const auto &old:previous) if(map.start>=old.start && map.start<old.end) {
            map.perms=(old.perms&24)|(prot&7);break;
        }
    }
}

OptionalRadix::Eligibility VirtualMemoryRemapper::eligibility(uint64_t address)
{
    std::lock_guard<std::recursive_mutex> lock(m_lock);
    using namespace OptionalRadix;
    uint64_t start = address & ~(BLOCK-1), last = start | (BLOCK-1), cursor=start;
    unsigned permissions = 0; bool found=false;
    // Support adjacent compatible VMAs without treating holes as coverage.
    while (true) {
        const Map *cover=nullptr;
        for (const auto &map : m_maps) {
            uint64_t base=effective_start(map), size=map.end-map.start;
            if (cursor >= base && cursor-base < size) { if (cover) throw std::runtime_error("radix64_optional: ambiguous metadata"); cover=&map; }
        }
        if (!cover) return {found ? Hole : Unknown, permissions};
        const Map &map=*cover;
        if (!map.eligibility_known || map.backing==Backing::Unknown) return {Unknown,0};
        if (map.backing!=Backing::Anonymous || !(map.perms & PROT_PRIVATE) || (map.type != MAP_TYPE_ANON && map.type != MAP_TYPE_HEAP && map.type != MAP_TYPE_STACK)) return {NotPrivateAnonymous,map.perms};
        if (!(map.perms & 7)) return {Permissions,map.perms};
        if (found && map.perms != permissions) return {Permissions,map.perms};
        permissions=map.perms; found=true;
        uint64_t base=effective_start(map);
        if ((base & 4095) || (map.start & 4095)) return {Alignment,permissions};
        uint64_t end=base+(map.end-map.start);
        if (end == 0 || end-1 >= last) return {Eligible,permissions};
        cursor=end;
    }
}

void VirtualMemoryRemapper::applyOfflineMapping(unsigned call, const std::array<uint64_t,6>& args, uint64_t result)
{
    // A syscall spanning several recorded VMAs must be classified against its
    // entire modeled extent, rather than spuriously becoming partial per VMA.
    struct Batch {
        struct Change {uint64_t a,b;bool unmap;unsigned perms;};
        std::function<void(uint64_t,uint64_t,bool,unsigned)> &slot,original;
        std::vector<Change> changes;
        int exceptions=std::uncaught_exceptions(); bool enabled;
        Batch(std::function<void(uint64_t,uint64_t,bool,unsigned)> &fn,bool active):slot(fn),original(fn),enabled(active && bool(fn)) {
            if(enabled)slot=[this](uint64_t a,uint64_t b,bool u,unsigned p){changes.push_back({a,b,u,p});};
        }
        ~Batch() noexcept(false) {
            if(!enabled)return;slot=original;
            if(std::uncaught_exceptions()!=exceptions)return;
            std::sort(changes.begin(),changes.end(),[](const Change&a,const Change&b){return a.a<b.a;});
            std::vector<Change> merged;
            for(auto c:changes) {
                if(!merged.empty() && merged.back().b==c.a && merged.back().unmap==c.unmap && (merged.back().perms&7)==(c.perms&7))merged.back().b=c.b;
                else merged.push_back(c);
            }
            for(auto c:merged)original(c.a,c.b,c.unmap,c.perms);
        }
    } batch(m_change,call==SYS_mprotect || call==SYS_munmap);

    std::lock_guard<std::recursive_mutex> guard(m_lock);
    rememberCoarseMetadata();
    ++m_fault_generation; // Offline mapping events execute at a shared drained cut.
    std::string line, details, label; unsigned recorded_call; std::array<uint64_t,6> recorded; uint64_t returned;
    if(!std::getline(m_mmap_tracking_file,line) || !std::getline(m_mmap_tracking_file,details))
        throw std::runtime_error("Truncated version-4 mapping event");
    std::istringstream input(line);input>>label>>recorded_call;
    for(auto &arg:recorded) input>>arg;
    input>>returned;
    if(!input || label!="EVENT:" || recorded_call!=call || recorded!=args || returned!=result)
        throw std::runtime_error("Mapping event/sidecar disagreement");
    if(details.find("VMA_DETAILS:")!=0) throw std::runtime_error("Missing mapping VMA metadata");
    if(int64_t(result)<0) return;
    auto rounded=[](uint64_t n) {if(!n || n>~uint64_t(0)-4095) throw std::runtime_error("Invalid mapping length");return (n+4095)&~uint64_t(4095);};
    auto end=[](uint64_t a,uint64_t n) {if((a&4095)||a+n<a) throw std::runtime_error("Invalid mapping range");return a+n;};
    uint64_t a=args[0];
    if(call==SYS_mmap) {
        uint64_t n=rounded(args[1]);end(result,n);
        Map map=parse_vma_details(details);
        if(result<map.start || result+n>map.end) throw std::runtime_error("mmap outside recorded VMA");
        if(map.backing==Backing::File) map.offset+=result-map.start;
        map.start=result;map.end=result+n;map.fixed_address=fixed_mapping(args[3]);
        if(args[3]&MAP_ANONYMOUS) map.backing=Backing::Anonymous;
        place_mmap(map);
        insert_map(map);
    } else if(call==SYS_munmap) {
        if(result!=0) throw std::runtime_error("Invalid munmap result");
        uint64_t b=end(a,rounded(args[1]));optional_change(a,b,true,0);m_holes.emplace_back(a,b);
    } else if(call==SYS_mprotect) {
        if(result!=0) throw std::runtime_error("Invalid mprotect result");
        uint64_t b=end(a,rounded(args[1]));
        // Retain private/shared metadata; only permissions change on success.
        auto old=m_maps;uint64_t cursor=a;std::vector<std::pair<uint64_t,uint64_t>> gaps;
        for(const auto &map:old) {
            uint64_t lo=std::max(a,map.start),hi=std::min(b,map.end);
            if(lo<hi) {
                if(cursor<lo) gaps.emplace_back(cursor,lo);
                cursor=hi;optional_change(lo,hi,false,(map.perms&24)|(args[2]&7));
            }
        }
        if(cursor<b) gaps.emplace_back(cursor,b);
        for(const auto &gap:gaps) {
            // Some initial image VMAs are absent from Pin's IMG bounds. A
            // successful mprotect supplies metadata, but not prior eligibility.
            // Keep the identity placement and any already installed 4 KiB PA.
            Map recovered=parse_vma_details(details);
            if(gap.first<recovered.start || gap.second>recovered.end)
                throw std::runtime_error("Protection gap lacks recoverable VMA metadata");
            recovered.start=gap.first;recovered.end=gap.second;recovered.offset=0;
            recovered.remapped_start=gap.first;recovered.eligibility_known=false;
            check_placement(gap.first,gap.second-gap.first,nullptr);
            if(m_change) m_change(gap.first,gap.second,false,recovered.perms);
            m_maps.push_back(recovered);
        }
        std::sort(m_maps.begin(),m_maps.end(),[](const Map &x,const Map &y){return x.start<y.start;});
    } else if(call==SYS_brk) {
        apply_brk(a,result,details);
    } else if(call==SYS_mremap) {
        uint64_t n=rounded(args[1]),m=rounded(args[2]);end(a,n);end(result,m);
        if((args[3]&~uint64_t(3)) || ((args[3]&2) && (!(args[3]&1)||result!=args[4])))
            throw std::runtime_error("Unsupported mremap flags/aliasing");
        if(result!=a && !(args[3]&1)) throw std::runtime_error("mremap moved without MAYMOVE");
        if(result!=a && a<result+m && result<a+n) throw std::runtime_error("Overlapping mremap ranges");
        auto it=std::find_if(m_maps.begin(),m_maps.end(),[&](const Map &v){return a>=v.start && a+n<=v.end;});
        if(it==m_maps.end()) throw std::runtime_error("mremap requires one contiguous recorded source VMA");
        Map old=*it;uint64_t old_base=effective_start(old)+a-old.start;
        if(m_optional_mode && !(old.perms&PROT_PRIVATE)) throw std::runtime_error("Shared/aliasing mremap is unsupported");
        Map actual=parse_vma_details(details);
        if(result<actual.start || result+m>actual.end || actual.perms!=old.perms)
            throw std::runtime_error("mremap result disagrees with recorded VMA");
        auto granule=coarseGranule(old_base);
        if(result!=a && granule && ((old_base|n|m)&(granule-1))) {
            // The recorded pointer moves; the modeled Performance mapping does not.
            Map moved=old;moved.start=result;moved.end=result+m;moved.remapped_start=old_base;
            moved.offset=old.offset+a-old.start;
            auto callback=m_change;m_change=nullptr;
            optional_change(a,a+n,true,0);m_change=callback;
            m_holes.emplace_back(a,a+n);
            check_placement(old_base,m,nullptr,moved.reservation);
            extend_reservation(moved,checked_end(old_base,m));
            m_maps.push_back(moved);
            std::sort(m_maps.begin(),m_maps.end(),[](const Map &x,const Map &y){return x.start<y.start;});
            if(m_move)m_move(old_base,n,old_base,m);
            return;
        }
        if(result==a) {
            if(m<n) {optional_change(a+m,a+n,true,0);m_holes.emplace_back(a+m,a+n);}
            else if(m>n) {
                for(const auto &v:m_maps) if(&v!=&*it && a+n<v.end && v.start<a+m) throw std::runtime_error("mremap growth overlaps VMA");
                if(a+n!=old.end) throw std::runtime_error("mremap growth inside larger VMA");
                check_placement(effective_start(old),a+m-old.start,&*it,old.reservation);
                extend_reservation(old,checked_end(effective_start(old),a+m-old.start));
                it->end=a+m;
            }
        } else {
            Map moved=old;moved.reservation.reset();moved.start=result;moved.end=result+m;moved.offset=0;moved.remapped_start=0;moved.fixed_address=(args[3]&2)!=0;
            remap_mmaped_map(moved);uint64_t new_base=effective_start(moved);
            optional_change(result,result+m,true,0);
            auto callback=m_change;m_change=nullptr;
            optional_change(a,a+n,true,0);m_change=callback;
            m_holes.emplace_back(a,a+n);
            check_placement(new_base,m,nullptr,moved.reservation);
            if(m_move) m_move(old_base,n,new_base,m);
            m_maps.push_back(moved);
            std::sort(m_maps.begin(),m_maps.end(),[](const Map &x,const Map &y){return x.start<y.start;});
            OfflineTranslationAudit::instance().invalidate(old_base,old_base+n);
            OfflineTranslationAudit::instance().invalidate(new_base,new_base+m);
        }
    } else throw std::runtime_error("Unsupported mapping syscall");
}

RevimapFault::Metadata VirtualMemoryRemapper::faultMetadata(uint64_t address, RevimapFault::Access access) {
    std::lock_guard<std::recursive_mutex> guard(m_lock);
    rememberCoarseMetadata();
    RevimapFault::Metadata result; result.generation=m_fault_generation;
    const auto &metadata=coarseGranule(address)?m_modeled_coarse_maps:m_maps;
    for(const auto &m:metadata) {
        uint64_t base=effective_start(m);
        if(address<base || address-base>=m.end-m.start) continue;
        result.permissions=m.perms;
        if(!m.eligibility_known) {result.unknown=RevimapFault::UnknownReason::UncertainMetadata;return result;}
        if(m.backing==Backing::Unknown) {result.unknown=RevimapFault::UnknownReason::UnclassifiedBacking;return result;}
        result.unknown=RevimapFault::UnknownReason::None;
        // The coarse Performance-leaf experiment replays successful legacy
        // accesses without enforcing recorded subpage permissions. Keep backing
        // classification (and zero/COW service) identical on the first touch.
        if(!coarseGranule(address) && !(m.perms & RevimapFault::permission(access))) result.kind=RevimapFault::Kind::Permission;
        else if(m.perms & PROT_SHARED) result.kind=RevimapFault::Kind::Shared;
        else if(m.backing==Backing::File) result.kind=RevimapFault::Kind::File;
        else result.kind=RevimapFault::Kind::Anonymous;
        return result;
    }
    return result;
}
