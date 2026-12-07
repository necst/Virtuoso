
#pragma once
#include "physical_memory_allocator.h"
#include "revimap_fault_protocol.h"
#include "page_fault_handler_base.h"
#include <iostream>
#include <fstream>
using namespace std;

class ParametricPageFaultHandler : public PageFaultHandlerBase
{
    private:
        PhysicalMemoryAllocator *allocator;
        bool is_guest;
        String name;
        std::ofstream log_file;
        std::string log_file_name;
        int m_physical_page_size;
    public:
        ParametricPageFaultHandler(PhysicalMemoryAllocator *allocator, int physical_page_size, String name, bool is_guest_);
        ~ParametricPageFaultHandler();

        void allocatePagetableFrames(UInt64 address, UInt64 core_id, UInt64 ppn, int page_size, int frame_number) override { allocatePagetableFrames(address,core_id,ppn,page_size,frame_number,nullptr); }
        void allocatePagetableFrames(UInt64 address, UInt64 core_id, UInt64 ppn, int page_size, int frame_number, RevimapFault::Request *request);
        void handlePageFault(UInt64 address, UInt64 core_id, int frames);
        void handleRevimapPageFault(UInt64 address, UInt64 frame_size_bits, UInt64 core_id, int frames, RevimapFault::Request *request = nullptr);
};
