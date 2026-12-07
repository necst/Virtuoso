#include "offline_trace.h"
#include "globals.h"
#include "threads.h"
#include "sift_assert.h"
#include <fstream>
#include <vector>
#include <unistd.h>
#include <sstream>
#include <map>
#include <atomic>
#include <deque>
#include "sde-instrument-order.H"
#include "offline_image_ranges.h"

// PinPlay owns the recorded execution and its cross-thread dependencies. Export
// those dependencies in SIFT instruction coordinates, without a response pipe.
static PIN_LOCK offline_lock;
static KNOB<UINT64> computation_budget(KNOB_MODE_WRITEONCE, "pintool", "sniper:computation-budget", "0", "aggregate instructions after computation begin; zero means complete execution");
static std::ofstream phase_events;
static bool computing=false;
static std::atomic<bool> budget_requested(false);
static std::atomic<bool> region_finalized(false), stop_claimed(false), finishing(false);
static UINT64 computation_count=0;
static PIN_THREAD_UID progress_uid;
static VOID computationMarker(THREADID tid, ADDRINT phase);

static std::ofstream events;
static std::deque<std::atomic<UINT64> > counts;
static bool enabled = false;
static bool logging = false;
static std::vector<bool> started, ended;
static std::vector<std::map<unsigned,UINT64>> mapping_begin;
static std::vector<OS_THREAD_ID> os_ids;
static std::vector<OfflineImages::Segment> app_images;
static VOID imageLoad(IMG image, VOID *) {
   // IMG_HighAddress can omit the writable PT_LOAD and its anonymous BSS.
   // LoadOffset is the relocation bias, including zero for a non-PIE image.
   auto segments = OfflineImages::load(IMG_Name(image), IMG_LoadOffset(image));
   app_images.insert(app_images.end(), segments.begin(), segments.end());
   RTN marker=RTN_FindByName(image,"revimap_computation_marker");
   if(RTN_Valid(marker)) {
      RTN_Open(marker);
      RTN_InsertCall(marker,IPOINT_BEFORE,(AFUNPTR)computationMarker,
                    IARG_THREAD_ID,IARG_FUNCARG_ENTRYPOINT_VALUE,0,IARG_END);
      RTN_Close(marker);
   }
}

static VOID computationMarker(THREADID tid, ADDRINT phase)
{
   PIN_GetLock(&offline_lock,tid+1);
   if (region_finalized.load()) { PIN_ReleaseLock(&offline_lock); return; }
   sift_assert(phase==1 || phase==2);
   sift_assert((phase==1 && !computing) || (phase==2 && computing));
   phase_events << (phase==1 ? "begin" : "end");
   for(unsigned i=0;i<counts.size();++i) if(started[i])
      phase_events << " " << i << ":" << counts[i];
   phase_events << "\n";phase_events.flush();
   computing=(phase==1);
   PIN_ReleaseLock(&offline_lock);
}

// A stop controller can resume workers while closing the process. Only emit
// instructions that the logger actually counted in its region. The equality
// case is outside that region, not an endpoint adjustment after recording.
bool offlineRecordInstruction(THREADID tid)
{
   if (!enabled || !logging) return true;
   const UINT64 pp = p_pinplay_engine->LoggerGetICount(tid);
   if (pp == counts[tid]) return false;
   sift_assert(pp == counts[tid] + 1);
   return true;
}

void offlineInstruction(THREADID tid)
{
   if (!enabled) return;
   if (!logging) {
      counts.at(tid).fetch_add(1, std::memory_order_relaxed);
      sift_assert(p_pinplay_engine->ReplayerGetICount(tid)==counts[tid]);
      return;
   }
   PIN_GetLock(&offline_lock, tid + 1);
   if (logging && tid == 0 && counts[tid] == 0)
   {
      std::ostringstream proc; proc << "/proc/" << PIN_GetPid();
      char exe[4096] = {0};
      ssize_t len = readlink((proc.str() + "/exe").c_str(), exe, sizeof(exe) - 1);
      sift_assert(len > 0);
      std::ofstream initial((KnobOutputFile.Value() + ".mmap_initial").c_str());
      initial << exe << "\n";
      std::ofstream images((KnobOutputFile.Value() + ".images").c_str());
      for (const auto &segment : app_images)
         images << std::hex << segment.begin << " " << segment.end << " "
                << segment.bias << " " << segment.offset << " " << segment.path << "\n";
      std::ifstream maps((proc.str() + "/maps").c_str()); std::string line;
      while (std::getline(maps, line)) {
         // IMG callbacks describe application images, excluding Pin/SDE itself.
         // At the first application instruction, keep those images (including
         // anonymous BSS) and kernel-provided stack/vDSO/vvar regions only.
         std::istringstream parser(line); std::string range; parser >> range;
         const size_t dash = range.find('-');
         const ADDRINT begin = std::stoull(range.substr(0, dash), NULL, 16);
         const ADDRINT end = std::stoull(range.substr(dash + 1), NULL, 16);
         bool keep = line.find('[') != std::string::npos;
         for (const auto &image : app_images)
            if (begin < image.end && end > image.begin) keep = true;
         if (keep) initial << "VMA_DETAILS: " << line << "\n";
      }
   }
   counts.at(tid).fetch_add(1, std::memory_order_relaxed);
   if(computing) ++computation_count;
   if(logging && computing && computation_budget.Value() &&
      computation_count>=computation_budget.Value() && !budget_requested) {
      budget_requested=true;
      phase_events << "budget_requested " << computation_count << "\n";
      phase_events.flush();
   }
   PIN_ReleaseLock(&offline_lock);
}

void offlineThreadStart(THREADID tid)
{
   if (!enabled) return;
   PIN_GetLock(&offline_lock, tid + 1);
   events << "start " << tid << " " << thread_data[tid].thread_num << " "
          << (logging ? p_pinplay_engine->LoggerGetPinPlayTid(tid) : p_pinplay_engine->ReplayerGetPinPlayTid(tid)) << "\n";
   os_ids[tid] = PIN_GetTid();
   if (logging && tid != 0) {
      bool found = false;
      for (unsigned parent = 0; parent < counts.size(); ++parent)
         if (started[parent] && os_ids[parent] == PIN_GetParentTid()) {
            events << "birth " << tid << " " << parent << " " << counts[parent] << "\n";
            found = true; break;
         }
      sift_assert(found);
   }
   started[tid] = true;
   PIN_ReleaseLock(&offline_lock);
}

void offlineThreadEnd(THREADID tid)
{
   if (!enabled) return;
   PIN_GetLock(&offline_lock, tid + 1);
   ended[tid]=true;
   events << "end " << tid << " " << counts.at(tid) << "\n";
   PIN_ReleaseLock(&offline_lock);
}

void offlineMappingBegin(THREADID tid)
{
   if(!enabled || !logging || region_finalized.load()) return;
   PIN_GetLock(&offline_lock,tid+1);
   auto &begin=mapping_begin[tid];begin.clear();
   for(unsigned i=0;i<counts.size();++i) if(started[i]&&!ended[i]) begin[i]=counts[i];
   PIN_ReleaseLock(&offline_lock);
}
void offlineMapping(THREADID tid, UINT64 syscall_number, const ADDRINT *args, ADDRINT result)
{
   if (!enabled || !logging || region_finalized.load()) return;
   PIN_GetLock(&offline_lock, tid + 1);
   auto &begin=mapping_begin[tid];
   for(unsigned i=0;i<counts.size();++i) if(started[i]&&!ended[i]&&!begin.count(i)) begin[i]=0;
   events << "map " << tid << " " << counts.at(tid) << " " << syscall_number;
   for(unsigned i=0;i<6;++i) events << " " << args[i];
   events << " " << result << " " << begin.size();
   for(const auto &entry:begin) events << " " << entry.first << " " << entry.second << " " << counts[entry.first];
   events << "\n";
   PIN_ReleaseLock(&offline_lock);
}

static VOID regionStopped(VOID *)
{
   // Natural completion may race a pending request; only a controller-owned
   // stop proves that the computation budget actually truncated execution.
   if(stop_claimed.load()) region_finalized.store(true);
}

static VOID checkBudget(THREADID tid, CONTEXT *ctxt, ADDRINT ip)
{
   if(!logging || !budget_requested.load()) return;
   PIN_GetLock(&offline_lock,tid+1);
   bool stop=computing && !region_finalized.load();
   PIN_ReleaseLock(&offline_lock);
   if(!stop || stop_claimed.exchange(true)) return;
   p_pinplay_engine->LoggerGetController()->Fire(CONTROLLER::EVENT_STOP,
       ctxt,(VOID*)ip,tid,TRUE,"revimap-computation-budget");
   if(!region_finalized.load())
      p_pinplay_engine->LoggerGetController()->LateFire(CONTROLLER::EVENT_STOP,
          ctxt,(VOID*)ip,tid,TRUE);
   sift_assert(region_finalized.load());
   PIN_ExitApplication(0);
}

static VOID budgetInstruction(INS ins, VOID *)
{
   INS_InsertCall(ins,IPOINT_BEFORE,(AFUNPTR)checkBudget,
       IARG_CALL_ORDER,PINPLAY_CALL_ORDER_BEFORE_FIRST-1,
       IARG_THREAD_ID,IARG_CONTEXT,IARG_INST_PTR,IARG_END);
}

static VOID progressMonitor(VOID *)
{
   const std::string path=KnobOutputFile.Value()+".progress";
   while(!finishing.load()) {
      std::ofstream out((path+".tmp").c_str());
      out << "{\"counts\":[";
      for(unsigned i=0;i<counts.size();++i) {
         if(i) out << ",";
         out << counts[i].load(std::memory_order_relaxed);
      }
      out << "]}\n";out.close();
      rename((path+".tmp").c_str(),path.c_str());
      for(unsigned i=0;i<50 && !finishing.load();++i) PIN_Sleep(100);
   }
}

static VOID prepareFinish(VOID *) {
   finishing.store(true);
   sift_assert(PIN_WaitForThreadTermination(progress_uid,10000,NULL));
}
static VOID finish(INT32 code, VOID *)
{
   phase_events << "termination " << (region_finalized ? "computation_budget_reached" : "application_complete") << " " << computation_count << "\n";
   phase_events.close();
   events << "complete " << code << "\n";
   events.close();
}

void initOfflineTrace()
{
#ifdef PINPLAY
   if (!KnobRecordMultithreaded.Value()) return;
#if defined(SDE_INIT)
   p_pinplay_engine = sde_tracing_get_pinplay_engine();
#endif
   if (!p_pinplay_engine) return;
   logging = p_pinplay_engine->IsLoggerActive();
   if (!logging && !p_pinplay_engine->IsReplayerActive()) return;
   sift_assert(!KnobUseResponseFiles.Value() && !KnobEmulateSyscalls.Value());
   sift_assert(!KnobUseROI.Value() && !KnobFastForwardTarget.Value() && !KnobBlocksize.Value());
   PIN_InitLock(&offline_lock);
   counts.resize(max_num_threads);
   for(auto &count:counts) count.store(0);
   os_ids.resize(max_num_threads, INVALID_OS_THREAD_ID);
   started.resize(max_num_threads, false);
   ended.resize(max_num_threads,false);mapping_begin.resize(max_num_threads);
   events.open((KnobOutputFile.Value() + ".threads").c_str());
   sift_assert(events.good());
   events << "SIFT_THREADS 4\n";
   enabled = true;
   phase_events.open((KnobOutputFile.Value()+".phases").c_str());
   sift_assert(phase_events.good());
   if (logging) IMG_AddInstrumentFunction(imageLoad, NULL);

   PIN_AddFiniFunction(finish, NULL);
   PIN_AddPrepareForFiniFunction(prepareFinish,NULL);
   sift_assert(PIN_SpawnInternalThread(progressMonitor,NULL,0,&progress_uid)!=INVALID_THREADID);
   if(logging && computation_budget.Value()) {
      p_pinplay_engine->RegisterRegionStop(regionStopped,NULL);
      INS_AddInstrumentFunction(budgetInstruction,NULL);
   }
#endif
}
