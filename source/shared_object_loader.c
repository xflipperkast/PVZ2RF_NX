/* Copyright (C) 2021 Andy Nguyen, fgsfds. MIT license; see LICENSE. */

#include <switch.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <elf.h>

#include "config.h"
#include "shared_object_loader.h"
#include "runtime_support.h"
#include "fatal_error.h"

#ifndef DT_RELR
#define DT_RELR    36
#define DT_RELRSZ  35
#define DT_RELRENT 37
#endif
#define DT_ANDROID_RELR    0x6fffe000
#define DT_ANDROID_RELRSZ  0x6fffe001
#define DT_ANDROID_RELRENT 0x6fffe003

static so_module *so_list = NULL;

static void *so_read_file_fast(const char *filename, size_t *out_size) {
  if (!filename || !out_size) return NULL;

  char resolved[0x400];
  const char *fs_path = NULL;
  if (strncmp(filename, "sdmc:", 5) == 0) {
    fs_path = filename + 5;
  } else if (filename[0] != '/' && strchr(filename, ':') == NULL) {
    const char *root = DATA_DIR;
    if (strncmp(root, "sdmc:", 5) != 0) return NULL;
    const int n = snprintf(resolved, sizeof(resolved), "%s/%s", root + 5, filename);
    if (n <= 0 || (size_t)n >= sizeof(resolved)) return NULL;
    fs_path = resolved;
  } else {
    return NULL;
  }

  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return NULL;

  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, fs_path, FsOpenMode_Read, &file)))
    return NULL;
  s64 signed_size = 0;
  if (R_FAILED(fsFileGetSize(&file, &signed_size)) || signed_size <= 0 ||
      (uint64_t)signed_size > SIZE_MAX) {
    fsFileClose(&file);
    return NULL;
  }

  const size_t size = (size_t)signed_size;
  uint8_t *bytes = (uint8_t *)memalign(0x1000, ALIGN_MEM(size, 0x1000));
  if (!bytes) {
    fsFileClose(&file);
    return NULL;
  }

  const size_t chunk_max = 8u * 1024u * 1024u;
  size_t offset = 0;
  int ok = 1;
  while (offset < size) {
    const size_t chunk = size - offset < chunk_max ? size - offset : chunk_max;
    u64 got = 0;
    const Result rc = fsFileRead(&file, (s64)offset, bytes + offset,
                                 (u64)chunk, FsReadOption_None, &got);
    if (R_FAILED(rc) || got != (u64)chunk) {
      ok = 0;
      break;
    }
    offset += chunk;
  }
  fsFileClose(&file);
  if (!ok) {
    free(bytes);
    return NULL;
  }
  *out_size = size;
  return bytes;
}

static void *so_read_file_stdio(const char *filename, size_t *out_size) {
  FILE *fd = fopen(filename, "rb");
  if (!fd) return NULL;
  if (fseek(fd, 0, SEEK_END) != 0) { fclose(fd); return NULL; }
  const long end = ftell(fd);
  if (end <= 0 || fseek(fd, 0, SEEK_SET) != 0) { fclose(fd); return NULL; }
  const size_t size = (size_t)end;
  void *bytes = memalign(0x1000, ALIGN_MEM(size, 0x1000));
  if (!bytes) { fclose(fd); return NULL; }
  const size_t got = fread(bytes, 1, size, fd);
  fclose(fd);
  if (got != size) { free(bytes); return NULL; }
  *out_size = size;
  return bytes;
}

void hook_arm64(uintptr_t addr, uintptr_t dst) {
  if (addr == 0)
    return;
  uint32_t *hook = (uint32_t *)addr;
  hook[0] = 0x58000051u;
  hook[1] = 0xd61f0220u;
  *(uint64_t *)(hook + 2) = dst;
}

void so_flush_caches(so_module *mod) {
  armDCacheFlush(mod->load_virtbase, mod->load_size);
  armICacheInvalidate(mod->load_virtbase, mod->load_size);
}

void so_free_temp(so_module *mod) {
  free(mod->so_base);
  mod->so_base = NULL;
}

void so_set_range_writable(so_module *mod, size_t offset, size_t size, int writable) {
  if (!mod || !mod->load_virtbase || !size || offset >= mod->load_size)
    return;
  if (size > mod->load_size - offset)
    size = mod->load_size - offset;

  const u64 begin = (u64)mod->load_virtbase + offset;
  const u64 start = begin & ~0xFFFull;
  const u64 end = ALIGN_MEM(begin + size, 0x1000);
  const Result rc = svcSetProcessMemoryPermission(
      envGetOwnProcessHandle(), start, end - start,
      writable ? Perm_Rw : Perm_Rx);
  if (R_FAILED(rc))
    fatal_error("Error: could not make %s +0x%zx..+0x%zx %s:\n%08x",
                mod->name, (size_t)(start - (u64)mod->load_virtbase),
                (size_t)(end - (u64)mod->load_virtbase),
                writable ? "RW" : "RX", rc);
}

void so_finalize(so_module *mod) {
  Result rc = 0;

  rc = svcMapProcessCodeMemory(envGetOwnProcessHandle(), (u64)mod->load_virtbase, (u64)mod->load_base, mod->load_size);
  if (R_FAILED(rc)) fatal_error("Error: svcMapProcessCodeMemory failed:\n%08x", rc);

  const size_t num_pages = mod->load_size / 0x1000;
  uint8_t *is_x_page = calloc(num_pages, 1);
  if (!is_x_page) fatal_error("Error: out of memory in so_finalize");

  for (int i = 0; i < mod->phnum; i++) {
    const Elf64_Phdr *p = &mod->phdr[i];
    if (p->p_type != PT_LOAD || (p->p_flags & PF_X) != PF_X)
      continue;
    const size_t first = p->p_vaddr / 0x1000;
    const size_t last = (ALIGN_MEM(p->p_vaddr + p->p_memsz, 0x1000) / 0x1000) - 1;
    for (size_t pg = first; pg <= last && pg < num_pages; pg++)
      is_x_page[pg] = 1;
  }

  for (int want_x = 1; want_x >= 0; want_x--) {
    size_t pg = 0;
    while (pg < num_pages) {
      if (is_x_page[pg] != want_x) {
        pg++;
        continue;
      }
      size_t run_end = pg;
      while (run_end < num_pages && is_x_page[run_end] == want_x)
        run_end++;
      const u64 addr = (u64)mod->load_virtbase + pg * 0x1000;
      const u64 size = (run_end - pg) * 0x1000;
      rc = svcSetProcessMemoryPermission(envGetOwnProcessHandle(), addr, size, want_x ? Perm_Rx : Perm_Rw);
      if (R_FAILED(rc)) fatal_error("Error: could not map %u bytes of %s memory at %p:\n%08x", (u32)size, want_x ? "RX" : "RW", (void *)addr, rc);
      pg = run_end;
    }
  }

  free(is_x_page);

  if (mod->syms)
    mod->syms = (Elf64_Sym *)((uintptr_t)mod->load_virtbase +
                              ((uintptr_t)mod->syms - (uintptr_t)mod->load_base));
  if (mod->dynstrtab)
    mod->dynstrtab = (char *)((uintptr_t)mod->load_virtbase +
                              ((uintptr_t)mod->dynstrtab - (uintptr_t)mod->load_base));
}

int so_load(so_module *mod, const char *filename, void *base, size_t max_size) {
  int res = 0;

  memset(mod, 0, sizeof(*mod));
  strncpy(mod->name, filename, sizeof(mod->name) - 1);

  mod->so_base = so_read_file_fast(filename, &mod->so_size);
  if (!mod->so_base)
    mod->so_base = so_read_file_stdio(filename, &mod->so_size);
  if (!mod->so_base) return -1;

  if (memcmp(mod->so_base, ELFMAG, SELFMAG) != 0) {
    res = -1;
    goto err_free_so;
  }

  mod->elf_hdr = (Elf64_Ehdr *)mod->so_base;
  mod->prog_hdr = (Elf64_Phdr *)((uintptr_t)mod->so_base + mod->elf_hdr->e_phoff);
  mod->sec_hdr = (Elf64_Shdr *)((uintptr_t)mod->so_base + mod->elf_hdr->e_shoff);
  mod->shstrtab = (char *)((uintptr_t)mod->so_base + mod->sec_hdr[mod->elf_hdr->e_shstrndx].sh_offset);

  if (mod->elf_hdr->e_phnum > SO_MAX_SEGMENTS * 2) {
    (void)0;
    res = -4;
    goto err_free_so;
  }

  mod->phnum = mod->elf_hdr->e_phnum;
  memcpy(mod->phdr, mod->prog_hdr, mod->phnum * sizeof(Elf64_Phdr));

  mod->load_size = 0;
  for (int i = 0; i < mod->elf_hdr->e_phnum; i++) {
    if (mod->prog_hdr[i].p_type == PT_LOAD) {
      const size_t seg_end = mod->prog_hdr[i].p_vaddr + mod->prog_hdr[i].p_memsz;
      if (seg_end > mod->load_size)
        mod->load_size = seg_end;
    }
  }

  mod->load_size = ALIGN_MEM(mod->load_size, 0x1000);
  if (mod->load_size > max_size) {
    res = -3;
    goto err_free_so;
  }

  mod->load_base = base;
  if (!mod->load_base) goto err_free_so;

  virtmemLock();
  mod->load_virtbase = virtmemFindCodeMemory(mod->load_size, 0x1000);
  mod->load_memrv = virtmemAddReservation(mod->load_virtbase, mod->load_size);
  virtmemUnlock();

  (void)0;

  for (int i = 0; i < mod->elf_hdr->e_phnum; i++) {
    Elf64_Phdr *p = &mod->prog_hdr[i];
    if (p->p_type == PT_LOAD) {
      uint8_t *dst = (uint8_t *)mod->load_base + p->p_vaddr;
      if (p->p_filesz)
        memcpy(dst, (const uint8_t *)mod->so_base + p->p_offset, p->p_filesz);
      if (p->p_memsz > p->p_filesz)
        memset(dst + p->p_filesz, 0, p->p_memsz - p->p_filesz);
    }
    p->p_vaddr += (Elf64_Addr)mod->load_virtbase;
  }

  mod->syms = NULL;
  mod->dynstrtab = NULL;

  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".dynsym") == 0) {
      mod->syms = (Elf64_Sym *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      mod->num_syms = mod->sec_hdr[i].sh_size / sizeof(Elf64_Sym);
    } else if (strcmp(sh_name, ".dynstr") == 0) {
      mod->dynstrtab = (char *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
    }
  }

  if (mod->syms == NULL || mod->dynstrtab == NULL) {
    res = -2;
    goto err_free_load;
  }

  mod->next = NULL;
  if (!so_list) {
    so_list = mod;
  } else {
    so_module *m = so_list;
    while (m->next) m = m->next;
    m->next = mod;
  }

  return 0;

err_free_load:
  virtmemLock();
  virtmemRemoveReservation(mod->load_memrv);
  virtmemUnlock();
err_free_so:
  free(mod->so_base);
  mod->so_base = NULL;

  return res;
}

static Elf64_Xword so_dynamic_tag(so_module *mod, Elf64_Sxword tag) {
  for (int i = 0; i < mod->phnum; i++) {
    if (mod->phdr[i].p_type == PT_DYNAMIC) {
      const Elf64_Dyn *dyn = (const Elf64_Dyn *)((uintptr_t)mod->so_base + mod->phdr[i].p_offset);
      for (; dyn->d_tag != DT_NULL; dyn++)
        if (dyn->d_tag == tag)
          return dyn->d_un.d_val;
    }
  }
  return 0;
}

static void so_process_relr(so_module *mod, const Elf64_Xword *relr, size_t relrsz) {
  uintptr_t where = 0;
  const size_t count = relrsz / sizeof(Elf64_Xword);
  for (size_t i = 0; i < count; i++) {
    const Elf64_Xword entry = relr[i];
    if ((entry & 1) == 0) {

      where = (uintptr_t)entry;
      *(uint64_t *)((uintptr_t)mod->load_base + where) += (uint64_t)mod->load_virtbase;
      where += 8;
    } else {

      for (int bit = 1; bit < 64; bit++) {
        if (entry & (1ull << bit))
          *(uint64_t *)((uintptr_t)mod->load_base + where + (bit - 1) * 8) += (uint64_t)mod->load_virtbase;
      }
      where += 63 * 8;
    }
  }
}

int so_relocate(so_module *mod) {
  int deferred_abs64 = 0;

  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".rela.dyn") == 0 || strcmp(sh_name, ".rela.plt") == 0) {
      Elf64_Rela *rels = (Elf64_Rela *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      for (size_t j = 0; j < mod->sec_hdr[i].sh_size / sizeof(Elf64_Rela); j++) {
        uintptr_t *ptr = (uintptr_t *)((uintptr_t)mod->load_base + rels[j].r_offset);
        Elf64_Sym *sym = &mod->syms[ELF64_R_SYM(rels[j].r_info)];

        int type = ELF64_R_TYPE(rels[j].r_info);
        switch (type) {
          case R_AARCH64_ABS64:
            if (sym->st_shndx == SHN_UNDEF) {

              *ptr = rels[j].r_addend;
              deferred_abs64++;
            } else {
              *ptr = (uintptr_t)mod->load_virtbase + sym->st_value + rels[j].r_addend;
            }
            break;

          case R_AARCH64_RELATIVE:

            *ptr = (uintptr_t)mod->load_virtbase + rels[j].r_addend;
            break;

          case R_AARCH64_GLOB_DAT:
          case R_AARCH64_JUMP_SLOT:
          {
            if (sym->st_shndx != SHN_UNDEF)
              *ptr = (uintptr_t)mod->load_virtbase + sym->st_value + rels[j].r_addend;
            break;
          }

          default:
            fatal_error("Error: unknown relocation type:\n%x\n", type);
            break;
        }
      }
    }
  }

  Elf64_Xword relr_off = so_dynamic_tag(mod, DT_RELR);
  Elf64_Xword relr_size = so_dynamic_tag(mod, DT_RELRSZ);
  if (!relr_off) {
    relr_off = so_dynamic_tag(mod, DT_ANDROID_RELR);
    relr_size = so_dynamic_tag(mod, DT_ANDROID_RELRSZ);
  }
  if (relr_off && relr_size) {
    (void)0;
    so_process_relr(mod, (const Elf64_Xword *)((uintptr_t)mod->load_base + relr_off), relr_size);
  }

  if (deferred_abs64)
    (void)0;

  return 0;
}

typedef struct {
  const char *name;
  uintptr_t addr;
  uint32_t hash;
} SoResolveSlot;

static uint32_t so_symbol_hash(const char *text) {
  uint32_t hash = 2166136261u;
  const unsigned char *p = (const unsigned char *)text;
  while (*p) {
    hash ^= *p++;
    hash *= 16777619u;
  }

  return hash ? hash : 1u;
}

static size_t so_resolve_capacity(size_t wanted) {
  size_t cap = 1024;

  while (cap < wanted * 2u) {
    if (cap > SIZE_MAX / 2u) return 0;
    cap *= 2u;
  }
  return cap;
}

static int so_resolve_insert(SoResolveSlot *slots, size_t cap,
                             const char *name, uintptr_t addr) {
  if (!slots || !cap || !name || !*name || !addr) return 0;
  const uint32_t hash = so_symbol_hash(name);
  size_t index = (size_t)hash & (cap - 1u);
  for (size_t probe = 0; probe < cap; ++probe) {
    SoResolveSlot *slot = &slots[index];
    if (!slot->name) {
      slot->name = name;
      slot->addr = addr;
      slot->hash = hash;
      return 1;
    }

    if (slot->hash == hash && strcmp(slot->name, name) == 0)
      return 1;
    index = (index + 1u) & (cap - 1u);
  }
  return 0;
}

static uintptr_t so_resolve_lookup(const SoResolveSlot *slots, size_t cap,
                                   const char *name) {
  if (!slots || !cap || !name || !*name) return 0;
  const uint32_t hash = so_symbol_hash(name);
  size_t index = (size_t)hash & (cap - 1u);
  for (size_t probe = 0; probe < cap; ++probe) {
    const SoResolveSlot *slot = &slots[index];
    if (!slot->name) return 0;
    if (slot->hash == hash && strcmp(slot->name, name) == 0)
      return slot->addr;
    index = (index + 1u) & (cap - 1u);
  }
  return 0;
}

static SoResolveSlot *so_build_resolve_table(so_module *mod,
                                             DynLibFunction *funcs,
                                             int num_funcs,
                                             size_t *out_cap) {
  size_t candidates = num_funcs > 0 ? (size_t)num_funcs : 0;
  for (so_module *m = so_list; m; m = m->next) {
    if (m != mod && m->num_syms > 0) candidates += (size_t)m->num_syms;
  }
  const size_t cap = so_resolve_capacity(candidates ? candidates : 1u);
  if (!cap) return NULL;
  SoResolveSlot *slots = (SoResolveSlot *)calloc(cap, sizeof(*slots));
  if (!slots) return NULL;

  for (int k = 0; k < num_funcs; ++k) {
    if (!so_resolve_insert(slots, cap, funcs[k].symbol, funcs[k].func)) {
      free(slots);
      return NULL;
    }
  }

  for (so_module *m = so_list; m; m = m->next) {
    if (m == mod) continue;
    for (int i = 0; i < m->num_syms; ++i) {
      const Elf64_Sym *sym = &m->syms[i];
      if (sym->st_shndx == SHN_UNDEF ||
          ELF64_ST_BIND(sym->st_info) == STB_LOCAL)
        continue;
      const char *name = m->dynstrtab + sym->st_name;
      const uintptr_t addr = (uintptr_t)m->load_virtbase + sym->st_value;
      if (!so_resolve_insert(slots, cap, name, addr)) {
        free(slots);
        return NULL;
      }
    }
  }
  *out_cap = cap;
  return slots;
}

static uintptr_t so_resolve_symbol_slow(so_module *mod,
                                        DynLibFunction *funcs,
                                        int num_funcs,
                                        const char *name) {
  for (int k = 0; k < num_funcs; ++k)
    if (!strcmp(name, funcs[k].symbol)) return funcs[k].func;
  for (so_module *m = so_list; m; m = m->next) {
    if (m == mod) continue;
    for (int i = 0; i < m->num_syms; ++i) {
      const Elf64_Sym *sym = &m->syms[i];
      if (sym->st_shndx == SHN_UNDEF ||
          ELF64_ST_BIND(sym->st_info) == STB_LOCAL)
        continue;
      const char *sname = m->dynstrtab + sym->st_name;
      if (sname[0] == name[0] && !strcmp(sname, name))
        return (uintptr_t)m->load_virtbase + sym->st_value;
    }
  }
  return 0;
}

int so_resolve(so_module *mod, DynLibFunction *funcs, int num_funcs, int taint_missing_imports) {
  int missing = 0;
  int resolved_abs64 = 0;
  size_t resolve_cap = 0;
  SoResolveSlot *resolve_table = so_build_resolve_table(
      mod, funcs, num_funcs, &resolve_cap);
  if (!resolve_table)
    (void)0;
  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".rela.dyn") == 0 || strcmp(sh_name, ".rela.plt") == 0) {
      Elf64_Rela *rels = (Elf64_Rela *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      for (size_t j = 0; j < mod->sec_hdr[i].sh_size / sizeof(Elf64_Rela); j++) {
        uintptr_t *ptr = (uintptr_t *)((uintptr_t)mod->load_base + rels[j].r_offset);
        Elf64_Sym *sym = &mod->syms[ELF64_R_SYM(rels[j].r_info)];

        int type = ELF64_R_TYPE(rels[j].r_info);
        switch (type) {
          case R_AARCH64_ABS64:
          case R_AARCH64_GLOB_DAT:
          case R_AARCH64_JUMP_SLOT:
          {
            if (sym->st_shndx == SHN_UNDEF) {
              char *name = mod->dynstrtab + sym->st_name;
              uintptr_t addr = resolve_table
                  ? so_resolve_lookup(resolve_table, resolve_cap, name)
                  : so_resolve_symbol_slow(mod, funcs, num_funcs, name);
              if (addr) {
                *ptr = addr + rels[j].r_addend;
                if (type == R_AARCH64_ABS64)
                  resolved_abs64++;
              } else {
                missing++;
                (void)0;

                if (taint_missing_imports)
                  *ptr = rels[j].r_offset;
              }
            }

            break;
          }

          default:
            break;
        }
      }
    }
  }

  if (missing)
    (void)0;
  if (resolved_abs64)
    (void)0;

  free(resolve_table);

  return 0;
}

typedef struct {
  int slot;
  uintptr_t target;
} Pvz2DeferredInit;

#define PVZ2_DEFERRED_INIT_CAPACITY 32
static Pvz2DeferredInit pvz2_deferred_inits[PVZ2_DEFERRED_INIT_CAPACITY];
static size_t pvz2_deferred_init_count;

size_t so_pvz2_deferred_init_count(void) {
  return pvz2_deferred_init_count;
}

int so_pvz2_deferred_init_get(size_t index, int *slot, uintptr_t *target) {
  if (index >= pvz2_deferred_init_count) return 0;
  if (slot) *slot = pvz2_deferred_inits[index].slot;
  if (target) *target = pvz2_deferred_inits[index].target;
  return 1;
}

void so_execute_init_array(so_module *mod) {
  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".init_array") == 0) {
      int (** init_array)() = (void *)((uintptr_t)mod->load_virtbase + mod->sec_hdr[i].sh_addr);
      for (size_t j = 0; j < mod->sec_hdr[i].sh_size / 8; j++) {

        if (strcmp(mod->name, SO_NAME) == 0 && j >= 1175) {
          if (pvz2_deferred_init_count < PVZ2_DEFERRED_INIT_CAPACITY) {
            Pvz2DeferredInit *entry =
                &pvz2_deferred_inits[pvz2_deferred_init_count++];
            entry->slot = (int)j;
            entry->target = (uintptr_t)init_array[j];
          }
          continue;
        }
        if (init_array[j] != 0)
          init_array[j]();
      }
    }
  }
}

uintptr_t so_find_addr(so_module *mod, const char *symbol) {
  for (int i = 0; i < mod->num_syms; i++) {
    char *name = mod->dynstrtab + mod->syms[i].st_name;
    if (strcmp(name, symbol) == 0)
      return (uintptr_t)mod->load_base + mod->syms[i].st_value;
  }

  fatal_error("Error: could not find symbol:\n%s\n", symbol);
  return 0;
}

uintptr_t so_find_addr_rx(so_module *mod, const char *symbol) {
  const uintptr_t addr = so_try_find_addr_rx(mod, symbol);
  if (!addr)
    fatal_error("Error: could not find symbol:\n%s\n", symbol);
  return addr;
}

uintptr_t so_try_find_addr_rx(so_module *mod, const char *symbol) {
  for (int i = 0; i < mod->num_syms; i++) {
    char *name = mod->dynstrtab + mod->syms[i].st_name;
    if (strcmp(name, symbol) == 0)
      return (uintptr_t)mod->load_virtbase + mod->syms[i].st_value;
  }
  return 0;
}

so_module *so_loaded_list(void) { return so_list; }

uintptr_t so_find_addr_in_loaded(const char *symbol) {
  for (so_module *m = so_list; m; m = m->next) {
    const uintptr_t addr = so_try_find_addr_rx(m, symbol);
    if (addr)
      return addr;
  }
  return 0;
}

DynLibFunction *so_find_import(DynLibFunction *funcs, int num_funcs, const char *name) {
  for (int i = 0; i < num_funcs; ++i)
    if (!strcmp(funcs[i].symbol, name))
      return &funcs[i];
  return NULL;
}

int so_unload(so_module *mod) {
  if (mod->load_base == NULL)
    return -1;

  if (mod->so_base) {

    so_free_temp(mod);
  }

  for (int i = 0; i < mod->phnum; i++) {
    const Elf64_Phdr *p = &mod->phdr[i];
    if (p->p_type != PT_LOAD || !(p->p_flags & PF_X))
      continue;
    const u64 seg_start = ((u64)mod->load_virtbase + p->p_vaddr) & ~0xFFFull;
    const u64 seg_end = ALIGN_MEM((u64)mod->load_virtbase + p->p_vaddr + p->p_memsz, 0x1000);
    svcSetProcessMemoryPermission(envGetOwnProcessHandle(), seg_start, seg_end - seg_start, Perm_Rw);
  }

  svcUnmapProcessCodeMemory(envGetOwnProcessHandle(), (u64)mod->load_virtbase, (u64)mod->load_base, mod->load_size);

  virtmemLock();
  virtmemRemoveReservation(mod->load_memrv);
  virtmemUnlock();

  if (so_list == mod) {
    so_list = mod->next;
  } else {
    for (so_module *m = so_list; m; m = m->next) {
      if (m->next == mod) {
        m->next = mod->next;
        break;
      }
    }
  }

  return 0;
}

struct so_dl_phdr_info {
  Elf64_Addr dlpi_addr;
  const char *dlpi_name;
  const Elf64_Phdr *dlpi_phdr;
  Elf64_Half dlpi_phnum;
};

int so_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data) {
  int ret = 0;
  for (so_module *mod = so_list; mod; mod = mod->next) {
    struct so_dl_phdr_info info;
    info.dlpi_addr = (Elf64_Addr)mod->load_virtbase;
    info.dlpi_name = mod->name;
    info.dlpi_phdr = mod->phdr;
    info.dlpi_phnum = mod->phnum;
    ret = callback(&info, sizeof(info), data);
    if (ret)
      break;
  }
  return ret;
}
