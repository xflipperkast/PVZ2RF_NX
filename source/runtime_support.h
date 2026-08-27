/* Copyright (C) 2021 fgsfds, Andy Nguyen. MIT license; see LICENSE. */

#ifndef PVZ2_RUNTIME_SUPPORT_H
#define PVZ2_RUNTIME_SUPPORT_H

#include <stdint.h>
#include "config.h"

void tls_setup_guard(void);
void pin_current_thread(void);

int ret0(void);
int retm1(void);

static inline void* armGetTlsRw(void) {
  void* ret;
  __asm__ ("mrs %x[data], s3_3_c13_c0_2" : [data] "=r" (ret));
  return ret;
}

static inline void armSetTlsRw(void *addr) {
  __asm__  ("msr s3_3_c13_c0_2, %0" : : "r"(addr));
}

static inline uint64_t umin(uint64_t a, uint64_t b) {
  return (a < b) ? a : b;
}

#endif
