#include "parametric_page_fault_handler.h"
#include "physical_memory_allocator.h"
#include "simulator.h"
#include "thread.h"
#include "core_manager.h"
#include "revimapos.h"
#include "mimicos.h"
#include "instruction.h"
#include "offline_translation_audit.h"
#include "config.hpp"
#include <cassert>

// #define DEBUG

ParametricPageFaultHandler::ParametricPageFaultHandler(PhysicalMemoryAllocator *allocator, int physical_page_size, String name_, bool is_guest_): PageFaultHandlerBase(allocator),
    m_physical_page_size(physical_page_size)
{  
    this->allocator = allocator;
    is_guest = is_guest_;
    name = name_;

    
    log_file_name = std::string(name.c_str()) + ".page_fault_handler.log";
    log_file_name = std::string(Sim()->getConfig()->getOutputDirectory().c_str()) + "/" + log_file_name;
    log_file.open(log_file_name);
    
    log_file << "Physical page size: " << m_physical_page_size << std::endl;
    log_file << "Guest: " << is_guest << std::endl;
}

ParametricPageFaultHandler::~ParametricPageFaultHandler()
{
}

void ParametricPageFaultHandler::allocatePagetableFrames(UInt64 address, UInt64 core_id, UInt64 ppn, int page_size, int frame_number, RevimapFault::Request *request)
{
    // First lets ask the page table if new frames are needed
    #ifdef DEBUG
        log_file << "[PF_HANDLER] is_guest: " << is_guest << std::endl;
        log_file << "[PF_HANDLER] Allocating page table frames: " << frame_number << std::endl;
    #endif
    int page_table_frames = frame_number;

    #ifdef DEBUG
        log_file << "[PF_HANDLER] Current kernel start address: " << allocator->getKernelStartAddress() << std::endl;
    #endif

    auto *revimap_os = is_guest ? Sim()->getRevimapOS_VM() : Sim()->getRevimapOS();
    auto *baseline_os = is_guest ? Sim()->getMimicOS_VM() : Sim()->getMimicOS();
    int app = Sim()->getCoreManager()->getCoreFromID(core_id)->getThread()->getAppId();
    // A radix node can be larger than an allocator granule (e.g. 8192 PTEs
    // require 64 KiB). Reserve the table's node size in every timing backend.
    auto *fault_table = revimap_os ? revimap_os->getPageTable(app,address) : baseline_os->getPageTable(app);
    const UInt64 frame_bytes = fault_table->faultTableFrameBytes();
    std::vector<UInt64> frames;
    for (int i = 0; i < page_table_frames; i++)
    {
        if((allocator->getKernelStartAddress()>allocator->getKernelEndAddress() ||
                       frame_bytes>allocator->getKernelEndAddress()-allocator->getKernelStartAddress()))
            throw std::runtime_error("Parametric fault: page-table pool exhausted");
        UInt64 frame = allocator->handle_page_table_allocations(frame_bytes);
        #ifdef DEBUG
            log_file << "[PF_HANDLER] Giving away page table frame: " << frame << std::endl;
        #endif
        if (frame == static_cast<UInt64>(-1))
        {
            // We are out of memory
            assert (false);
        }
        
        frames.push_back(frame);
    }

    #ifdef DEBUG
        log_file << "[PF_HANDLER] Current kernel start address after frame allocation: " << allocator->getKernelStartAddress() << std::endl;
    #endif

    Core* core_faulter = Sim()->getCoreManager()->getCoreFromID(core_id);
    Thread* thread_faulter = core_faulter->getThread();

    int app_id_faulter = thread_faulter->getAppId();

    #ifdef DEBUG
        log_file << "[PF_HANDLER] App ID of the faulter: " << app_id_faulter << std::endl;
        log_file << "[PF_HANDLER] Address: " << address << std::endl;
        log_file << "[PF_HANDLER] Core ID: " << core_id << std::endl;
        log_file << "[PF_HANDLER] Frames needed: " << page_table_frames << std::endl;
    #endif

    RevimapOS *os;
    if (is_guest) {
        os = Sim()->getRevimapOS_VM();
    } else {
        os = Sim()->getRevimapOS();
    }

    #ifdef DEBUG
        std::cerr << "[PF_HANDLER] Allocating page table for app_id: " << app_id_faulter << " with address: " << address << std::endl;
    #endif

    auto *table = os ? os->getPageTable(app_id_faulter, address) : baseline_os->getPageTable(app_id_faulter);
    int frames_used = table->updatePageTableFrames(address, core_id, ppn, page_size, frames);

    #ifdef DEBUG
        log_file << "[PF_HANDLER] Page table frames used: " << frames_used << std::endl;
    #endif

    if(request) for(int i=0;i<frames_used;++i)
        request->clear.push_back({frames[i]*allocator->getPhysicalPageSize(), frame_bytes, true});

    for (int i = 0; i < (page_table_frames - frames_used); i++)
    {
        allocator->handle_page_table_deallocations(frame_bytes);
    }
    #ifdef DEBUG
        log_file << "[PF_HANDLER] Deallocated page table frames: " << (page_table_frames - frames_used) << std::endl;
        log_file << "[PF_HANDLER] New kernel start address after frame deallocation: " << allocator->getKernelStartAddress() << std::endl;
    #endif
} 


void ParametricPageFaultHandler::handlePageFault(UInt64 address, UInt64 core_id, int frames)
{
    // The parametric radix baselines use MimicOS, not the segmented OS.
    std::lock_guard<std::recursive_mutex> guard(ParametricDramDirectoryMSI::PageTable::modelLock());
    auto *os = is_guest ? Sim()->getMimicOS_VM() : Sim()->getMimicOS();
    int app = Sim()->getCoreManager()->getCoreFromID(core_id)->getThread()->getAppId();
    auto *table = os->getPageTable(app);
    if (!std::get<4>(table->initializeWalkForCore(core_id, address, false, false, false))) return;
    auto allocation = allocator->allocate(m_physical_page_size, address, core_id, false);
    if (allocation.first == UInt64(-1)) throw std::runtime_error("Parametric baseline: allocation exhausted");
    allocatePagetableFrames(address, core_id, allocation.first, allocation.second, frames);
}

void ParametricPageFaultHandler::handleRevimapPageFault(UInt64 address, UInt64 frame_size_bits, UInt64 core_id, int frames, RevimapFault::Request *request)
{
    std::lock_guard<std::recursive_mutex> guard(ParametricDramDirectoryMSI::PageTable::modelLock());
    // Another core may have resolved this shared-address-space fault while our
    // timing model simulated the walk. Do not allocate a second physical page.
    int app = Sim()->getCoreManager()->getCoreFromID(core_id)->getThread()->getAppId();
    auto *fault_os = is_guest ? Sim()->getRevimapOS_VM() : Sim()->getRevimapOS();
    auto *table = fault_os->getPageTable(app, address);
    auto existing = request ? table->faultProbe(address) : table->initializeWalkForCore(core_id, address, false, false, false);
    if (!std::get<4>(existing)) return;

    // Now lets try to allocate the page
    // The allocator will return a pair with the address and the size of the page
#ifdef DEBUG
    log_file << "[PF_HANDLER] Handling page fault for address: " << address << " for core: " << core_id << std::endl;
    log_file << "[PF_HANDLER] We need to allocate: " << frames << " frames" << std::endl;
#endif

    std::pair<UInt64, UInt64> allocation_result = request && request->supplied_backing
        ? std::make_pair(request->physical/allocator->getPhysicalPageSize(),UInt64(frame_size_bits))
        : allocator->allocate(UInt64(1)<<frame_size_bits, address, core_id, false);

    // Next lets try to allocate the page table frames
    // This function will return if no frames are needed
    if(allocation_result.first==UInt64(-1)) throw std::runtime_error("Parametric fault: physical allocation exhausted");
    if(request) {
        request->page_bits=frame_size_bits;
        if(!request->supplied_backing)
            request->clear.push_back({allocation_result.first*allocator->getPhysicalPageSize(), UInt64(1)<<frame_size_bits, false});
        request->physical=allocation_result.first*allocator->getPhysicalPageSize();
        request->supplied_backing=true;
    }
    if (!request && !is_guest && !Sim()->getCfg()->getBool("general/virtualized_environment") &&
        Sim()->getCfg()->hasKey("traceinput/offline_audit") && Sim()->getCfg()->getBool("traceinput/offline_audit")) {
        // Check against allocator ownership, independently of MMU PPN conversion.
        const UInt64 bytes=UInt64(1)<<frame_size_bits;
        OfflineTranslationAudit::instance().expect(address&~(bytes-1),
            allocation_result.first*allocator->getPhysicalPageSize(),bytes);
    }
    allocatePagetableFrames(address, core_id, allocation_result.first, frame_size_bits, frames, request);
}
