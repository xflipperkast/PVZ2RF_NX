#ifndef PVZ2_INSTALL_TRACE_H
#define PVZ2_INSTALL_TRACE_H

void install_trace_session_begin(void);
void install_trace_log(const char *fmt, ...);
void install_trace_commit(void);

#endif
