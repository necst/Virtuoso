#include "offline_translation_audit.h"
#include "trace_manager.h"
#include "rob_performance_model.h"
#include <sstream>
#include "trace_thread.h"
#include "simulator.h"
#include "thread_manager.h"
#include "hooks_manager.h"
#include "config.hpp"
#include "sim_api.h"
#include "stats.h"
#include "mimicos.h"
#include "revimapos.h"

#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fstream>
#include <algorithm>
#include "performance_model.h"
#include "instruction.h"

#define DEBUG

TraceManager::TraceManager()
   : m_monitor(new Monitor(this)), m_threads(0), m_num_threads_started(0), m_num_threads_running(0), m_done(0), m_stop_with_first_app(Sim()->getCfg()->getBool("traceinput/stop_with_first_app")), m_app_restart(Sim()->getCfg()->getBool("traceinput/restart_apps")), m_emulate_syscalls(Sim()->getCfg()->getBool("traceinput/emulate_syscalls")), m_num_apps(Sim()->getCfg()->getInt("traceinput/num_apps")), m_num_apps_nonfinish(m_num_apps), m_app_info(m_num_apps), m_tracefiles(m_num_apps), m_responsefiles(m_num_apps)
{
   setupTraceFiles(0);
}

void TraceManager::setupTraceFiles(int index)
{
#ifdef DEBUG
   std::cout << "TraceManager::setupTraceFiles Function" << std::endl;
#endif
   m_trace_prefix = Sim()->getCfg()->getStringArray("traceinput/trace_prefix", index);
#ifdef DEBUG
   std::cout << "trace_prefix: " << m_trace_prefix << std::endl;
#endif

   if (m_emulate_syscalls)
   {
     if (m_trace_prefix == "")
     {
       std::cerr << "Error: a trace prefix is required when emulating syscalls." << std::endl;
       exit(1);
     }
   }

   if (m_trace_prefix != "")
   {
     for (UInt32 i = 0; i < m_num_apps; i++)
     {
       m_tracefiles[i] = getFifoName(i, 0, false /*response*/, false /*create*/);
#ifdef DEBUG
       std::cout << "m_tracefiles[" << i << "]: " << m_tracefiles[i] << std::endl;
#endif

       m_responsefiles[i] = getFifoName(i, 0, true /*response*/, false /*create*/);
     }
   }
   else
   {
     for (UInt32 i = 0; i < m_num_apps; i++)
     {
       m_tracefiles[i] = Sim()->getCfg()->getStringArray("traceinput/thread_" + itostr(i), index);
#ifdef DEBUG
       std::cout << "m_tracefiles[" << i << "]: " << m_tracefiles[i] << std::endl;
#endif
     }
   }
}

void TraceManager::init()
{
   m_offline = Sim()->getCfg()->hasKey("traceinput/offline_threads");
   if (m_offline)
   {
      LOG_ASSERT_ERROR(Sim()->getCfg()->hasKey("traceinput/offline_format") && Sim()->getCfg()->getInt("traceinput/offline_format")==5,
                       "Re-record threaded traces using version 5");
      const unsigned n = Sim()->getCfg()->getInt("traceinput/offline_threads");
      LOG_ASSERT_ERROR(n > 0 && m_num_apps == 1 && !m_emulate_syscalls && !m_app_restart,
                       "Offline threads require one application without syscall emulation or restart");
      m_dependencies.resize(n); m_dependency_index.resize(n, 0);
      m_milestones.resize(n); m_progress.resize(n, 0); m_waiting.resize(n, false);
      m_thread_maps.resize(n); m_thread_map_index.resize(n, 0); m_waiting_map.resize(n, false);
      m_checkpoints.resize(n); m_checkpoint_index.resize(n, 0);
      String path = Sim()->getCfg()->getString("traceinput/offline_dependencies");
      std::ifstream input(path.c_str());
      LOG_ASSERT_ERROR(input.good(), "Cannot open offline dependencies: %s", path.c_str());
      unsigned tid, remote; UInt64 at, count;
      while (input >> tid >> at >> remote >> count)
      {
         LOG_ASSERT_ERROR(tid < n && remote < n && tid != remote, "Invalid offline dependency");
         m_dependencies[tid].push_back({at, (thread_id_t)remote, count});
         m_milestones[remote][count] = SubsecondTime::Zero();
         m_checkpoints[tid].push_back(at);
         m_checkpoints[remote].push_back(count);
      }
      LOG_ASSERT_ERROR(input.eof(), "Malformed offline dependencies");
      if (Sim()->getCfg()->hasKey("traceinput/offline_mappings"))
      {
         std::ifstream mappings(Sim()->getCfg()->getString("traceinput/offline_mappings").c_str());
         LOG_ASSERT_ERROR(mappings.good(), "Cannot open offline mapping events");
         std::string line;
         while(std::getline(mappings,line)) {
            OfflineMap event;unsigned participants;std::istringstream row(line);
            row>>event.tid>>event.at>>event.syscall;
            for(auto &arg:event.args) row>>arg;
            row>>event.result>>participants;
            LOG_ASSERT_ERROR(row && event.tid>=0 && unsigned(event.tid)<n && participants>0 && participants<=n,"Invalid mapping event");
            for(unsigned i=0;i<participants;++i) {
               unsigned remote;UInt64 begin,cut;row>>remote>>begin>>cut;
               LOG_ASSERT_ERROR(row && remote<n && begin<=cut && !event.cuts.count(remote),"Invalid mapping cut");
               event.cuts[remote]=cut;
               m_thread_maps[remote].push_back(m_mapping_events.size());
               m_checkpoints[remote].push_back(cut);
            }
            std::string extra;LOG_ASSERT_ERROR(!(row>>extra),"Trailing mapping event fields");
            LOG_ASSERT_ERROR(event.cuts.count(event.tid) && event.cuts.at(event.tid)==event.at,"Missing mapping owner cut");
            m_mapping_events.push_back(event);
         }
         LOG_ASSERT_ERROR(mappings.eof(), "Malformed mapping events");
      }
      m_phase_points.resize(n); m_phase_index.resize(n, 0);
      if (Sim()->getCfg()->hasKey("traceinput/offline_phases")) {
         LOG_ASSERT_ERROR(n <= Sim()->getConfig()->getApplicationCores(),
                          "Phase attribution requires a dedicated pinned core per thread");
         std::ifstream phases(Sim()->getCfg()->getString("traceinput/offline_phases").c_str());
         LOG_ASSERT_ERROR(phases.good(), "Cannot open offline phases");
         std::string phase; unsigned id; UInt64 cut;
         while (phases >> id >> phase >> cut) {
            LOG_ASSERT_ERROR(id < n, "Invalid phase thread");
            auto &points = m_phase_points[id];
            const char *expected[] = {"begin", "end", "terminal"};
            LOG_ASSERT_ERROR(points.size() < 3 && phase == expected[points.size()] &&
                             (points.empty() || cut >= points.back().count), "Invalid phase cut order");
            OfflinePhasePoint point; point.phase=phase; point.count=cut;
            points.push_back(point);
         }
         LOG_ASSERT_ERROR(phases.eof(), "Malformed offline phases");
         for (const auto &points : m_phase_points)
            LOG_ASSERT_ERROR(points.size() == 3, "Missing thread phase cuts");
      }
      for (auto &deps : m_dependencies)
         std::stable_sort(deps.begin(), deps.end(), [](const OfflineDependency &a, const OfflineDependency &b) { return a.at < b.at; });
      for (auto &points : m_checkpoints)
      {
         points.push_back(0);
         std::sort(points.begin(), points.end());
         points.erase(std::unique(points.begin(), points.end()), points.end());
      }
      for (unsigned i = 0; i < n; ++i)
         newThread(0, i == 0, false, false, SubsecondTime::Zero(), INVALID_THREAD_ID);
      return;
   }
#ifdef DEBUG
   std::cout << "TraceManager::init Function" << std::endl;
#endif
   // print threads
#ifdef DEBUG
   std::cout << "Number of apps: " << m_num_apps << std::endl;
#endif
   for (UInt32 i = 0; i < m_num_apps; i++)
   {
     newThread(i /*app_id*/, true /*first*/, false /*init_fifo*/, false /*spawn*/, SubsecondTime::Zero(), INVALID_THREAD_ID);
   }
}

String TraceManager::getFifoName(app_id_t app_id, UInt64 thread_num, bool response, bool create)
{
   String filename = m_trace_prefix + (response ? "_response" : "") + ".app" + itostr(app_id) + ".th" + itostr(thread_num) + ".sift";
   if (create)
     mkfifo(filename.c_str(), 0600);
   return filename;
}

bool TraceManager::offlinePhaseDue(thread_id_t tid, UInt64 count) const
{
   const auto &points = m_phase_points.at(tid);
   return m_phase_index[tid] < points.size() && count >= points[m_phase_index[tid]].count;
}

void TraceManager::offlinePhaseCheckpoint(Thread *thread, UInt64 count)
{
   const auto tid = thread->getId();
   if (!offlinePhaseDue(tid, count)) return;
   auto *rob = dynamic_cast<RobPerformanceModel*>(thread->getCore()->getPerformanceModel());
   LOG_ASSERT_ERROR(rob && Sim()->getInstrumentationMode() == InstMode::DETAILED,
                    "Phase snapshots require detailed ROB replay");
   rob->drainForMappingChange();
   // Capture the completed local prefix BEFORE its mapping/dependency wait.
   // No new cross-thread barrier and no cache/TLB flush are introduced.
   ScopedLock lock(Sim()->getThreadManager()->getLock());
   auto &points = m_phase_points[tid];
   auto &index = m_phase_index[tid];
   while (index < points.size() && points[index].count <= count) {
      auto &point = points[index++];
      LOG_ASSERT_ERROR(point.count == count, "Skipped computation phase cut");
      point.core = thread->getCore()->getId();
      point.metrics = Sim()->getStatsManager()->sampleCorePhaseStats(point.core);
   }
}

void TraceManager::writeOfflinePhases()
{
   if (!Sim()->getCfg()->hasKey("traceinput/offline_phases")) return;
   std::ofstream out(Sim()->getCfg()->getString("traceinput/offline_phases_output").c_str());
   LOG_ASSERT_ERROR(out.good(), "Cannot write phase statistics");
   out << "thread\tphase\tcount\tcore\tmetric\tvalue\n";
   std::set<core_id_t> cores;
   for (unsigned tid=0; tid<m_phase_points.size(); ++tid) {
      const auto &points=m_phase_points[tid];
      LOG_ASSERT_ERROR(m_phase_index[tid] == points.size(), "Incomplete phase snapshots");
      LOG_ASSERT_ERROR(cores.insert(points.front().core).second, "Phase attribution requires unique cores");
      for (const auto &point : points) {
         LOG_ASSERT_ERROR(point.core == points.front().core, "Phase thread migrated cores");
         for (const auto &metric : point.metrics)
            out << tid << '\t' << point.phase << '\t' << point.count << '\t' << point.core
                << '\t' << metric.first << '\t' << metric.second << '\n';
      }
   }
   out.close();
   LOG_ASSERT_ERROR(out.good(), "Failed to write phase statistics");
}

void TraceManager::offlineCheckpoint(Thread *thread, UInt64 count)
{
   const thread_id_t tid = thread->getId();
   // Only this trace reader accesses its cursor. Synchronize at every required
   // arrival, wait, and mapping event, rather than locking per instruction.
   auto &checkpoint = m_checkpoint_index[tid];
   if (checkpoint == m_checkpoints[tid].size() || count < m_checkpoints[tid][checkpoint]) return;
   LOG_ASSERT_ERROR(count == m_checkpoints[tid][checkpoint], "Skipped offline checkpoint");
   ++checkpoint;
   // Complete the recorded prefix before advertising it. No scheduler/model
   // lock is held while the ROB issues cache requests or waits at time barriers.
   if(Sim()->getInstrumentationMode()==InstMode::DETAILED) {
      auto *rob=dynamic_cast<RobPerformanceModel*>(thread->getCore()->getPerformanceModel());
      if(!rob) throw std::runtime_error("Offline checkpoints require ROB performance model");
      rob->drainForMappingChange();
   }
   auto *tm = Sim()->getThreadManager();
   SubsecondTime time = thread->getCore()->getPerformanceModel()->getElapsedTime();
   {
      ScopedLock lock(tm->getLock());
      m_progress[tid] = count;
      auto milestone = m_milestones[tid].find(count);
      if (milestone != m_milestones[tid].end()) milestone->second = time;
      for (size_t other = 0; other < m_waiting.size(); ++other)
      {
         if (!m_waiting[other]) continue;
         const auto &dep = m_dependencies[other][m_dependency_index[other]];
         if (dep.remote == tid && dep.count <= count)
         {
            m_waiting[other] = false;
            tm->resumeThread(other, tid, time);
         }
      }
      auto &map_index = m_thread_map_index[tid];
      while(map_index<m_thread_maps[tid].size() && m_mapping_events[m_thread_maps[tid][map_index]].cuts.at(tid)<=count) {
         size_t expected=m_thread_maps[tid][map_index];
         while(m_mapping_index<expected) {
            m_waiting_map[tid]=true;
            time=std::max(time,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,time));
         }
         auto &event=m_mapping_events[expected];
         if(m_mapping_index==expected) {
            event.arrived.insert(tid);event.time=std::max(event.time,time);
            if(event.arrived.size()==event.cuts.size()) {
               if(Sim()->isRevimapRunning()) {
                  event.time=Sim()->getRevimapOS()->waitForFaultsAtMapping(thread,event.time);
                  Sim()->getRevimapOS()->getVirtualMemoryRemapper().applyOfflineMapping(event.syscall,event.args,event.result);
               }
               ++m_mapping_index;
               for(unsigned other=0;other<m_waiting_map.size();++other) if(m_waiting_map[other]) {
                  m_waiting_map[other]=false;tm->resumeThread(other,tid,event.time);
               }
            }
         }
         while(m_mapping_index==expected) {
            m_waiting_map[tid]=true;
            time=std::max(time,tm->stallThread(tid,ThreadManager::STALL_SYSCALL,time));
         }
         time=std::max(time,event.time);++map_index;
      }
      auto &index = m_dependency_index[tid];
      const auto &deps = m_dependencies[tid];
      while (index < deps.size() && deps[index].at <= count)
      {
         const auto &dep = deps[index];
         while (m_progress[dep.remote] < dep.count)
         {
            m_waiting[tid] = true;
            time = std::max(time, tm->stallThread(tid, ThreadManager::STALL_COND, time));
         }
         time = std::max(time, m_milestones[dep.remote].at(dep.count));
         ++index;
      }
   }
   thread->reschedule(time, thread->getCore());
   auto *pm = thread->getCore()->getPerformanceModel();
   if (time > pm->getElapsedTime())
      pm->queuePseudoInstruction(new SyncInstruction(time, SyncInstruction::UNSCHEDULED));
}

thread_id_t TraceManager::createThread(app_id_t app_id, SubsecondTime time, thread_id_t creator_thread_id)
{
   // External version: acquire lock first
   ScopedLock sl(m_lock);

   return newThread(app_id, false /*first*/, true /*init_fifo*/, true /*spawn*/, time, creator_thread_id);
}

thread_id_t TraceManager::newThread(app_id_t app_id, bool first, bool init_fifo, bool spawn, SubsecondTime time, thread_id_t creator_thread_id)
{
   // Internal version: assume we're already holding the lock

   assert(static_cast<decltype(app_id)>(m_num_apps) > app_id);

   // @hsongara: Instantiate applications
   // For non-virtualized environments:
   // Create (only) one App Instance for the Host, this is the hypervisor application
   // For virtualized environments:
   // Create one App Instance for the application in the VM

   if (Sim()->isVirtualizedSystem() == true) {
      app_id_t vm_id = 0;
      if (Sim()->isRevimapRunning())
      {
         Sim()->getRevimapOS()->createApplication(vm_id);
         Sim()->getRevimapOS_VM()->createApplication(app_id);
      }
      else
      {
         Sim()->getMimicOS()->createApplication(vm_id);
         Sim()->getMimicOS_VM()->createApplication(app_id);
      }
   }
   else {
      if (Sim()->isRevimapRunning())
      {
         // If Revimap is running, we need to create the application in the RevimapOS
         Sim()->getRevimapOS()->createApplication(app_id);
      }
      else
      {
         Sim()->getMimicOS()->createApplication(app_id);
      }
   }

   String tracefile = "", responsefile = "";
   int thread_num;
   if (first)
   {
     m_app_info[app_id].num_threads = 1;
     m_app_info[app_id].thread_count = 1;
     Sim()->getHooksManager()->callHooks(HookType::HOOK_APPLICATION_START, (UInt64)app_id);
     Sim()->getStatsManager()->logEvent(StatsManager::EVENT_APP_START, SubsecondTime::MaxTime(), INVALID_CORE_ID, INVALID_THREAD_ID, (UInt64)app_id, 0, "");
     thread_num = 0;

     if (!init_fifo)
     {
       tracefile = m_tracefiles[app_id];
       if (m_responsefiles.size())
         responsefile = m_responsefiles[app_id];
     }
   }
   else
   {
     m_app_info[app_id].num_threads++;
     thread_num = m_app_info[app_id].thread_count++;
   }

   if (m_offline)
   {
      tracefile = Sim()->getCfg()->getString("traceinput/offline_file_" + itostr(thread_num));
      responsefile = "";
   }

   if (init_fifo)
   {
     tracefile = getFifoName(app_id, thread_num, false /*response*/, true /*create*/);
#ifdef DEBUG
     std::cout << "tracefile: " << tracefile << std::endl;
#endif
     if (m_responsefiles.size()){
       responsefile = getFifoName(app_id, thread_num, true /*response*/, true /*create*/);
#ifdef DEBUG
       std::cout << "responsefile: " << responsefile << std::endl;
#endif
     }

   }

   m_num_threads_running++;
   Thread *thread = Sim()->getThreadManager()->createThread(app_id, creator_thread_id);
   TraceThread *tthread = new TraceThread(thread, time, tracefile, responsefile, app_id, init_fifo /*cleaup*/);
   m_threads.push_back(tthread);

   if (spawn)
   {
     /* First thread of each app spawns only when initialization is done,
       next threads are created once we're running so spawn them right away. */
     tthread->spawn();
   }

   return thread->getId();
}

app_id_t TraceManager::createApplication(SubsecondTime time, thread_id_t creator_thread_id)
{
   ScopedLock sl(m_lock);

#ifdef DEBUG
   std::cout << "TraceManager creates new application: " << m_num_apps << std::endl;
#endif

   app_id_t app_id = m_num_apps;
   m_num_apps++;
   m_num_apps_nonfinish++;

   app_info_t app_info;
   m_app_info.push_back(app_info);


   newThread(app_id, true /*first*/, true /*init_fifo*/, true /*spawn*/, time, creator_thread_id);

   return app_id;
}

app_id_t TraceManager::createTraceBasedApplication(SubsecondTime time, char *trace, thread_id_t creator_thread_id)
{

   ScopedLock sl(m_lock);

   app_id_t app_id = m_num_apps;
   m_num_apps++;
   m_num_apps_nonfinish++;

   app_info_t app_info;
   m_app_info.push_back(app_info);

#ifdef DEBUG
   std::cout << "TraceManager creates new trace-based application: " << trace << std::endl;
#endif
   m_app_info[app_id].num_threads = 1;
   m_app_info[app_id].thread_count = 1;

   Sim()->getHooksManager()->callHooks(HookType::HOOK_APPLICATION_START, (UInt64)app_id);
   Sim()->getStatsManager()->logEvent(StatsManager::EVENT_APP_START, SubsecondTime::MaxTime(), INVALID_CORE_ID, INVALID_THREAD_ID, (UInt64)app_id, 0, "");

   m_num_threads_running++;

   Thread *thread = Sim()->getThreadManager()->createThread_unlocked(app_id, creator_thread_id);
   TraceThread *tthread = new TraceThread(thread, time, trace, "", app_id, true /*cleaup*/);
   m_threads.push_back(tthread);

   tthread->spawn();

   return app_id;
}
void TraceManager::signalStarted()
{
   ++m_num_threads_started;
}

void TraceManager::signalDone(TraceThread *thread, SubsecondTime time, bool aborted)
{
#ifdef DEBUG
   std::cout << "TraceManager::signalDone Function" << std::endl;
#endif
   ScopedLock sl(m_lock);

   // dump the maps
   if (Sim()->isRevimapRunning() && (!m_offline || m_app_info[thread->getThread()->getAppId()].num_threads == 1))
   {
      Sim()->getRevimapOS()->getVirtualMemoryRemapper().dump_maps();
      Sim()->getRevimapOS()->executeTraceEndCallbacks();
   }

   // Make sure threads don't call signalDone twice (once through endApplication,
   //   and once the regular way), as this would throw off our counts
   if (thread->m_stopped)
   {
     return;
   }
   thread->m_stopped = true;

   app_id_t app_id = thread->getThread()->getAppId();
   m_app_info[app_id].num_threads--;

   if (!aborted)
   {
     if (m_app_info[app_id].num_threads == 0)
     {
       if (m_offline)
       {
          size_t dependencies = 0;
          for (size_t i = 0; i < m_dependencies.size(); ++i)
          {
             LOG_ASSERT_ERROR(m_dependency_index[i] == m_dependencies[i].size() &&
                              m_thread_map_index[i] == m_thread_maps[i].size() &&
                              m_checkpoint_index[i] == m_checkpoints[i].size(),
                              "Incomplete offline synchronization events");
             dependencies += m_dependency_index[i];
          }
          LOG_ASSERT_ERROR(m_mapping_index == m_mapping_events.size(), "Incomplete offline mappings");
          writeOfflinePhases();
          printf("[OFFLINE_EVENTS] dependencies=%zu mappings=%zu\n", dependencies, m_mapping_index);
       }
       if (m_offline && Sim()->getCfg()->hasKey("traceinput/offline_audit") &&
           Sim()->getCfg()->getBool("traceinput/offline_audit"))
          OfflineTranslationAudit::instance().report();
       m_app_info[app_id].num_runs++;
       Sim()->getHooksManager()->callHooks(HookType::HOOK_APPLICATION_EXIT, (UInt64)app_id);
       Sim()->getStatsManager()->logEvent(StatsManager::EVENT_APP_EXIT, SubsecondTime::MaxTime(), INVALID_CORE_ID, INVALID_THREAD_ID, (UInt64)app_id, 0, "");

       if (m_app_info[app_id].num_runs == 1)
         m_num_apps_nonfinish--;

       if (m_stop_with_first_app)
       {
         // First app has ended: stop
         stop();
       }
       else if (m_num_apps_nonfinish == 0)
       {
         // All apps have completed at least once: stop
         stop();
       }
       else
       {
         // Stop condition not met. Restart app?
         if (m_app_restart)
         {
            newThread(app_id, true /*first*/, false /*init_fifo*/, true /*spawn*/, time, INVALID_THREAD_ID);
         }
       }
     }
   }

   m_num_threads_running--;
}

void TraceManager::endApplication(TraceThread *thread, SubsecondTime time)
{
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
   {
     // Abort all threads in this application, except ourselves (we should end normally soon)
     if ((*it)->getThread()->getAppId() == thread->getThread()->getAppId() && *it != thread)
     {
       // Ask thread to stop
       (*it)->stop();
       // Threads are often blocked on a futex in this case, so call signalDone in their place
       signalDone(*it, time, true /* aborted */);
     }
   }
}

void TraceManager::cleanup()
{
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
     delete *it;
   m_threads.clear();

   m_num_threads_running = 0;
   m_app_info.clear();
   m_app_info.resize(m_num_apps);
   m_num_apps_nonfinish = m_num_apps;
}

TraceManager::~TraceManager()
{
   cleanup();
}

void TraceManager::start()
{
   // Begin of region-of-interest when running Sniper inside Sniper
   SimRoiStart();

   m_monitor->spawn();
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
     (*it)->spawn();
}

void TraceManager::stop()
{
   // End of region-of-interest when running Sniper inside Sniper
   SimRoiEnd();

   // Signal threads to stop.
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
     (*it)->stop();
   // Give threads some time to end.
   sleep(1);
   // Some threads may be blocked (SIFT reader, syscall, etc.). Don't wait for them or we'll deadlock.
   m_done.signal();
   // Notify SIFT recorders that simulation is done,
   // and that they should hide their errors when writing to an already-closed SIFT pipe.
   mark_done();
}

void TraceManager::mark_done()
{
   FILE *fp = fopen((m_trace_prefix + ".sift_done").c_str(), "w");
   fclose(fp);
}

void TraceManager::wait()
{
   m_done.wait();
}

void TraceManager::run()
{
#ifdef DEBUG
   std::cout << "TraceManager::run Function" << std::endl;
#endif
   start();
#ifdef DEBUG
   std::cout << "TraceManager::wait Function" << std::endl;
#endif
   wait();
#ifdef DEBUG
   std::cout << "TraceManager::wait after Function" << std::endl;
#endif
}

UInt64 TraceManager::getProgressExpect()
{
   return 1000000;
}

UInt64 TraceManager::getProgressValue()
{
   UInt64 value = 0;
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
   {
     uint64_t expect = (*it)->getProgressExpect();
     if (expect)
     {
       UInt64 this_value = 1000000 * (*it)->getProgressValue() / expect;

       if (m_stop_with_first_app)
         // Stop with first app
         value = std::max(value, this_value);
       else
         // Stop with last app
         value = std::min(value, this_value);
     }
   }
   return value;
}

// This should only be called when already holding the thread lock to prevent migrations while we scan for a core id match
void TraceManager::accessMemory(int core_id, Core::lock_signal_t lock_signal, Core::mem_op_t mem_op_type, IntPtr d_addr, char *data_buffer, UInt32 data_size)
{
   for (std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it)
   {
     TraceThread *tthread = *it;
     assert(tthread != NULL);
     if (tthread->getThread() && tthread->getThread()->getCore() && core_id == tthread->getThread()->getCore()->getId())
     {
       if (tthread->m_stopped)
       {
         // FIXME: should we try doing the memory access through another thread in the same application?
         LOG_PRINT_WARNING_ONCE("accessMemory() called but thread already killed since application ended");
         return;
       }
       tthread->handleAccessMemory(lock_signal, mem_op_type, d_addr, data_buffer, data_size);
       return;
     }
   }
   LOG_PRINT_ERROR("Unable to find core %d", core_id);
}

TraceManager::Monitor::Monitor(TraceManager *manager)
   : m_manager(manager)
{
}

TraceManager::Monitor::~Monitor()
{
   delete m_thread;
}

void TraceManager::Monitor::run()
{
   // Set thread name for Sniper-in-Sniper simulations
   String threadName("trace-monitor");
   SimSetThreadName(threadName.c_str());

   UInt64 n = 0;
   while (true)
   {
     if (m_manager->m_num_threads_started > 0)
       break;

     if (n == 10)
     {
       fprintf(stderr, "[SNIPER] WARNING: No SIFT connections made yet. Waiting...\n");
     }
     else if (n == 60)
     {
       fprintf(stderr, "[SNIPER] ERROR: Could not establish SIFT connection, aborting! Check benchmark-app*.log for errors.\n");
       exit(1);
     }

     sleep(1);
     ++n;
   }
}

void TraceManager::Monitor::spawn()
{
   m_thread = _Thread::create(this);
   m_thread->run();
}

void TraceManager::endFrontEnd()
{
   for(std::vector<TraceThread *>::iterator it = m_threads.begin(); it != m_threads.end(); ++it){
      if(!(*it)->m_stopped)
         (*it)->frontEndStop();
   }
}
