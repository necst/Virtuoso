#pragma once
// ELF-backed application ownership, independent of Pin's aggregate image bounds.
#include <elf.h>
#include <cstdint>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
namespace OfflineImages {
inline void fail(const std::string &message) {std::fprintf(stderr,"%s\n",message.c_str());std::abort();}
struct Segment { uint64_t begin, end, bias, offset; std::string path; };
inline std::vector<Segment> load(const std::string &path, uint64_t bias) {
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) return {}; // vDSO and other non-file images use recorded VMAs.
    Elf64_Ehdr header{};
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!input || header.e_ident[EI_MAG0]!=ELFMAG0 || header.e_ident[EI_MAG1]!=ELFMAG1 ||
        header.e_ident[EI_MAG2]!=ELFMAG2 || header.e_ident[EI_MAG3]!=ELFMAG3 ||
        header.e_ident[EI_CLASS]!=ELFCLASS64 || header.e_ident[EI_DATA]!=ELFDATA2LSB ||
        header.e_phentsize!=sizeof(Elf64_Phdr))
        fail("Offline recording requires a valid ELF64 application image: "+path);
    std::vector<Segment> result;
    for (unsigned i=0;i<header.e_phnum;++i) {
        Elf64_Phdr ph{};
        input.seekg(header.e_phoff+uint64_t(i)*sizeof(ph));
        input.read(reinterpret_cast<char*>(&ph),sizeof(ph));
        if (!input) fail("Truncated ELF program headers: "+path);
        if (ph.p_type!=PT_LOAD || !ph.p_memsz) continue;
        uint64_t begin=bias+ph.p_vaddr, end=begin+ph.p_memsz;
        if(begin<bias || end<begin || end>UINT64_MAX-4095)
            fail("Overflow in ELF load range: "+path);
        result.push_back({begin&~uint64_t(4095),(end+4095)&~uint64_t(4095),bias,ph.p_offset,path});
    }
    return result;
}
}
