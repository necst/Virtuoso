#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>

// Stage PPNs use their owning allocator's granule. Combined TLB entries use
// a fixed 4 KiB PPN unit, independently of either stage's mapping size.
namespace NestedTranslation {
inline uint64_t mask(unsigned bits) {
    if(bits < 12 || bits >= 64) throw std::runtime_error("Invalid nested leaf size");
    return (uint64_t(1) << bits)-1;
}
inline uint64_t resolve(uint64_t ppn, uint64_t granule, unsigned bits, uint64_t address) {
    const uint64_t offset=address & mask(bits);
    if(granule < 4096 || (granule & (granule-1)) ||
       ppn > (std::numeric_limits<uint64_t>::max()-offset)/granule)
        throw std::runtime_error("Invalid nested physical page number");
    return ppn*granule+offset;
}
struct Entry { unsigned bits; uint64_t ppn; };
inline Entry compose(uint64_t va,uint64_t gpa,uint64_t hpa,unsigned guest_bits,unsigned host_bits) {
    mask(guest_bits);mask(host_bits);
    unsigned bits=std::min(guest_bits,host_bits);
    while(bits>12 && ((va & mask(bits))!=(gpa & mask(bits)) ||
                     (va & mask(bits))!=(hpa & mask(bits)))) --bits;
    if((va & mask(bits))!=(gpa & mask(bits)) || (va & mask(bits))!=(hpa & mask(bits)))
        throw std::runtime_error("Nested translation does not preserve base-page offset");
    return {bits,(hpa & ~mask(bits)) >> 12};
}
}
