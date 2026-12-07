// Create a factory class for page fault handlers
# pragma once
# include "page_fault_handler.h"
# include "parametric_page_fault_handler.h"
# include "utopia_page_fault_handler.h"
# include "physical_memory_allocator.h"
# include "page_fault_handler_base.h"
# include <string>


class HandlerFactory {

    public:
        // Create a page fault handler
        static PageFaultHandlerBase* createHandler(String handlerType, PhysicalMemoryAllocator *allocator, String name, bool is_guest) {

            if (handlerType == "default") {
                return new PageFaultHandler(allocator, name, is_guest);
            } else if (handlerType == "parametric") {
                return new ParametricPageFaultHandler(allocator, allocator->getPhysicalPageSize(), name, is_guest);
            } else if (handlerType == "utopia") {
                return new UtopiaPageFaultHandler(allocator, is_guest);
            }
              else {
                return NULL;
            }
        }
};
