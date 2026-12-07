#pragma once
#include <cstdint>

// Carried by each dynamic instruction/uop/access, never by its current core.
struct MemoryAccessContext {
    bool fault_service = false;
    bool rep_transfer = false, rep_first = false, rep_last = false;
    unsigned rep_startup_cycles = 0, rep_cycles_per_chunk = 1;
    uint64_t service_request = 0;
    unsigned service_phase = 0;
    uint64_t initialization_audit = 0; // Nonzero only for audited clearing stores.
};
