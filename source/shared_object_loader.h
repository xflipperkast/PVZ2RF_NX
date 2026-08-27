/* Copyright (C) 2021 Andy Nguyen, fgsfds. MIT license; see LICENSE. */

#ifndef PVZ2_SHARED_OBJECT_LOADER_H
#define PVZ2_SHARED_OBJECT_LOADER_H

#include <stdint.h>
#include <stddef.h>
#include <elf.h>

#define ALIGN_MEM(x, align) \
  (((x) + ((uintptr_t)(align) - (uintptr_t)1)) & \
   ~((uintptr_t)(align) - (uintptr_t)1))

#define SO_MAX_SEGMENTS 8

typedef struct {
  char *symbol;
  uintptr_t func;
} DynLibFunction;

typedef struct so_module {
  struct so_module *next;
  char name[64];

  void *load_base, *load_virtbase;
  size_t load_size;
  void *load_memrv;

  Elf64_Phdr phdr[SO_MAX_SEGMENTS * 2];
  int phnum;

  void *so_base;
  size_t so_size;

  Elf64_Ehdr *elf_hdr;
  Elf64_Phdr *prog_hdr;
  Elf64_Shdr *sec_hdr;
  Elf64_Sym *syms;
  int num_syms;
  char *shstrtab;
  char *dynstrtab;
} so_module;

void hook_arm64(uintptr_t addr, uintptr_t dst);

void so_flush_caches(so_module *mod);
void so_free_temp(so_module *mod);
int so_load(so_module *mod, const char *filename, void *base, size_t max_size);
int so_relocate(so_module *mod);
int so_resolve(so_module *mod, DynLibFunction *funcs, int num_funcs, int taint_missing_imports);
void so_execute_init_array(so_module *mod);
size_t so_pvz2_deferred_init_count(void);
int so_pvz2_deferred_init_get(size_t index, int *slot, uintptr_t *target);
uintptr_t so_find_addr(so_module *mod, const char *symbol);
uintptr_t so_find_addr_rx(so_module *mod, const char *symbol);
uintptr_t so_find_addr_in_loaded(const char *symbol);

so_module *so_loaded_list(void);

uintptr_t so_try_find_addr_rx(so_module *mod, const char *symbol);
DynLibFunction *so_find_import(DynLibFunction *funcs, int num_funcs, const char *name);
void so_finalize(so_module *mod);
void so_set_range_writable(so_module *mod, size_t offset, size_t size, int writable);
int so_unload(so_module *mod);

int so_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data);

#endif
