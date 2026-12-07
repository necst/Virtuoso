#pragma once
// ReviMAPOS-owned protocol. Synthetic service work, not Linux execution.
#include <cstdint>
#include <vector>
#include <stdexcept>
namespace RevimapFault {
using U = uint64_t;
constexpr unsigned VERSION = 2;
enum class Access { Read, Write, Execute };
enum class Cause { Demand, ZeroRead, ZeroWrite };
enum class UnknownReason { None, NoVma, UnclassifiedBacking, UncertainMetadata, IncompatibleExtent };
enum class Kind { Anonymous, Unknown, File, Shared, Permission };
struct Metadata { Kind kind = Kind::Unknown; unsigned permissions = 0; U generation = 0; UnknownReason unknown = UnknownReason::NoVma; };
struct Region { U physical, bytes; bool table; bool metadata=false; };
struct Request {
    unsigned version = VERSION;
    U id=0, app=0, thread=0, core=0, original=0, remapped=0, generation=0;
    Access access=Access::Read; Kind kind=Kind::Unknown;
    unsigned permissions=0, page_bits=0;
    Cause cause=Cause::Demand;
    U physical=0;
    bool supplied_backing=false;
    bool cached_allocator=false;
    U allocation_operations=0;
    U metadata_physical=0;
    bool backed_metadata=false;
    std::vector<Region> clear;
    std::vector<U> ptes;
    void validate() const {
        if(version!=VERSION || (page_bits!=12 && page_bits!=16 && page_bits!=21))
            throw std::runtime_error("revimap_detailed: unsupported protocol/page size");
        if(supplied_backing && (physical & ((U(1)<<page_bits)-1)))
            throw std::runtime_error("revimap_detailed: unaligned data reservation");
        if(!supplied_backing && (clear.empty() || clear.front().table || clear.front().metadata || clear.front().bytes!=(U(1)<<page_bits)))
            throw std::runtime_error("revimap_detailed: missing or inconsistent data reservation");
        for(auto r:clear) if(!r.bytes || (r.physical&7) || (r.bytes&4095) || r.physical+r.bytes<r.physical)
            throw std::runtime_error("revimap_detailed: invalid initialization region");
        for(unsigned i=0;i<clear.size();++i) for(unsigned j=0;j<i;++j)
            if(clear[i].physical<clear[j].physical+clear[j].bytes && clear[j].physical<clear[i].physical+clear[i].bytes)
                throw std::runtime_error("revimap_detailed: overlapping initialization regions");
    }
};
inline bool published(int owner, U ready, U now) { return owner < 0 && ready <= now; }
inline unsigned permission(Access a) { return a==Access::Write?2:a==Access::Execute?4:1; }
}
