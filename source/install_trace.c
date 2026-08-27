#include <switch.h>

#include <stdarg.h>
#include <stdio.h>

#include "config.h"
#include "install_trace.h"

#define INSTALL_TRACE_PATH DATA_DIR "/pvz2_install_index.log"

static unsigned long long trace_milliseconds(void) {
  const u64 hz = armGetSystemTickFreq();
  const u64 tick = armGetSystemTick();
  return hz ? (unsigned long long)((tick * 1000ull) / hz) : 0ull;
}

void install_trace_log(const char *fmt, ...) {
  FILE *file = fopen(INSTALL_TRACE_PATH, "a");
  if (!file) return;

  fprintf(file, "[%10llums] ", trace_milliseconds());
  va_list args;
  va_start(args, fmt);
  vfprintf(file, fmt, args);
  va_end(args);
  fputc('\n', file);
  fflush(file);
  fclose(file);
}

void install_trace_session_begin(void) {
  install_trace_log("============================================================");
  install_trace_log("installer/index diagnostic session begin");
}

void install_trace_commit(void) {
  (void)fsdevCommitDevice("sdmc");
}
