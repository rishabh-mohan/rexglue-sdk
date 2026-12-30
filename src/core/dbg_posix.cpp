/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2017 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay & Rien Gupta, 2026 - Adapted for ReXGlue runtime (POSIX + macOS)
 */

#include <csignal>
#include <iostream>
#include <mutex>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>
#else
#include <cstdarg>
#include <fstream>
#include <sstream>
#endif

#include <rex/dbg.h>

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <unwind.h>

#include <cstdint>

#include <rex/logging.h>
#endif

namespace rex::debug {

bool IsDebuggerAttached() {
#if defined(__APPLE__)
  // Darwin has no /proc; query the process's traced flag via sysctl.
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
  kinfo_proc process_info = {};
  size_t process_info_size = sizeof(process_info);
  if (sysctl(mib, 4, &process_info, &process_info_size, nullptr, 0) != 0 ||
      process_info_size < sizeof(process_info)) {
    return false;
  }
  return (process_info.kp_proc.p_flag & P_TRACED) != 0;
#else
  std::ifstream proc_status_stream("/proc/self/status");
  if (!proc_status_stream.is_open()) {
    return false;
  }
  std::string line;
  while (std::getline(proc_status_stream, line)) {
    std::istringstream line_stream(line);
    std::string key;
    line_stream >> key;
    if (key == "TracerPid:") {
      uint32_t tracer_pid;
      line_stream >> tracer_pid;
      return tracer_pid != 0;
    }
  }
  return false;
#endif
}

#if defined(__ANDROID__)
namespace {
struct BreakTrace {
  int depth = 0;
};
_Unwind_Reason_Code BreakTraceFrame(struct _Unwind_Context* context, void* arg) {
  auto* trace = static_cast<BreakTrace*>(arg);
  uintptr_t pc = _Unwind_GetIP(context);
  if (!pc || trace->depth >= 32) {
    return _URC_END_OF_STACK;
  }
  Dl_info info = {};
  if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname) {
    REXLOG_CRITICAL("  #{:02} pc {:#x} {}+{:#x} ({})", trace->depth, pc, info.dli_fname,
                    pc - reinterpret_cast<uintptr_t>(info.dli_fbase),
                    info.dli_sname ? info.dli_sname : "?");
  } else {
    REXLOG_CRITICAL("  #{:02} pc {:#x}", trace->depth, pc);
  }
  ++trace->depth;
  return _URC_NO_REASON;
}
}  // namespace
#endif

void Break() {
#if defined(__ANDROID__)
  // Android bring-up: log who asked for the break, and only trap when a debugger is attached
  // ("Breaks into the debugger if it is attached", dbg.h). Raising SIGTRAP with no debugger also
  // replaces debuggerd's handler, so the next trap kills the process with no tombstone.
  REXLOG_CRITICAL("debug::Break() called (debugger attached: {}); backtrace:", IsDebuggerAttached());
  BreakTrace trace;
  _Unwind_Backtrace(BreakTraceFrame, &trace);
  if (auto logger = ::rex::GetLogger()) {
    logger->flush();
  }
  if (!IsDebuggerAttached()) {
    return;
  }
#endif
  static std::once_flag flag;
  std::call_once(flag, []() {
    // Install handler for sigtrap only once
    std::signal(SIGTRAP, [](int) {
      // Forward signal to default handler after being caught
      std::signal(SIGTRAP, SIG_DFL);
    });
  });
  std::raise(SIGTRAP);
}

namespace detail {
void DebugPrint(const char* s) {
  std::clog << s << std::endl;
}
}  // namespace detail

}  // namespace rex::debug
