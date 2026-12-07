#ifndef OFFLINE_TRACE_H
#define OFFLINE_TRACE_H
#include "pin.H"
void initOfflineTrace();
void offlineMappingBegin(THREADID tid);
void offlineMapping(THREADID tid, UINT64 syscall_number, const ADDRINT *args, ADDRINT result);
bool offlineRecordInstruction(THREADID tid);
void offlineInstruction(THREADID tid);
void offlineThreadStart(THREADID tid);
void offlineThreadEnd(THREADID tid);
#endif
