#include "revimap_phase_accounting.h"
#include "offline_translation_audit.h"
#include "trace_thread.h"
#include "revimapos.h"
#include "trace_manager.h"
#include "simulator.h"
#include "core_manager.h"
#include "thread_manager.h"
#include "thread.h"
#include "dvfs_manager.h"
#include "instruction.h"
#include "dynamic_instruction.h"
#include "performance_model.h"
#include "instruction_decoder_wlib.h"
#include "micro_op.h"
#include "config.hpp"
#include "syscall_model.h"
#include "rob_performance_model.h"
#include "core.h"
#include "magic_client.h"
#include "branch_predictor.h"
#include "rng.h"
#include "routine_tracer.h"
#include "sim_api.h"

#include "stats.h"

#include <unistd.h>
#include <sys/syscall.h>

#include <x86_decoder.h>  // TODO remove when the decode function in microop perf model is adapted

int TraceThread::m_isa = 0;

TraceThread::TraceThread(Thread *thread, SubsecondTime time_start, String tracefile, String responsefile, app_id_t app_id, bool cleanup)
   : m__thread(NULL)
   , m_thread(thread)
   , m_time_start(time_start)
   , m_trace(tracefile.c_str(), responsefile.c_str(), thread->getId())
   , m_trace_has_pa(false)
   , m_optional_radix_mode(Sim()->getCfg()->getString("perf_model/mmu/type") == "radix64_optional")
   , m_address_randomization(Sim()->getCfg()->getBool("traceinput/address_randomization"))
   , m_appid_from_coreid(Sim()->getCfg()->getString("scheduler/type") == "sequential" ? true : false)
   , m_stop(false)
   , m_bbv_base(0)
   , m_bbv_count(0)
   , m_bbv_last(0)
   , m_bbv_end(false)
   , m_output_leftover_size(0)
   , m_tracefile(tracefile)
   , m_responsefile(responsefile)
   , m_app_id(app_id)
   , m_blocked(false)
   , m_cleanup(cleanup)
   , m_started(false)
   , m_stopped(false)
{

   m_trace.setHandleInstructionCountFunc(TraceThread::__handleInstructionCountFunc, this);
   m_trace.setHandleCacheOnlyFunc(TraceThread::__handleCacheOnlyFunc, this);
   if (Sim()->getCfg()->getBool("traceinput/mirror_output"))
      m_trace.setHandleOutputFunc(TraceThread::__handleOutputFunc, this);
   m_trace.setHandleSyscallFunc(TraceThread::__handleSyscallFunc, this);
   m_trace.setHandleNewThreadFunc(TraceThread::__handleNewThreadFunc, this);
   m_trace.setHandleJoinFunc(TraceThread::__handleJoinFunc, this);
   m_trace.setHandleMagicFunc(TraceThread::__handleMagicFunc, this);
   m_trace.setHandleEmuFunc(TraceThread::__handleEmuFunc, this);
   m_trace.setHandleForkFunc(TraceThread::__handleForkFunc, this);
   if (Sim()->getRoutineTracer())
      m_trace.setHandleRoutineFunc(TraceThread::__handleRoutineChangeFunc, TraceThread::__handleRoutineAnnounceFunc, this);

   if (m_address_randomization)
   {
      // Fisher-Yates shuffle, simultaneously initializing array to m_address_randomization_table[i] = i
      // See http://en.wikipedia.org/wiki/Fisher%E2%80%93Yates_shuffle#The_.22inside-out.22_algorithm
      // By using the app_id as a random seed, we get an app_id-specific pseudo-random permutation of 0..255
      UInt64 state = rng_seed(app_id);
      m_address_randomization_table[0] = 0;
      for(unsigned int i = 1; i < 256; ++i)
      {
         uint8_t j = rng_next(state) % (i + 1);
         m_address_randomization_table[i] = m_address_randomization_table[j];
         m_address_randomization_table[j] = i;
      }
   }

   thread->setVa2paFunc(_va2pa, (UInt64)this);
   m_detailed_faults=Sim()->isRevimapRunning() && Sim()->getRevimapOS()->detailedFaults();
   if(m_detailed_faults) {
      Sift::Reader helper(Sim()->getCfg()->getString("perf_model/revimap/fault_helper_trace").c_str());
      Sift::Instruction instruction;
      auto *cfg=Sim()->getCfg();
      if(cfg->hasKey("perf_model/revimap/fault_clearing"))
         m_clearing=RevimapClearing::mode(cfg->getString("perf_model/revimap/fault_clearing").c_str());
      int startup=cfg->hasKey("perf_model/revimap/fault_rep_startup_cycles")?cfg->getInt("perf_model/revimap/fault_rep_startup_cycles"):16;
      int interval=cfg->hasKey("perf_model/revimap/fault_rep_cycles_per_chunk")?cfg->getInt("perf_model/revimap/fault_rep_cycles_per_chunk"):1;
      RevimapClearing::validateTiming(startup,interval);m_rep_startup=startup;m_rep_interval=interval;
      for(unsigned i=0;i<RevimapClearing::Templates;++i) {
         if(!helper.Read(instruction) || instruction.sinst->addr!=(uint64_t(1)<<62)+4096+i*16)
            throw std::runtime_error("revimap_detailed: invalid helper template protocol");
         if(instruction.sinst->size!=RevimapClearing::sizes[i] ||
            std::memcmp(instruction.sinst->data,RevimapClearing::ops[i],RevimapClearing::sizes[i]))
            throw std::runtime_error("Invalid helper template bytes (regenerate helper)");
         m_helper_code[i]=*instruction.sinst; m_helper_code[i].next=nullptr;
      }
      if(helper.Read(instruction) || !helper.seenEndRecord())
         throw std::runtime_error("revimap_detailed: incomplete helper template");
   }
   
}

TraceThread::~TraceThread()
{
   if(m_rep_instruction) {
      for(auto u:*m_rep_instruction->getMicroOps())delete u;
      delete m_rep_instruction->getMicroOps();delete m_rep_instruction;delete m_rep_decoded;
   }
   for(auto entry:m_helper_decoder_cache) delete entry.second;
   delete m__thread;
   if (m_cleanup)
   {
      unlink(m_tracefile.c_str());
      unlink(m_responsefile.c_str());
   }
   for(std::unordered_map<IntPtr, const dl::DecodedInst *>::iterator i = m_decoder_cache.begin() ; i != m_decoder_cache.end() ; ++i)
   {
      delete (*i).second;
   }
}

UInt64 TraceThread::va2pa(UInt64 va, bool *noMapping)
{
   if (m_in_fault_helper || m_detailed_faults || m_optional_radix_mode) { if (noMapping) *noMapping = false; return va; }
   if (m_trace_has_pa)
   {
      UInt64 pa = m_trace.va2pa(va);
      if (pa != 0)
      {
         return pa;
      }
      else
      {
         if (noMapping)
            *noMapping = true;
         //else
         //   LOG_PRINT_WARNING("No mapping found for logical address %lx", va);
         // Fall through to construct an address with our thread id in the upper bits (assume address is private)
      }
   }

   UInt64 haddr;

   // When the scheduler is set to sequential, every thread with same core affinity
   // will be considered chunks of the same process, therefore they have the same
   // physical address space.
   if (m_appid_from_coreid)
   {
        haddr = UInt64(m_thread->getCore()->getId());
   }
   else
   {
        haddr = UInt64(m_thread->getAppId());
   }

   if (m_address_randomization)
   {
      // Set 16 bits to app_id | remap middle 36 bits using app_id-specific mapping | keep lower 12 bits (page offset)
      return (haddr << pa_core_shift) | (remapAddress(va >> va_page_shift) << va_page_shift) | (va & va_page_mask);
   }
   else
   {
      // Set 16 bits to app_id | keep lower 48 bits
      return (haddr << pa_core_shift) | (va & pa_va_mask);
   }
}

UInt64 TraceThread::remapAddress(UInt64 va_page)
{
   // va is the virtual address shifted right by the page size
   // By randomly remapping the lower 24 bits of va_page, addresses will be distributed
   // over a 1<<(16+3*8) = 64 GB range which should avoid artificial set contention in all cache levels.
   // Of course we want the remapping to be invertible so we never map different incoming addresses
   // onto the same outgoing address. This is guaranteed since m_address_randomization_table
   // contains each 0..255 number only once.
   UInt64 result = va_page;
   uint8_t *array = (uint8_t *)&result;
   array[0] = m_address_randomization_table[array[0]];
   array[1] = m_address_randomization_table[array[1]];
   array[2] = m_address_randomization_table[array[2]];
   return result;
}

void TraceThread::handleOutputFunc(uint8_t fd, const uint8_t *data, uint32_t size)
{
   FILE *fp;
   if (fd == 1)
      fp = stdout;
   else if (fd == 2)
      fp = stderr;
   else
      return;

   while(size)
   {
      const uint8_t* ptr = data;
      while(ptr < data + size && *ptr != '\r' && *ptr != '\n') ++ptr;
      if (ptr == data + size)
      {
         if (size > sizeof(m_output_leftover))
            size = sizeof(m_output_leftover);
         memcpy(m_output_leftover, data, size);
         m_output_leftover_size = size;
         break;
      }

      fprintf(fp, "[TRACE:%u] ", m_thread->getId());
      if (m_output_leftover_size)
      {
         fwrite(m_output_leftover, m_output_leftover_size, 1, fp);
         m_output_leftover_size = 0;
      }
      fwrite(data, ptr - data, 1, fp);
      fprintf(fp, "\n");

      while(ptr < data + size && (*ptr == '\r' || *ptr == '\n')) ++ptr;
      size -= (ptr - data);
      data = ptr;
   }
}

void TraceThread::drainOptionalMemory()
{
   if (Sim()->getInstrumentationMode() != InstMode::DETAILED) return;
   auto *rob = dynamic_cast<RobPerformanceModel*>(m_thread->getCore()->getPerformanceModel());
   if (!rob) throw std::runtime_error("radix64_optional: mapping ordering requires ROB performance model");
   rob->drainForMappingChange();
}

void TraceThread::applyPendingSyscalls()
{
   if (!m_optional_radix_mode || m_pending_syscalls.empty()) return;
   // Read(next_inst) invokes callbacks before inst has even entered the ROB.
   // Replay only after that earlier instruction, and retire its old-address
   // memory operations before changing any mapping or ending the application.
   m_replaying_syscall = true;
   for (const auto &call : m_pending_syscalls) {
      switch (call.number) {
         case SYS_mmap: case SYS_munmap: case SYS_mprotect: case SYS_mremap:
         case SYS_brk: case SYS_exit: case SYS_exit_group:
            drainOptionalMemory(); break;
      }
      handleSyscallFunc(call.number, call.data.data(), call.data.size());
   }
   m_pending_syscalls.clear();
   m_replaying_syscall = false;
}

uint64_t TraceThread::handleSyscallFunc(uint16_t syscall_number, const uint8_t *data, uint32_t size)
{
   // Offline PinPlay execution already resolved syscall outcomes and waits.
   // In particular exit_group must not kill readers still consuming their trace.
   if (Sim()->getTraceManager()->offline()) return 0;
   if (m_optional_radix_mode && !m_replaying_syscall) {
      m_pending_syscalls.push_back({syscall_number, std::vector<uint8_t>(data, data+size)});
      return 0;
   }
   // std::cerr << "Syscall: " << syscall_number << std::endl;

   // We may have been blocked in a system call, if we start executing instructions again that means we're continuing
   if (m_blocked)
   {
      unblock();
   }

   LOG_ASSERT_ERROR(m_thread->getCore(), "Cannot execute while not on a core");
   uint64_t ret = 0;

   switch(syscall_number)
   {
      case SYS_exit_group:
         if (Sim()->getCfg()->getString("perf_model/mmu/type") == "radix64_optional") {
            LOG_ASSERT_ERROR(size == sizeof(SyscallMdl::syscall_args_t), "Invalid exit trace record");
            auto *exit_args = (SyscallMdl::syscall_args_t *)data;
            if (exit_args->arg0 != 0) throw std::runtime_error("radix64_optional: recorded application exit was nonzero");
            printf("[RADIX64_OPTIONAL] VALID_TRACE_EXIT\n");
         }
         Sim()->getTraceManager()->endApplication(this, getCurrentTime());
         break;

      default:
      {
         LOG_ASSERT_ERROR(size == sizeof(SyscallMdl::syscall_args_t), "Syscall arguments not the correct size");

         SyscallMdl::syscall_args_t *args = (SyscallMdl::syscall_args_t *) data;

         m_blocked = m_thread->getSyscallMdl()->runEnter(syscall_number, *args);
         if (m_blocked == false)
         {
            ret = m_thread->getSyscallMdl()->runExit(ret);
         }
         break;
      }
   }

   return ret;
}

int32_t TraceThread::handleNewThreadFunc()
{
   return Sim()->getTraceManager()->createThread(m_app_id, getCurrentTime(), m_thread->getId());
}

int32_t TraceThread::handleForkFunc()
{
   return Sim()->getTraceManager()->createApplication(getCurrentTime(), m_thread->getId());
}

int32_t TraceThread::handleJoinFunc(int32_t join_thread_id)
{
   Sim()->getThreadManager()->joinThread(m_thread->getId(), join_thread_id);
   return 0;
}

uint64_t TraceThread::handleMagicFunc(uint64_t a, uint64_t b, uint64_t c)
{
   return handleMagicInstruction(m_thread->getId(), a, b, c);
}

void TraceThread::handleRoutineChangeFunc(Sift::RoutineOpType event, uint64_t eip, uint64_t esp, uint64_t callEip)
{
   switch(event)
   {
      case Sift::RoutineEnter:
         m_thread->getRoutineTracer()->routineEnter(eip, esp, callEip);
         break;
      case Sift::RoutineExit:
         m_thread->getRoutineTracer()->routineExit(eip, esp);
         break;
      case Sift::RoutineAssert:
         m_thread->getRoutineTracer()->routineAssert(eip, esp);
         break;
      default:
         LOG_PRINT_ERROR("Invalid Sift::RoutineOpType %d", event);
   }
}

bool TraceThread::handleEmuFunc(Sift::EmuType type, Sift::EmuRequest &req, Sift::EmuReply &res)
{
   // We may have been blocked in a system call, if we start executing instructions again that means we're continuing
   if (m_blocked)
   {
      unblock();
   }

   LOG_ASSERT_ERROR(m_thread->getCore(), "Cannot execute while not on a core");

   switch(type)
   {
      case Sift::EmuTypeRdtsc:
      {
         SubsecondTime cycles_fs = getCurrentTime();
         // Convert SubsecondTime to cycles in global clock domain
         const ComponentPeriod *dom_global = Sim()->getDvfsManager()->getGlobalDomain();
         UInt64 cycles = SubsecondTime::divideRounded(cycles_fs, *dom_global);

         res.rdtsc.cycles = cycles;
         return true;
      }
      case Sift::EmuTypeGetProcInfo:
      {
         res.getprocinfo.procid = m_thread->getCore()->getId();
         res.getprocinfo.nprocs = Sim()->getConfig()->getApplicationCores();
         res.getprocinfo.emunprocs = Sim()->getConfig()->getOSEmuNprocs() ? Sim()->getConfig()->getOSEmuNprocs() : Sim()->getConfig()->getApplicationCores();
         return true;
      }
      case Sift::EmuTypeGetTime:
      {
         res.gettime.time_ns = Sim()->getConfig()->getOSEmuTimeStart() * 1000000000
                             + getCurrentTime().getNS();
         return true;
      }
      case Sift::EmuTypeCpuid:
      {
         cpuid_result_t result;
         m_thread->getCore()->emulateCpuid(req.cpuid.eax, req.cpuid.ecx, result);
         res.cpuid.eax = result.eax;
         res.cpuid.ebx = result.ebx;
         res.cpuid.ecx = result.ecx;
         res.cpuid.edx = result.edx;
         return true;
      }
      case Sift::EmuTypeSetThreadInfo:
      {
         m_thread->m_os_info.tid = req.setthreadinfo.tid;
         return true;
      }
      case Sift::EmuTypePAPIstart:
      {
        m_papi_counters = new long long[NUM_PAPI_COUNTERS];
        for(unsigned int i = 0; i < NUM_PAPI_COUNTERS; i++)
          m_papi_counters[i] = 0;
        return true;
      }
      case Sift::EmuTypePAPIread:
      {
        m_papi_counters[PAPI_TOT_INS] = m_thread->getCore()->getPerformanceModel()->getInstructionCount();

        SubsecondTime cycles_fs = getCurrentTime();
        // Convert SubsecondTime to cycles in global clock domain
        const ComponentPeriod *dom_global = Sim()->getDvfsManager()->getGlobalDomain();
        UInt64 cycles = SubsecondTime::divideRounded(cycles_fs, *dom_global);

        m_papi_counters[PAPI_TOT_CYC] = cycles;

        UInt64 load_misses_l1d = Sim()->getStatsManager()->getMetricObject("L1-D", m_thread->getCore()->getId(), "load-misses")->recordMetric();
        UInt64 store_misses_l1d= Sim()->getStatsManager()->getMetricObject("L1-D", m_thread->getCore()->getId(), "store-misses")->recordMetric();

        UInt64 load_misses_l2  = Sim()->getStatsManager()->getMetricObject("L2", m_thread->getCore()->getId(), "load-misses")->recordMetric();
        UInt64 store_misses_l2 = Sim()->getStatsManager()->getMetricObject("L2", m_thread->getCore()->getId(), "store-misses")->recordMetric();

        UInt64 load_misses_l3  = Sim()->getStatsManager()->getMetricObject("L3", m_thread->getCore()->getId(), "load-misses")->recordMetric();
        UInt64 store_misses_l3 = Sim()->getStatsManager()->getMetricObject("L3", m_thread->getCore()->getId(), "store-misses")->recordMetric();


        m_papi_counters[PAPI_L1_DCM] = load_misses_l1d + store_misses_l1d;
        m_papi_counters[PAPI_L2_DCM] = load_misses_l2 + store_misses_l2;
        m_papi_counters[PAPI_L3_TCM] = load_misses_l3 + store_misses_l3;

        m_papi_counters[PAPI_BR_MSP] = m_thread->getCore()->getPerformanceModel()->getBranchPredictor()->getNumIncorrectPredictions();

        for(unsigned i = 0; i < NUM_PAPI_COUNTERS; i++)
          res.papi.values[i] = m_papi_counters[i];

        return true;
      }
      default:
         // Not emulated
         return false;
   }
}

void TraceThread::handleRoutineAnnounceFunc(uint64_t eip, const char *name, const char *imgname, uint64_t offset, uint32_t line, uint32_t column, const char *filename)
{
   Sim()->getRoutineTracer()->addRoutine(eip, name, imgname, offset, column, line, filename);
}

SubsecondTime TraceThread::getCurrentTime() const
{
   LOG_ASSERT_ERROR(m_thread->getCore() != NULL, "Cannot get time while not on a core");
   return m_thread->getCore()->getPerformanceModel()->getElapsedTime();
}

Instruction* TraceThread::decode(Sift::Instruction &inst)
{

   //printf("PC: %lx Size: %d num_addresses=%d is_branch=%d\n", inst.sinst->addr, inst.sinst->size, inst.num_addresses, inst.is_branch);
   if (m_decoder_cache.count(inst.sinst->addr) == 0)
      m_decoder_cache[inst.sinst->addr] = staticDecode(inst);
   
   const dl::DecodedInst& dec_inst = *(m_decoder_cache[inst.sinst->addr]);

   OperandList list;

   // Ignore memory-referencing operands in NOP instructions
   if (!(dec_inst.is_nop()))
   {
      for(uint32_t mem_idx = 0; mem_idx < Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
         if (Sim()->getDecoder()->op_read_mem(&dec_inst, mem_idx))
            list.push_back(Operand(Operand::MEMORY, 0, Operand::READ));

      for(uint32_t mem_idx = 0; mem_idx < Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
         if (Sim()->getDecoder()->op_write_mem(&dec_inst, mem_idx))
            list.push_back(Operand(Operand::MEMORY, 0, Operand::WRITE));
   }

   Instruction *instruction;
   if (inst.is_branch)
     instruction = new BranchInstruction(list); 

   else
      instruction = new GenericInstruction(list);

   instruction->setAddress(va2pa(inst.sinst->addr));
   instruction->setSize(inst.sinst->size);
   instruction->setAtomic(dec_inst.is_atomic());
   instruction->setDisassembly(dec_inst.disassembly_to_str().c_str());
   
   const std::vector<const MicroOp*> *uops = InstructionDecoder::decode(inst.sinst->addr, &dec_inst, instruction);
   instruction->setMicroOps(uops);

   return instruction;
}

Sift::Mode TraceThread::handleInstructionCountFunc(uint32_t icount)
{
   if (!m_started)
   {
      // Received first instruction, let TraceManager know our SIFT connection is up and running
      Sim()->getTraceManager()->signalStarted();
      m_started = true;
   }

   // We may have been blocked in a system call, if we start executing instructions again that means we're continuing
   if (m_blocked)
   {
      unblock();
   }

   Core *core = m_thread->getCore();
   LOG_ASSERT_ERROR(core, "We cannot execute instructions while not on a core");
   SubsecondTime time = core->getPerformanceModel()->getElapsedTime();
   core->countInstructions(0, icount);

   if (Sim()->getInstrumentationMode() == InstMode::DETAILED && icount)
   {
      // We're in detailed mode, but our SIFT recorder doesn't know it yet
      // Do something to advance time
      core->getPerformanceModel()->queuePseudoInstruction(new UnknownInstruction(icount * core->getDvfsDomain()->getPeriod()));
      core->getPerformanceModel()->iterate();
   }

   // We may have been rescheduled
   if (m_thread->reschedule(time, core))
   {
      core = m_thread->getCore();
      core->getPerformanceModel()->queuePseudoInstruction(new SyncInstruction(time, SyncInstruction::UNSCHEDULED));
   }

   switch(Sim()->getInstrumentationMode())
   {
      case InstMode::FAST_FORWARD:
         return Sift::ModeIcount;
      case InstMode::CACHE_ONLY:
         return Sift::ModeMemory;
      case InstMode::DETAILED:
         return Sift::ModeDetailed;
      case InstMode::INVALID:
         return Sift::ModeUnknown;
   }
   assert(false);
}

void TraceThread::handleCacheOnlyFunc(uint8_t icount, Sift::CacheOnlyType type, uint64_t eip, uint64_t address)
{
   Core *core = m_thread->getCore();
   if (!core)
   {
      //LOG_PRINT_WARNING("Ignoring warmup while not on a core");
      return;
   }
   //LOG_ASSERT_ERROR(core, "We cannot perform warmup while not on a core");

   if (icount)
      core->countInstructions(0, icount);

   switch(type)
   {
      case Sift::CacheOnlyBranchTaken:
      case Sift::CacheOnlyBranchNotTaken:
      {
         bool taken = (type == Sift::CacheOnlyBranchTaken);
         bool mispredict = core->accessBranchPredictor(va2pa(eip), taken, false, va2pa(address));
         if (mispredict)
            core->getPerformanceModel()->handleBranchMispredict();
         break;
      }

      case Sift::CacheOnlyMemRead:
      case Sift::CacheOnlyMemWrite:
         core->accessMemory(
               Core::NONE,
               type == Sift::CacheOnlyMemRead ? Core::READ : Core::WRITE,
               va2pa(address),
               NULL,
               4,
               Core::MEM_MODELED_COUNT,
               va2pa(eip));
         break;

      case Sift::CacheOnlyMemIcache:
         if (Sim()->getConfig()->getEnableICacheModeling())
            core->readInstructionMemory(va2pa(eip), address);
         break;
   }
}

const dl::DecodedInst* TraceThread::staticDecode(Sift::Instruction &inst)
{
   dl::DecodedInst *dec_inst = m_factory->CreateInstruction(Sim()->getDecoder(), inst.sinst->data, 
                                                            inst.sinst->size, inst.sinst->addr);
   Sim()->getDecoder()->decode(dec_inst, (dl::dl_isa)inst.isa);
   return dec_inst;
}

void TraceThread::handleInstructionWarmup(Sift::Instruction &inst, Sift::Instruction &next_inst, Core *core, bool do_icache_warmup, UInt64 icache_warmup_addr, UInt64 icache_warmup_size)
{
   if (m_decoder_cache.count(inst.sinst->addr) == 0)
      m_decoder_cache[inst.sinst->addr] = staticDecode(inst);
   
   const dl::DecodedInst &dec_inst = *(m_decoder_cache[inst.sinst->addr]);

   // Warmup instruction caches

   if (do_icache_warmup && Sim()->getConfig()->getEnableICacheModeling())
   {
      core->readInstructionMemory(va2pa(icache_warmup_addr), icache_warmup_size);
   }

   // Warmup branch predictor

   if (inst.is_branch)
   {
      bool mispredict = core->accessBranchPredictor(va2pa(inst.sinst->addr), inst.taken, dec_inst.is_indirect_branch(), va2pa(next_inst.sinst->addr));
      if (mispredict)
         core->getPerformanceModel()->handleBranchMispredict();
   }

   // Warmup data caches

   if (inst.executed)
   {
      const bool is_atomic_update = dec_inst.is_atomic();
      const bool is_prefetch = dec_inst.is_prefetch();

      // Ignore memory-referencing operands in NOP instructions
      if (!dec_inst.is_nop())
      {
         for(uint32_t mem_idx = 0; mem_idx <  Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
         {
            if (Sim()->getDecoder()->op_read_mem(&dec_inst, mem_idx))
            {
               UInt64 mem_address;
               // LDP ARM instructions, second element to be loaded, using the address of the first element
               if (dec_inst.is_mem_pair() && ((int)mem_idx == (inst.num_addresses + 1)))  
               {
                  LOG_ASSERT_ERROR((int)mem_idx < (inst.num_addresses + 1), "Did not receive enough data addresses");
                  
                  mem_address = inst.addresses[mem_idx - 1] + Sim()->getDecoder()->size_mem_op(&dec_inst, mem_idx);
               }
               else
               {
                  LOG_ASSERT_ERROR(mem_idx < inst.num_addresses, "Did not receive enough data addresses");
                 
                  mem_address = inst.addresses[mem_idx];
               }
               
               bool no_mapping = false;
               UInt64 pa = va2pa(mem_address, is_prefetch ? &no_mapping : NULL);
               if (no_mapping)
                  continue;

               core->accessMemory(
                     /*(is_atomic_update) ? Core::LOCK :*/ Core::NONE,
                     (is_atomic_update) ? Core::READ_EX : Core::READ,
                     pa,
                     NULL,
                     Sim()->getDecoder()->size_mem_op(&dec_inst, mem_idx),
                     Core::MEM_MODELED_COUNT,
                     va2pa(inst.sinst->addr));
            }
         }

         for(uint32_t mem_idx = 0; mem_idx < Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
         {
            if (Sim()->getDecoder()->op_write_mem(&dec_inst, mem_idx))
            {
               UInt64 mem_address;
               // STP ARM instructions, second element to be stored, using the address of the first element
               if (dec_inst.is_mem_pair() && ((int)mem_idx == (inst.num_addresses + 1)))  
               {
                  LOG_ASSERT_ERROR((int)mem_idx < (inst.num_addresses + 1), "Did not receive enough data addresses");
                  
                  mem_address = inst.addresses[mem_idx - 1] + Sim()->getDecoder()->size_mem_op(&dec_inst, mem_idx);
               }
               else
               {
                  LOG_ASSERT_ERROR(mem_idx < inst.num_addresses, "Did not receive enough data addresses");
                 
                  mem_address = inst.addresses[mem_idx];
               }
               
               bool no_mapping = false;
               UInt64 pa = va2pa(mem_address, is_prefetch ? &no_mapping : NULL);
               if (no_mapping)
                  continue;

               if (is_atomic_update)
                  core->logMemoryHit(false, Core::WRITE, pa, Core::MEM_MODELED_COUNT, va2pa(inst.sinst->addr));
               else
                  core->accessMemory(
                        /*(is_atomic_update) ? Core::UNLOCK :*/ Core::NONE,
                        Core::WRITE,
                        pa,
                        NULL,
                        Sim()->getDecoder()->size_mem_op(&dec_inst, mem_idx),
                        Core::MEM_MODELED_COUNT,
                        va2pa(inst.sinst->addr));
            }
         }
      }
   }
}

PerformanceModel *TraceThread::handleInstructionDetailed(Sift::Instruction &inst, Sift::Instruction &next_inst, PerformanceModel *prfmdl, MemoryAccessContext context)
{

   // Set up instruction

   if (m_icache.count(inst.sinst->addr) == 0)
      m_icache[inst.sinst->addr] = decode(inst);
   // Here get the decoder instruction without checking, because we must have it for sure
   const dl::DecodedInst &dec_inst = *(m_decoder_cache[inst.sinst->addr]);

   if(m_detailed_faults && !m_in_fault_helper) {
      prepareFaults(inst,dec_inst);
      prfmdl=m_thread->getCore()->getPerformanceModel();
   }

   Instruction *ins = m_icache[inst.sinst->addr];
   DynamicInstruction *dynins = prfmdl->createDynamicInstruction(ins, va2pa(inst.sinst->addr));

   dynins->memory_context = context;

   // Add dynamic instruction info

   if (inst.is_branch)
   {
      dynins->addBranch(inst.taken, va2pa(next_inst.sinst->addr), dec_inst.is_indirect_branch());
   }

   // Ignore memory-referencing operands in NOP instructions
   if (!dec_inst.is_nop())
   {
      const bool is_prefetch = dec_inst.is_prefetch();

      for(uint32_t mem_idx = 0; mem_idx < Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
      {
         if (Sim()->getDecoder()->op_read_mem(&dec_inst, mem_idx))
         {
            addDetailedMemoryInfo(dynins, inst, dec_inst, mem_idx, Operand::READ, is_prefetch, prfmdl);
         }
      }

      for(uint32_t mem_idx = 0; mem_idx < Sim()->getDecoder()->num_memory_operands(&dec_inst); ++mem_idx)
      {
         if (Sim()->getDecoder()->op_write_mem(&dec_inst, mem_idx))
         {
            addDetailedMemoryInfo(dynins, inst, dec_inst, mem_idx, Operand::WRITE, is_prefetch, prfmdl);
         }
      }
   }

   // Push instruction

   prfmdl->queueInstruction(dynins);

   // simulate

   prfmdl->iterate();
   return prfmdl;
}

void TraceThread::addDetailedMemoryInfo(DynamicInstruction *dynins, Sift::Instruction &inst, const dl::DecodedInst &decoded_inst, uint32_t mem_idx, Operand::Direction op_type, bool is_prefetch, PerformanceModel *prfmdl)
{
   UInt64 mem_address;
   // LDP/STP ARM instructions, second element to be ld/st, using the address of the first element
   if (decoded_inst.is_mem_pair() && ((int)mem_idx == inst.num_addresses))  
   {
      assert((int)mem_idx < (inst.num_addresses + 1));
      mem_address = inst.addresses[mem_idx - 1] + Sim()->getDecoder()->size_mem_op(&decoded_inst, mem_idx);
   }
   else
   {
      assert(mem_idx < inst.num_addresses);
      mem_address = inst.addresses[mem_idx];
   }
               
   bool no_mapping = false;
   UInt64 pa = va2pa(mem_address, is_prefetch ? &no_mapping : NULL);
   if(m_detailed_faults && !m_in_fault_helper && is_prefetch &&
      !Sim()->getRevimapOS()->prefetchMapped(m_thread->getAppId(),m_thread->getCore()->getId(),mem_address,prfmdl->getElapsedTime())) no_mapping=true;

   if (no_mapping)
   {
      dynins->addMemory(
         inst.executed,
         SubsecondTime::Zero(),
         0,
         Sim()->getDecoder()->size_mem_op(&decoded_inst, mem_idx),
         op_type,
         0,
         HitWhere::PREFETCH_NO_MAPPING);
   }
   else
   {
      dynins->addMemory(
         inst.executed,
         SubsecondTime::Zero(),
         pa,
         Sim()->getDecoder()->size_mem_op(&decoded_inst, mem_idx),
         op_type,
         0,
         HitWhere::UNKNOWN);
   }
}

void TraceThread::unblock()
{
   LOG_ASSERT_ERROR(m_blocked == true, "Must call only when m_blocked == true");

   SubsecondTime end_time = Sim()->getClockSkewMinimizationServer()->getGlobalTime(true /*upper_bound*/);
   m_thread->getSyscallMdl()->runExit(0);
   {
      ScopedLock sl(Sim()->getThreadManager()->getLock());
      // We were blocked on a system call, but started executing instructions again.
      // This means we woke up. Since there is no explicit wakeup nor an associated time,
      // use global time.
      Sim()->getThreadManager()->resumeThread_async(m_thread->getId(), INVALID_THREAD_ID, end_time, NULL);
   }

   if (m_thread->getCore())
   {
      m_thread->getCore()->getPerformanceModel()->queuePseudoInstruction(new SyncInstruction(end_time, SyncInstruction::SYSCALL));
   }
   else
   {
      // We were scheduled out during the system call
      m_thread->reschedule(end_time, NULL);
      m_thread->getCore()->getPerformanceModel()->queuePseudoInstruction(new SyncInstruction(end_time, SyncInstruction::UNSCHEDULED));
   }

   m_blocked = false;
}

void TraceThread::run()
{
   // Set thread name for Sniper-in-Sniper simulations
   String threadName = String("trace-") + itostr(m_thread->getId());
   SimSetThreadName(threadName.c_str());

   Sim()->getThreadManager()->onThreadStart(m_thread->getId(), m_time_start);

   // Open the trace (be sure to do this before potentially blocking on reschedule() as this causes deadlock)
   m_trace.initStream();
   m_trace_has_pa = m_trace.getTraceHasPhysicalAddresses();

   if (m_thread->getCore() == NULL)
   {
      // We didn't get scheduled on startup, wait here
      SubsecondTime time = SubsecondTime::Zero();
      m_thread->reschedule(time, NULL);
   }

   Core *core = m_thread->getCore();
   PerformanceModel *prfmdl = core->getPerformanceModel();

   Sift::Instruction inst, next_inst;

   bool have_first = m_trace.Read(inst);
   applyPendingSyscalls();
   const bool offline = Sim()->getTraceManager()->offline();
   UInt64 offline_count = 0;

   while(have_first)
   {
      const bool have_next = m_trace.Read(next_inst);
      if (!have_next && !offline && !m_optional_radix_mode) break;
      if (!have_next) next_inst = inst;
      if (offline) {
         if (Sim()->getTraceManager()->offlinePhaseDue(m_thread->getId(), offline_count)) {
            core->countInstructions(m_bbv_base, m_bbv_count);
            m_bbv_count = 0;
            Sim()->getTraceManager()->offlinePhaseCheckpoint(m_thread, offline_count);
         }
         Sim()->getTraceManager()->offlineCheckpoint(m_thread, offline_count);
      }
      if (!m_started)
      {
         // Received first instructions, let TraceManager know our SIFT connection is up and running
         // Only enable once we have received two instructions, otherwise, we could deadlock
         Sim()->getTraceManager()->signalStarted();
         m_started = true;
      }
      if (m_blocked)
      {
         unblock();
      }

      core = m_thread->getCore();
      prfmdl = core->getPerformanceModel();

      bool do_icache_warmup = false;
      UInt64 icache_warmup_addr = 0, icache_warmup_size = 0;

      // Reconstruct and count basic blocks

      if (m_bbv_end || m_bbv_last != inst.sinst->addr)
      {
         // We're the start of a new basic block
         core->countInstructions(m_bbv_base, m_bbv_count);
         // In cache-only mode, we'll want to do I-cache warmup
         if (m_bbv_base)
         {
            do_icache_warmup = true;
            icache_warmup_addr = m_bbv_base;
            icache_warmup_size = m_bbv_last - m_bbv_base;
         }
         // Set up new basic block info
         m_bbv_base = inst.sinst->addr;
         m_bbv_count = 0;
      }
      m_bbv_count++;
      m_bbv_last = inst.sinst->addr + inst.sinst->size;
      // Force BBV end on non-taken branches
      m_bbv_end = inst.is_branch;


      switch(Sim()->getInstrumentationMode())
      {
         case InstMode::FAST_FORWARD:
            break;

         case InstMode::CACHE_ONLY:
            handleInstructionWarmup(inst, next_inst, core, do_icache_warmup, icache_warmup_addr, icache_warmup_size);
            break;

         case InstMode::DETAILED:
            prfmdl = handleInstructionDetailed(inst, next_inst, prfmdl);
            core = prfmdl->getCore();
            break;

         default:
            LOG_PRINT_ERROR("Unknown instrumentation mode");
      }


      // We may have been rescheduled to a different core
      // by prfmdl->iterate (in handleInstructionDetailed),
      // or core->countInstructions (when using a fast-forward performance model)
      SubsecondTime time = prfmdl->getElapsedTime();
      if (m_thread->reschedule(time, core))
      {
         core = m_thread->getCore();
         prfmdl = core->getPerformanceModel();
      }


      applyPendingSyscalls();
      if (m_stop)
         break;

      ++offline_count;
      if (!have_next) break;
      inst = next_inst;
   }

   if (offline)
   {
      if (!m_stop && !m_trace.seenEndRecord()) throw std::runtime_error("Offline trace missing end record");
      if (Sim()->getInstrumentationMode() == InstMode::DETAILED) {
         auto *rob = dynamic_cast<RobPerformanceModel*>(m_thread->getCore()->getPerformanceModel());
         if (!rob) throw std::runtime_error("Offline completion requires ROB model");
         rob->drainForMappingChange();
      }
      m_thread->getCore()->countInstructions(m_bbv_base, m_bbv_count);
      m_bbv_count = 0;
      Sim()->getTraceManager()->offlinePhaseCheckpoint(m_thread, offline_count);
      Sim()->getTraceManager()->offlineCheckpoint(m_thread, offline_count);
      printf("[OFFLINE_THREAD] tid=%u app=%u instructions=%" PRIu64 "\n", m_thread->getId(), m_app_id, offline_count);
   }

   if (!offline && m_optional_radix_mode && !m_stop) {
      if (!m_trace.seenEndRecord()) throw std::runtime_error("radix64_optional: trace missing end record");
      drainOptionalMemory();
      m_thread->getCore()->countInstructions(m_bbv_base, m_bbv_count);
      m_bbv_count = 0;
      printf("[RADIX64_OPTIONAL] VALID_TRACE_END\n");
   }
   printf("[TRACE:%u] -- %s --\n", m_thread->getId(), m_stop ? "STOP" : "DONE");

   SubsecondTime time_end = prfmdl->getElapsedTime();

   Sim()->getThreadManager()->onThreadExit(m_thread->getId());
   Sim()->getTraceManager()->signalDone(this, time_end, m_stop /*aborted*/);
}

void TraceThread::spawn()
{
   m__thread = _Thread::create(this);
   m__thread->run();
}

UInt64 TraceThread::getProgressExpect()
{
   return m_trace.getLength();
}

UInt64 TraceThread::getProgressValue()
{
   return m_trace.getPosition();
}

void TraceThread::frontEndStop(){
	m_trace.frontEndStop();
}

void TraceThread::handleAccessMemory(Core::lock_signal_t lock_signal, Core::mem_op_t mem_op_type, IntPtr d_addr, char* data_buffer, UInt32 data_size)
{
   Sift::MemoryLockType sift_lock_signal;
   Sift::MemoryOpType sift_mem_op;

   switch (lock_signal)
   {
      case (Core::NONE):
         sift_lock_signal = Sift::MemNoLock;
         break;
      case (Core::LOCK):
         sift_lock_signal = Sift::MemLock;
         break;
      case (Core::UNLOCK):
         sift_lock_signal = Sift::MemUnlock;
         break;
      default:
         sift_lock_signal = Sift::MemInvalidLock;
         break;
   }

   switch (mem_op_type)
   {
      case (Core::READ):
      case (Core::READ_EX):
         sift_mem_op = Sift::MemRead;
         break;
      case (Core::WRITE):
         sift_mem_op = Sift::MemWrite;
         break;
      default:
         sift_mem_op = Sift::MemInvalidOp;
         break;
   }

   m_trace.AccessMemory(sift_lock_signal, sift_mem_op, d_addr, (uint8_t*)data_buffer, data_size);
}

void TraceThread::prepareFaults(Sift::Instruction &inst, const dl::DecodedInst &decoded) {
    auto *os=Sim()->getRevimapOS();
    auto prepare=[&](uint64_t address,uint64_t bytes,RevimapFault::Access access) {
        if(!bytes || address+bytes-1<address) throw std::runtime_error("Invalid fault operand extent");
        auto last=(address+bytes-1)>>12;
        for(auto page=address>>12;;++page) {
            os->serviceFault(m_thread,page==address>>12?address:page<<12,access,
                [this](const RevimapFault::Request &r){return runFaultHelper(r);});
            if(page==last)break;
        }
    };
    if(Sim()->getConfig()->getEnableICacheModeling()) prepare(inst.sinst->addr,inst.sinst->size,RevimapFault::Access::Execute);
    if(!inst.executed || decoded.is_nop() || decoded.is_prefetch()) return;
    for(unsigned i=0;i<Sim()->getDecoder()->num_memory_operands(&decoded);++i) {
        if(!Sim()->getDecoder()->op_read_mem(&decoded,i) && !Sim()->getDecoder()->op_write_mem(&decoded,i)) continue;
        if(i>=inst.num_addresses) throw std::runtime_error("revimap_detailed requires recorded x86 memory operands");
        auto access=Sim()->getDecoder()->op_write_mem(&decoded,i)?RevimapFault::Access::Write:RevimapFault::Access::Read;
        prepare(inst.addresses[i],Sim()->getDecoder()->size_mem_op(&decoded,i),access);
    }
}

SubsecondTime TraceThread::runFaultHelper(const RevimapFault::Request &request) {
    request.validate();
    auto *pm=m_thread->getCore()->getPerformanceModel();
    if(!dynamic_cast<RobPerformanceModel*>(pm) || m_in_fault_helper)
        throw std::runtime_error("Invalid fault helper execution context");
    SubsecondTime scheduler_wait=SubsecondTime::Zero();
    auto reschedule=[&]() {
        auto *previous=pm;
        auto time=previous->getElapsedTime(), before=time;
        if(m_thread->reschedule(time,previous->getCore())) {
            previous->countFaultServiceReschedule(time-before);
            scheduler_wait+=time-before;
        }
        pm=m_thread->getCore()->getPerformanceModel();
    };
    // Drain before the scheduling boundary, never access an old ROB after yielding.
    auto drain=[&]() {
        dynamic_cast<RobPerformanceModel*>(pm)->drainForMappingChange(false);
        pm->synchronize();reschedule();
    };
    drain();
    const bool audit=Sim()->getCfg()->hasKey("traceinput/offline_audit") && Sim()->getCfg()->getBool("traceinput/offline_audit");
    if(audit) OfflineTranslationAudit::instance().beginInitialization(request.id,request.clear);
    m_icache.swap(m_helper_icache);m_decoder_cache.swap(m_helper_decoder_cache);
    m_in_fault_helper=true;
    auto &phases=RevimapFault::PhaseAccounting::instance();
    phases.begin(request.id,request.page_bits);
    unsigned phase=RevimapFault::Entry;
    try {
        auto emit=[&](unsigned op,uint64_t address=0,bool initialization=false,bool taken=false) {
            Sift::Instruction inst{}; inst.sinst=&m_helper_code.at(op);inst.executed=true;inst.isa=0;
            if(RevimapClearing::memory(op)) { inst.num_addresses=1;inst.addresses[0]=address; }
            MemoryAccessContext context;context.fault_service=true;
            context.service_request=request.id;context.service_phase=phase;
            unsigned category=(op>=10 && op<18)?2:(op<=3?op:0);
            phases.emit(request.id,phase,category);
            if(initialization && audit) context.initialization_audit=request.id;
            pm->countFaultServiceInstruction(category);
            inst.is_branch=op==8;inst.taken=taken;
            Sift::Instruction next=inst;next.sinst=&m_helper_code.at(op==8 && taken?6:9);
            pm=handleInstructionDetailed(inst,next,pm,context);
            reschedule();
        };
        const auto scale=Sim()->getCfg()->hasKey("perf_model/revimap/fault_phase_work_scale")?
            Sim()->getCfg()->getInt("perf_model/revimap/fault_phase_work_scale"):1;
        if(scale<0 || scale>16)throw std::runtime_error("Invalid fault phase work scale");
        // Independent LEAs model uncalibrated non-memory phase work. Clearing
        // and observed allocator memory traffic do not scale with this knob.
        auto compute=[&](unsigned count){for(unsigned i=0;i<count*scale;++i)emit(0);};
        auto clear=[&](const RevimapFault::Region &region) {
            if(m_clearing!=RevimapClearing::Scalar) {
                const unsigned setup=m_clearing==RevimapClearing::RepStosq?18:20, rep=setup+1;
                if(!m_rep_instruction) {
                    Sift::Instruction inst{};inst.sinst=&m_helper_code.at(rep);inst.isa=0;
                    const auto *decoded=staticDecode(inst);m_rep_decoded=decoded;
                    OperandList operands;operands.emplace_back(Operand::MEMORY,0,Operand::WRITE);
                    m_rep_instruction=new GenericInstruction(operands);
                    m_rep_instruction->setAddress(inst.sinst->addr);m_rep_instruction->setSize(inst.sinst->size);
                    auto *uop=new MicroOp();uop->setDecodedInstruction(decoded);
                    // Internal engine transfer, not an AVX instruction or one byte STOS.
                    uop->makeStore(0,0,decoded->inst_num_id(),"REP-STOS-transfer",RevimapClearing::ChunkBytes);
                    // Preserve dependencies on count/zero setup. Physical addresses are
                    // supplied explicitly, so no per-byte RDI/RCX update uops are emitted.
                    uop->addSourceRegister(XED_REG_RAX,"rax");
                    uop->addSourceRegister(XED_REG_RCX,"rcx");
                    uop->addSourceRegister(XED_REG_RDI,"rdi");
                    uop->setInstruction(m_rep_instruction);uop->setFirst(false);uop->setLast(false);
                    Memory::Access ip;ip.set(inst.sinst->addr);uop->setInstructionPointer(ip);
                    m_rep_instruction->setMicroOps(new std::vector<const MicroOp*>{uop});
                }
                RevimapClearing::transfers(region.physical,region.bytes,[&](uint64_t address,bool first,bool last) {
                    if(first) {
                        emit(setup);emit(4); // mov ecx, count; xor eax,eax
                        phases.emit(request.id,phase,0);pm->countFaultServiceInstruction(0);
                    }
                    auto *dyn=pm->createDynamicInstruction(m_rep_instruction,m_rep_instruction->getAddress());
                    auto &ctx=dyn->memory_context;ctx.fault_service=true;
                    ctx.service_request=request.id;ctx.service_phase=phase;
                    ctx.initialization_audit=audit?request.id:0;
                    ctx.rep_transfer=true;ctx.rep_first=first;ctx.rep_last=last;
                    ctx.rep_startup_cycles=m_rep_startup;ctx.rep_cycles_per_chunk=m_rep_interval;
                    dyn->addMemory(true,SubsecondTime::Zero(),address,RevimapClearing::ChunkBytes,Operand::WRITE,0,HitWhere::UNKNOWN);
                    phases.transfer(request.id,phase,RevimapClearing::ChunkBytes);
                    pm->countFaultRepTransfer(RevimapClearing::ChunkBytes,first);
                    pm->queueInstruction(dyn);pm->iterate();reschedule();
                });
                return;
            }
            for(uint64_t page=0;page<region.bytes;page+=4096) {
                emit(4);emit(5);
                for(uint64_t line=0;line<4096;line+=64) {
                    emit(6);
                    for(unsigned word=0;word<8;++word)emit(10+word,region.physical+page+line+8*word,true);
                    emit(7);emit(8,0,false,line+64<4096);
                }
                emit(9);
            }
        };
        const uint64_t metadata=request.backed_metadata?request.metadata_physical:
            (uint64_t(1)<<62)+(uint64_t(1)<<30)+request.core*65536;
        // Bootstrap each metadata arena before its first lookup/store, once only.
        for(auto region:request.clear) if(region.metadata) {
            phase=RevimapFault::Initialization;
            clear(region);
        }
        phase=RevimapFault::Entry;
        compute(32);
        phase=RevimapFault::Vma;
        for(unsigned i=0;i<8;++i)emit(1,metadata+i*64);
        phase=RevimapFault::PhysicalAllocation;
        if(request.cached_allocator) {
            // One compute/load/store template per observed cache/shared-allocator operation.
            // This is an explicit synthetic model, not a measured Linux operation cost.
            for(uint64_t i=0;i<request.allocation_operations;++i) {
                compute(1);emit(1,metadata+4096+(i%64)*64);emit(2,metadata+4096+(i%64)*64);
            }
        } else {
            compute(32);
            for(unsigned i=0;i<8;++i)emit(2,metadata+4096+i*64);
        }
        for(auto region:request.clear) {
            if(region.metadata)continue;
            phase=region.table?RevimapFault::TableAllocation:RevimapFault::Initialization;
            if(region.physical+region.bytes >= (uint64_t(1)<<60))
                throw std::runtime_error("Fault backing overlaps reserved helper physical range");
            clear(region);
        }
        drain();
        auto *os=Sim()->getRevimapOS();
        os->beginPublication(m_thread,request);
        pm=m_thread->getCore()->getPerformanceModel();
        phase=RevimapFault::PteInstallation;
        for(auto pte:request.ptes)emit(2,pte);
        phase=RevimapFault::Synchronization;emit(3);
        drain();os->endPublication(m_thread,request);
        phase=RevimapFault::Bookkeeping;compute(16);
        phase=RevimapFault::Exit;compute(32);
        drain();
        if(audit) OfflineTranslationAudit::instance().finishInitialization(request.id);
        phases.finish(request.id);
    } catch(...) {
        m_in_fault_helper=false;
        m_icache.swap(m_helper_icache);m_decoder_cache.swap(m_helper_decoder_cache);throw;
    }
    m_icache.swap(m_helper_icache);m_decoder_cache.swap(m_helper_decoder_cache);
    m_in_fault_helper=false;
    return scheduler_wait;
}
