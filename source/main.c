#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netdb.h>

#include "config.h"
#include "fatal_error.h"
#include "crash_handler.h"
#include "android_imports.h"
#include "installer.h"
#include "jni_runtime.h"
#include "bionic_libc.h"
#include "obb_archive.h"
#include "opensles_audio.h"
#include "switch_platform.h"
#include "pvz2_runtime.h"
#include "shared_object_loader.h"
#include "runtime_support.h"

#ifndef PVZ2_ENABLE_DEEP_TRACE
#define PVZ2_ENABLE_DEEP_TRACE 0
#endif

#define PVZ2_ENABLE_READINESS_TRACE 0
#define PVZ2_ENABLE_BLOCKER_TRACE 0

#define PVZ2_ENABLE_BLOCKER_XREF_SCAN 0
#define PVZ2_ENABLE_TOUCH_TRACE 0

#if PVZ2_REFLOURISHED
#define PVZ2_STOCK_ONLY_UNUSED __attribute__((unused))
#else
#define PVZ2_STOCK_ONLY_UNUSED
#endif

int screen_width = 1280;
int screen_height = 720;
Config config = {0, 0, 1920, 1080, "auto"};

static so_module cxx_mod;
static so_module nimble_mod;
static so_module game_mod;

uintptr_t rf_credits_list_finalize_continue;
extern void rf_credits_list_finalize_probe(void);

#if PVZ2_REFLOURISHED
static so_module rflib_mod;

typedef void (*RflibRelocateOriginal)(void *target, unsigned instruction_count,
                                      void *trampoline);
static RflibRelocateOriginal rflib_relocate_original;

#define RFLIB_PAGE_SIZE 0x1000u
#define RFLIB_PATCH_ALIAS_SIZE 0x2000u

static uint8_t *rflib_trampoline_phys;
static uint8_t *rflib_trampoline_virt;
static VirtmemReservation *rflib_trampoline_memrv;
static uint8_t *rflib_trampoline_stage;
static VirtmemReservation *rflib_trampoline_stage_memrv;
static uint8_t *rflib_patch_alias;
static VirtmemReservation *rflib_patch_alias_memrv;
static unsigned rflib_original_hook_count;
static unsigned rflib_total_hook_count;

static void *rflib_reserve_vmem(int code_memory, size_t size,
                                VirtmemReservation **out_reservation) {
  void *addr = NULL;
  VirtmemReservation *reservation = NULL;
  virtmemLock();
  addr = code_memory ? virtmemFindCodeMemory(size, RFLIB_PAGE_SIZE)
                     : virtmemFindAslr(size, RFLIB_PAGE_SIZE);
  if (addr)
    reservation = virtmemAddReservation(addr, size);
  virtmemUnlock();
  if (!addr || !reservation)
    return NULL;
  if (out_reservation)
    *out_reservation = reservation;
  return addr;
}

static void rflib_prepare_hook_memory(void *physical, size_t available) {
  if (!physical || available < RFLIB_TRAMPOLINE_ARENA_SIZE)
    fatal_error("Could not allocate the Reflourished hook arena (%u bytes needed).",
                (unsigned)RFLIB_TRAMPOLINE_ARENA_SIZE);
  if (((uintptr_t)physical & (RFLIB_PAGE_SIZE - 1u)) != 0)
    fatal_error("Reflourished hook arena backing is not page aligned.");

  if (!envIsSyscallHinted(0x74) || !envIsSyscallHinted(0x75) ||
      !envIsSyscallHinted(0x77) || !envIsSyscallHinted(0x78)) {
    fatal_error("hbloader does not expose the process/code-memory SVCs required by Reflourished hooks.");
  }

  memset(physical, 0, RFLIB_TRAMPOLINE_ARENA_SIZE);
  rflib_trampoline_phys = (uint8_t *)physical;
  rflib_trampoline_virt = (uint8_t *)rflib_reserve_vmem(
      1, RFLIB_TRAMPOLINE_ARENA_SIZE, &rflib_trampoline_memrv);
  rflib_trampoline_stage = (uint8_t *)rflib_reserve_vmem(
      1, RFLIB_PAGE_SIZE, &rflib_trampoline_stage_memrv);
  rflib_patch_alias = (uint8_t *)rflib_reserve_vmem(
      0, RFLIB_PATCH_ALIAS_SIZE, &rflib_patch_alias_memrv);
  if (!rflib_trampoline_virt || !rflib_trampoline_stage || !rflib_patch_alias)
    fatal_error("Could not reserve Reflourished hook virtual memory.");

  rflib_original_hook_count = 0;
  rflib_total_hook_count = 0;
  (void)0;
}

static void rflib_query_mapping(const char *what, uintptr_t address,
                                u32 expected_type, u32 expected_perm) {
  MemoryInfo info;
  u32 page_info = 0;
  const Result rc = svcQueryMemory(&info, &page_info, (u64)address);
  if (R_FAILED(rc))
    fatal_error("Could not query %s mapping at %p: 0x%x.", what,
                (void *)address, (unsigned)rc);
  if (info.type != expected_type || info.perm != expected_perm) {
    fatal_error("Unexpected %s mapping at %p (type=%u perm=%u; expected type=%u perm=%u).",
                what, (void *)address, info.type, info.perm,
                expected_type, expected_perm);
  }
}

static uint8_t *rflib_map_target_alias(uintptr_t target_page, size_t page_span) {
  if (!rflib_patch_alias || page_span == 0 ||
      page_span > RFLIB_PATCH_ALIAS_SIZE ||
      (target_page & (RFLIB_PAGE_SIZE - 1u)) != 0 ||
      (page_span & (RFLIB_PAGE_SIZE - 1u)) != 0) {
    fatal_error("Invalid Reflourished target alias request (%p, 0x%zx).",
                (void *)target_page, page_span);
  }

  const Result rc = svcMapProcessMemory(
      rflib_patch_alias, envGetOwnProcessHandle(), (u64)target_page, page_span);
  if (R_FAILED(rc))
    fatal_error("Could not create Reflourished PVZ2 RW alias for %p..%p: 0x%x.",
                (void *)target_page, (void *)(target_page + page_span),
                (unsigned)rc);
  return rflib_patch_alias;
}

static void rflib_unmap_target_alias(uintptr_t target_page, size_t page_span) {
  armDCacheFlush(rflib_patch_alias, page_span);
  const Result rc = svcUnmapProcessMemory(
      rflib_patch_alias, envGetOwnProcessHandle(), (u64)target_page, page_span);
  if (R_FAILED(rc))
    fatal_error("Could not remove Reflourished PVZ2 RW alias for %p..%p: 0x%x.",
                (void *)target_page, (void *)(target_page + page_span),
                (unsigned)rc);
  armICacheInvalidate((void *)target_page, page_span);
}

#if PVZ2_REFLOURISHED
volatile unsigned long long g_frame_count = 0;
#endif

static void *rflib_build_original_trampoline(uintptr_t target,
                                             unsigned instruction_count) {
  if (!rflib_relocate_original || !rflib_trampoline_virt ||
      !rflib_trampoline_phys || !rflib_trampoline_stage)
    fatal_error("Reflourished trampoline relocation was called before initialization.");

  const unsigned index = ++rflib_original_hook_count;
  if (index >= RFLIB_HOOK_SLOT_COUNT)
    fatal_error("Reflourished requested more than 255 original-call hook trampolines.");

#if PVZ2_REFLOURISHED_HOOK_TRACE
  (void)0;
  (void)0;
#endif

  uint8_t *const physical =
      rflib_trampoline_phys + (size_t)index * RFLIB_PAGE_SIZE;
  uint8_t *const executable =
      rflib_trampoline_virt + (size_t)index * RFLIB_PAGE_SIZE;
  const Handle process = envGetOwnProcessHandle();

  Result rc = svcMapProcessCodeMemory(process, (u64)rflib_trampoline_stage,
                                      (u64)physical, RFLIB_PAGE_SIZE);
  if (R_FAILED(rc))
    fatal_error("Could not stage Reflourished trampoline %u as code: 0x%x.",
                index, (unsigned)rc);
  rc = svcSetProcessMemoryPermission(process, (u64)rflib_trampoline_stage,
                                     RFLIB_PAGE_SIZE, Perm_Rx);
  if (R_FAILED(rc))
    fatal_error("Could not make staged Reflourished trampoline %u RX: 0x%x.",
                index, (unsigned)rc);
  rflib_query_mapping("staged Reflourished trampoline",
                      (uintptr_t)rflib_trampoline_stage,
                      MemType_ModuleCodeStatic, Perm_Rx);

  rc = svcMapProcessMemory(executable, process,
                           (u64)rflib_trampoline_stage, RFLIB_PAGE_SIZE);
  if (R_FAILED(rc))
    fatal_error("Could not create final-PC RW alias for Reflourished trampoline %u: 0x%x.",
                index, (unsigned)rc);
  rflib_query_mapping("Reflourished trampoline RW alias",
                      (uintptr_t)executable, MemType_ProcessMem, Perm_Rw);

  memset(executable, 0, RFLIB_PAGE_SIZE);
  rflib_relocate_original((void *)target, instruction_count, executable);
  armDCacheFlush(executable, RFLIB_PAGE_SIZE);

  rc = svcUnmapProcessMemory(executable, process,
                             (u64)rflib_trampoline_stage, RFLIB_PAGE_SIZE);
  if (R_FAILED(rc))
    fatal_error("Could not remove final-PC RW alias for Reflourished trampoline %u: 0x%x.",
                index, (unsigned)rc);

  rc = svcUnmapProcessCodeMemory(process, (u64)rflib_trampoline_stage,
                                 (u64)physical, RFLIB_PAGE_SIZE);
  if (R_FAILED(rc))
    fatal_error("Could not release staged Reflourished trampoline %u: 0x%x.",
                index, (unsigned)rc);
  rc = svcMapProcessCodeMemory(process, (u64)executable,
                               (u64)physical, RFLIB_PAGE_SIZE);
  if (R_FAILED(rc))
    fatal_error("Could not map Reflourished trampoline %u at final code address: 0x%x.",
                index, (unsigned)rc);
  rc = svcSetProcessMemoryPermission(process, (u64)executable,
                                     RFLIB_PAGE_SIZE, Perm_Rx);
  if (R_FAILED(rc))
    fatal_error("Could not establish final RX permission for Reflourished trampoline %u: 0x%x.",
                index, (unsigned)rc);

  armICacheInvalidate(executable, RFLIB_PAGE_SIZE);
  rflib_query_mapping("final Reflourished trampoline",
                      (uintptr_t)executable,
                      MemType_ModuleCodeStatic, Perm_Rx);
#if PVZ2_REFLOURISHED_HOOK_TRACE
  (void)0;
  (void)0;
#endif
  return executable;
}

static uint64_t rflib_abs_i64(int64_t value) {

  return value < 0 ? (uint64_t)(-value) : (uint64_t)value;
}

static void rflib_switch_hook_bridge(uintptr_t pvz2_offset,
                                     void *replacement,
                                     void **original) {
  if (!rflib_relocate_original || !rflib_patch_alias)
    fatal_error("Reflourished hook bridge was called before initialization.");
  if (pvz2_offset >= game_mod.load_size)
    fatal_error("Reflourished hook target +0x%llx is outside libPVZ2.so.",
                (unsigned long long)pvz2_offset);

  const uintptr_t target =
      (uintptr_t)game_mod.load_virtbase + pvz2_offset;
  const uintptr_t replacement_addr = (uintptr_t)replacement;
  const int64_t delta = (int64_t)replacement_addr - (int64_t)target;
  const int64_t branch_words = delta >> 2;
  const int near_branch =
      rflib_abs_i64(branch_words) < UINT64_C(0x01ffffff);

  unsigned instruction_count;
  size_t patch_size;
  int needs_alignment_nop = 0;
  if (near_branch) {
    instruction_count = 1;
    patch_size = sizeof(uint32_t);
  } else {
    needs_alignment_nop = ((target + 8u) & 7u) != 0;
    instruction_count = 4u + (unsigned)needs_alignment_nop;
    patch_size = (size_t)instruction_count * sizeof(uint32_t);
  }

  if (pvz2_offset + patch_size < pvz2_offset ||
      pvz2_offset + patch_size > game_mod.load_size)
    fatal_error("Reflourished hook patch at +0x%llx exceeds libPVZ2.so.",
                (unsigned long long)pvz2_offset);

  const unsigned pending_hook_number = rflib_total_hook_count + 1u;
#if PVZ2_REFLOURISHED_HOOK_TRACE
  (void)0;
  (void)0;
#else
  (void)pending_hook_number;
#endif

  void *trampoline = NULL;
  if (original) {
    trampoline = rflib_build_original_trampoline(target, instruction_count);
    *original = trampoline;
  }

  const uintptr_t target_page = target & ~(uintptr_t)(RFLIB_PAGE_SIZE - 1u);
  const uintptr_t target_end =
      ALIGN_MEM(target + patch_size, RFLIB_PAGE_SIZE);
  const size_t page_span = (size_t)(target_end - target_page);

  rflib_query_mapping("libPVZ2 hook target", target,
                      MemType_ModuleCodeStatic, Perm_Rx);
  uint8_t *const alias_base =
      rflib_map_target_alias(target_page, page_span);
  uint8_t *patch = alias_base + (target - target_page);

  if (near_branch) {
    const uint32_t branch =
        0x14000000u | ((uint32_t)branch_words & 0x03ffffffu);
    memcpy(patch, &branch, sizeof(branch));
  } else {
    static const uint32_t kNop = 0xd503201fu;
    static const uint32_t kLdrX17Literal = 0x58000051u;
    static const uint32_t kBrX17 = 0xd61f0220u;
    if (needs_alignment_nop) {
      memcpy(patch, &kNop, sizeof(kNop));
      patch += sizeof(kNop);
    }
    memcpy(patch + 0, &kLdrX17Literal, sizeof(kLdrX17Literal));
    memcpy(patch + 4, &kBrX17, sizeof(kBrX17));
    memcpy(patch + 8, &replacement_addr, sizeof(replacement_addr));
  }

  rflib_unmap_target_alias(target_page, page_span);
  rflib_query_mapping("libPVZ2 hook target after patch", target,
                      MemType_ModuleCodeStatic, Perm_Rx);

  const unsigned hook_number = ++rflib_total_hook_count;
#if PVZ2_REFLOURISHED_HOOK_TRACE
  (void)0;
  (void)0;
#else
  (void)hook_number;
  (void)trampoline;
#endif
}

static void patch_reflourished_openssl_tick(void) {

  static const uint32_t A64_MRS_X0_CNTVCT_EL0 = 0xd53be040u;
  static const uint32_t A64_MRS_X0_CNTPCT_EL0 = 0xd53be020u;
  static const uint32_t A64_RET = 0xd65f03c0u;

  uint32_t *tick = (uint32_t *)so_find_addr(&game_mod, "_armv7_tick");
  if (tick[0] == A64_MRS_X0_CNTPCT_EL0 && tick[1] == A64_RET) {
    (void)0;
    return;
  }
  if (tick[0] != A64_MRS_X0_CNTVCT_EL0 || tick[1] != A64_RET)
    fatal_error("Unsupported libPVZ2.so: _armv7_tick signature mismatch.");

  tick[0] = A64_MRS_X0_CNTPCT_EL0;
  (void)0;
}

static void install_reflourished_hook_bridge(void) {

  static const uint32_t expected[4] = {
      0xf0001a28u, 0xf9441508u, 0x8b000100u, 0x140b6022u};
  const uintptr_t helper =
      (uintptr_t)rflib_mod.load_base + RFLIB_PVZ2_HOOK_HELPER;
  if (RFLIB_PVZ2_HOOK_HELPER + sizeof(expected) > rflib_mod.load_size ||
      memcmp((const void *)helper, expected, sizeof(expected)) != 0) {
    fatal_error("Unsupported libRFLib.so: 1.4.2-R1 hook helper signature mismatch.");
  }

  static const uint32_t relocate_expected[4] = {
      0xfc170fecu, 0x6d012bebu, 0x6d0223e9u, 0xa9037bfdu};
  const uintptr_t relocate_raw =
      (uintptr_t)rflib_mod.load_base + RFLIB_A64_RELOCATE_OFFSET;
  if (RFLIB_A64_RELOCATE_OFFSET + sizeof(relocate_expected) > rflib_mod.load_size ||
      memcmp((const void *)relocate_raw, relocate_expected,
             sizeof(relocate_expected)) != 0) {
    fatal_error("Unsupported libRFLib.so: And64InlineHook relocation signature mismatch.");
  }

  rflib_relocate_original = (RflibRelocateOriginal)(
      (uintptr_t)rflib_mod.load_virtbase + RFLIB_A64_RELOCATE_OFFSET);
  hook_arm64(helper, (uintptr_t)rflib_switch_hook_bridge);
  (void)0;
}
#endif

uintptr_t glu_ctor_continue;
uintptr_t title_state_continue;
uintptr_t splash_logo_gate_continue;
uintptr_t splash_logo_gate_return;
uintptr_t splash_logo_draw_continue;
uintptr_t purchase_driver_continue;
uintptr_t title_state6_exit_continue;
uintptr_t title_state_setter;
uintptr_t readiness_waiter_state1_exit;
uintptr_t readiness_waiter_state1_after_input;
uintptr_t readiness_waiter_state1_after_global;
uintptr_t readiness_waiter_input_global_page;
uintptr_t readiness_waiter_state2_exit;
uintptr_t readiness_waiter_state2_after_helper;
uintptr_t readiness_waiter_state2_helper;
uintptr_t readiness_waiter_state3_failure;
uintptr_t readiness_waiter_state3_no_detail;
uintptr_t readiness_waiter_state3_continue;
uintptr_t nimble_message_registry_lookup_continue;
uintptr_t nimble_message_component_continue;
uintptr_t nimble_message_component_null_cleanup;
uintptr_t joust_force_update_lookup;
uintptr_t joust_version_string_copy;
uintptr_t joust_available_rejoin;
static void *glu_services;
static int glu_analytics_initialized;
static void *purchase_driver;
static void *catalog_loading_screen;
static void *catalog_last_screen;
static u64 catalog_loading_frame;
static int catalog_completion_delivered;
static int title_loading_state = -1;
#if PVZ2_ENABLE_STARTUP_PROFILER
static void startup_profile_subsystem_snapshot(const char *tag);
static void startup_top2_install_vtable_profile(void);
static void startup_top2_restore_vtable_profile(void);
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
static void coldboot_hotpath_restore(void);
#endif
static long long official_server_epoch;
static void initialize_glu_analytics_id(void);

extern void glu_ctor_probe(void);
extern void title_state_probe(void);
extern void splash_logo_gate_probe(void);
extern void splash_logo_draw_probe(void);
extern void purchase_driver_probe(void);
extern void title_state6_exit_probe(void);
extern void nimble_message_registry_lookup_probe(void);
extern void nimble_message_component_guard_probe(void);
extern void joust_status_guard_probe(void);
extern void account_email_bridge_probe(void);


static int memory_range_readable(uintptr_t address, size_t size) {
  if (!address || address + size < address) return 0;
  MemoryInfo mi;
  u32 page_info = 0;
  return R_SUCCEEDED(svcQueryMemory(&mi, &page_info, address)) &&
      (mi.perm & Perm_R) && address >= mi.addr &&
      address + size <= mi.addr + mi.size;
}

static int memory_range_writable(uintptr_t address, size_t size) {
  if (!address || address + size < address) return 0;
  MemoryInfo mi;
  u32 page_info = 0;
  return R_SUCCEEDED(svcQueryMemory(&mi, &page_info, address)) &&
      (mi.perm & Perm_W) && address >= mi.addr &&
      address + size <= mi.addr + mi.size;
}

static int read_libcpp_string(uintptr_t object, char *out,
                                     size_t out_size) {
  if (!out || out_size < 2 || !memory_range_readable(object, 24)) return 0;
  const unsigned char *p = (const unsigned char *)object;
  size_t length = 0;
  const char *data = NULL;
  if ((p[0] & 1u) == 0) {
    length = p[0] >> 1;
    data = (const char *)(p + 1);
    if (length > 22) return 0;
  } else {

    const uintptr_t data_ptr = *(const uintptr_t *)(object + 16);
    length = *(const size_t *)(object + 8);
    if (!data_ptr || length > 4096 || !memory_range_readable(data_ptr, length + 1))
      return 0;
    data = (const char *)data_ptr;
  }
  const size_t copy = length < out_size - 1 ? length : out_size - 1;
  memcpy(out, data, copy);
  out[copy] = 0;
  return 1;
}

#define NIMBLE_COMPONENT_REGISTRY_CAPACITY 64
#define NIMBLE_COMPONENT_NAME_CAPACITY 128

typedef struct NimbleComponentRegistration {
  char name[NIMBLE_COMPONENT_NAME_CAPACITY];
  uintptr_t object;
  uintptr_t control;
} NimbleComponentRegistration;

static NimbleComponentRegistration
    nimble_component_registry[NIMBLE_COMPONENT_REGISTRY_CAPACITY];
static size_t nimble_component_registry_count;
static Mutex nimble_component_registry_mutex;
static int nimble_component_registry_mutex_ready;

uintptr_t nimble_cpp_component_native_get;
uintptr_t nimble_cpp_component_native_register;

static void nimble_component_registry_init(void) {
  if (nimble_component_registry_mutex_ready) return;
  mutexInit(&nimble_component_registry_mutex);
  nimble_component_registry_mutex_ready = 1;
}

static void nimble_component_registry_lock(void) {

  nimble_component_registry_init();
  mutexLock(&nimble_component_registry_mutex);
}

static void nimble_component_registry_unlock(void) {
  mutexUnlock(&nimble_component_registry_mutex);
}

static int nimble_shared_ptr_retain(uintptr_t control) {
  if (!control) return 1;

  const uintptr_t owners = control + 0x08;
  if (!memory_range_writable(owners, sizeof(long))) return 0;
  __atomic_fetch_add((long *)owners, 1L, __ATOMIC_RELAXED);
  return 1;
}

void nimble_cpp_component_register(const void *name_object,
                                   const void *shared_ptr_object) {
  char name[NIMBLE_COMPONENT_NAME_CAPACITY];
  if (!read_libcpp_string((uintptr_t)name_object, name, sizeof(name))) {
    (void)0;
    return;
  }

  if (!memory_range_readable((uintptr_t)shared_ptr_object,
                             2 * sizeof(uintptr_t))) {
    (void)0;
    return;
  }

  const uintptr_t object = *(const uintptr_t *)shared_ptr_object;
  const uintptr_t control =
      *(const uintptr_t *)((uintptr_t)shared_ptr_object + sizeof(uintptr_t));
  if (!object || !memory_range_readable(object, sizeof(uintptr_t))) {
    (void)0;
    return;
  }

  size_t stored_index = SIZE_MAX;
  int duplicate = 0;
  int retained = 0;
  nimble_component_registry_lock();
  for (size_t i = 0; i < nimble_component_registry_count; ++i) {
    const NimbleComponentRegistration *entry = &nimble_component_registry[i];
    if (entry->object == object && entry->control == control &&
        strcmp(entry->name, name) == 0) {
      duplicate = 1;
      stored_index = i;
      break;
    }
  }
  if (!duplicate) {
    if (nimble_component_registry_count < NIMBLE_COMPONENT_REGISTRY_CAPACITY) {
      retained = nimble_shared_ptr_retain(control);
      if (retained) {
        stored_index = nimble_component_registry_count++;
        NimbleComponentRegistration *entry =
            &nimble_component_registry[stored_index];
        memset(entry, 0, sizeof(*entry));
        snprintf(entry->name, sizeof(entry->name), "%s", name);
        entry->object = object;
        entry->control = control;
      }
    }
  }
  nimble_component_registry_unlock();

  if (nimble_cpp_component_native_register) {
    (void)0;
    (void)0;
    ((void (*)(const void *, const void *))nimble_cpp_component_native_register)(
        name_object, shared_ptr_object);
    (void)0;
    (void)0;
  } else {
    (void)0;
    (void)0;
  }
}

static uintptr_t nexus_service_object;

int nimble_probe_native_component(const char *name, const char *stage) {
  if (!name || !*name) return 0;
  if (!nimble_cpp_component_native_get) {
    (void)0;
    (void)0;
    return 0;
  }

  unsigned char name_object[24] __attribute__((aligned(8)));
  memset(name_object, 0, sizeof(name_object));
  const size_t length = strlen(name);
  if (length <= 22) {
    name_object[0] = (unsigned char)(length << 1);
    memcpy(name_object + 1, name, length);
  } else {
    const size_t encoded_capacity = length | (size_t)1;
    const char *data = name;
    memcpy(name_object + 0, &encoded_capacity, sizeof(encoded_capacity));
    memcpy(name_object + 8, &length, sizeof(length));
    memcpy(name_object + 16, &data, sizeof(data));
  }

  uintptr_t result[2] = {0, 0};
  nimble_cpp_component_native_lookup(result, name_object);
  if (result[0] && !strcmp(name, "com.ea.nimble.cpp.nexusservice"))
    nexus_service_object = result[0];
  (void)0;
  return result[0] != 0;
}

static uintptr_t nimble_aruba_proxy_component_base(void);

void nimble_cpp_component_lookup(void *result_shared_ptr,
                                 const void *name_object) {
  uintptr_t *result = (uintptr_t *)result_shared_ptr;
  if (!result ||
      !memory_range_writable((uintptr_t)result, 2 * sizeof(uintptr_t)))
    return;
  result[0] = 0;
  result[1] = 0;

  char name[NIMBLE_COMPONENT_NAME_CAPACITY];
  if (!read_libcpp_string((uintptr_t)name_object, name, sizeof(name))) {
    (void)0;
    return;
  }

  uintptr_t native_result[2] = {0, 0};

  if (nimble_cpp_component_native_get &&
      strcmp(name, "com.ea.nimble.cpp.arubaservice") != 0)
    nimble_cpp_component_native_lookup(native_result, name_object);
  if (native_result[0]) {
    result[0] = native_result[0];
    result[1] = native_result[1];
    static unsigned native_lookup_calls;
    const unsigned call = ++native_lookup_calls;
    if (call <= 32) {
      (void)0;
    }
    return;
  }

  uintptr_t object = 0;
  uintptr_t control = 0;
  size_t found_index = SIZE_MAX;
  int retained = 0;
  nimble_component_registry_lock();
  for (size_t i = nimble_component_registry_count; i > 0; --i) {
    const NimbleComponentRegistration *entry =
        &nimble_component_registry[i - 1];
    if (strcmp(entry->name, name) != 0) continue;
    object = entry->object;
    control = entry->control;
    found_index = i - 1;
    retained = nimble_shared_ptr_retain(control);
    if (retained) {
      result[0] = object;
      result[1] = control;
    }
    break;
  }
  nimble_component_registry_unlock();

  if (found_index == SIZE_MAX &&
      strcmp(name, "com.ea.nimble.cpp.arubaservice") == 0) {
    object = nimble_aruba_proxy_component_base();
    control = 0;
    if (object) {
      result[0] = object;
      result[1] = 0;
    }
  }

}

static int is_main_experiment_owner(uintptr_t owner) {
  if (!owner || (owner & 7) || !memory_range_readable(owner, 0x90)) return 0;
  const uintptr_t begin = *(const uintptr_t *)(owner + 0x78);
  const uintptr_t end = *(const uintptr_t *)(owner + 0x80);
  const uintptr_t capacity = *(const uintptr_t *)(owner + 0x88);
  if (!begin || end != begin + 24 || capacity < end ||
      !memory_range_readable(begin, 24)) return 0;
  char value[64];
  return read_libcpp_string(begin, value, sizeof(value)) &&
      strcmp(value, "main_experiment") == 0;
}

#define NIMBLE_ARUBA_CALLBACK_FILE_OFF 0x10196dcUL

typedef struct NimbleArubaProxyBase {
  uintptr_t reserved0;
  uintptr_t reserved1;
  uintptr_t reserved2;
  uintptr_t interface_vtable;
} NimbleArubaProxyBase;

static uintptr_t nimble_aruba_proxy_vtable[10];
static NimbleArubaProxyBase nimble_aruba_proxy;
static int nimble_aruba_proxy_ready;

static void nimble_aruba_request_proxy(void *interface_object,
                                       void *request_context,
                                       void *request_metadata,
                                       void *callback_shared_ptr,
                                       void *request_names) {
  (void)interface_object;

  uintptr_t callback = 0;
  if (memory_range_readable((uintptr_t)callback_shared_ptr, 16))
    callback = *(const uintptr_t *)callback_shared_ptr;

  uintptr_t owner = 0;
  uintptr_t table = 0;
  uintptr_t target = 0;
  if (callback && memory_range_readable(callback, 16)) {
    table = *(const uintptr_t *)callback;
    owner = *(const uintptr_t *)(callback + 8);
    if (table && memory_range_readable(table + 0x30, sizeof(uintptr_t)))
      target = *(const uintptr_t *)(table + 0x30);
  }

  const uintptr_t expected =
      (uintptr_t)game_mod.load_virtbase + NIMBLE_ARUBA_CALLBACK_FILE_OFF;

  if (!is_main_experiment_owner(owner) || target != expected) {
    (void)0;
    return;
  }

  static const unsigned char main_experiment_key[24] = {
      0x1e,
      'm','a','i','n','_','e','x','p','e','r','i','m','e','n','t',
      0,0,0,0,0,0,0,0
  };
  static uintptr_t unavailable_marker_storage = 1;
  uintptr_t result1_shared[2] = {
      (uintptr_t)main_experiment_key, 0
  };
  uintptr_t unavailable_result[3] = {
      0, (uintptr_t)&unavailable_marker_storage, 0
  };
  typedef void (*NimbleArubaResultCallback)(void *, void *, void *);
  ((NimbleArubaResultCallback)target)((void *)callback,
                                      result1_shared,
                                      unavailable_result);

}

static uintptr_t nimble_aruba_proxy_component_base(void) {
  if (!nimble_aruba_proxy_ready) {
    memset(nimble_aruba_proxy_vtable, 0, sizeof(nimble_aruba_proxy_vtable));
    memset(&nimble_aruba_proxy, 0, sizeof(nimble_aruba_proxy));

    nimble_aruba_proxy_vtable[3] = (uintptr_t)nimble_aruba_request_proxy;
    nimble_aruba_proxy.interface_vtable =
        (uintptr_t)nimble_aruba_proxy_vtable;
    nimble_aruba_proxy_ready = 1;
  }
  return (uintptr_t)&nimble_aruba_proxy;
}

int nimble_message_component_guard_observed(void *component,
                                             uintptr_t reg20,
                                             uintptr_t reg21,
                                             uintptr_t reg22,
                                             uintptr_t frame,
                                             uintptr_t adapter_stack) {
  (void)reg20; (void)reg21; (void)reg22;
  (void)frame; (void)adapter_stack;
  int safe = 0;
  uintptr_t table = 0;
  uintptr_t target = 0;
  if (component &&
      memory_range_readable((uintptr_t)component, sizeof(uintptr_t))) {
    table = *(const uintptr_t *)component;
    if (table && memory_range_readable(table + 0x18, sizeof(uintptr_t))) {
      target = *(const uintptr_t *)(table + 0x18);
      MemoryInfo mi;
      u32 page_info = 0;
      if (target && R_SUCCEEDED(svcQueryMemory(&mi, &page_info, target)) &&
          (mi.perm & Perm_X) && target >= mi.addr && target < mi.addr + mi.size)
        safe = 1;
    }
  }
  return safe;
}

static int __attribute__((unused)) install_exact_hook(uintptr_t file_off,
                                     const uint32_t expected[4],
                                     uintptr_t probe, const char *label) {
  const uintptr_t site = (uintptr_t)game_mod.load_base + file_off;
  const uint32_t *actual = (const uint32_t *)site;
  for (unsigned i = 0; i < 4; ++i) {
    if (actual[i] != expected[i]) {
      (void)0;
      return 0;
    }
  }
  hook_arm64(site, probe);
  (void)0;
  return 1;
}

#if PVZ2_REFLOURISHED

typedef struct {
  uint64_t capacity_and_long_flag;
  uint64_t size;
  const uint32_t *data;
} RfCreditsWideStringLong;

static const uint32_t rf_credits_ported_by_flippy_chars[] = {
    'P','o','r','t','e','d',' ','b','y',' ','f','l','i','p','p','y', 0};
static const RfCreditsWideStringLong rf_credits_ported_by_flippy = {
    1u, 16u, rf_credits_ported_by_flippy_chars};

void rf_credits_inject_native_entry_and_finish(void *scroller) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  typedef void (*RfCreditsOneArg)(void *);
  typedef void (*RfCreditsAddLine)(void *, const RfCreditsWideStringLong *);

  const RfCreditsOneArg add_blank = (RfCreditsOneArg)(base + 0x13a70d4u);
  const RfCreditsAddLine add_line = (RfCreditsAddLine)(base + 0x13a71a8u);
  const RfCreditsOneArg add_native_endcap = (RfCreditsOneArg)(base + 0x13a733cu);
  const RfCreditsOneArg layout_native_list = (RfCreditsOneArg)(base + 0x13a7404u);

  if (scroller) {

    add_blank(scroller);
    add_line(scroller, &rf_credits_ported_by_flippy);
    (void)0;
  }

  add_native_endcap(scroller);
  layout_native_list(scroller);
}

static void install_rf_credits_list_hook(void) {

  static const uint32_t sig[4] = {
      0xf9406260u, 0x940002a8u, 0xf9406260u, 0x940002d8u};
  rf_credits_list_finalize_continue =
      (uintptr_t)game_mod.load_virtbase + 0x13a68a8u;
  (void)install_exact_hook(
      0x13a6898u, sig, (uintptr_t)rf_credits_list_finalize_probe,
      "RF native Credits list finalization");
}
#endif

void glu_services_created(void *self) {
  glu_services = self;
  (void)0;
  initialize_glu_analytics_id();
}

static void initialize_glu_analytics_id(void) {
  if (glu_analytics_initialized || !glu_services) return;

  struct { unsigned char size; char text[23]; } id = {0};
  const char *uuid = pvz2_device_uuid();
  const size_t length = strlen(uuid);
  const size_t used = length > 22 ? 22 : length;
  id.size = (unsigned char)(used << 1);
  memcpy(id.text, uuid, used);
  ((void (*)(void *, const void *))((uintptr_t)game_mod.load_virtbase +
      0x250223c))(glu_services, &id);
  glu_analytics_initialized = 1;
  (void)0;
}

volatile uint32_t wwise_init_result = UINT32_MAX;
uintptr_t wwise_init_success;
uintptr_t wwise_init_failure;
uintptr_t wwise_term_continue;
uintptr_t wwise_loadbank_continue;
volatile int wwise_probe_active;
static uintptr_t wwise_state_base;
extern void wwise_init_probe(void);
extern void wwise_term_trampoline(void);
extern void wwise_loadbank_probe(void);
extern void audio_event_probe(void);

typedef void (*fn_void)(JNIEnv, jobject);
typedef void (*fn_size)(JNIEnv, jobject, int, int);
typedef void (*fn_network_status)(JNIEnv, jobject, jint);
typedef void (*fn_bool)(JNIEnv, jobject, jboolean);
#if PVZ2_REFLOURISHED

typedef jboolean (*fn_initialize)(JNIEnv, jobject, jobject, jobject, jobject,
                                  jobject, jobject, jobject, jobject);
typedef void (*fn_app_will_finish)(JNIEnv, jobject, jstring);
#else
typedef jboolean (*fn_initialize)(JNIEnv, jobject, jobject, jobject, jobject,
                                  jobject, jobject, jobject, jobject, jobject);
typedef fn_void fn_app_will_finish;
#endif

static fn_initialize game_initialize;
static fn_app_will_finish app_will_finish;
static fn_void app_did_finish;
static fn_void app_did_become_active;
static fn_void app_will_resign_active;
static fn_void app_did_enter_background;
static fn_void app_will_become_foreground;
static fn_void create_lifecycle_observer;
static fn_void audio_gained;
static fn_void audio_lost;
static fn_network_status set_current_network_status;
static int last_network_status = INT_MIN;
static fn_void surface_created;
static fn_size surface_changed;
static fn_void draw_frame;
#if PVZ2_REFLOURISHED
static fn_void pump_message_queue;
static fn_bool notify_app_running;
static fn_bool notify_focus_change;
static fn_bool notify_surface_change;
#endif
typedef void (*fn_nimble_component_setup)(JNIEnv, jobject);
static fn_nimble_component_setup nimble_component_setup;
static fn_nimble_component_setup nimble_component_restore;
typedef void (*fn_nimble_lifecycle)(JNIEnv, jobject, jobject);
static fn_nimble_lifecycle nimble_on_application_launch;
static fn_nimble_lifecycle nimble_on_application_resume;
static int nimble_launch_edge_pending;
static int nimble_resume_edge_pending;
static int nimble_launch_edge_delivered;
static int nimble_resume_edge_delivered;
static int nimble_nexus_restore_stage_complete;

void nimble_setup_cpp_component(jobject component) {
  if (!component || !nimble_component_setup) {
    (void)0;
    return;
  }
  nimble_component_setup(fake_env, component);
}

void nimble_restore_cpp_component(jobject component) {
  if (!component || !nimble_component_restore) {
    (void)0;
    return;
  }
  nimble_component_restore(fake_env, component);
}

static void nimble_message_noop(void) {}

uintptr_t account_email_bridge_nonnull_continue;
uintptr_t account_email_bridge_null_return;

static void install_account_email_bridge(void) {
  const uintptr_t base = (uintptr_t)game_mod.load_base;
  const uintptr_t site = base + 0x23f7700;
  static const uint32_t expected[4] = {
      0xf9400288u,
      0xf9401508u,
      0x910003e1u,
      0xd10103a3u,
  };
  const uint32_t *actual = (const uint32_t *)site;
  for (unsigned i = 0; i < 4; ++i) {
    if (actual[i] != expected[i]) {
      (void)0;
      return;
    }
  }
  account_email_bridge_nonnull_continue = (uintptr_t)game_mod.load_virtbase + 0x23f7710;

  account_email_bridge_null_return = (uintptr_t)game_mod.load_virtbase + 0x23f779c;
  hook_arm64(site, (uintptr_t)account_email_bridge_probe);
  (void)0;
}

static void nimble_message_lookup(void) {
  __asm__ volatile("stp xzr, xzr, [x8]\nret");
}

static void PVZ2_STOCK_ONLY_UNUSED get_screen_size(void *self, int *width, int *height) {
  (void)self;
  *width = screen_width;
  *height = screen_height;
}

static void PVZ2_STOCK_ONLY_UNUSED patch_missing_string_map_at(void) {
  const uintptr_t base = (uintptr_t)game_mod.load_base;
  const uintptr_t from = base + 0x1060f88;
  const uintptr_t to = base + 0x1060f50;
  const intptr_t words = ((intptr_t)to - (intptr_t)from) >> 2;
  *(uint32_t *)from = 0x14000000u | ((uint32_t)words & 0x03ffffffu);

  const uintptr_t missing_a = base + 0x21cff00;
  const uintptr_t default_a = base + 0x21cff18;
  const uintptr_t missing_b = base + 0x21cff68;
  const uintptr_t default_b = base + 0x21cff80;
  *(uint32_t *)missing_a = 0x14000000u |
      ((uint32_t)(((intptr_t)default_a - (intptr_t)missing_a) >> 2) & 0x03ffffffu);
  *(uint32_t *)missing_b = 0x14000000u |
      ((uint32_t)(((intptr_t)default_b - (intptr_t)missing_b) >> 2) & 0x03ffffffu);
  (void)0;
}

static int validation_rearmed;

typedef struct {
  uintptr_t unused;
  uintptr_t online;
} ValidationRearmClosure;

static size_t libcpp_string_length(uintptr_t object) {
  if (!memory_range_readable(object, 24)) return 0;
  const unsigned char *p = (const unsigned char *)object;
  if ((p[0] & 1u) == 0) {
    const size_t length = p[0] >> 1;
    return length <= 22 ? length : 0;
  }
  const size_t length = *(const size_t *)(object + 8);
  const uintptr_t data = *(const uintptr_t *)(object + 16);
  if (!length || length > 16384 || !data || !memory_range_readable(data, 1))
    return 0;
  return length;
}

static void PVZ2_STOCK_ONLY_UNUSED maintain_online_identity_validation(void) {
  static unsigned long long last_sample_frame = ULLONG_MAX;
  if (last_sample_frame != ULLONG_MAX &&
      g_frame_count - last_sample_frame < 4)
    return;
  last_sample_frame = g_frame_count;

  if (validation_rearmed || title_loading_state != 15) return;

  const uintptr_t slot = (uintptr_t)game_mod.load_virtbase + 0x2d68fc0;
  if (!memory_range_readable(slot, sizeof(uintptr_t))) return;
  const uintptr_t outer = *(const uintptr_t *)slot;
  if (!outer || !memory_range_readable(outer, 0x138)) return;

  const uintptr_t online = *(const uintptr_t *)(outer + 0x130);
  if (!online || !memory_range_readable(online, 0x50)) return;

  const uintptr_t validate_req = *(const uintptr_t *)(online + 0x08);
  const uintptr_t assoc_req = *(const uintptr_t *)(online + 0x18);
  const uint32_t retry = *(const uint32_t *)(online + 0x2c);
  const unsigned char gate = *(const unsigned char *)(online + 0x30);
  if (retry < 3 || gate || validate_req || assoc_req) return;

  const uintptr_t nexus = nexus_service_object;
  if (!nexus || !memory_range_readable(nexus + 0x120, 24) ||
      !memory_range_readable(nexus + 0xe8, sizeof(int64_t)) ||
      !memory_range_readable(nexus + 0xb8, 24) ||
      !memory_range_readable(nexus + 0x58, sizeof(uint32_t)))
    return;
  if (*(const uint32_t *)(nexus + 0x58) != 3) return;

  const size_t token_len = libcpp_string_length(nexus + 0xb8);
  const size_t persona_len = libcpp_string_length(nexus + 0x120);
  const long long expiry = *(const int64_t *)(nexus + 0xe8);
  const long long host_epoch = (long long)time(NULL);
  if (!token_len || !persona_len || expiry <= host_epoch ||
      (official_server_epoch > 0 && expiry <= official_server_epoch))
    return;

  const uintptr_t rearm = (uintptr_t)game_mod.load_virtbase + 0x1e43430;
  if (!memory_range_readable(rearm, 4)) return;
  ValidationRearmClosure closure = {0, online};
  ((void (*)(void *))rearm)(&closure);
  validation_rearmed = 1;
}

void note_official_server_time(long long epoch, const char *date_header,
                               const char *url) {
  (void)date_header;
  (void)url;
  if (epoch >= 1500000000LL && epoch <= 4102444800LL)
    official_server_epoch = epoch;
}

static void PVZ2_STOCK_ONLY_UNUSED update_joust_server_time(void) {
  typedef void (*UpdateSeasonFn)(void);
  typedef void (*SetServerTimeFn)(void *, long long);
  static unsigned attempts;
  static unsigned long long last_attempt;
  static int complete;

  if (complete || title_loading_state != 15 || !official_server_epoch) return;
  if (last_attempt && g_frame_count - last_attempt < 120) return;
  if (attempts++ >= 12) return;
  last_attempt = g_frame_count;

  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t time_slot = base + 0x2d60370;
  const uintptr_t status_slot = base + 0x2d6d648;
  UpdateSeasonFn update_current_season = (UpdateSeasonFn)(base + 0x112c738);
  SetServerTimeFn set_server_time = (SetServerTimeFn)(base + 0x1dc1f40);

  update_current_season();

  uintptr_t time_obj = 0;
  if (memory_range_readable(time_slot, sizeof(uintptr_t)))
    time_obj = *(const uintptr_t *)time_slot;
  if (!time_obj || !memory_range_readable(time_obj + 0x48, sizeof(float))) return;

  float sync_marker = 0.0f;
  memcpy(&sync_marker, (const void *)(time_obj + 0x48), sizeof(sync_marker));
  if (sync_marker == 0.0f)
    set_server_time((void *)time_obj, official_server_epoch);

  update_current_season();

  if (memory_range_readable(status_slot, sizeof(uintptr_t))) {
    const uintptr_t status = *(const uintptr_t *)status_slot;
    if (status && memory_range_readable(status + 0x218, sizeof(uintptr_t)) &&
        *(const uintptr_t *)(status + 0x218))
      complete = 1;
  }
}

static void PVZ2_STOCK_ONLY_UNUSED install_archive_cleanup_fix(void) {

  const uintptr_t cleanup_delete = (uintptr_t)game_mod.load_base + 0x1791cd0;
  const uint32_t cleanup_delete_expected = 0x944d6e58u;
  if (*(const uint32_t *)cleanup_delete == cleanup_delete_expected) {
    *(uint32_t *)cleanup_delete = 0xd503201fu;
    (void)0;
  } else {
    (void)0;
  }
}

static void PVZ2_STOCK_ONLY_UNUSED install_joust_availability_guard(void) {
  const uintptr_t site = (uintptr_t)game_mod.load_base + 0x1da8450;
  static const uint32_t expected[4] = {
      0x940f0255u,
      0x36000234u,
      0x91010001u,
      0x910003e0u,
  };
  if (memcmp((const void *)site, expected, sizeof(expected)) != 0) {
    (void)0;
    return;
  }
  joust_force_update_lookup = (uintptr_t)game_mod.load_virtbase + 0x2168da4;
  joust_version_string_copy =
      (uintptr_t)game_mod.load_virtbase + 0x1da8460;
  joust_available_rejoin =
      (uintptr_t)game_mod.load_virtbase + 0x1da8480;
  hook_arm64(site, (uintptr_t)joust_status_guard_probe);
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED hide_google_play_menu_button(void) {
  const uintptr_t site = (uintptr_t)game_mod.load_base + 0x105e84c;
  const uint32_t expected = 0xb5000528u;
  if (*(const uint32_t *)site != expected) {
    (void)0;
    return;
  }
  const uintptr_t exit = (uintptr_t)game_mod.load_base + 0x105e8f0;
  const intptr_t words = ((intptr_t)exit - (intptr_t)site) >> 2;
  *(uint32_t *)site = 0x14000000u | ((uint32_t)words & 0x03ffffffu);
  (void)0;
}

static void install_nimble_message_registry_lookup(void) {
  static const uint32_t expected[4] = {
    0x910063e8u,
    0x910003e0u,
    0x94000490u,
    0xa941a7e8u,
  };
  const uintptr_t file_site = (uintptr_t)game_mod.load_base + 0x27481bc;
  const uint32_t *actual = (const uint32_t *)file_site;
  for (unsigned i = 0; i < 4; ++i) {
    if (actual[i] != expected[i]) {
      (void)0;
      return;
    }
  }
  nimble_message_registry_lookup_continue =
      (uintptr_t)game_mod.load_virtbase + 0x27481cc;
  hook_arm64(file_site, (uintptr_t)nimble_message_registry_lookup_probe);
  (void)0;
}

static void install_nimble_message_component_guard(void) {
  static const uint32_t expected[4] = {
    0xf9400268u,
    0xf9400d08u,
    0x9100a3e1u,
    0xd100c3a2u,
  };
  const uintptr_t file_site = (uintptr_t)game_mod.load_base + 0x23f4868;
  const uint32_t *actual = (const uint32_t *)file_site;
  for (unsigned i = 0; i < 4; ++i) {
    if (actual[i] != expected[i]) {
      (void)0;
      return;
    }
  }
  nimble_message_component_continue =
      (uintptr_t)game_mod.load_virtbase + 0x23f4878;

  nimble_message_component_null_cleanup =
      (uintptr_t)game_mod.load_virtbase + 0x23f4888;
  hook_arm64(file_site, (uintptr_t)nimble_message_component_guard_probe);
  (void)0;
}

static void install_joust_unlock_presentation_fix(void) {
  const uintptr_t hbase = (uintptr_t)game_mod.load_base;
  if (!hbase) return;

  struct JoustPresentationPatch {
    uintptr_t off;
    uint32_t expected;
    const char *label;
  };
  static const struct JoustPresentationPatch patches[] = {
      {0x1DA83F4u, 0x370000b6u, "nar_joust_unlock pending branch"},
      {0x1DA83FCu, 0x37000060u, "nar_joust_unlock_anim pending branch"},
  };

  for (unsigned i = 0; i < sizeof(patches) / sizeof(patches[0]); ++i) {
    uint32_t *word = (uint32_t *)(hbase + patches[i].off);
    if (*word != patches[i].expected) {
      (void)0;
      continue;
    }
    *word = 0xd503201fu;
    (void)0;
  }
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED configure_nimble_bridge(void) {

  nimble_component_setup = (fn_nimble_component_setup)so_find_addr_rx(
      &game_mod,
      "Java_com_ea_nimble_bridge_NimbleCppComponentRegistrar_00024NimbleCppComponent_setup");
  nimble_component_restore = (fn_nimble_component_setup)so_find_addr_rx(
      &game_mod,
      "Java_com_ea_nimble_bridge_NimbleCppComponentRegistrar_00024NimbleCppComponent_restore");
  nimble_cpp_component_native_get = so_find_addr_rx(
      &game_mod,
      "_ZN2EA6Nimble12BaseInternal25NimbleCppComponentManager12getComponentERKNSt6__ndk112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEE");
  nimble_cpp_component_native_register = so_find_addr_rx(
      &game_mod,
      "_ZN2EA6Nimble12BaseInternal25NimbleCppComponentManager17registerComponentERKNSt6__ndk112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEENS3_10shared_ptrINS1_18NimbleCppComponentEEE");
  (void)0;
  if (!nimble_component_setup || !nimble_component_restore)
    fatal_error("stock Nimble component setup/restore export missing.");
  (void)0;
  const uintptr_t base = (uintptr_t)game_mod.load_base;
  nimble_component_registry_init();
  (void)0;
  install_nimble_message_registry_lookup();
  install_nimble_message_component_guard();
  install_account_email_bridge();
  hook_arm64(base + 0x23f49d4, (uintptr_t)nimble_message_noop);
  hook_arm64(base + 0x23f4af4, (uintptr_t)nimble_message_noop);
  hook_arm64(base + 0x23f4bb8, (uintptr_t)nimble_message_lookup);
  hook_arm64(base + 0x23f4c84, (uintptr_t)nimble_message_noop);
  install_joust_unlock_presentation_fix();
}

static void PVZ2_STOCK_ONLY_UNUSED hook_glu_service_constructor(void) {

  glu_ctor_continue = (uintptr_t)game_mod.load_virtbase + 0x2500bb0;
  hook_arm64((uintptr_t)game_mod.load_base + 0x2500ba0,
             (uintptr_t)glu_ctor_probe);
}

void purchase_driver_created(void *self) {
  purchase_driver = self;
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED hook_purchase_driver_constructor(void) {

  purchase_driver_continue = (uintptr_t)game_mod.load_virtbase + 0x240a210;
  hook_arm64((uintptr_t)game_mod.load_base + 0x240a200,
             (uintptr_t)purchase_driver_probe);
}

static volatile int g_network_defer_hooks_installed;
typedef struct DeferredNetworkDescriptorCopy {
  _Alignas(8) unsigned char bytes[32];
} DeferredNetworkDescriptorCopy;

static const char *const g_deferred_network_names[] = {
  "products.rton",
  "calendar_schedule.rton",
  "market_schedule.rton",
  "playersegments.rton",
  "pinatacoreloot.rton",
  "LevelGen.rton",
  "PropertySheets.rton",
  "PlantLevels.rton",
  "PlantPowerUps.rton",
  "PlantProperties.rton",
  "Quests.rton",
  "event_schedule.rton",
  "lod_holidays.rton",
  "joust_schedule.rton",
};
#define DEFERRED_NETWORK_COUNT \
  (sizeof(g_deferred_network_names) / sizeof(g_deferred_network_names[0]))
static DeferredNetworkDescriptorCopy g_deferred_network_desc[DEFERRED_NETWORK_COUNT];
static volatile unsigned char g_deferred_network_ready[DEFERRED_NETWORK_COUNT];
uintptr_t network_table_load_continue;
uintptr_t state7_worker_defer_continue;
extern void network_table_defer_gate_probe(void);
extern void state7_worker_defer_probe(void);

static int deferred_network_slot_for_descriptor(const unsigned char *src,
                                               unsigned id) {
  if (!src) return -1;

  if (id == 42u) return 0;
  if (id == 44u) return 2;
  if (id == 54u) return 4;

  if (src[8] & 1u) return -1;
  const size_t len = (size_t)(src[8] >> 1);
  if (len > 22u) return -1;
  const char *name = (const char *)(src + 9);
  for (unsigned i = 0; i < DEFERRED_NETWORK_COUNT; ++i) {
    const size_t wanted = strlen(g_deferred_network_names[i]);
    if (wanted == len && memcmp(name, g_deferred_network_names[i], len) == 0)
      return (int)i;
  }
  return -1;
}

int pvz2_network_descriptor_defer_gate(void *descriptor) {
  if (!descriptor ||
      !__atomic_load_n(&g_network_defer_hooks_installed, __ATOMIC_ACQUIRE) ||
      title_loading_state != -1 || g_frame_count > 3)
    return 0;
  const unsigned char *src = (const unsigned char *)descriptor;
  const unsigned id = *(const uint32_t *)(src + 4);
  const int slot = deferred_network_slot_for_descriptor(src, id);
  if (slot < 0) return 0;

  if (src[8] & 1u)
    return 0;
  if (!__atomic_load_n(&g_deferred_network_ready[slot], __ATOMIC_ACQUIRE)) {
    memcpy(g_deferred_network_desc[slot].bytes, src,
           sizeof(g_deferred_network_desc[slot].bytes));
    __atomic_store_n(&g_deferred_network_ready[slot], 1, __ATOMIC_RELEASE);
  }
  return 1;
}

void pvz2_state7_load_tables_with_deferred(void *owner, void *result_tree) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (!base || !owner || !result_tree) return;

  typedef void (*load_descriptor_fn)(void *, void *, void *);
  typedef void (*load_tables_fn)(void *, void *, int, int);
  const load_descriptor_fn load_descriptor =
      (load_descriptor_fn)(base + 0x1795480);
  const load_tables_fn load_tables =
      (load_tables_fn)(base + 0x14fe718);

  if (__atomic_load_n(&g_network_defer_hooks_installed, __ATOMIC_ACQUIRE)) {
    for (unsigned i = 0; i < DEFERRED_NETWORK_COUNT; ++i) {
      if (!__atomic_exchange_n(&g_deferred_network_ready[i], 0,
                               __ATOMIC_ACQ_REL))
        continue;
      void *descriptor = g_deferred_network_desc[i].bytes;

      load_descriptor(owner, descriptor, result_tree);
    }
  }

  load_tables(owner, result_tree, 0, 1);

}

static void PVZ2_STOCK_ONLY_UNUSED install_network_table_defer_hooks(void) {
  static const uint32_t loader_expected[] = {
      0xd10203ffu,
      0xa9047bfdu,
      0xf9002bf7u,
      0xa90657f6u,
  };
  static const uint32_t state7_call_expected[] = {
      0x910003e1u,
      0x2a1f03e2u,
      0x52800023u,
      0x9405ef88u,
  };
  uint32_t *loader =
      (uint32_t *)((uintptr_t)game_mod.load_base + 0x1795480);
  uint32_t *state7_call =
      (uint32_t *)((uintptr_t)game_mod.load_base + 0x13828ec);
  if (memcmp(loader, loader_expected, sizeof(loader_expected)) != 0 ||
      memcmp(state7_call, state7_call_expected,
             sizeof(state7_call_expected)) != 0) {
    ((void)0);
    return;
  }
  network_table_load_continue =
      (uintptr_t)game_mod.load_virtbase + 0x1795490;
  state7_worker_defer_continue =
      (uintptr_t)game_mod.load_virtbase + 0x13828fc;
  hook_arm64((uintptr_t)loader, (uintptr_t)network_table_defer_gate_probe);
  hook_arm64((uintptr_t)state7_call, (uintptr_t)state7_worker_defer_probe);
  __atomic_store_n(&g_network_defer_hooks_installed, 1, __ATOMIC_RELEASE);
  ((void)0);
}

static volatile int g_state7_async_job_started;
static volatile int g_state7_async_guard_installed;
uintptr_t state7_async_guard_continue;
extern void state7_async_guard_probe(void);

static int pvz2_state7_async_start_once(const char *reason) {
  int expected = 0;
  if (!__atomic_compare_exchange_n(&g_state7_async_job_started, &expected, 1,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return 0;
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  void *lawn_app = base ? *(void **)(base + 0x2dca2d0) : NULL;
  if (!lawn_app) {
    __atomic_store_n(&g_state7_async_job_started, 0, __ATOMIC_RELEASE);
    return 0;
  }
  ((void (*)(void *))(base + 0x138297c))(lawn_app);
  ((void)0);
  return 1;
}

void pvz2_state7_async_guard_call(void) {
  (void)pvz2_state7_async_start_once("state7");
}

static void PVZ2_STOCK_ONLY_UNUSED install_state7_async_one_shot(void) {
  static const uint32_t expected[] = {
      0xd000cf08u,
      0x910b4108u,
      0xf9400100u,
      0x97fe6677u,
  };
  uint32_t *site = (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e8f94);
  if (memcmp(site, expected, sizeof(expected)) != 0) {
    ((void)0);
    return;
  }
  state7_async_guard_continue = (uintptr_t)game_mod.load_virtbase + 0x13e8fa4;
  hook_arm64((uintptr_t)site, (uintptr_t)state7_async_guard_probe);
  __atomic_store_n(&g_state7_async_guard_installed, 1, __ATOMIC_RELEASE);
}

void title_state_changed(void *screen, int state) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  const char *name = state == 13 ? "WaitingForABTestsToLoad" :
                     state == 14 ? "Finalizing" :
                     state == 15 ? "Finished" : "other";
  if (pvz2_startup_profile_active()) {
    char marker[64];
    snprintf(marker, sizeof(marker), "loading-state=%d(%s)", state, name);
    pvz2_startup_profile_mark(marker);
  }
#endif
  title_loading_state = state;

  if (state == 9)
    startup_hot_index_prebuild_async();
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (pvz2_startup_profile_active() &&
      (state == 0 || state == 1 || state == 2 || state == 3 ||
       state == 4 || state == 13 || state == 15)) {
    char summary_tag[32];
    snprintf(summary_tag, sizeof(summary_tag), "state-%d", state);
    startup_profile_subsystem_snapshot(summary_tag);
  }
#endif
  catalog_last_screen = screen;
  if (state == 13)
    pvz2_release_startup_wait_timer();
  if (state == 15) {
    pvz2_heap_startup_summary();
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    coldboot_hotpath_restore();
#endif
    obb_allow_runtime_index_build();
  }
  if (state == 6 && pvz2_take_catalog_refresh_request()) {
    catalog_loading_screen = screen;
    catalog_loading_frame = g_frame_count;
    catalog_completion_delivered = 0;
    (void)0;
  }
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (state == 15) {
    startup_top2_restore_vtable_profile();
    pvz2_startup_profile_finish();
    (void)0;
  } else if (pvz2_startup_profile_active()) {
    (void)0;
  }
#endif
}

void title_state6_exit_observed(void *screen, uint32_t result) {
  (void)screen;
  (void)result;
}


void readiness_waiter_predicate_observed(unsigned phase, void *waiter,
                                         uint32_t result) {
  (void)phase;
  (void)waiter;
  (void)result;
}


static void PVZ2_STOCK_ONLY_UNUSED pump_finish_initial_load_substates(void) {
  if (title_loading_state != 12 || !catalog_last_screen) return;

  const uintptr_t screen = (uintptr_t)catalog_last_screen;
  if (screen < 0x10000 || (screen & 7u)) return;
  const uintptr_t wrapper = *(const uintptr_t *)(screen + 0x108);
  if (wrapper < 0x10000 || (wrapper & 7u)) return;
  const uintptr_t state_object = *(const uintptr_t *)(wrapper + 0x08);
  if (state_object < 0x10000 || (state_object & 3u)) return;

  uint32_t state = *(const uint32_t *)state_object;
  if (state >= 9) return;

  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (!base) return;

  static int signature_ok = -1;
  if (signature_ok < 0) {
    static const uint32_t expected[4] = {
      0xf9400400u, 0x14000001u, 0xd10103ffu, 0xa9027bfdu
    };
    signature_ok = memcmp((const void *)(base + 0x13953d4), expected,
                          sizeof(expected)) == 0;
    if (!signature_ok)
      ((void)0);
  }
  if (!signature_ok) return;

  typedef void (*advance_fn)(void *wrapper_ptr);
  const advance_fn advance = (advance_fn)(base + 0x13953d4);
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
  const uint32_t first = state;
  unsigned steps = 0;
#endif
  for (unsigned i = 0; i < 8 && state < 9; ++i) {
    const uint32_t before = state;
    advance((void *)wrapper);
    state = *(const uint32_t *)state_object;
    if (state == before) break;
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    ++steps;
#endif
    if (state > 9) break;
  }
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
  if (steps)
    ((void)0);
#endif
}

static void complete_local_catalog_refresh(void) {

  if (!catalog_loading_screen && catalog_last_screen &&
      *(int *)((uintptr_t)catalog_last_screen + 184) == 6 &&
      pvz2_take_catalog_refresh_request()) {
    catalog_loading_screen = catalog_last_screen;
    catalog_loading_frame = g_frame_count;
    catalog_completion_delivered = 0;
    (void)0;
  }
  if (!catalog_loading_screen || g_frame_count <= catalog_loading_frame) return;
  void *screen = catalog_loading_screen;
  if (!purchase_driver || *(int *)((uintptr_t)screen + 184) != 6) {
    catalog_loading_screen = NULL;
    (void)0;
    return;
  }
  const int refresh_failed = pvz2_catalog_refresh_failed();
  if (!refresh_failed && !pvz2_catalog_refresh_ready()) return;
  if (!catalog_completion_delivered) {

    const uintptr_t listener_target =
        (uintptr_t)game_mod.load_virtbase + 0x240a574;
    ((void (*)(void *))listener_target)(purchase_driver);
    catalog_completion_delivered = 1;
    catalog_loading_frame = g_frame_count;
    return;
  }
  catalog_loading_screen = NULL;
  (void)0;
}

static uintptr_t current_input_state_object(uint32_t *state_out) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (state_out) *state_out = UINT32_MAX;
  if (!base) return 0;

  const uintptr_t slot = base + 0x2d37a60;
  if (!memory_range_readable(slot, sizeof(uintptr_t))) return 0;
  const uintptr_t p1 = *(const uintptr_t *)slot;
  if (!p1 || !memory_range_readable(p1, sizeof(uintptr_t))) return 0;
  const uintptr_t p2 = *(const uintptr_t *)p1;
  if (!p2 || !memory_range_readable(p2 + 0x808, sizeof(uintptr_t))) return 0;
  const uintptr_t obj = *(const uintptr_t *)(p2 + 0x808);
  if (obj && state_out && memory_range_readable(obj + 0xe0, sizeof(uint32_t)))
    *state_out = *(const uint32_t *)(obj + 0xe0);
  return obj;
}

static volatile uintptr_t g_nav_seedchooser_object;
static volatile int g_nav_seedchooser_visible;
static volatile int g_nav_lets_rock_seen;
static uintptr_t g_nav_board;
static unsigned g_nav_board_age;
static int g_nav_level_latched;
static int g_nav_level_entered_edge;
static int g_nav_seedchooser_probe_installed;
static int g_nav_letsrock_probe_installed;

uintptr_t controller_seedchooser_ctor_continue;
uintptr_t controller_letsrock_release_continue;
uintptr_t controller_letsrock_event_target;
uintptr_t controller_letsrock_event_string;
extern void controller_seedchooser_ctor_probe(void);
extern void controller_letsrock_release_probe(void);

static int controller_board_active(uintptr_t *board_out, uint32_t *state_out) {
  uint32_t state = UINT32_MAX;
  const uintptr_t board = current_input_state_object(&state);
  if (board_out) *board_out = board;
  if (state_out) *state_out = state;
  return board && (state == 3 || state == 4 || state == 5);
}

static int controller_seedchooser_object_alive(void) {
  const uintptr_t chooser = g_nav_seedchooser_object;
  if (!g_nav_seedchooser_visible || !chooser) return 0;
  if (!memory_range_readable(chooser, sizeof(uintptr_t))) return 0;

  const uintptr_t expected_vptr = (uintptr_t)game_mod.load_virtbase + 0x2b3e718;
  return *(const uintptr_t *)chooser == expected_vptr;
}

void controller_seedchooser_ctor_observed(void *chooser_ptr) {
  g_nav_seedchooser_object = (uintptr_t)chooser_ptr;
  g_nav_seedchooser_visible = 1;
  g_nav_lets_rock_seen = 0;
  g_nav_level_latched = 0;
  (void)0;
  ((void)0);
}

static void controller_seedchooser_commit_observed(const char *source) {
  g_nav_seedchooser_visible = 0;
  g_nav_seedchooser_object = 0;
  g_nav_lets_rock_seen = 1;
  if (!g_nav_level_latched) {
    g_nav_level_latched = 1;
    g_nav_level_entered_edge = 1;
  }
  (void)0;
  ((void)0);
}

void controller_letsrock_release_observed(void) {

  controller_seedchooser_commit_observed("lets-rock-native");
  ((void)0);
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED install_controller_context_probes(void) {
  const uintptr_t hbase = (uintptr_t)game_mod.load_base;
  const uintptr_t vbase = (uintptr_t)game_mod.load_virtbase;
  if (!hbase || !vbase) return;

  {
    const uintptr_t site = hbase + 0x13ae94c;
    static const uint32_t expected[4] = {
      0xd10243ffu,
      0xa9047bfdu,
      0xf9002bf9u,
      0xa9065ff8u
    };
    if (!memcmp((const void *)site, expected, sizeof(expected))) {
      controller_seedchooser_ctor_continue = vbase + 0x13ae95c;
      hook_arm64(site, (uintptr_t)controller_seedchooser_ctor_probe);
      g_nav_seedchooser_probe_installed = 1;
      (void)0;
    } else {
      (void)0;
    }
  }

  {
    const uintptr_t site = hbase + 0x13b53b0;
    static const uint32_t expected[4] = {
      0xb0ffa6c1u,
      0x913b5c21u,
      0xaa1f03e2u,
      0x9403a716u
    };
    if (!memcmp((const void *)site, expected, sizeof(expected))) {
      controller_letsrock_release_continue = vbase + 0x13b53c0;
      controller_letsrock_event_target = vbase + 0x149f014;
      controller_letsrock_event_string = vbase + 0x88eed7;
      hook_arm64(site, (uintptr_t)controller_letsrock_release_probe);
      g_nav_letsrock_probe_installed = 1;
      (void)0;
    } else {
      (void)0;
    }
  }
}

static int PVZ2_STOCK_ONLY_UNUSED controller_navigation_context(void) {
  uintptr_t board = 0;
  uint32_t state = UINT32_MAX;
  const int active = controller_board_active(&board, &state);

  if (g_nav_seedchooser_visible) {
    if (controller_seedchooser_object_alive())
      return PLATFORM_NAV_PLANT_SELECT;

    g_nav_seedchooser_visible = 0;
    g_nav_seedchooser_object = 0;
  }

  if (!active) {

    g_nav_board = 0;
    g_nav_board_age = 0;
    return PLATFORM_NAV_MENU;
  }

  if (board != g_nav_board) {
    g_nav_board = board;
    g_nav_board_age = 0;

  }
  if (g_nav_board_age < 1000000u) g_nav_board_age++;

  if (g_nav_lets_rock_seen || g_nav_level_latched) {
    if (!g_nav_level_latched) {
      g_nav_level_latched = 1;
      g_nav_level_entered_edge = 1;
    }
    return PLATFORM_NAV_LEVEL;
  }

  if (g_nav_board_age <= 2)
    return PLATFORM_NAV_MENU;

  g_nav_level_latched = 1;
  g_nav_level_entered_edge = 1;
  (void)0;
  return PLATFORM_NAV_LEVEL;
}

#if PVZ2_REFLOURISHED

enum {
  RF_NAV_SEEDCHOOSER_CTOR_OFF = 0x971f5cu,
  RF_NAV_SEEDCHOOSER_CTOR_CONTINUE_OFF = 0x971f6cu,
  RF_NAV_SEEDCHOOSER_VPTR_OFF = 0x23b7db0u,
  RF_NAV_BOARD_CTOR_OFF = 0xa99d24u,
  RF_NAV_BOARD_CTOR_CONTINUE_OFF = 0xa99d34u,
  RF_NAV_BOARD_VPTR_OFF = 0x23caef0u,
};

static uintptr_t g_rf_nav_seedchooser_object;
static uintptr_t g_rf_nav_board_object;
static int g_rf_nav_seedchooser_probe_installed;
static int g_rf_nav_board_probe_installed;

uintptr_t rf_controller_seedchooser_ctor_continue;
uintptr_t rf_controller_board_ctor_continue;
extern void rf_controller_seedchooser_ctor_probe(void);
extern void rf_controller_board_ctor_probe(void);

void rf_controller_seedchooser_ctor_observed(void *chooser) {
  __atomic_store_n(&g_rf_nav_seedchooser_object, (uintptr_t)chooser,
                   __ATOMIC_RELEASE);
  (void)0;
}

void rf_controller_board_ctor_observed(void *board) {
  __atomic_store_n(&g_rf_nav_board_object, (uintptr_t)board,
                   __ATOMIC_RELEASE);
  (void)0;
}

static int rf_controller_object_has_vptr(uintptr_t object,
                                         uintptr_t expected_vptr_off) {
  if (!object || !memory_range_readable(object, sizeof(uintptr_t))) return 0;
  const uintptr_t expected =
      (uintptr_t)game_mod.load_virtbase + expected_vptr_off;
  return *(const uintptr_t *)object == expected;
}

static int rf_controller_navigation_context(void) {
  uintptr_t chooser = __atomic_load_n(&g_rf_nav_seedchooser_object,
                                      __ATOMIC_ACQUIRE);
  if (chooser) {

    if (rf_controller_object_has_vptr(chooser, RF_NAV_SEEDCHOOSER_VPTR_OFF))
      return PLATFORM_NAV_PLANT_SELECT;
    (void)__atomic_compare_exchange_n(&g_rf_nav_seedchooser_object, &chooser, 0,
                                      0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }

  uintptr_t board = __atomic_load_n(&g_rf_nav_board_object, __ATOMIC_ACQUIRE);
  if (board) {
    if (rf_controller_object_has_vptr(board, RF_NAV_BOARD_VPTR_OFF))
      return PLATFORM_NAV_LEVEL;
    (void)__atomic_compare_exchange_n(&g_rf_nav_board_object, &board, 0,
                                      0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }

  return PLATFORM_NAV_MENU;
}

static void install_rf_controller_context_probes(void) {
  static const uint32_t seed_sig[4] = {
      0xa9bc5ff8u,
      0xa90157f6u,
      0xa9024ff4u,
      0xa9037bfdu
  };
  static const uint32_t board_sig[4] = {
      0xd10703ffu,
      0xa9166ffcu,
      0xa91767fau,
      0xa9185ff8u
  };

  rf_controller_seedchooser_ctor_continue =
      (uintptr_t)game_mod.load_virtbase + RF_NAV_SEEDCHOOSER_CTOR_CONTINUE_OFF;
  rf_controller_board_ctor_continue =
      (uintptr_t)game_mod.load_virtbase + RF_NAV_BOARD_CTOR_CONTINUE_OFF;

  g_rf_nav_seedchooser_probe_installed = install_exact_hook(
      RF_NAV_SEEDCHOOSER_CTOR_OFF, seed_sig,
      (uintptr_t)rf_controller_seedchooser_ctor_probe,
      "RF SeedChooser controller lifecycle");
  g_rf_nav_board_probe_installed = install_exact_hook(
      RF_NAV_BOARD_CTOR_OFF, board_sig,
      (uintptr_t)rf_controller_board_ctor_probe,
      "RF Board controller lifecycle");

  (void)0;
}
#endif

static int PVZ2_STOCK_ONLY_UNUSED controller_take_level_entered_edge(void) {
  const int edge = g_nav_level_entered_edge;
  g_nav_level_entered_edge = 0;
  return edge;
}

static void PVZ2_STOCK_ONLY_UNUSED skip_state2_timing_wait(void) {

  static const uint32_t expected[] = {
      0x1e213841u,
      0x1e242862u,
      0x1e222020u,
      0x5400014du,
  };
  uint32_t *site = (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e8628);
  if (memcmp(site, expected, sizeof(expected)) != 0) {
    (void)0;
    return;
  }
  site[3] = 0xd503201fu;
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED skip_unavailable_abtest_wait(void) {

  static const uint32_t expected[] = {
      0x1e213800u,
      0x1e249001u,
      0x1e212000u,
      0x540000ecu,
  };
  uint32_t *site = (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e8108);
  if (memcmp(site, expected, sizeof(expected)) != 0) {
    (void)0;
    return;
  }
  site[3] = 0x14000007u;
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED skip_state14_progress_wait(void) {

  static const uint32_t expected[] = {
      0x71000abfu,
      0x1e285800u,
      0xbd00c260u,
      0x5400012bu,
      0x1e2e1001u,
      0x1e212000u,
      0x540000cbu,
  };
  uint32_t *site = (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e9948);
  if (memcmp(site, expected, sizeof(expected)) != 0) {
    (void)0;
    return;
  }
  site[3] = 0xd503201fu;
  site[6] = 0xd503201fu;
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED install_title_state_hooks(void) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;

  title_state_continue = base + 0x13e61ec;
  hook_arm64((uintptr_t)game_mod.load_base + 0x13e61dc,
             (uintptr_t)title_state_probe);

  title_state6_exit_continue = (uintptr_t)game_mod.load_virtbase + 0x13e8e28;
  title_state_setter = (uintptr_t)game_mod.load_virtbase + 0x13e6138;
  hook_arm64((uintptr_t)game_mod.load_base + 0x13e8e18,
             (uintptr_t)title_state6_exit_probe);

}

#define STARTUP_SPLASH_MIN_PRESENT_FRAMES 45u
static volatile uintptr_t g_splash_screen;
static volatile int g_splash_index = -1;
static volatile unsigned g_splash_presented[2];
static volatile int g_splash_release_started;
static volatile int g_splash_drawn_this_frame;
static volatile int g_splash_drawn_index = -1;

static void splash_reset_for(uintptr_t screen, int index) {
  g_splash_screen = screen;
  g_splash_index = index;
  if (index >= 0 && index < 2) g_splash_presented[index] = 0;
  g_splash_release_started = 0;
  g_splash_drawn_this_frame = 0;
  g_splash_drawn_index = -1;
  ((void)0);
  if (index == 1 &&
      __atomic_load_n(&g_state7_async_guard_installed, __ATOMIC_ACQUIRE))
    (void)pvz2_state7_async_start_once("second-logo");
}

int splash_logo_gate_should_hold(void *screen_ptr, void *clock_ptr,
                                 const void *entry_ptr, int index_from_game) {
  const uintptr_t screen = (uintptr_t)screen_ptr;
  const uintptr_t clock = (uintptr_t)clock_ptr;
  const uintptr_t entry = (uintptr_t)entry_ptr;
  const int index = index_from_game;
  if (!screen || !clock || !entry || index < 0 || index > 1) return 0;

  if (g_splash_screen != screen || g_splash_index != index)
    splash_reset_for(screen, index);

  const unsigned shown = g_splash_presented[index];
  if (shown >= STARTUP_SPLASH_MIN_PRESENT_FRAMES) {
    if (!g_splash_release_started) {
      g_splash_release_started = 1;
      ((void)0);
    }
    return 0;
  }

  float fade_in = *(const float *)(entry + 0x18);
  float hold = *(const float *)(entry + 0x1c);
  if (!(fade_in >= 0.0f && fade_in <= 5.0f)) fade_in = 0.25f;
  if (!(hold >= 0.0f && hold <= 5.0f)) hold = 0.50f;
  const float now = *(const float *)(clock + 0x24);
  const float visible_elapsed = fade_in + (hold > 0.02f ? hold * 0.5f : 0.01f);
  *(float *)(screen + 0xbc) = now - visible_elapsed;
  return 1;
}

void splash_logo_draw_observed(void *screen_ptr) {
  const uintptr_t screen = (uintptr_t)screen_ptr;
  if (!screen) return;
  const int index = *(const int *)(screen + 0xc4);
  if (index < 0 || index > 1) return;
  if (g_splash_screen != screen || g_splash_index != index)
    splash_reset_for(screen, index);
  g_splash_drawn_index = index;
  g_splash_drawn_this_frame = 1;
}

static void PVZ2_STOCK_ONLY_UNUSED splash_logo_after_present(void) {
  if (!g_splash_drawn_this_frame) return;
  const int index = g_splash_drawn_index;
  g_splash_drawn_this_frame = 0;
  g_splash_drawn_index = -1;
  if (index < 0 || index > 1 || index != g_splash_index) return;
  unsigned shown = g_splash_presented[index];
  if (shown >= STARTUP_SPLASH_MIN_PRESENT_FRAMES) return;
  shown++;
  g_splash_presented[index] = shown;
  if (shown == 1u) {
    ((void)0);
    if (index == 0 &&
        __atomic_load_n(&g_state7_async_guard_installed, __ATOMIC_ACQUIRE))
      (void)pvz2_state7_async_start_once("first-logo-presented");
  } else if (shown == STARTUP_SPLASH_MIN_PRESENT_FRAMES) {
    ((void)0);
  }

  if (index == 1 &&
      __atomic_load_n(&g_state7_async_guard_installed, __ATOMIC_ACQUIRE))
    (void)pvz2_state7_async_start_once("second-logo-after-meta");
}

static void PVZ2_STOCK_ONLY_UNUSED install_startup_splash_timing_fix(void) {

  static const uint32_t gate_expected[4] = {
      0x1e222821u,
      0x1e212060u,
      0x540003adu,
      0x7100051fu,
  };
  uint32_t *gate_site =
      (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e8408);
  if (memcmp(gate_site, gate_expected, sizeof(gate_expected)) != 0) {
    (void)0;
    ((void)0);
    return;
  }

  static const uint32_t draw_expected[4] = {
      0xd102c3ffu,
      0x6d0423e9u,
      0xa9057bfdu,
      0xa9066ffcu,
  };
  uint32_t *draw_site =
      (uint32_t *)((uintptr_t)game_mod.load_base + 0x13e68b0);
  if (memcmp(draw_site, draw_expected, sizeof(draw_expected)) != 0) {
    (void)0;
    ((void)0);
    return;
  }

  splash_logo_gate_continue = (uintptr_t)game_mod.load_virtbase + 0x13e8418;
  splash_logo_gate_return = (uintptr_t)game_mod.load_virtbase + 0x13e8484;
  splash_logo_draw_continue = (uintptr_t)game_mod.load_virtbase + 0x13e68c0;
  hook_arm64((uintptr_t)gate_site, (uintptr_t)splash_logo_gate_probe);
  hook_arm64((uintptr_t)draw_site, (uintptr_t)splash_logo_draw_probe);
  ((void)0);
}

static void wwise_term_probe(void) {
  wwise_term_trampoline();
}

void audio_event_observe(const char *name) {
  (void)name;
}

void wwise_loadbank_observe(const char *name, uint32_t *id_out) {
  (void)name;
  (void)id_out;
}

static void PVZ2_STOCK_ONLY_UNUSED install_wwise_hooks(void) {

  wwise_init_success = (uintptr_t)game_mod.load_virtbase + 0x23f2d24;
  wwise_init_failure = (uintptr_t)game_mod.load_virtbase + 0x23f2d60;
  hook_arm64((uintptr_t)game_mod.load_base + 0x23f2d14,
             (uintptr_t)wwise_init_probe);

  wwise_state_base = (uintptr_t)game_mod.load_virtbase + 0x2e53000;
  wwise_term_continue = (uintptr_t)game_mod.load_virtbase + 0x25daff4;
  hook_arm64((uintptr_t)game_mod.load_base + 0x25dafe4,
             (uintptr_t)wwise_term_probe);

}

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE

typedef void (*coldboot_unary_fn)(void *self);
typedef void (*coldboot_three_arg_fn)(void *self, void *arg1, void *arg2);
static uintptr_t *coldboot_owner_setup_slot;
static uintptr_t *coldboot_owner_finalize_slot;
static uintptr_t *coldboot_owner_update_slot;
static coldboot_three_arg_fn coldboot_owner_setup_original;
static coldboot_unary_fn coldboot_owner_finalize_original;
static coldboot_unary_fn coldboot_owner_update_original;
static int coldboot_hotpath_installed;

static unsigned long long coldboot_ticks_ms(u64 begin, u64 end) {
  const u64 hz = armGetSystemTickFreq();
  return hz ? (unsigned long long)((end - begin) * 1000ULL / hz) : 0ULL;
}

static void coldboot_owner_setup_probe(void *self, void *arg1, void *arg2) {
  const u64 begin = armGetSystemTick();
  coldboot_owner_setup_original(self, arg1, arg2);
  const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
  ((void)0);
}

static void coldboot_owner_finalize_probe(void *self) {
  const u64 begin = armGetSystemTick();
  coldboot_owner_finalize_original(self);
  const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
  if (ms >= 5)
    ((void)0);
}

static void coldboot_owner_update_probe(void *self) {
  const unsigned long long frame = (unsigned long long)g_frame_count;
  const u64 begin = armGetSystemTick();
  coldboot_owner_update_original(self);
  const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
  if (frame <= 8 || ms >= 20)
    ((void)0);
}

static void coldboot_hotpath_restore(void) {
  if (!coldboot_hotpath_installed) return;
  if (coldboot_owner_setup_slot && coldboot_owner_setup_original)
    *coldboot_owner_setup_slot = (uintptr_t)coldboot_owner_setup_original;
  if (coldboot_owner_finalize_slot && coldboot_owner_finalize_original)
    *coldboot_owner_finalize_slot = (uintptr_t)coldboot_owner_finalize_original;
  if (coldboot_owner_update_slot && coldboot_owner_update_original)
    *coldboot_owner_update_slot = (uintptr_t)coldboot_owner_update_original;
  coldboot_hotpath_installed = 0;
}

static void coldboot_hotpath_install(void) {
  if (coldboot_hotpath_installed) return;
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (!base || !memory_range_readable(base + 0x2e2af10, sizeof(uintptr_t))) return;
  const uintptr_t root = *(const uintptr_t *)(base + 0x2e2af10);
  if (!root || !memory_range_readable(root + 0x88, sizeof(uintptr_t))) {
    ((void)0);
    return;
  }
  const uintptr_t owner = *(const uintptr_t *)(root + 0x88);
  if (!owner || !memory_range_readable(owner, sizeof(uintptr_t))) {
    ((void)0);
    return;
  }
  const uintptr_t vt = *(const uintptr_t *)owner;
  if (!vt || !memory_range_readable(vt + 0x198, sizeof(uintptr_t)) ||
      !memory_range_readable(vt + 0x190, sizeof(uintptr_t)) ||
      !memory_range_readable(vt + 0x68, sizeof(uintptr_t))) {
    ((void)0);
    return;
  }
  coldboot_owner_setup_slot = (uintptr_t *)(vt + 0x198);
  coldboot_owner_finalize_slot = (uintptr_t *)(vt + 0x190);
  coldboot_owner_update_slot = (uintptr_t *)(vt + 0x68);
  const uintptr_t setup = *coldboot_owner_setup_slot;
  const uintptr_t finalize = *coldboot_owner_finalize_slot;
  const uintptr_t update = *coldboot_owner_update_slot;
  if (setup != base + 0x1395620 || finalize != base + 0x138f45c ||
      update != base + 0x138f46c) {
    ((void)0);
    return;
  }
  coldboot_owner_setup_original = (coldboot_three_arg_fn)setup;
  coldboot_owner_finalize_original = (coldboot_unary_fn)finalize;
  coldboot_owner_update_original = (coldboot_unary_fn)update;
  *coldboot_owner_setup_slot = (uintptr_t)coldboot_owner_setup_probe;
  *coldboot_owner_finalize_slot = (uintptr_t)coldboot_owner_finalize_probe;
  *coldboot_owner_update_slot = (uintptr_t)coldboot_owner_update_probe;
  coldboot_hotpath_installed = 1;
  ((void)0);
}
#endif

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE && PVZ2_ENABLE_STARTUP_NATIVE_SCOPE_TRACE

typedef uintptr_t (*startup_scope_fn)(void *dispatcher, const void *label);
static uintptr_t *startup_scope_begin_slot;
static uintptr_t *startup_scope_end_slot;
static startup_scope_fn startup_scope_begin_original;
static startup_scope_fn startup_scope_end_original;
static int startup_scope_installed;
static int startup_scope_surface_phase;

typedef struct StartupScopeRecord {
  u64 tick;
  unsigned long long frame;
  char name[96];
} StartupScopeRecord;

static StartupScopeRecord startup_scope_stack[64];
static unsigned startup_scope_depth;
static unsigned startup_scope_overflow;

static unsigned long long startup_scope_ticks_ms(u64 ticks) {
  const u64 hz = armGetSystemTickFreq();
  return hz ? (unsigned long long)(ticks * 1000ULL / hz) : 0ULL;
}

static void startup_scope_copy_libcpp_string(char out[96], const void *object) {
  out[0] = '\0';
  if (!object || !memory_range_readable((uintptr_t)object, 24)) return;
  const unsigned char first = *(const unsigned char *)object;
  const char *text = NULL;
  size_t length = 0;
  if (first & 1u) {
    length = *(const size_t *)((const unsigned char *)object + 8);
    text = *(const char *const *)((const unsigned char *)object + 16);
  } else {
    length = first >> 1;
    text = (const char *)object + 1;
  }
  if (!text || !length || length > 4096 ||
      !memory_range_readable((uintptr_t)text, length)) return;
  if (length >= 96) length = 95;
  memcpy(out, text, length);
  out[length] = '\0';
}

static uintptr_t startup_scope_begin_probe(void *dispatcher, const void *label) {
  const int collect = startup_scope_installed && 0 &&
      0 && g_frame_count <= 3;
  if (collect) {
    if (startup_scope_depth <
        sizeof(startup_scope_stack) / sizeof(startup_scope_stack[0])) {
      StartupScopeRecord *record = &startup_scope_stack[startup_scope_depth++];
      record->tick = armGetSystemTick();
      record->frame = (unsigned long long)g_frame_count;
      startup_scope_copy_libcpp_string(record->name, label);
    } else {
      startup_scope_overflow++;
    }
  }

  return startup_scope_begin_original(dispatcher, label);
}

static uintptr_t startup_scope_end_probe(void *dispatcher, const void *label) {
  const u64 end = armGetSystemTick();
  const uintptr_t result = startup_scope_end_original(dispatcher, label);
  if (!startup_scope_installed || !0 ||
      !0) return result;
  if (startup_scope_overflow) {
    startup_scope_overflow--;
    return result;
  }
  if (!startup_scope_depth) return result;
  StartupScopeRecord record = startup_scope_stack[--startup_scope_depth];
  const unsigned long long ms = startup_scope_ticks_ms(end - record.tick);
  if (ms >= 8)
    ((void)0);
  return result;
}

static void startup_scope_trace_install(void) {
  if (startup_scope_installed) return;
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (!base) return;
  startup_scope_begin_slot = (uintptr_t *)(base + 0x2cbad98);
  startup_scope_end_slot = (uintptr_t *)(base + 0x2cbada0);
  const uintptr_t begin = *startup_scope_begin_slot;
  const uintptr_t end = *startup_scope_end_slot;
  if (begin != base + 0x24037d8 || end != base + 0x24037e0) {
    ((void)0);
    startup_scope_begin_slot = NULL;
    startup_scope_end_slot = NULL;
    return;
  }
  startup_scope_begin_original = (startup_scope_fn)begin;
  startup_scope_end_original = (startup_scope_fn)end;
  startup_scope_depth = 0;
  startup_scope_overflow = 0;
  startup_scope_installed = 1;
  *startup_scope_begin_slot = (uintptr_t)startup_scope_begin_probe;
  *startup_scope_end_slot = (uintptr_t)startup_scope_end_probe;
  ((void)0);
}

static void startup_scope_trace_restore(void) {
  if (!startup_scope_installed) return;
  if (startup_scope_begin_slot && startup_scope_begin_original)
    *startup_scope_begin_slot = (uintptr_t)startup_scope_begin_original;
  if (startup_scope_end_slot && startup_scope_end_original)
    *startup_scope_end_slot = (uintptr_t)startup_scope_end_original;
  startup_scope_depth = 0;
  startup_scope_overflow = 0;
  startup_scope_installed = 0;
  ((void)0);
}
#endif

#if PVZ2_ENABLE_STARTUP_PROFILER
static unsigned long long startup_profile_duration_ms(u64 begin, u64 end) {
  const u64 hz = armGetSystemTickFreq();
  return hz ? (unsigned long long)((end - begin) * 1000u / hz) : 0;
}

static void startup_profile_slow_step(const char *name, u64 begin) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!pvz2_startup_profile_active()) return;
  const unsigned long long ms = startup_profile_duration_ms(begin, armGetSystemTick());
  if (ms >= 100)
    (void)0;
#else
  (void)name; (void)begin;
#endif
}

typedef void (*startup_top2_unary_fn)(void *self);
typedef void (*startup_top2_three_arg_fn)(void *self, void *arg1, void *arg2);

static uintptr_t *startup_top2_root_surface_slot;
static uintptr_t *startup_top2_owner_setup_slot;
static uintptr_t *startup_top2_owner_finalize_slot;
static uintptr_t *startup_top2_owner_update_slot;
static startup_top2_unary_fn startup_top2_root_surface_original;
static startup_top2_three_arg_fn startup_top2_owner_setup_original;
static startup_top2_unary_fn startup_top2_owner_finalize_original;
static startup_top2_unary_fn startup_top2_owner_update_original;

typedef void (*startup_top2_scope_fn)(void *self, const void *label);
static uintptr_t *startup_top2_scope_begin_slot;
static uintptr_t *startup_top2_scope_end_slot;
static startup_top2_scope_fn startup_top2_scope_begin_original;
static startup_top2_scope_fn startup_top2_scope_end_original;
static uintptr_t *startup_top2_queue_pump_slot;
static startup_top2_unary_fn startup_top2_queue_pump_original;
static u64 startup_top2_main_tid;

typedef struct {
  u64 tick;
  unsigned long long frame;
  char name[80];
} startup_top2_scope_record;
static startup_top2_scope_record startup_top2_scope_stack[32];
static unsigned startup_top2_scope_depth;
static int startup_top2_vtable_installed;

static int startup_top2_is_main_thread(void) {
  u64 tid = 0;
  return startup_top2_main_tid &&
         R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE)) &&
         tid == startup_top2_main_tid;
}

static void startup_top2_copy_cxx_string(char out[80], const void *object) {
  out[0] = '\0';
  if (!object || !memory_range_readable((uintptr_t)object, 24)) return;
  const unsigned char first = *(const unsigned char *)object;
  const char *text = NULL;
  size_t length = 0;
  if (first & 1u) {
    length = *(const size_t *)((const unsigned char *)object + 8);
    text = *(const char *const *)((const unsigned char *)object + 16);
  } else {
    length = first >> 1;
    text = (const char *)object + 1;
  }
  if (!text || length == 0 || length > 4096 ||
      !memory_range_readable((uintptr_t)text, length)) return;
  if (length >= 80) length = 79;
  memcpy(out, text, length);
  out[length] = '\0';
}

static void startup_top2_scope_begin_probe(void *self, const void *label) {
  const int collect = pvz2_startup_profile_active() && g_frame_count <= 3 &&
                      startup_top2_is_main_thread();
  if (collect && startup_top2_scope_depth <
                     sizeof(startup_top2_scope_stack) / sizeof(startup_top2_scope_stack[0])) {
    startup_top2_scope_record *record =
        &startup_top2_scope_stack[startup_top2_scope_depth++];
    record->tick = armGetSystemTick();
    record->frame = (unsigned long long)g_frame_count;
    startup_top2_copy_cxx_string(record->name, label);
  }
  startup_top2_scope_begin_original(self, label);
}

static void startup_top2_scope_end_probe(void *self, const void *label) {
  const u64 end = armGetSystemTick();
  startup_top2_scope_end_original(self, label);
  if (!startup_top2_scope_depth || !startup_top2_is_main_thread()) return;
  startup_top2_scope_record record =
      startup_top2_scope_stack[--startup_top2_scope_depth];
  const unsigned long long ms = startup_profile_duration_ms(record.tick, end);
  if (ms >= 25)
    (void)0;
}

static void startup_top2_queue_pump_probe(void *self) {
  const u64 begin = armGetSystemTick();
  startup_top2_queue_pump_original(self);
  if (pvz2_startup_profile_active() && startup_top2_is_main_thread()) {
    const unsigned long long ms =
        startup_profile_duration_ms(begin, armGetSystemTick());
    if (g_frame_count <= 3 || ms >= 25)
      (void)0;
  }
}

static unsigned long startup_top2_native_off(uintptr_t pc) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  return base && pc >= base && pc < base + game_mod.load_size
      ? (unsigned long)(pc - base) : 0ul;
}

static void startup_top2_root_surface_probe(void *self) {
  const u64 begin = armGetSystemTick();
  startup_top2_root_surface_original(self);
  if (pvz2_startup_profile_active())
    (void)0;
}

static void startup_top2_owner_setup_probe(void *self, void *arg1, void *arg2) {
  const u64 begin = armGetSystemTick();
  startup_top2_owner_setup_original(self, arg1, arg2);
  if (pvz2_startup_profile_active())
    (void)0;
}

static void startup_top2_owner_finalize_probe(void *self) {
  const u64 begin = armGetSystemTick();
  startup_top2_owner_finalize_original(self);
  if (pvz2_startup_profile_active())
    (void)0;
}

static void startup_top2_owner_update_probe(void *self) {
  const u64 begin = armGetSystemTick();
  startup_top2_owner_update_original(self);
  if (pvz2_startup_profile_active()) {
    const unsigned long long ms = startup_profile_duration_ms(begin, armGetSystemTick());
    if (g_frame_count <= 6 || ms >= 100)
      (void)0;
  }
}

static void startup_top2_restore_vtable_profile(void) {
  if (!startup_top2_vtable_installed) return;
  if (startup_top2_root_surface_slot)
    *startup_top2_root_surface_slot = (uintptr_t)startup_top2_root_surface_original;
  if (startup_top2_owner_setup_slot)
    *startup_top2_owner_setup_slot = (uintptr_t)startup_top2_owner_setup_original;
  if (startup_top2_owner_finalize_slot)
    *startup_top2_owner_finalize_slot = (uintptr_t)startup_top2_owner_finalize_original;
  if (startup_top2_owner_update_slot)
    *startup_top2_owner_update_slot = (uintptr_t)startup_top2_owner_update_original;
  if (startup_top2_scope_begin_slot && startup_top2_scope_begin_original)
    *startup_top2_scope_begin_slot = (uintptr_t)startup_top2_scope_begin_original;
  if (startup_top2_scope_end_slot && startup_top2_scope_end_original)
    *startup_top2_scope_end_slot = (uintptr_t)startup_top2_scope_end_original;
  if (startup_top2_queue_pump_slot && startup_top2_queue_pump_original)
    *startup_top2_queue_pump_slot = (uintptr_t)startup_top2_queue_pump_original;
  startup_top2_scope_depth = 0;
  startup_top2_vtable_installed = 0;
}

static void startup_top2_install_vtable_profile(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (startup_top2_vtable_installed) return;
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (!base) return;
  const uintptr_t root = *(const uintptr_t *)(base + 0x2e2af10);
  if (!root || !memory_range_readable(root, 0x90)) {
    (void)0;
    return;
  }
  const uintptr_t owner = *(const uintptr_t *)(root + 0x88);
  if (!owner || !memory_range_readable(owner, sizeof(uintptr_t))) {
    (void)0;
    return;
  }
  const uintptr_t root_vtable = *(const uintptr_t *)root;
  const uintptr_t owner_vtable = *(const uintptr_t *)owner;
  if (!root_vtable || !owner_vtable ||
      !memory_range_readable(root_vtable + 0x268, sizeof(uintptr_t)) ||
      !memory_range_readable(owner_vtable + 0x198, sizeof(uintptr_t)) ||
      !memory_range_readable(owner_vtable + 0x190, sizeof(uintptr_t)) ||
      !memory_range_readable(owner_vtable + 0x68, sizeof(uintptr_t))) {
    (void)0;
    return;
  }

  startup_top2_root_surface_slot = (uintptr_t *)(root_vtable + 0x268);
  startup_top2_owner_setup_slot = (uintptr_t *)(owner_vtable + 0x198);
  startup_top2_owner_finalize_slot = (uintptr_t *)(owner_vtable + 0x190);
  startup_top2_owner_update_slot = (uintptr_t *)(owner_vtable + 0x68);
  startup_top2_root_surface_original = (startup_top2_unary_fn)*startup_top2_root_surface_slot;
  startup_top2_owner_setup_original = (startup_top2_three_arg_fn)*startup_top2_owner_setup_slot;
  startup_top2_owner_finalize_original = (startup_top2_unary_fn)*startup_top2_owner_finalize_slot;
  startup_top2_owner_update_original = (startup_top2_unary_fn)*startup_top2_owner_update_slot;

  if (!startup_top2_root_surface_original || !startup_top2_owner_setup_original ||
      !startup_top2_owner_finalize_original || !startup_top2_owner_update_original) {
    (void)0;
    return;
  }

  const uintptr_t module_end = base + game_mod.load_size;
  const uintptr_t targets[] = {
      (uintptr_t)startup_top2_root_surface_original,
      (uintptr_t)startup_top2_owner_setup_original,
      (uintptr_t)startup_top2_owner_finalize_original,
      (uintptr_t)startup_top2_owner_update_original,
  };
  for (unsigned i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
    if (targets[i] < base || targets[i] >= module_end) {
      (void)0;
      return;
    }
  }

  *startup_top2_root_surface_slot = (uintptr_t)startup_top2_root_surface_probe;
  *startup_top2_owner_setup_slot = (uintptr_t)startup_top2_owner_setup_probe;
  *startup_top2_owner_finalize_slot = (uintptr_t)startup_top2_owner_finalize_probe;
  *startup_top2_owner_update_slot = (uintptr_t)startup_top2_owner_update_probe;

  startup_top2_scope_begin_slot = (uintptr_t *)(base + 0x2cbad98);
  startup_top2_scope_end_slot = (uintptr_t *)(base + 0x2cbada0);
  startup_top2_queue_pump_slot = (uintptr_t *)(base + 0x2cba438);
  if (*startup_top2_scope_begin_slot == base + 0x24037d8 &&
      *startup_top2_scope_end_slot == base + 0x24037e0) {
    startup_top2_scope_begin_original =
        (startup_top2_scope_fn)*startup_top2_scope_begin_slot;
    startup_top2_scope_end_original =
        (startup_top2_scope_fn)*startup_top2_scope_end_slot;
    *startup_top2_scope_begin_slot = (uintptr_t)startup_top2_scope_begin_probe;
    *startup_top2_scope_end_slot = (uintptr_t)startup_top2_scope_end_probe;
    startup_top2_scope_depth = 0;
    (void)svcGetThreadId(&startup_top2_main_tid, CUR_THREAD_HANDLE);
    (void)0;
  } else {
    (void)0;
    startup_top2_scope_begin_slot = NULL;
    startup_top2_scope_end_slot = NULL;
  }
  if (*startup_top2_queue_pump_slot == base + 0x23fd634) {
    startup_top2_queue_pump_original =
        (startup_top2_unary_fn)*startup_top2_queue_pump_slot;
    *startup_top2_queue_pump_slot = (uintptr_t)startup_top2_queue_pump_probe;
    (void)0;
  } else {
    (void)0;
    startup_top2_queue_pump_slot = NULL;
  }

  startup_top2_vtable_installed = 1;
  (void)0;
#endif
}

static void startup_profile_subsystem_snapshot(const char *tag) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!pvz2_startup_profile_active()) return;
  android_imports_startup_profile_snapshot(tag);
  opensles_startup_profile_snapshot(tag);
  libc_startup_profile_snapshot(tag);
  obb_startup_profile_snapshot(tag);
#else
  (void)tag;
#endif
}

#endif

static void stage(const char *text) {
  (void)text;
}

static void PVZ2_STOCK_ONLY_UNUSED initialize_wwise(void *lawn_app, jobject activity) {
  const uintptr_t app = (uintptr_t)lawn_app;
  void *driver = *(void **)(app + 0x18);
  if (!driver) fatal_error("PVZ2 did not create its Wwise audio driver.");
  if (*(uint8_t *)((uintptr_t)driver + 0x28)) {
    (void)0;
    return;
  }

  JavaVM vm = fake_vm;
  jobject native_activity = activity;
  *(JavaVM *)(app + 0x840) = vm;
  *(jobject *)(app + 0x848) = native_activity;

  uintptr_t *scheduler = (uintptr_t *)((uintptr_t)game_mod.load_virtbase +
                                       0x2e535d0 + 0x78);
  (void)0;
  *scheduler = 0;

  (void)0;
  wwise_init_result = UINT32_MAX;
  wwise_probe_active = 1;
  const jboolean initialized =
      ((jboolean (*)(void *, JavaVM, jobject))
       ((uintptr_t)game_mod.load_virtbase + 0x226a6e4))
      (lawn_app, vm, native_activity);
  wwise_probe_active = 0;

  if (wwise_init_result == UINT32_MAX)
    (void)0;
  else
    (void)0;
  if (!initialized)
    fatal_error("Wwise initialization failed (AKRESULT %u).",
                wwise_init_result);
}

static void *required_native(const char *name) {
  void *fn = jni_registered(name);
  if (!fn) fatal_error("PVZ2 did not register %s.", name);
  return fn;
}

#if PVZ2_REFLOURISHED

static int reflourished_activate_android_app_driver(const char *where,
                                                     int required) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t app_global = base + (uintptr_t)0x2599998;
  const uintptr_t surface_driver_global = base + (uintptr_t)0x25a4e50;
  const uintptr_t expected_vtable = base + (uintptr_t)0x24e2070;
  const uintptr_t expected_activate = base + (uintptr_t)0x1670890;
  const uintptr_t expected_setter = base + (uintptr_t)0x1665c90;

  if (!memory_range_readable(app_global, sizeof(uintptr_t)) ||
      !memory_range_readable(surface_driver_global, sizeof(uintptr_t))) {
    if (required)
      fatal_error("Reflourished AndroidAppDriver globals are not readable (%s).",
                  where ? where : "unknown stage");
    (void)0;
    (void)0;
    return 0;
  }

  const uintptr_t app = *(const uintptr_t *)app_global;
  if (!app || !memory_range_readable(app + 0x10, sizeof(uintptr_t))) {
    if (required)
      fatal_error("Reflourished did not create its application object/driver (%s): app=%p.",
                  where ? where : "unknown stage", (void *)app);
    (void)0;
    (void)0;
    return 0;
  }

  const uintptr_t driver = *(const uintptr_t *)(app + 0x10);
  if (!driver || !memory_range_readable(driver, 0x90)) {
    if (required)
      fatal_error("Reflourished AndroidAppDriver is unavailable (%s): app=%p driver=%p.",
                  where ? where : "unknown stage", (void *)app, (void *)driver);
    (void)0;
    (void)0;
    return 0;
  }

  const uintptr_t vtable = *(const uintptr_t *)driver;
  const uintptr_t owner = *(const uintptr_t *)(driver + 0x88);
  const uintptr_t current = *(const uintptr_t *)surface_driver_global;
  if (vtable != expected_vtable || owner != app ||
      !memory_range_readable(vtable + 0x298, sizeof(uintptr_t))) {
    fatal_error("Reflourished AndroidAppDriver layout mismatch (%s): app=%p driver=%p owner=%p vtable=%p expected_vtable=%p.",
                where ? where : "unknown stage", (void *)app, (void *)driver,
                (void *)owner, (void *)vtable, (void *)expected_vtable);
  }

  const uintptr_t activate = *(const uintptr_t *)(vtable + 0x298);
  if (activate != expected_activate ||
      !memory_range_readable(expected_activate, sizeof(uint32_t)) ||
      !memory_range_readable(expected_setter, 3 * sizeof(uint32_t))) {
    fatal_error("Reflourished AndroidAppDriver activation slot mismatch (%s): got=%p expected=%p.",
                where ? where : "unknown stage", (void *)activate,
                (void *)expected_activate);
  }

  const uint32_t activate_word = *(const uint32_t *)expected_activate;
  const uint32_t *setter_words = (const uint32_t *)expected_setter;
  if (activate_word != 0x17ffd500u || setter_words[0] != 0xf00079e8u ||
      setter_words[1] != 0xf9072900u || setter_words[2] != 0xd65f03c0u) {
    fatal_error("Reflourished AndroidAppDriver activation signature mismatch (%s): branch=%08x setter=%08x/%08x/%08x.",
                where ? where : "unknown stage", activate_word,
                setter_words[0], setter_words[1], setter_words[2]);
  }

  (void)0;
  (void)0;

  if (current != driver) {
    ((void (*)(void *))activate)((void *)driver);
    __asm__ volatile("dmb ish" ::: "memory");
  }

  const uintptr_t installed = *(const uintptr_t *)surface_driver_global;
  if (installed != driver)
    fatal_error("Reflourished AndroidAppDriver activation failed (%s): global=%p expected=%p.",
                where ? where : "unknown stage", (void *)installed,
                (void *)driver);

  (void)0;
  (void)0;
  return 1;
}

static void reflourished_validate_display_dimensions(const char *where) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t app_global = base + (uintptr_t)0x2599998;
  if (!memory_range_readable(app_global, sizeof(uintptr_t)))
    fatal_error("Reflourished display preflight cannot read LawnApp global (%s).",
                where ? where : "unknown stage");

  const uintptr_t app = *(const uintptr_t *)app_global;
  if (!app || !memory_range_readable(app + 0x870, sizeof(uint32_t)))
    fatal_error("Reflourished display preflight has no readable LawnApp (%s): app=%p.",
                where ? where : "unknown stage", (void *)app);

  const uint32_t java_w = *(const uint32_t *)(app + 0x744);
  const uint32_t java_h = *(const uint32_t *)(app + 0x748);
  const uint32_t logical_w = *(const uint32_t *)(app + 0x0f4);
  const uint32_t logical_h = *(const uint32_t *)(app + 0x0f8);
  const uint32_t orig_w = *(const uint32_t *)(app + 0x86c);
  const uint32_t orig_h = *(const uint32_t *)(app + 0x870);

  (void)0;
  (void)0;

  if (!java_w || !java_h || !orig_w || !orig_h ||
      !logical_w || !logical_h) {
    fatal_error("Reflourished screen-size JNI contract failed (%s): javaPixels=%ux%u original=%ux%u logical=%ux%u. Graphics_GetScreenSizeInPixels([I)V must populate both dimensions before LawnApp::SetWidthHeight.",
                where ? where : "unknown stage", java_w, java_h,
                orig_w, orig_h, logical_w, logical_h);
  }
}
#endif

static void reflourished_validate_orientation(const char *where) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t bridge_global = base + (uintptr_t)0x25a4e50;
  if (!memory_range_readable(bridge_global, sizeof(uintptr_t)))
    fatal_error("Reflourished orientation preflight cannot read Android bridge global (%s).",
                where ? where : "unknown stage");

  const uintptr_t bridge = *(const uintptr_t *)bridge_global;
  if (!bridge || !memory_range_readable(bridge + 0x118, sizeof(uint32_t)))
    fatal_error("Reflourished orientation preflight has no readable Android bridge (%s): bridge=%p.",
                where ? where : "unknown stage", (void *)bridge);

  const uint32_t pending = *(const uint32_t *)(bridge + 0x114);
  const uint32_t current = *(const uint32_t *)(bridge + 0x118);
  if (current < 3 || current > 4)
    fatal_error("Reflourished Android UI orientation is not landscape after InitWindowCreated (%s): current=%u pending=%u. Device_GetCurrentUIOrientation must return LANDSCAPE_LEFT/RIGHT (3/4) before ReinitForSurfaceChange.",
                where ? where : "unknown stage", current, pending);
}

static void reflourished_validate_render_surface(const char *where,
                                                  int required) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t driver_global = base + (uintptr_t)0x25a4e50;
  if (!memory_range_readable(driver_global, sizeof(uintptr_t))) {
    if (required)
      fatal_error("Reflourished render-driver global unavailable (%s).",
                  where ? where : "unknown stage");
    return;
  }

  const uintptr_t bridge = *(const uintptr_t *)driver_global;
  uintptr_t driver = 0;
  if (bridge && memory_range_readable(bridge + 0x98, sizeof(uintptr_t)))
    driver = *(const uintptr_t *)(bridge + 0x98);
  if (!bridge || !driver ||
      !memory_range_readable(driver + 0xcb8, sizeof(uintptr_t))) {
    if (required)
      fatal_error("Reflourished render driver unavailable after message pump (%s): bridge=%p renderer=%p.",
                  where ? where : "unknown stage", (void *)bridge,
                  (void *)driver);
    return;
  }

  const uintptr_t primary = *(const uintptr_t *)(driver + 0xcb0);

  if (required && !primary)
    fatal_error("Reflourished surface-change message queue did not create the primary render surface (%s): driver=%p +0xCB0=NULL.",
                where ? where : "unknown stage", (void *)driver);
}

static void resolve_lifecycle_natives(void) {
  app_will_finish = (fn_app_will_finish)jni_registered(
      "Native_applicationWillFinishLaunching");
  app_did_finish = (fn_void)jni_registered("Native_applicationDidFinishLaunching");
  app_did_become_active =
      (fn_void)jni_registered("Native_applicationDidBecomeActive");
  app_will_resign_active =
      (fn_void)jni_registered("Native_applicationWillResignActive");
  app_did_enter_background =
      (fn_void)jni_registered("Native_applicationDidEnterBackground");
  app_will_become_foreground =
      (fn_void)jni_registered("Native_applicationWillBecomeForeground");
  create_lifecycle_observer =
      (fn_void)jni_registered("Native_createNativeApplicationLifecycleObserver");
  audio_gained = (fn_void)jni_registered("Native_NotifyAudioGainedFocus");
  audio_lost = (fn_void)jni_registered("Native_NotifyAudioLostFocus");
  set_current_network_status =
      (fn_network_status)jni_registered("Native_SetCurrentNetworkStatus");
#if PVZ2_REFLOURISHED
  notify_app_running =
      (fn_bool)jni_registered("Native_NotifyAppRunning");
  notify_focus_change =
      (fn_bool)jni_registered("Native_NotifyFocusChange");
  notify_surface_change =
      (fn_bool)jni_registered("Native_NotifySurfaceChange");
#endif
}

static void resolve_natives(void) {
  game_initialize = required_native("Native_GameAppInitialize");
  resolve_lifecycle_natives();

  nimble_on_application_launch = (fn_nimble_lifecycle)so_find_addr_rx(
      &game_mod,
      "Java_com_ea_nimble_bridge_NimbleCppApplicationLifeCycle_onApplicationLaunch");
  nimble_on_application_resume = (fn_nimble_lifecycle)so_find_addr_rx(
      &game_mod,
      "Java_com_ea_nimble_bridge_NimbleCppApplicationLifeCycle_onApplicationResume");
  if (!nimble_on_application_launch || !nimble_on_application_resume)
    fatal_error("stock Nimble lifecycle JNI exports missing.");
  (void)0;
}

typedef struct compat_rand_method {
  int (*seed)(const void *buf, int num);
  int (*bytes)(unsigned char *buf, int num);
  void (*cleanup)(void);
  int (*add)(const void *buf, int num, double entropy);
  int (*pseudorand)(unsigned char *buf, int num);
  int (*status)(void);
} compat_rand_method;
_Static_assert(sizeof(compat_rand_method) == 6u * sizeof(void *),
               "OpenSSL RAND_METHOD ABI must be six function pointers");

typedef int (*compat_rand_set_method_fn)(const compat_rand_method *method);

static int compat_rand_method_attempted;
static int compat_csrng_ready;
static unsigned compat_rand_bytes_calls;

static int compat_rand_seed(const void *buf, int num) {
  (void)buf;
  (void)num;

  return compat_csrng_ready;
}

static int compat_rand_fill(unsigned char *buf, int num, const char *kind) {
  if (num < 0 || (num > 0 && !buf)) return 0;

  Result rc = 0;
  if (num > 0) rc = csrngGetRandomBytes(buf, (size_t)num);
  const unsigned call = __atomic_add_fetch(&compat_rand_bytes_calls, 1u,
                                           __ATOMIC_RELAXED);
  if (call <= 8u || R_FAILED(rc)) {
    (void)0;
    (void)0;
  }
  return R_SUCCEEDED(rc) ? 1 : 0;
}

static int compat_rand_bytes(unsigned char *buf, int num) {
  return compat_rand_fill(buf, num, "bytes");
}

static void compat_rand_cleanup(void) {

}

static int compat_rand_add(const void *buf, int num, double entropy) {
  (void)buf;
  (void)num;
  (void)entropy;
  return compat_csrng_ready;
}

static int compat_rand_pseudorand(unsigned char *buf, int num) {
  return compat_rand_fill(buf, num, "pseudorand");
}

static int compat_rand_status(void) {
  return compat_csrng_ready;
}

static const compat_rand_method compat_switch_rand_method = {
  .seed = compat_rand_seed,
  .bytes = compat_rand_bytes,
  .cleanup = compat_rand_cleanup,
  .add = compat_rand_add,
  .pseudorand = compat_rand_pseudorand,
  .status = compat_rand_status,
};

static void install_embedded_openssl_rand_method(void) {
  if (compat_rand_method_attempted) return;
  compat_rand_method_attempted = 1;

  const uintptr_t set_method_addr =
      so_try_find_addr_rx(&game_mod, "RAND_set_rand_method");
  if (!set_method_addr) {
    (void)0;
    (void)0;
    return;
  }

  unsigned char probe[32];
  const Result csrng_rc = csrngGetRandomBytes(probe, sizeof(probe));
  memset(probe, 0, sizeof(probe));
  if (R_FAILED(csrng_rc)) {
    (void)0;
    (void)0;
    return;
  }
  compat_csrng_ready = 1;

  compat_rand_set_method_fn set_method =
      (compat_rand_set_method_fn)set_method_addr;
  const int set_rc = set_method(&compat_switch_rand_method);
  if (set_rc != 1) {
    compat_csrng_ready = 0;
    (void)0;
    (void)0;
    return;
  }

  (void)0;
}

typedef void *(*compat_provider_load_fn)(void *libctx, const char *name);

static int compat_default_provider_attempted;
static void *compat_default_provider_handle;

static void activate_embedded_openssl_default_provider(void) {
  if (compat_default_provider_attempted) return;
  compat_default_provider_attempted = 1;

  const uintptr_t load_addr =
      so_try_find_addr_rx(&game_mod, "OSSL_PROVIDER_load");
  if (!load_addr) {
    (void)0;
    (void)0;
    return;
  }

  compat_provider_load_fn provider_load =
      (compat_provider_load_fn)load_addr;
  void *provider = provider_load(NULL, "default");
  if (!provider) {
    (void)0;
    (void)0;
    return;
  }

  compat_default_provider_handle = provider;
  (void)0;
  (void)0;
}

#define OPENSSL_INIT_NO_LOAD_CONFIG 0x80ull

typedef int (*compat_openssl_init_crypto_fn_a)(uint64_t opts,
                                                 const void *settings);
typedef unsigned long (*compat_err_peek_last_error_fn_a)(void);
typedef void (*compat_err_error_string_n_fn_a)(unsigned long error,
                                                  char *buf, size_t len);
typedef void (*compat_err_clear_error_fn_a)(void);

static int compat_preconstructor_no_config_attempted;
static int compat_preconstructor_no_config_rc = -2;

static void compat_log_error_snapshot_a(
    const char *stage, compat_err_peek_last_error_fn_a peek,
    compat_err_error_string_n_fn_a to_string) {
  const unsigned long code = peek ? peek() : 0;
  if (!code) {
    (void)0;
    return;
  }
  char text[256];
  memset(text, 0, sizeof(text));
  if (to_string) to_string(code, text, sizeof(text));
  (void)0;
}

static void disable_openssl_config_before_pvz2_constructors(void) {
  if (compat_preconstructor_no_config_attempted) return;
  compat_preconstructor_no_config_attempted = 1;

  const uintptr_t init_addr =
      so_try_find_addr_rx(&game_mod, "OPENSSL_init_crypto");
  const uintptr_t peek_addr =
      so_try_find_addr_rx(&game_mod, "ERR_peek_last_error");
  const uintptr_t string_addr =
      so_try_find_addr_rx(&game_mod, "ERR_error_string_n");
  const uintptr_t clear_addr =
      so_try_find_addr_rx(&game_mod, "ERR_clear_error");
  compat_openssl_init_crypto_fn_a init_crypto =
      (compat_openssl_init_crypto_fn_a)init_addr;
  compat_err_peek_last_error_fn_a peek =
      (compat_err_peek_last_error_fn_a)peek_addr;
  compat_err_error_string_n_fn_a to_string =
      (compat_err_error_string_n_fn_a)string_addr;
  compat_err_clear_error_fn_a clear_error =
      (compat_err_clear_error_fn_a)clear_addr;

  (void)0;
  if (!init_crypto) {
    compat_preconstructor_no_config_rc = -1;
    (void)0;
    (void)0;
    return;
  }

  if (clear_error) clear_error();
  compat_preconstructor_no_config_rc =
      init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, NULL);
  (void)0;
  if (compat_preconstructor_no_config_rc != 1)
    compat_log_error_snapshot_a("preconstructor NO_LOAD_CONFIG", peek,
                                  to_string);
  if (clear_error) clear_error();
  (void)0;
  (void)0;
}

typedef void *(*compat_ssl_ctx_new_ex_fn)(void *libctx,
                                               const char *propq,
                                               const void *method);
typedef void *(*compat_ssl_ctx_get_cert_store_fn)(const void *ctx);
typedef void *(*compat_d2i_x509_fn)(void **x509,
                                        const unsigned char **data,
                                        long len);
typedef int (*compat_x509_store_add_cert_fn)(void *store, void *x509);
typedef void (*compat_x509_free_fn)(void *x509);
typedef void (*compat_err_clear_error_fn_b)(void);

static void *compat_horizon_ca_buffer;
static u32 compat_horizon_ca_count;
static int compat_horizon_ca_ready;
static int compat_ssl_ctx_hook_installed;

static compat_ssl_ctx_new_ex_fn compat_ssl_ctx_new_ex;
static compat_ssl_ctx_get_cert_store_fn compat_ssl_ctx_get_cert_store;
static compat_d2i_x509_fn compat_d2i_x509;
static compat_x509_store_add_cert_fn compat_x509_store_add_cert;
static compat_x509_free_fn compat_x509_free;
static compat_err_clear_error_fn_b compat_err_clear_error;

static void *ssl_ctx_new_with_horizon_trust(const void *method) {
  if (!compat_ssl_ctx_new_ex) return NULL;

  void *ctx = compat_ssl_ctx_new_ex(NULL, NULL, method);
  if (!ctx) return NULL;

  void *store = compat_ssl_ctx_get_cert_store
      ? compat_ssl_ctx_get_cert_store(ctx) : NULL;
  if (store && compat_horizon_ca_ready && compat_horizon_ca_buffer &&
      compat_d2i_x509 && compat_x509_store_add_cert &&
      compat_x509_free) {
    SslBuiltInCertificateInfo *certs =
        (SslBuiltInCertificateInfo *)compat_horizon_ca_buffer;
    for (u32 i = 0; i < compat_horizon_ca_count; ++i) {
      if (certs[i].status != SslTrustedCertStatus_EnabledTrusted ||
          !certs[i].cert_data || !certs[i].cert_size)
        continue;
      const unsigned char *der = certs[i].cert_data;
      void *x509 = compat_d2i_x509(NULL, &der, (long)certs[i].cert_size);
      if (!x509) {
        if (compat_err_clear_error) compat_err_clear_error();
        continue;
      }
      (void)compat_x509_store_add_cert(store, x509);
      compat_x509_free(x509);

      if (compat_err_clear_error) compat_err_clear_error();
    }
  }

  return ctx;
}

static void PVZ2_STOCK_ONLY_UNUSED install_ssl_ctx_trust_hook(void) {
  if (compat_ssl_ctx_hook_installed) return;

  const uintptr_t ctx_new_addr =
      so_try_find_addr_rx(&game_mod, "SSL_CTX_new");
  const uintptr_t ctx_new_ex_addr =
      so_try_find_addr_rx(&game_mod, "SSL_CTX_new_ex");
  const uintptr_t get_store_addr =
      so_try_find_addr_rx(&game_mod, "SSL_CTX_get_cert_store");
  const uintptr_t d2i_addr =
      so_try_find_addr_rx(&game_mod, "d2i_X509");
  const uintptr_t add_addr =
      so_try_find_addr_rx(&game_mod, "X509_STORE_add_cert");
  const uintptr_t x509_free_addr =
      so_try_find_addr_rx(&game_mod, "X509_free");
  const uintptr_t clear_addr =
      so_try_find_addr_rx(&game_mod, "ERR_clear_error");

  compat_ssl_ctx_new_ex =
      (compat_ssl_ctx_new_ex_fn)ctx_new_ex_addr;
  compat_ssl_ctx_get_cert_store =
      (compat_ssl_ctx_get_cert_store_fn)get_store_addr;
  compat_d2i_x509 = (compat_d2i_x509_fn)d2i_addr;
  compat_x509_store_add_cert =
      (compat_x509_store_add_cert_fn)add_addr;
  compat_x509_free = (compat_x509_free_fn)x509_free_addr;
  compat_err_clear_error =
      (compat_err_clear_error_fn_b)clear_addr;

  (void)0;

  if (!ctx_new_addr || !ctx_new_ex_addr || !get_store_addr || !d2i_addr ||
      !add_addr || !x509_free_addr) {
    (void)0;
    (void)0;
    return;
  }

  const uintptr_t ctx_new_off =
      ctx_new_addr - (uintptr_t)game_mod.load_virtbase;
  const uintptr_t ctx_new_stage =
      (uintptr_t)game_mod.load_base + ctx_new_off;

  static const uint32_t expected[4] = {
      0xaa0003e2u,
      0xaa1f03e0u,
      0xaa1f03e1u,
      0x1409c045u,
  };
  const uint32_t *actual = (const uint32_t *)ctx_new_stage;
  int sig_ok = 1;
  for (unsigned i = 0; i < 4; ++i) {
    if (actual[i] != expected[i]) {
      sig_ok = 0;
      (void)0;
    }
  }

  if (sig_ok) {
    hook_arm64(ctx_new_stage,
               (uintptr_t)ssl_ctx_new_with_horizon_trust);
    compat_ssl_ctx_hook_installed = 1;
    (void)0;
  } else {
    (void)0;
  }
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED prepare_horizon_ca_trust(void) {
  if (compat_horizon_ca_ready) return;

  (void)0;
  Result rc = sslInitialize(3);
  (void)0;
  if (R_SUCCEEDED(rc)) {
    u32 ids[1] = { (u32)SslCaCertificateId_All };
    u32 need = 0;
    rc = sslGetCertificateBufSize(ids, 1, &need);
    (void)0;
    if (R_SUCCEEDED(rc) && need >= sizeof(SslBuiltInCertificateInfo)) {
      void *buf = calloc(1, need);
      if (buf) {
        u32 total = 0;
        rc = sslGetCertificates(buf, need, ids, 1, &total);
        (void)0;
        if (R_SUCCEEDED(rc) && total &&
            (size_t)total <= (size_t)need / sizeof(SslBuiltInCertificateInfo)) {
          SslBuiltInCertificateInfo *certs =
              (SslBuiltInCertificateInfo *)buf;
          u32 trusted = 0;
          for (u32 i = 0; i < total; ++i) {
            if ((SslTrustedCertStatus)certs[i].status ==
                SslTrustedCertStatus_EnabledTrusted)
              ++trusted;
          }
          compat_horizon_ca_buffer = buf;
          compat_horizon_ca_count = total;
          compat_horizon_ca_ready = trusted != 0;
          buf = NULL;
          (void)0;
        }
        free(buf);
      } else {
        (void)0;
      }
    }
    sslExit();
  }

  (void)0;
  (void)0;
}

static int compat_openssl_pre_network_prepared;

static void PVZ2_STOCK_ONLY_UNUSED prepare_embedded_openssl_before_network(void) {
  if (compat_openssl_pre_network_prepared) return;
  compat_openssl_pre_network_prepared = 1;

  (void)0;
  install_embedded_openssl_rand_method();
  activate_embedded_openssl_default_provider();
  (void)0;
  (void)0;
}

static void PVZ2_STOCK_ONLY_UNUSED pump_nimble_startup_lifecycle(void) {
  if (!pvz2_nimble_setup_ready()) return;
  if (nimble_resume_edge_delivered && nimble_nexus_restore_stage_complete &&
      !nimble_launch_edge_pending && !nimble_resume_edge_pending)
    return;

  if (nimble_launch_edge_pending && !nimble_launch_edge_delivered) {
    (void)0;
    (void)0;
    nimble_on_application_launch(fake_env, NULL, NULL);
    nimble_launch_edge_pending = 0;
    nimble_launch_edge_delivered = 1;
    (void)0;
    (void)0;
  }

  if (nimble_launch_edge_delivered && !nimble_nexus_restore_stage_complete) {
    static const char nexus_id[] = "com.ea.nimble.cpp.nexusservice";
    pvz2_nimble_persistence_log_summary();

    if (!pvz2_nimble_persistence_preflight_ok()) {
      (void)0;
      nimble_nexus_restore_stage_complete = 1;
      (void)0;
    } else {
      jobject component = jni_make_object_class_string(
          "com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent",
          nexus_id);
      if (!component) {
        (void)0;
        nimble_nexus_restore_stage_complete = 1;
        (void)0;
      } else if (!nimble_probe_native_component(nexus_id, "pre-restore")) {
        (void)0;
        nimble_nexus_restore_stage_complete = 1;
        (void)0;
        jni_free_wrapper(component);
      } else {
        (void)0;
        (void)0;
        nimble_restore_cpp_component(component);
        nimble_nexus_restore_stage_complete = 1;
        (void)0;
        nimble_probe_native_component(nexus_id, "post-restore");
        pvz2_nimble_persistence_log_summary();
        (void)0;
        jni_free_wrapper(component);
      }
    }
  }

  if (nimble_resume_edge_pending && nimble_launch_edge_delivered &&
      nimble_nexus_restore_stage_complete && !nimble_resume_edge_delivered) {
    (void)0;
    (void)0;
    nimble_on_application_resume(fake_env, NULL, NULL);
    nimble_resume_edge_pending = 0;
    nimble_resume_edge_delivered = 1;
    (void)0;
    (void)0;
  }
}

#if PVZ2_REFLOURISHED

static void pump_reflourished_nimble_startup_lifecycle(void) {
  if (!pvz2_nimble_setup_ready()) return;

  if (nimble_launch_edge_pending && !nimble_launch_edge_delivered) {
    nimble_on_application_launch(fake_env, NULL, NULL);
    nimble_launch_edge_pending = 0;
    nimble_launch_edge_delivered = 1;
    (void)0;
  }

  if (nimble_resume_edge_pending && nimble_launch_edge_delivered &&
      !nimble_resume_edge_delivered) {
    nimble_on_application_resume(fake_env, NULL, NULL);
    nimble_resume_edge_pending = 0;
    nimble_resume_edge_delivered = 1;
    (void)0;
  }
}
#endif

static void deliver_network_status(jobject activity) {

  if (!set_current_network_status)
    set_current_network_status =
        (fn_network_status)jni_registered("Native_SetCurrentNetworkStatus");
  if (!set_current_network_status) return;

  const int status = pvz2_current_network_status();
  if (status == last_network_status) return;

  (void)0;
  (void)0;
  set_current_network_status(fake_env, activity, status);

  pvz2_nimble_network_status_changed(status);
  last_network_status = status;
}

uintptr_t startup_state3_continue;
uintptr_t startup_content_refresh_continue;
uintptr_t startup_listener_iter_continue;
extern void startup_state3_trampoline(void *self);
extern void startup_content_refresh_trampoline(void);
extern void startup_listener_iter_trampoline(void *list);
uintptr_t startup_rm_child_a_continue;
uintptr_t startup_rm_child_b_continue;
uintptr_t startup_rm_child_c_continue;
extern void startup_rm_child_a_trampoline(void *self);
extern int startup_rm_child_b_trampoline(void *self);
extern int startup_rm_child_c_trampoline(void *self, void *path);

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
static void coldboot_rm_child_a_probe(void *self) {
  const int trace = 0;
  const u64 begin = trace ? armGetSystemTick() : 0;
  startup_rm_child_a_trampoline(self);
  if (trace) {
    const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
    if (ms >= 5)
      ((void)0);
  }
}

static int coldboot_rm_child_b_probe(void *self) {
  const int trace = 0;
  const u64 begin = trace ? armGetSystemTick() : 0;
  const int result = startup_rm_child_b_trampoline(self);
  if (trace) {
    const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
    if (ms >= 5)
      ((void)0);
  }
  return result;
}

static int coldboot_rm_child_c_probe(void *self, void *path) {
  const int trace = 0;
  const u64 begin = trace ? armGetSystemTick() : 0;
  const int result = startup_rm_child_c_trampoline(self, path);
  if (trace) {
    const unsigned long long ms = coldboot_ticks_ms(begin, armGetSystemTick());
    if (ms >= 5)
      ((void)0);
  }
  return result;
}

static void coldboot_rm_hooks_install(void) {
  static int installed;
  if (installed) return;
  static const uint32_t rm_a_sig[4] = {
      0xd10243ffu, 0xa9057bfdu, 0xa9065ff8u, 0xa90757f6u};
  static const uint32_t rm_b_sig[4] = {
      0xa9bc7bfdu, 0xf9000bf7u, 0xa90257f6u, 0xa9034ff4u};
  static const uint32_t rm_c_sig[4] = {
      0xd106c3ffu, 0xa9157bfdu, 0xa9166ffcu, 0xa91767fau};
  startup_rm_child_a_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3c1c;
  startup_rm_child_b_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3ec8;
  startup_rm_child_c_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3fc4;
  const int a = install_exact_hook(0x23b3c0c, rm_a_sig,
      (uintptr_t)coldboot_rm_child_a_probe, "ResourceManager A");
  const int b = install_exact_hook(0x23b3eb8, rm_b_sig,
      (uintptr_t)coldboot_rm_child_b_probe, "ResourceManager B");
  const int c = install_exact_hook(0x23b3fb4, rm_c_sig,
      (uintptr_t)coldboot_rm_child_c_probe, "ResourceManager C");
  installed = a || b || c;
  ((void)0);
}
#endif

uintptr_t pvz2_startup_profile_native_offset(uintptr_t pc) {
  const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
  if (base && pc >= base && pc < base + game_mod.load_size) return pc - base;
  return UINTPTR_MAX;
}

int pvz2_startup_profile_loading_state(void) {
  return title_loading_state;
}

unsigned long long pvz2_startup_profile_frame(void) {
  return (unsigned long long)g_frame_count;
}

#if PVZ2_ENABLE_STARTUP_PROFILER
static int startup_deep_profile_enabled(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  return pvz2_startup_profile_active() && title_loading_state == 3;
#else
  return 0;
#endif
}

static void startup_deep_begin(const char *name) {
  if (!startup_deep_profile_enabled()) return;
  (void)0;
}

static void startup_deep_end(const char *name, u64 begin) {
  const unsigned long long ms = startup_profile_duration_ms(begin, armGetSystemTick());
  (void)0;
}

static void startup_state3_probe(void *self) {
  const int trace = startup_deep_profile_enabled();
  const u64 begin = trace ? armGetSystemTick() : 0;
  if (trace) startup_deep_begin("state3-handler@13e86c4");
  startup_state3_trampoline(self);
  if (trace) startup_deep_end("state3-handler@13e86c4", begin);
}

static void startup_content_refresh_probe(void) {
  const int trace = startup_deep_profile_enabled();
  const u64 begin = trace ? armGetSystemTick() : 0;
  if (trace) startup_deep_begin("content-refresh@100c254");
  startup_content_refresh_trampoline();
  if (trace) startup_deep_end("content-refresh@100c254", begin);
}

static void startup_listener_iter_probe(void *list) {
  const int trace = startup_deep_profile_enabled();
  const u64 begin = trace ? armGetSystemTick() : 0;
  if (trace) startup_deep_begin("listener-iteration@173f500");
  startup_listener_iter_trampoline(list);
  if (trace) startup_deep_end("listener-iteration@173f500", begin);
}

static void startup_rm_child_a_probe(void *self) {
  const int trace = pvz2_startup_profile_active();
  const u64 begin = trace ? armGetSystemTick() : 0;
  startup_rm_child_a_trampoline(self);
  if (trace) {
    const unsigned long long ms =
        startup_profile_duration_ms(begin, armGetSystemTick());
    if (ms >= 10)
      (void)0;
  }
}

static int startup_rm_child_b_probe(void *self) {
  const int trace = pvz2_startup_profile_active();
  const u64 begin = trace ? armGetSystemTick() : 0;
  const int result = startup_rm_child_b_trampoline(self);
  if (trace) {
    const unsigned long long ms =
        startup_profile_duration_ms(begin, armGetSystemTick());
    if (ms >= 10)
      (void)0;
  }
  return result;
}

static int startup_rm_child_c_probe(void *self, void *path) {
  const int trace = pvz2_startup_profile_active();
  const u64 begin = trace ? armGetSystemTick() : 0;
  const int result = startup_rm_child_c_trampoline(self, path);
  if (trace) {
    const unsigned long long ms =
        startup_profile_duration_ms(begin, armGetSystemTick());
    if (ms >= 10)
      (void)0;
  }
  return result;
}

static void install_startup_deep_profile_hooks(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  static const uint32_t state3_sig[4] = {
      0xd10183ffu, 0xa9027bfdu, 0xf9001bf7u, 0xa90457f6u};
  static const uint32_t refresh_sig[4] = {
      0xd101c3ffu, 0xa9047bfdu, 0xa90557f6u, 0xa9064ff4u};
  static const uint32_t iter_sig[4] = {
      0xa9be7bfdu, 0xa9014ff4u, 0x910003fdu, 0xa9405013u};

  startup_state3_continue = (uintptr_t)game_mod.load_virtbase + 0x13e86d4;
  startup_content_refresh_continue = (uintptr_t)game_mod.load_virtbase + 0x100c264;
  startup_listener_iter_continue = (uintptr_t)game_mod.load_virtbase + 0x173f510;

  const int a = install_exact_hook(0x13e86c4, state3_sig,
                                               (uintptr_t)startup_state3_probe,
                                               "startup state3 deep profiler");
  const int b = install_exact_hook(0x100c254, refresh_sig,
                                               (uintptr_t)startup_content_refresh_probe,
                                               "startup content-refresh deep profiler");
  const int c = install_exact_hook(0x173f500, iter_sig,
                                               (uintptr_t)startup_listener_iter_probe,
                                               "startup listener-iteration deep profiler");
  (void)0;

  static const uint32_t rm_a_sig[4] = {
      0xd10243ffu, 0xa9057bfdu, 0xa9065ff8u, 0xa90757f6u};
  static const uint32_t rm_b_sig[4] = {
      0xa9bc7bfdu, 0xf9000bf7u, 0xa90257f6u, 0xa9034ff4u};
  static const uint32_t rm_c_sig[4] = {
      0xd106c3ffu, 0xa9157bfdu, 0xa9166ffcu, 0xa91767fau};
  startup_rm_child_a_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3c1c;
  startup_rm_child_b_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3ec8;
  startup_rm_child_c_continue = (uintptr_t)game_mod.load_virtbase + 0x23b3fc4;
  const int ra = install_exact_hook(0x23b3c0c, rm_a_sig,
                                                (uintptr_t)startup_rm_child_a_probe,
                                                "ResourceManager child +0x23b3c0c");
  const int rb = install_exact_hook(0x23b3eb8, rm_b_sig,
                                                (uintptr_t)startup_rm_child_b_probe,
                                                "ResourceManager child +0x23b3eb8");
  const int rc = install_exact_hook(0x23b3fb4, rm_c_sig,
                                                (uintptr_t)startup_rm_child_c_probe,
                                                "ResourceManager child +0x23b3fb4");
  (void)0;
#endif
}

#endif

static void resolve_frame_natives(void) {
  surface_created = required_native("Native_onSurfaceCreated");
  surface_changed = required_native("Native_onSurfaceChanged");
  draw_frame = required_native("Native_onDrawFrame");
#if PVZ2_REFLOURISHED

  pump_message_queue = required_native("PumpMessageQueue");
#endif
}

static void load_modules(void) {
  void *base = heap_so_base();
  const size_t total = heap_so_limit();
  if (!base) fatal_error("Could not reserve the shared-object load zone.");

  stage("load libc++");
  int rc = so_load(&cxx_mod, CXX_SO_NAME, base, total);
  if (rc < 0) fatal_error("Could not load " CXX_SO_NAME " (%d).", rc);
  stage("loaded libc++");

  void *nimble_base = (void *)ALIGN_MEM((uintptr_t)base + cxx_mod.load_size, 0x1000);
  size_t nimble_limit = total - ((uintptr_t)nimble_base - (uintptr_t)base);
  stage("load Nimble");
  rc = so_load(&nimble_mod, NIMBLE_SO_NAME, nimble_base, nimble_limit);
  if (rc < 0) fatal_error("Could not load " NIMBLE_SO_NAME " (%d).", rc);
  stage("loaded Nimble");

  void *game_base = (void *)ALIGN_MEM((uintptr_t)nimble_base + nimble_mod.load_size, 0x1000);
  size_t game_limit = total - ((uintptr_t)game_base - (uintptr_t)base);
  stage("load PVZ2");
  rc = so_load(&game_mod, SO_NAME, game_base, game_limit);
  if (rc < 0) fatal_error("Could not load " SO_NAME " (%d).", rc);
  stage("loaded PVZ2");

#if PVZ2_REFLOURISHED
  void *rflib_base = (void *)ALIGN_MEM((uintptr_t)game_base + game_mod.load_size, 0x1000);
  size_t rflib_limit = total - ((uintptr_t)rflib_base - (uintptr_t)base);
  stage("load Reflourished mod library");
  rc = so_load(&rflib_mod, RFLIB_SO_NAME, rflib_base, rflib_limit);
  if (rc < 0) fatal_error("Could not load " RFLIB_SO_NAME " (%d).", rc);
  stage("loaded Reflourished mod library");

  *(uintptr_t *)((uintptr_t)rflib_mod.load_base + RFLIB_PVZ2_BASE_SLOT) =
      (uintptr_t)game_mod.load_virtbase;
  (void)0;


  void *trampoline_phys =
      memalign(RFLIB_PAGE_SIZE, RFLIB_TRAMPOLINE_ARENA_SIZE);
  if (!trampoline_phys)
    fatal_error("Could not allocate Reflourished hook trampoline backing.");
  rflib_prepare_hook_memory(trampoline_phys, RFLIB_TRAMPOLINE_ARENA_SIZE);
#endif

  stage("relocate modules");
  android_imports_update();
  so_relocate(&cxx_mod);
  so_relocate(&nimble_mod);
  so_relocate(&game_mod);
#if PVZ2_REFLOURISHED
  so_relocate(&rflib_mod);
#endif
  stage("resolve imports");
  so_resolve(&cxx_mod, dynlib_functions, dynlib_numfunctions, 1);
  so_resolve(&nimble_mod, dynlib_functions, dynlib_numfunctions, 1);
  so_resolve(&game_mod, dynlib_functions, dynlib_numfunctions, 1);
#if PVZ2_REFLOURISHED
  so_resolve(&rflib_mod, dynlib_functions, dynlib_numfunctions, 1);
  stage("patch Reflourished OpenSSL counter read");
  patch_reflourished_openssl_tick();
  stage("install Reflourished RX-alias hook bridge");
  install_reflourished_hook_bridge();
#endif

#if !PVZ2_REFLOURISHED
  stage("configure Nimble bridge");
  configure_nimble_bridge();
  stage("patch string-map defaults");
  patch_missing_string_map_at();
  install_joust_availability_guard();
  install_archive_cleanup_fix();
  hide_google_play_menu_button();
  install_controller_context_probes();
  stage("initialize Glu services");
  hook_glu_service_constructor();
  stage("observe loading state");
  install_title_state_hooks();
  install_network_table_defer_hooks();
  install_state7_async_one_shot();
  ((void)0);
  ((void)0);
  ((void)0);
  install_startup_splash_timing_fix();
  skip_state2_timing_wait();
  skip_unavailable_abtest_wait();
  skip_state14_progress_wait();
  stage("initialize purchase driver");
  hook_purchase_driver_constructor();
  stage("initialize Wwise");
  install_wwise_hooks();
  stage("touch diagnostics disabled");
  stage("provide screen size");
  hook_arm64((uintptr_t)game_mod.load_base + 0x23cf6f8,
             (uintptr_t)get_screen_size);
  install_ssl_ctx_trust_hook();
#else
  stage("install Reflourished native credits-list entry");
  install_rf_credits_list_hook();
  stage("install Reflourished controller context probes");
  install_rf_controller_context_probes();
  stage("skip stock 13.3.1 fixed-offset patches");
#endif
  stage("finalize modules");
  so_finalize(&cxx_mod);
  so_finalize(&nimble_mod);
  so_finalize(&game_mod);
#if PVZ2_REFLOURISHED

  so_finalize(&rflib_mod);
#endif
  so_flush_caches(&cxx_mod);
  so_flush_caches(&nimble_mod);
  so_flush_caches(&game_mod);
#if PVZ2_REFLOURISHED
  so_flush_caches(&rflib_mod);
#endif

  stage("construct libc++");
  so_execute_init_array(&cxx_mod);
  stage("construct Nimble");
  so_execute_init_array(&nimble_mod);
  disable_openssl_config_before_pvz2_constructors();
  stage("construct PVZ2");
  so_execute_init_array(&game_mod);
#if !PVZ2_REFLOURISHED

#else

  stage("defer Reflourished constructors until JNI_OnLoad");
  (void)0;
#endif
  stage("base constructors complete");
  so_free_temp(&cxx_mod);
  so_free_temp(&nimble_mod);
  so_free_temp(&game_mod);
#if PVZ2_REFLOURISHED

#endif
}

int main(int argc, char **argv) {
  (void)argc; (void)argv;
  mkdir("sdmc:/switch", 0777);
  mkdir(DATA_DIR, 0777);
  mkdir(DATA_DIR "/cache", 0777);
  mkdir(DATA_DIR "/No_Backup", 0777);

  rmdir("sdmc:/No_Backup");
  mkdir(DATA_DIR "/tags", 0777);
  mkdir(DATA_DIR "/payloads", 0777);
  if (chdir(DATA_DIR) < 0) fatal_error("Could not enter " DATA_DIR ".");
  remove(DATA_DIR "/pvz2_rf_nx.log");
  remove(DATA_DIR "/rf_startup_timeline.txt");
  crash_log_open();
  stage("initialize CSRNG");
  const Result identity_rng_rc = csrngInitialize();
  (void)0;
  ((void)0);
  stage("initialize sockets");
  const Result net_rc = socketInitializeDefault();
  (void)0;
  ((void)0);
  (void)0;

  ((void)0);
  stage("prepare Reflourished APK/OBB files");
  if (installer_prepare_game_files() < 0) {
    const char *install_error = installer_last_error();
    if (R_SUCCEEDED(net_rc)) socketExit();
    if (R_SUCCEEDED(identity_rng_rc)) csrngExit();
    fatal_error("%s", install_error);
  }
  ((void)0);
  (void)0;
  (void)0;
  (void)0;

  tls_setup_guard();
  pin_current_thread();
  stage("open PVZ2 asset archive");
  if (obb_open(OBB_NAME) < 0)
    fatal_error("Could not index " OBB_NAME ".");

  stage("load modules");
  load_modules();
  stage("create EGL context");
  egl_init_context();

  jni_init();
  jint (*nimble_onload)(JavaVM, void *) =
      (void *)so_find_addr_rx(&nimble_mod, "JNI_OnLoad");
  jint (*game_onload)(JavaVM, void *) =
      (void *)so_find_addr_rx(&game_mod, "JNI_OnLoad");
  if (!nimble_onload)
    fatal_error("JNI_OnLoad was not found in " NIMBLE_SO_NAME ".");
  const jint nimble_jni_version = nimble_onload(fake_vm, NULL);
  if (nimble_jni_version != JNI_VERSION_1_6)
    fatal_error("libNimble JNI_OnLoad failed/version mismatch: 0x%x.",
                (unsigned)nimble_jni_version);

#if PVZ2_REFLOURISHED

  {
    JavaVM *const nimble_vm_slot =
        (JavaVM *)((uintptr_t)nimble_mod.load_virtbase + 0x11008);
    const JavaVM vm_seen = *nimble_vm_slot;
    (void)0;
    if (vm_seen != fake_vm)
      fatal_error("Reflourished libNimble JavaVM slot mismatch after JNI_OnLoad.");

    JNIEnv (*nimble_get_env)(void) =
        (void *)so_find_addr_rx(&nimble_mod, "_ZN2EA6Nimble6getEnvEv");
    if (!nimble_get_env)
      fatal_error("Reflourished EA::Nimble::getEnv was not found.");
    const JNIEnv env_seen = nimble_get_env();
    (void)0;
    if (env_seen != fake_env)
      fatal_error("Reflourished EA::Nimble::getEnv did not return the active fake JNIEnv.");
  }
#endif

#if !PVZ2_REFLOURISHED

  {
    JavaVM *const nimble_vm_slot =
        (JavaVM *)((uintptr_t)nimble_mod.load_virtbase + 0x8f68);
    JavaVM vm_seen = *nimble_vm_slot;
    (void)0;
    if (vm_seen != fake_vm)
      fatal_error("libNimble JavaVM slot mismatch after stock JNI_OnLoad.");

    JNIEnv (*nimble_get_env)(void) =
        (void *)so_find_addr_rx(&nimble_mod, "_ZN2EA6Nimble6getEnvEv");
    if (!nimble_get_env)
      fatal_error("EA::Nimble::getEnv was not found.");
    JNIEnv env_seen = nimble_get_env();
    (void)0;
    if (env_seen != fake_env)
      fatal_error("EA::Nimble::getEnv did not return the active fake JNIEnv.");
    (void)0;
  }

  pvz2_set_basenativecallback_native(NULL);

  {
    void *native_callback = (void *)so_find_addr_rx(
        &game_mod,
        "Java_com_ea_nimble_bridge_BaseNativeCallback_nativeCallback");
    if (!native_callback)
      fatal_error("stock BaseNativeCallback.nativeCallback export missing.");
    pvz2_set_basenativecallback_native(native_callback);
    (void)0;
    (void)0;
  }

  {
    const uintptr_t registrar_addr =
        (uintptr_t)game_mod.load_virtbase + 0x26f8b34;
    const uint32_t *registrar_sig = (const uint32_t *)registrar_addr;
    static const uint32_t expected_sig[4] = {
        0xd10183ffu, 0xa9037bfdu, 0xf90023f5u, 0xa9054ff4u
    };
    if (memcmp(registrar_sig, expected_sig, sizeof(expected_sig)) != 0)
      fatal_error("stock Nexus registrar signature mismatch at libPVZ2+0x26F8B34.");
    (void)0;
    (void)0;
    ((void (*)(void))registrar_addr)();
    (void)0;
    (void)0;
    (void)0;
  }

  {
    const size_t deferred_count = so_pvz2_deferred_init_count();
    (void)0;
    int jwk_present = nimble_probe_native_component(
        "com.ea.nimble.cpp.nexus.jwk", "before-init-1176plus");
    for (size_t i = 0; i < deferred_count; ++i) {
      int slot = -1;
      uintptr_t target = 0;
      if (!so_pvz2_deferred_init_get(i, &slot, &target)) continue;
      if (slot <= 1175) continue;

      const uintptr_t base = (uintptr_t)game_mod.load_virtbase;
      const uintptr_t end = base + game_mod.load_size;
      if (target < base || target + 16 > end ||
          !memory_range_readable(target, 16)) {
        (void)0;
        (void)0;
        continue;
      }

      (void)0;
      ((void (*)(void))target)();
      (void)0;
      (void)0;

      char stage_name[48];
      snprintf(stage_name, sizeof(stage_name), "after-init-%d", slot);
      const int jwk_now = nimble_probe_native_component(
          "com.ea.nimble.cpp.nexus.jwk", stage_name);
      if (!jwk_present && jwk_now) {
        (void)0;
        (void)0;
      }
      if (jwk_now) jwk_present = 1;
    }
    (void)0;
    (void)0;
  }

#endif

  if (!game_onload) fatal_error("JNI_OnLoad was not found in " SO_NAME ".");

  stage("PVZ2 JNI_OnLoad");
  (void)game_onload(fake_vm, NULL);
#if PVZ2_REFLOURISHED
  (void)0;
#else
  (void)0;
#endif

#if PVZ2_REFLOURISHED

  stage("construct Reflourished mod library after JNI_OnLoad");
  (void)0;
  so_execute_init_array(&rflib_mod);
  so_flush_caches(&game_mod);
  so_flush_caches(&rflib_mod);
  so_free_temp(&rflib_mod);
  stage("Reflourished constructors complete");
#endif

  resolve_natives();

  jobject activity = jni_make_activity();
  jobject surface_view = jni_make_surface();

  jobject http = jni_make_object_class(
      "com/popcap/SexyAppFramework/AndroidHttpProxy");
  jobject cloud = jni_make_object_class(
      "com/popcap/SexyAppFramework/cloud/Cloud");
  jobject play_connect = jni_make_object_class(
      "com/popcap/SexyAppFramework/GooglePlay/GooglePlayConnect");
  jobject achievements = jni_make_object_class(
      "com/popcap/SexyAppFramework/GooglePlay/GooglePlayAchievements");
  jobject leaderboard = jni_make_object_class(
      "com/popcap/SexyAppFramework/GooglePlay/GooglePlayLeaderboard");

  stage("initialize game");
#if PVZ2_REFLOURISHED

  stage("GameAppInitialize");
  const jboolean initialized = game_initialize(
      fake_env, activity, surface_view, http, cloud, play_connect,
      achievements, leaderboard, NULL);
  if (!initialized) fatal_error("Native_GameAppInitialize returned false.");

  stage("resolve Reflourished lifecycle natives after GameAppInitialize");
  resolve_lifecycle_natives();
  if (!app_will_finish)
    fatal_error("Reflourished GameAppInitialize did not register "
                "Native_applicationWillFinishLaunching.");
  (void)0;

  stage("create lifecycle observer");
  if (create_lifecycle_observer) create_lifecycle_observer(fake_env, activity);
  stage("will finish launching");

  app_will_finish(fake_env, activity, NULL);

  const uintptr_t rf_base = (uintptr_t)game_mod.load_virtbase;
  const uintptr_t rf_factory_singleton =
      *(const uintptr_t *)(rf_base + (uintptr_t)0x2593760);
  const uintptr_t rf_lawn_app =
      *(const uintptr_t *)(rf_base + (uintptr_t)0x2599998);
  (void)0;
  if (!rf_factory_singleton || !rf_lawn_app)
    fatal_error("Reflourished will-finish did not create its real application "
                "object: factory=%p app=%p.",
                (void *)rf_factory_singleton, (void *)rf_lawn_app);

  reflourished_validate_display_dimensions("after will-finish");
  (void)reflourished_activate_android_app_driver("after will-finish", 1);
#else
  stage("create lifecycle observer");
  if (create_lifecycle_observer) create_lifecycle_observer(fake_env, activity);
  stage("will finish launching");
  if (app_will_finish) app_will_finish(fake_env, activity);
  void *lawn_app = *(void **)((uintptr_t)game_mod.load_virtbase + 0x2dca2d0);
  void *app_driver = lawn_app ? *(void **)((uintptr_t)lawn_app + 0x10) : NULL;
  if (!app_driver) fatal_error("PVZ2 did not create its Android app driver.");
  ((void (*)(void *))((uintptr_t)game_mod.load_virtbase + 0x23c92c4))(app_driver);

  stage("GameAppInitialize");
  const jboolean initialized = game_initialize(fake_env, activity, surface_view, http,
      cloud, play_connect, achievements, leaderboard, NULL, activity);
  if (!initialized) fatal_error("Native_GameAppInitialize returned false.");
#endif
  stage("GameAppInitialize complete");
  stage("deliver network status");
  deliver_network_status(activity);
#if !PVZ2_REFLOURISHED
  stage("initialize Wwise");
  initialize_wwise(lawn_app, activity);

  pvz2_heap_set_game_base((uintptr_t)game_mod.load_virtbase);
#else
  stage("use Reflourished native audio initialization");
#endif
  stage("resolve renderer");
  resolve_frame_natives();
  stage("did finish launching");
  if (app_did_finish) app_did_finish(fake_env, activity);
#if PVZ2_REFLOURISHED

  nimble_launch_edge_pending = 1;
  if (notify_app_running) notify_app_running(fake_env, activity, JNI_TRUE);
  stage("will become foreground");
  if (app_will_become_foreground)
    app_will_become_foreground(fake_env, activity);
#endif
#if !PVZ2_REFLOURISHED
  nimble_launch_edge_pending = 1;
  (void)0;
  (void)0;

  prepare_embedded_openssl_before_network();
  prepare_horizon_ca_trust();
#else
  (void)0;
#endif

  ((void)0);

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE && PVZ2_ENABLE_STARTUP_NATIVE_SCOPE_TRACE
  startup_scope_trace_install();
  startup_scope_surface_phase = 1;
#endif
  stage("surface created");
#if !PVZ2_REFLOURISHED
  gl_surface_validation_begin((uintptr_t)game_mod.load_virtbase);
  surface_created(fake_env, surface_view);
  gl_surface_validation_end();
  (void)0;
#else
  (void)reflourished_activate_android_app_driver("before surface-created", 1);
  if (notify_surface_change)
    notify_surface_change(fake_env, activity, JNI_TRUE);

  gl_surface_validation_begin((uintptr_t)game_mod.load_virtbase);
  surface_created(fake_env, surface_view);
  gl_surface_validation_end();
  pvz2_heap_startup_summary();
  (void)0;
  reflourished_validate_orientation("after surface-created");
#endif
  stage("surface changed");
  surface_changed(fake_env, surface_view, screen_width, screen_height);
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE && PVZ2_ENABLE_STARTUP_NATIVE_SCOPE_TRACE
  startup_scope_surface_phase = 0;
#endif
  stage("became active");
#if PVZ2_REFLOURISHED
  if (notify_focus_change) notify_focus_change(fake_env, activity, JNI_TRUE);
#endif
  if (app_did_become_active) app_did_become_active(fake_env, activity);
  pvz2_nimble_set_main_application_active(1);
  nimble_resume_edge_pending = 1;
  (void)0;
  (void)0;
  stage("audio focus");
  if (audio_gained) audio_gained(fake_env, activity);

#if PVZ2_ENABLE_LEVEL_LOAD_PROFILER
  ((void)0);
#endif

  stage("first frame");
#if PVZ2_REFLOURISHED
  int rf_first_renderer_pump = 1;
#endif
  while (appletMainLoop() && !jni_quit_requested) {
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const int trace_frame = 0;
    const u64 frame_begin = trace_frame ? armGetSystemTick() : 0;
    u64 phase_begin = frame_begin;
#endif

#if !PVZ2_REFLOURISHED
    const int nav_context_before_frame = controller_navigation_context();
    platform_set_navigation_context(nav_context_before_frame);
#else

    platform_set_navigation_context(rf_controller_navigation_context());
#endif
    padUpdate_all();
#if !PVZ2_REFLOURISHED

    if (platform_take_level_start_edge())
      controller_seedchooser_commit_observed("chooser-confirm-hit");
    (void)platform_take_menu_activation_edge();
#endif
#if PVZ2_ENABLE_LEVEL_LOAD_PROFILER
    ((void)0);
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 input_ticks = trace_frame ? armGetSystemTick() - phase_begin : 0;
#endif
    if (should_quit()) break;

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    phase_begin = trace_frame ? armGetSystemTick() : 0;
#endif
    if (handle_dock_change(&screen_width, &screen_height))
      surface_changed(fake_env, surface_view, screen_width, screen_height);
    deliver_network_status(activity);
#if PVZ2_REFLOURISHED
    pump_reflourished_nimble_startup_lifecycle();
    pvz2_nimble_broadcast_pump();
#else
    pump_nimble_startup_lifecycle();

    pvz2_nimble_broadcast_pump();
#endif

    opensles_pump();

    pvz2_http_pump();
#if !PVZ2_REFLOURISHED
    update_joust_server_time();
    maintain_online_identity_validation();
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 services_ticks = trace_frame ? armGetSystemTick() - phase_begin : 0;
#endif

#if PVZ2_ENABLE_LEVEL_LOAD_PROFILER
    const int profile_frame = 0;
    const u64 profile_draw_begin = profile_frame ? armGetSystemTick() : 0;
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 draw_begin = trace_frame ? armGetSystemTick() : 0;
#endif
#if PVZ2_REFLOURISHED

    if (rf_first_renderer_pump) {
      (void)0;
      (void)0;
    }
    pump_message_queue(fake_env, surface_view);
    if (rf_first_renderer_pump) {
      reflourished_validate_render_surface("after first renderer message pump", 1);
      rf_first_renderer_pump = 0;
    }
#endif
    draw_frame(fake_env, surface_view);
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 draw_ticks = trace_frame ? armGetSystemTick() - draw_begin : 0;
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE && PVZ2_ENABLE_STARTUP_NATIVE_SCOPE_TRACE
    if (g_frame_count >= 3) startup_scope_trace_restore();
#endif
#if PVZ2_ENABLE_LEVEL_LOAD_PROFILER
    if (profile_frame)
      ((void)0);
#endif

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    phase_begin = trace_frame ? armGetSystemTick() : 0;
#endif
#if !PVZ2_REFLOURISHED
    pump_finish_initial_load_substates();
#endif
#if PVZ2_ENABLE_LEVEL_LOAD_PROFILER
    (void)controller_take_level_entered_edge();
    if (0) {
      ((void)0);
      ((void)0);
      ((void)0);
    }
#else
#if !PVZ2_REFLOURISHED
    (void)controller_take_level_entered_edge();
#endif
#endif

    complete_local_catalog_refresh();
    initialize_glu_analytics_id();
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 post_ticks = trace_frame ? armGetSystemTick() - phase_begin : 0;
    const unsigned long long traced_frame_number = (unsigned long long)g_frame_count;
#endif
    g_frame_count++;

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 swap_begin = trace_frame ? armGetSystemTick() : 0;
#endif
    egl_swap_buffers();
#if PVZ2_REFLOURISHED

    pvz2_rf_keyboard_pump_after_present();
#endif
#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    const u64 swap_ticks = trace_frame ? armGetSystemTick() - swap_begin : 0;
#endif
#if !PVZ2_REFLOURISHED

    splash_logo_after_present();
#endif
    opensles_pump();

#if PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE
    if (trace_frame) {
      const u64 total_ticks = armGetSystemTick() - frame_begin;
      ((void)0);
      ((void)0);
    }
#endif
  }

  pvz2_java_store_flush_deferred();
  if (audio_lost) audio_lost(fake_env, activity);
#if PVZ2_REFLOURISHED
  if (notify_focus_change) notify_focus_change(fake_env, activity, JNI_FALSE);
  if (notify_surface_change) notify_surface_change(fake_env, activity, JNI_FALSE);
  if (notify_app_running) notify_app_running(fake_env, activity, JNI_FALSE);
#endif
  pvz2_nimble_set_main_application_active(0);
  if (app_will_resign_active) app_will_resign_active(fake_env, activity);
  if (app_did_enter_background) app_did_enter_background(fake_env, activity);
#if !PVZ2_REFLOURISHED
  (void)app_will_become_foreground;
#endif
  opensles_shutdown();
  obb_close();
  egl_exit_context();
  crash_log_close_clean();
  if (R_SUCCEEDED(net_rc)) socketExit();
  if (R_SUCCEEDED(identity_rng_rc)) csrngExit();
  return 0;
}
