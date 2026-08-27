/* Copyright (C) 2021 fgsfds, Andy Nguyen. MIT license; see LICENSE. */

#include <switch.h>
#include <stdint.h>
#include <stdlib.h>

#include "runtime_support.h"
#include "config.h"

extern uintptr_t __stack_chk_guard;

#define BIONIC_TLS_SIZE      0x400
#define BIONIC_TLS_TP_OFFSET 0x200

void pin_current_thread(void) {
#if SINGLE_CORE
  (void)svcSetThreadCoreMask(CUR_THREAD_HANDLE, SINGLE_CORE_ID,
                             (u32)(1u << SINGLE_CORE_ID));
#endif
}

void tls_setup_guard(void) {
  uint8_t *block = calloc(1, BIONIC_TLS_SIZE);
  if (!block) return;

  uint8_t *tp = block + BIONIC_TLS_TP_OFFSET;
  *(uint64_t *)(tp + 0x28) = (uint64_t)__stack_chk_guard;
  armSetTlsRw(tp);
}

int ret0(void) { return 0; }
int retm1(void) { return -1; }
