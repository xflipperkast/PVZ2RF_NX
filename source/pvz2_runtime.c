#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <fcntl.h>
#include <strings.h>
#include <switch.h>
#include <switch/applets/web.h>
#include <curl/curl.h>
#include <mbedtls/md5.h>

#include <sys/statvfs.h>

#include "config.h"
#include "software_keyboard.h"
#include "jni_runtime.h"
#include "bionic_libc.h"
#include "obb_archive.h"
#include "switch_platform.h"
#include "pvz2_runtime.h"
#include "runtime_support.h"

#define PVZ2_ENABLE_TOUCH_TRACE 0

extern int screen_width;
extern int screen_height;
extern void note_official_server_time(long long epoch,
                                      const char *date_header,
                                      const char *url);
extern int nimble_probe_native_component(const char *name, const char *stage);

#if PVZ2_REFLOURISHED

#define RF_ASSET_FD_CACHE_SLOTS 128u

typedef struct {
  char name[768];
  char path[800];
  uint64_t offset;
  uint64_t size;
  int used;
} RfAssetFdCacheEntry;

static RfAssetFdCacheEntry rf_asset_fd_cache[RF_ASSET_FD_CACHE_SLOTS];
static Mutex rf_asset_fd_cache_lock;
static volatile int rf_asset_fd_cache_init_state;

static uint32_t rf_asset_fd_hash(const char *text) {
  uint32_t hash = 2166136261u;
  for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; ++p) {
    unsigned char c = *p;
    if (c == '\\') c = '/';
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    hash ^= c;
    hash *= 16777619u;
  }
  return hash;
}

static void rf_asset_fd_cache_init(void) {
  int state = __atomic_load_n(&rf_asset_fd_cache_init_state, __ATOMIC_ACQUIRE);
  if (state == 2) return;
  int expected = 0;
  if (__atomic_compare_exchange_n(&rf_asset_fd_cache_init_state, &expected, 1,
                                  0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    mutexInit(&rf_asset_fd_cache_lock);
    __atomic_store_n(&rf_asset_fd_cache_init_state, 2, __ATOMIC_RELEASE);
    return;
  }
  while (__atomic_load_n(&rf_asset_fd_cache_init_state, __ATOMIC_ACQUIRE) != 2)
    __asm__ volatile("yield");
}

static int rf_asset_fd_cache_lookup(const char *name, char *path, size_t path_cap,
                                    uint64_t *offset, uint64_t *size) {
  if (!name || !*name || !path || !path_cap) return 0;
  rf_asset_fd_cache_init();
  const size_t slot = rf_asset_fd_hash(name) % RF_ASSET_FD_CACHE_SLOTS;
  mutexLock(&rf_asset_fd_cache_lock);
  const RfAssetFdCacheEntry *entry = &rf_asset_fd_cache[slot];
  const int hit = entry->used && !strcasecmp(entry->name, name);
  if (hit) {
    snprintf(path, path_cap, "%s", entry->path);
    if (offset) *offset = entry->offset;
    if (size) *size = entry->size;
  }
  mutexUnlock(&rf_asset_fd_cache_lock);
  return hit;
}

static void rf_asset_fd_cache_store(const char *name, const char *path,
                                    uint64_t offset, uint64_t size) {
  if (!name || !*name || !path || !*path) return;
  rf_asset_fd_cache_init();
  const size_t slot = rf_asset_fd_hash(name) % RF_ASSET_FD_CACHE_SLOTS;
  mutexLock(&rf_asset_fd_cache_lock);
  RfAssetFdCacheEntry *entry = &rf_asset_fd_cache[slot];
  snprintf(entry->name, sizeof(entry->name), "%s", name);
  snprintf(entry->path, sizeof(entry->path), "%s", path);
  entry->offset = offset;
  entry->size = size;
  entry->used = 1;
  mutexUnlock(&rf_asset_fd_cache_lock);
}
#endif

#if PVZ2_ENABLE_STARTUP_PROFILER
static u64 startup_profile_start_tick;
static u64 startup_profile_last_tick;
static int startup_profile_running;

static unsigned long long startup_profile_ticks_ms(u64 ticks) {
  const u64 hz = armGetSystemTickFreq();
  return hz ? (unsigned long long)(ticks * 1000u / hz) : 0;
}

#endif

void pvz2_startup_profile_begin(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  startup_profile_start_tick = armGetSystemTick();
  startup_profile_last_tick = startup_profile_start_tick;
  startup_profile_running = 1;
  (void)0;
#endif
}

int pvz2_startup_profile_active(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  return startup_profile_running;
#else
  return 0;
#endif
}

unsigned long long pvz2_startup_profile_elapsed_ms(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!startup_profile_start_tick) return 0;
  return startup_profile_ticks_ms(armGetSystemTick() - startup_profile_start_tick);
#else
  return 0;
#endif
}

void pvz2_startup_profile_mark(const char *name) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!startup_profile_running) return;
  const u64 now = armGetSystemTick();
  const unsigned long long total = startup_profile_ticks_ms(now - startup_profile_start_tick);
  const unsigned long long delta = startup_profile_ticks_ms(now - startup_profile_last_tick);
  startup_profile_last_tick = now;
  (void)0;
#else
  (void)name;
#endif
}

void pvz2_startup_profile_finish(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!startup_profile_running) return;
  (void)0;
  startup_profile_running = 0;
  (void)0;
#endif
}

static float s_graphics_view_scale_factor;

#if PVZ2_REFLOURISHED

#define RF_UI_ORIENTATION_LANDSCAPE_LEFT 3
static int s_rf_current_ui_orientation = RF_UI_ORIENTATION_LANDSCAPE_LEFT;
#endif

typedef struct {
  const char *locale;
  const char *language;
  const char *country;
} SwitchLocaleInfo;

static SwitchLocaleInfo get_switch_locale(void) {
  static SwitchLocaleInfo cached;
  static int initialized = 0;
  if (initialized) return cached;
  initialized = 1;

  cached.locale   = "en_US";
  cached.language = "en";
  cached.country  = "US";

  u64 lang_code = 0;
  SetLanguage set_lang = SetLanguage_ENUS;
  if (R_SUCCEEDED(setInitialize())) {
    if (R_SUCCEEDED(setGetSystemLanguage(&lang_code))) {
      if (R_SUCCEEDED(setMakeLanguage(lang_code, &set_lang))) {
        switch (set_lang) {
          case SetLanguage_JA:
            cached.locale = "ja_JP"; cached.language = "ja"; cached.country = "JP"; break;
          case SetLanguage_ENUS:
            cached.locale = "en_US"; cached.language = "en"; cached.country = "US"; break;
          case SetLanguage_FR:
            cached.locale = "fr_FR"; cached.language = "fr"; cached.country = "FR"; break;
          case SetLanguage_DE:
            cached.locale = "de_DE"; cached.language = "de"; cached.country = "DE"; break;
          case SetLanguage_IT:
            cached.locale = "it_IT"; cached.language = "it"; cached.country = "IT"; break;
          case SetLanguage_ES:
            cached.locale = "es_ES"; cached.language = "es"; cached.country = "ES"; break;
          case SetLanguage_ZHCN:
          case SetLanguage_ZHHANS:
            cached.locale = "zh_CN"; cached.language = "zh"; cached.country = "CN"; break;
          case SetLanguage_KO:
            cached.locale = "ko_KR"; cached.language = "ko"; cached.country = "KR"; break;
          case SetLanguage_NL:
            cached.locale = "nl_NL"; cached.language = "nl"; cached.country = "NL"; break;
          case SetLanguage_PT:
            cached.locale = "pt_PT"; cached.language = "pt"; cached.country = "PT"; break;
          case SetLanguage_RU:
            cached.locale = "ru_RU"; cached.language = "ru"; cached.country = "RU"; break;
          case SetLanguage_ZHTW:
          case SetLanguage_ZHHANT:
            cached.locale = "zh_TW"; cached.language = "zh"; cached.country = "TW"; break;
          case SetLanguage_ENGB:
            cached.locale = "en_GB"; cached.language = "en"; cached.country = "GB"; break;
          case SetLanguage_FRCA:
            cached.locale = "fr_CA"; cached.language = "fr"; cached.country = "CA"; break;
          case SetLanguage_ES419:
            cached.locale = "es_419"; cached.language = "es"; cached.country = "MX"; break;
          case SetLanguage_PTBR:
            cached.locale = "pt_BR"; cached.language = "pt"; cached.country = "BR"; break;
          default:
            break;
        }
      }
    }
    setExit();
  }
  (void)0;
  return cached;
}

typedef struct {
  u32 percent;
  int is_charging;
  int available;
} SwitchBatteryInfo;

static SwitchBatteryInfo get_switch_battery(void) {
  SwitchBatteryInfo info = { 100, 0, 0 };
  if (R_SUCCEEDED(psmInitialize())) {
    u32 pct = 0;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&pct))) {
      info.percent = pct > 100 ? 100 : pct;
      info.available = 1;
    }
    PsmChargerType charger = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&charger))) {
      info.is_charging = (charger != PsmChargerType_Unconnected);
    }
    psmExit();
  }
  return info;
}

typedef struct {
  u64 total_ram;
  u64 used_ram;
  u64 avail_ram;
} SwitchMemoryInfo;

static SwitchMemoryInfo get_switch_memory_info(void) {
  SwitchMemoryInfo mem = {
    .total_ram = 3ULL * 1024 * 1024 * 1024,
    .used_ram  = 512ULL * 1024 * 1024,
    .avail_ram = 2ULL * 1024 * 1024 * 1024,
  };

  u64 total = 0, used = 0;
  Result r1 = svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
  Result r2 = svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
  if (R_SUCCEEDED(r1) && total > 0) {
    mem.total_ram = total;
  }
  if (R_SUCCEEDED(r2)) {
    mem.used_ram = used;
  }
  if (mem.total_ram > mem.used_ram) {
    mem.avail_ram = mem.total_ram - mem.used_ram;
  } else {
    mem.avail_ram = 0;
  }
  return mem;
}

typedef struct {
  u64 block_size;
  u64 total_blocks;
  u64 free_blocks;
  u64 total_bytes;
  u64 free_bytes;
  int available;
} SwitchStorageInfo;

static SwitchStorageInfo get_switch_storage_info(void) {
  SwitchStorageInfo st = {
    .block_size = 4096,
    .total_blocks = 512 * 1024,
    .free_blocks = 512 * 1024,
    .total_bytes = 2ULL * 1024 * 1024 * 1024,
    .free_bytes = 2ULL * 1024 * 1024 * 1024,
    .available = 0,
  };

  struct statvfs vfs;
  const char *paths[] = { DATA_DIR, "sdmc:/", "/", NULL };
  for (int i = 0; paths[i]; i++) {
    if (statvfs(paths[i], &vfs) == 0 && vfs.f_blocks > 0) {
      st.block_size   = vfs.f_frsize ? (u64)vfs.f_frsize : (u64)vfs.f_bsize;
      st.total_blocks = (u64)vfs.f_blocks;
      st.free_blocks  = (u64)vfs.f_bavail;
      st.total_bytes  = st.total_blocks * st.block_size;
      st.free_bytes   = st.free_blocks * st.block_size;
      st.available    = 1;
      break;
    }
  }
  return st;
}

typedef struct {
  int is_connected;
  int android_net_type;
  const char *type_name;

  int nimble_ordinal;
} SwitchNetworkInfo;

static Mutex switch_network_mutex;
static int switch_network_initialized;
static Result switch_network_init_result;
static int switch_network_cache_valid;
static u64 switch_network_next_refresh_tick;
static SwitchNetworkInfo switch_network_cache = {
  .is_connected = 0,
  .android_net_type = -1,
  .type_name = "NONE",
  .nimble_ordinal = 1,
};

static jint nimble_log_threshold_level = PVZ2_NIMBLE_LOG_MIN_LEVEL;

static SwitchNetworkInfo get_switch_network_info(void) {
  const u64 now = armGetSystemTick();
  mutexLock(&switch_network_mutex);
  if (!switch_network_initialized) {
    switch_network_init_result = nifmInitialize(NifmServiceType_User);
    switch_network_initialized = 1;
  }

  if (!switch_network_cache_valid || now >= switch_network_next_refresh_tick) {
    SwitchNetworkInfo net = {
      .is_connected = 0,
      .android_net_type = -1,
      .type_name = "NONE",
      .nimble_ordinal = 1,
    };
    if (R_SUCCEEDED(switch_network_init_result)) {

      NifmInternetConnectionType conn_type = 0;
      NifmInternetConnectionStatus conn_status = 0;
      u32 wifi_strength = 0;
      if (R_SUCCEEDED(nifmGetInternetConnectionStatus(
              &conn_type, &wifi_strength, &conn_status)) &&
          conn_status == NifmInternetConnectionStatus_Connected) {
        net.is_connected = 1;

        net.nimble_ordinal = 3;
        if (conn_type == NifmInternetConnectionType_Ethernet) {
          net.android_net_type = 9;
          net.type_name = "ETHERNET";
        } else {
          net.android_net_type = 1;
          net.type_name = "WIFI";
        }
      }
    }
    switch_network_cache = net;
    switch_network_cache_valid = 1;
    const u64 hz = armGetSystemTickFreq();
    switch_network_next_refresh_tick = now +
        (hz * (u64)PVZ2_NETWORK_STATUS_CACHE_MS) / 1000u;
  }

  const SwitchNetworkInfo result = switch_network_cache;
  mutexUnlock(&switch_network_mutex);
  return result;
}

int pvz2_current_network_status(void) {
  const SwitchNetworkInfo net = get_switch_network_info();
#if PVZ2_REFLOURISHED

  return net.is_connected ? 2 : 0;
#else
  return net.android_net_type;
#endif
}

static int nimble_network_status_ordinal(void) {
  return get_switch_network_info().nimble_ordinal;
}

static const char *device_uuid(void) {
  static char uuid[37];
  if (uuid[0]) return uuid;

  FILE *file = fopen(DATA_DIR "/No_Backup/device_uuid", "rb");
  if (file) {
    const size_t size = fread(uuid, 1, 36, file);
    fclose(file);
    if (size == 36) {
      uuid[36] = 0;
      (void)0;
      return uuid;
    }
  }

  unsigned char bytes[16];
  if (R_FAILED(csrngGetRandomBytes(bytes, sizeof(bytes)))) {
    static const unsigned char fallback[16] =
        {0x53, 0x77, 0x69, 0x74, 0x63, 0x68, 0x50, 0x76,
         0x5a, 0x32, 0x4c, 0x6f, 0x63, 0x61, 0x6c, 0x31};
    memcpy(bytes, fallback, sizeof(bytes));
  }
  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;
  snprintf(uuid, sizeof(uuid),
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           (unsigned)bytes[0], (unsigned)bytes[1], (unsigned)bytes[2], (unsigned)bytes[3],
           (unsigned)bytes[4], (unsigned)bytes[5], (unsigned)bytes[6], (unsigned)bytes[7],
           (unsigned)bytes[8], (unsigned)bytes[9], (unsigned)bytes[10], (unsigned)bytes[11],
           (unsigned)bytes[12], (unsigned)bytes[13], (unsigned)bytes[14], (unsigned)bytes[15]);
  file = fopen(DATA_DIR "/No_Backup/device_uuid", "wb");
  if (file) {
    fwrite(uuid, 1, 36, file);
    fclose(file);
  }
  (void)0;
  return uuid;
}

const char *pvz2_device_uuid(void) {
  return device_uuid();
}

static int stock_generate_uuid_v4(char out[37], const char *caller) {
  unsigned char bytes[16];
  if (!out) return 0;
  out[0] = 0;
  const Result rc = csrngGetRandomBytes(bytes, sizeof(bytes));
  if (R_FAILED(rc)) {
    (void)0;
    return 0;
  }

  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;
  snprintf(out, 37,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           (unsigned)bytes[0], (unsigned)bytes[1], (unsigned)bytes[2], (unsigned)bytes[3],
           (unsigned)bytes[4], (unsigned)bytes[5], (unsigned)bytes[6], (unsigned)bytes[7],
           (unsigned)bytes[8], (unsigned)bytes[9], (unsigned)bytes[10], (unsigned)bytes[11],
           (unsigned)bytes[12], (unsigned)bytes[13], (unsigned)bytes[14], (unsigned)bytes[15]);
  (void)caller;
  return 1;
}

static const char *game_version(void) {
  return GAME_VERSION;
}

static int game_version_code(void) {
  const char *number = OBB_NAME;
  if (!strncmp(number, "main.", 5)) number += 5;
  return (int)strtol(number, NULL, 10);
}

static jboolean remove_private_data(jobject argument) {
  const char *name = jni_cstr(argument);
  char path[768];
  if (!name || !*name || strstr(name, "..") || strchr(name, ':')) return JNI_FALSE;
  if (name[0] == '/') snprintf(path, sizeof(path), DATA_DIR "%s", name);
  else snprintf(path, sizeof(path), DATA_DIR "/%s", name);

  unsigned files_removed = 0;
  unsigned dirs_removed = 0;
  const int rc = remove_private_tree_fake(path, &files_removed, &dirs_removed);
  (void)0;
  return rc == 0 ? JNI_TRUE : JNI_FALSE;
}

static int parse_args(const char *sig, va_list ap, jvalue *argv, int cap) {
  const char *p = sig;
  if (*p == '(') p++;
  int n = 0;
  while (*p && *p != ')' && n < cap) {
    switch (*p) {
      case 'Z': case 'B': case 'C': case 'S': case 'I':
        argv[n].i = va_arg(ap, int); p++; break;
      case 'J': argv[n].j = va_arg(ap, long long); p++; break;
      case 'F': argv[n].f = (float)va_arg(ap, double); p++; break;
      case 'D': argv[n].d = va_arg(ap, double); p++; break;
      case 'L':
        argv[n].l = va_arg(ap, void *);
        while (*p && *p != ';') p++;
        if (*p) p++;
        break;
      case '[':
        argv[n].l = va_arg(ap, void *); p++;
        if (*p == 'L') { while (*p && *p != ';') p++; if (*p) p++; }
        else if (*p) p++;
        break;
      default: p++; continue;
    }
    n++;
  }
  return n;
}

static jvalue typed_default(const char *sig) {
  jvalue r; r.j = 0;
  const char *ret = strrchr(sig, ')');
  const char type = ret ? ret[1] : 'V';
  if (type == 'L') {
    if (!strncmp(ret + 1, "Ljava/lang/String;", 18)) {
      r.l = jni_make_string("");
    } else {
      const char *class_name = ret + 2;
      const char *end = strchr(class_name, ';');
      char cls[128] = "java/lang/Object";
      if (end && (size_t)(end - class_name) < sizeof(cls)) {
        memcpy(cls, class_name, (size_t)(end - class_name));
        cls[end - class_name] = 0;
      }
      r.l = jni_make_object_class(cls);
    }
  } else if (type == '[') {
    r.l = jni_make_object();
  }
  return r;
}

static int has(const char *s, const char *part) { return strstr(s, part) != NULL; }

static void md5_direct_buffers(jobject input, jobject output) {
  int input_length = 0, output_length = 0;
  const unsigned char *source = jni_buffer_data(input, &input_length);
  unsigned char *digest = jni_buffer_data(output, &output_length);
  if (!source || input_length < 0 || !digest || output_length < 16) {
    (void)0;
    return;
  }
  (void)mbedtls_md5_ret(source, (size_t)input_length, digest);
}

static void put_bytes(unsigned char *dst, const void *value, size_t size) {
  memcpy(dst, value, size);
}

typedef struct {
  const char *callback;
  jobject self;
  jlong argument;
  int boolean_argument;
  const void *data;
  int data_length;
  int status;

  void *data_owner;
} PendingJavaCallback;

#define MAX_PENDING_JAVA_CALLBACKS 64
static PendingJavaCallback pending_callbacks[MAX_PENDING_JAVA_CALLBACKS];
static int pending_callback_count;

static Mutex pending_callback_mutex;

static void queue_java_callback(const char *callback, jobject self,
                                jlong argument);

typedef struct {
  jobject self;
  jlong callback;
  u64 due_tick;
  double delay_ms;
  int active;
} ScheduledJavaTimer;

#define MAX_SCHEDULED_JAVA_TIMERS 32
static ScheduledJavaTimer scheduled_java_timers[MAX_SCHEDULED_JAVA_TIMERS];
static Mutex scheduled_java_timer_mutex;

static u64 timer_delay_to_ticks(const char *sig, const jvalue *argv,
                                double *delay_ms_out) {
  double delay_ms = 0.0;
  if (sig && sig[0] == '(') {
    switch (sig[1]) {
      case 'D': delay_ms = argv[0].d * 1000.0; break;
      case 'F': delay_ms = (double)argv[0].f * 1000.0; break;
      case 'I': delay_ms = argv[0].i; break;
      case 'J': delay_ms = (double)argv[0].j; break;
      default:  delay_ms = 0.0; break;
    }
  } else {
    delay_ms = (double)argv[0].j;
  }

  if (delay_ms < 0.0) delay_ms = 0.0;
  if (delay_ms > 86400000.0) delay_ms = 86400000.0;
  if (delay_ms_out) *delay_ms_out = delay_ms;

  const u64 hz = armGetSystemTickFreq();
  const double ticks = delay_ms * (double)hz / 1000.0;
  return ticks > (double)UINT64_MAX ? UINT64_MAX : (u64)ticks;
}

static int schedule_java_timer(jobject self, jlong callback, const char *sig,
                               const jvalue *argv) {
  double delay_ms = 0.0;
  const u64 delay_ticks = timer_delay_to_ticks(sig, argv, &delay_ms);
  const u64 due = armGetSystemTick() + delay_ticks;
  int slot = -1;

  mutexLock(&scheduled_java_timer_mutex);
  for (int i = 0; i < MAX_SCHEDULED_JAVA_TIMERS; ++i) {
    if (!scheduled_java_timers[i].active) { slot = i; break; }
  }
  if (slot >= 0) {
    scheduled_java_timers[slot] = (ScheduledJavaTimer){
        .self = self, .callback = callback, .due_tick = due,
        .delay_ms = delay_ms, .active = 1};
  }
  mutexUnlock(&scheduled_java_timer_mutex);

  if (slot < 0) {
    (void)0;
    return 0;
  }

  return 1;
}

void pvz2_release_startup_wait_timer(void) {
  static int attempted;
  if (attempted) return;
  attempted = 1;

  const u64 now = armGetSystemTick();
  int selected = -1;
  u64 earliest_due = UINT64_MAX;

  mutexLock(&scheduled_java_timer_mutex);
  for (int i = 0; i < MAX_SCHEDULED_JAVA_TIMERS; ++i) {
    const ScheduledJavaTimer *timer = &scheduled_java_timers[i];
    if (!timer->active || timer->delay_ms < 9000.0 ||
        timer->delay_ms > 11000.0 || (s64)(timer->due_tick - now) <= 0)
      continue;
    if (timer->due_tick < earliest_due) {
      earliest_due = timer->due_tick;
      selected = i;
    }
  }
  if (selected >= 0) {
    ScheduledJavaTimer *timer = &scheduled_java_timers[selected];
    timer->due_tick = now;
  }
  mutexUnlock(&scheduled_java_timer_mutex);
}

static void java_store_pump_deferred_save(void);

static void pump_java_timers(void) {
  java_store_pump_deferred_save();
  ScheduledJavaTimer due[MAX_SCHEDULED_JAVA_TIMERS];
  int due_count = 0;
  const u64 now = armGetSystemTick();

  mutexLock(&scheduled_java_timer_mutex);
  for (int i = 0; i < MAX_SCHEDULED_JAVA_TIMERS; ++i) {
    ScheduledJavaTimer *timer = &scheduled_java_timers[i];
    if (!timer->active) continue;

    if ((s64)(now - timer->due_tick) < 0) continue;
    due[due_count++] = *timer;
    *timer = (ScheduledJavaTimer){0};
  }
  mutexUnlock(&scheduled_java_timer_mutex);

  for (int i = 0; i < due_count; ++i) {
    queue_java_callback("onTimerEvent", due[i].self, due[i].callback);
  }
}

static int enqueue_pending_callback(PendingJavaCallback callback) {
  int queued = 0;
  mutexLock(&pending_callback_mutex);
  if (pending_callback_count < MAX_PENDING_JAVA_CALLBACKS) {
    pending_callbacks[pending_callback_count++] = callback;
    queued = 1;
  }
  mutexUnlock(&pending_callback_mutex);
  if (!queued)
    (void)0;
  return queued;
}

static int enqueue_pending_callback_batch(const PendingJavaCallback *callbacks, int count) {
  if (!callbacks || count <= 0 || count > MAX_PENDING_JAVA_CALLBACKS) return 0;
  int queued = 0;
  mutexLock(&pending_callback_mutex);
  if (pending_callback_count <= MAX_PENDING_JAVA_CALLBACKS - count) {
    memcpy(&pending_callbacks[pending_callback_count], callbacks,
           (size_t)count * sizeof(*callbacks));
    pending_callback_count += count;
    queued = 1;
  }
  mutexUnlock(&pending_callback_mutex);
  if (!queued) (void)0;
  return queued;
}

static void release_pending_callback_payload(PendingJavaCallback *callback) {
  if (!callback) return;
  if (callback->data_owner)
    free(callback->data_owner);
  else if (callback->data)
    free((void *)callback->data);
  callback->data = NULL;
  callback->data_owner = NULL;
}

static volatile int catalog_refresh_requested;
static volatile int catalog_http_start_pending;
static volatile int catalog_http_in_flight;
static volatile int catalog_refresh_ready_flag;
static volatile int catalog_refresh_failed_flag;
static jobject catalog_items;
static jobject catalog_empty_items;
static jobject catalog_local_bootstrap_items;
static char synergy_product_url[1024];
static char director_sell_id[64];
static char director_product_id[64];

static volatile int synergy_direction_pending;
static volatile int synergy_direction_in_flight;
static volatile int synergy_direction_ready;
static volatile int synergy_device_id_pending;
static volatile int synergy_device_id_in_flight;
static volatile int synergy_device_id_done;
static int synergy_cache_blocked;
static int synergy_bootstrap_cache_ready;
static char synergy_session_id[33];
static char synergy_hw_id[64];
static char synergy_bootstrap_sell_id[64];
static char synergy_user_url[1024];
static char synergy_ea_device_id[256];
static volatile int synergy_anon_pending;
static volatile int synergy_anon_in_flight;
static volatile int synergy_anon_done;
static volatile int synergy_environment_live;
static volatile int synergy_update_in_progress;
static volatile int synergy_id_manager_startup_seen;
static int synergy_main_application_active;
static char synergy_anonymous_id[256];
static char synergy_id_manager_anonymous_id[256];
static char synergy_current_id[256];
static char synergy_authenticator[160];
static char *synergy_direction_json;
static size_t synergy_direction_json_length;
static long long synergy_direction_timestamp_ms;
static char synergy_direction_language[32];

static void publish_empty_catalog_result(const char *reason) {
  if (!catalog_empty_items)
    catalog_empty_items = jni_make_catalog_list(NULL, 0);
  catalog_items = catalog_empty_items;
  catalog_refresh_ready_flag = 1;
  catalog_refresh_failed_flag = 0;
  (void)reason;
}

static void publish_local_bootstrap_catalog(const char *reason) {
  if (!catalog_local_bootstrap_items) {
    char sku[160];
    snprintf(sku, sizeof(sku), PVZ2_PACKAGE_NAME ".switch.bootstrap%s%s",
             director_product_id[0] ? "." : "",
             director_product_id[0] ? director_product_id : "");

    const JniCatalogItem bootstrap = {
      .sku = sku,
      .sell_id = director_sell_id[0] ? director_sell_id : "865536",
      .title = "Switch Local Catalog",
      .description = "Local compatibility catalog bootstrap",
      .formatted_price = "$0.00",
      .metadata_url = "",
      .price = 0.0f,
      .item_type = 1,
      .is_free = 1,
    };
    catalog_local_bootstrap_items = jni_make_catalog_list(&bootstrap, 1);
  }

  if (!catalog_local_bootstrap_items) {
    publish_empty_catalog_result("local bootstrap allocation failed");
    return;
  }

  catalog_items = catalog_local_bootstrap_items;
  catalog_refresh_ready_flag = 1;
  catalog_refresh_failed_flag = 0;
  (void)reason;
}

void pvz2_catalog_refresh_requested(void) {

  catalog_refresh_requested = 1;
  catalog_http_start_pending = 0;
  catalog_http_in_flight = 0;
  synergy_product_url[0] = 0;
  publish_local_bootstrap_catalog("Switch offline catalog");
}

int pvz2_take_catalog_refresh_request(void) {
  if (!catalog_refresh_requested) return 0;
  catalog_refresh_requested = 0;
  return 1;
}

int pvz2_catalog_refresh_ready(void) {
  return catalog_refresh_ready_flag != 0;
}

int pvz2_catalog_refresh_failed(void) {
  return catalog_refresh_failed_flag != 0;
}

int pvz2_catalog_item_count(void) {
  return catalog_items && catalog_refresh_ready_flag ?
      jni_list_length(catalog_items) : -1;
}

static void queue_java_callback(const char *callback, jobject self, jlong argument) {
  (void)enqueue_pending_callback(
      (PendingJavaCallback){
          .callback = callback, .self = self, .argument = argument,
          .boolean_argument = -1, .data = NULL, .data_length = 0,
          .status = 0});
}

static void queue_java_bool_callback(const char *callback, jobject self,
                                     jlong argument, jboolean value) {
  (void)enqueue_pending_callback(
      (PendingJavaCallback){
          .callback = callback, .self = self, .argument = argument,
          .boolean_argument = value, .data = NULL, .data_length = 0,
          .status = 0});
}

static void queue_java_string_callback(const char *callback, jobject self,
                                       jlong argument, const char *value) {
  char *copy = strdup(value ? value : "");
  if (!copy) return;
  PendingJavaCallback pending = {
      .callback = callback, .self = self, .argument = argument,
      .boolean_argument = -2, .data = copy, .data_length = 0, .status = 0};
  if (!enqueue_pending_callback(pending)) free(copy);
}

static void persist_consent_age(long age, long birth_year, long birth_month);
static int reuse_persisted_consent_age(jobject self, jlong callback);

static long parse_decimal_strict(const char *text) {
  if (!text || !text[0]) return -1;
  char *end = NULL;
  const long value = strtol(text, &end, 10);
  return (end && *end == '\0') ? value : -1;
}

static int json_int_or_default(const char *json, const char *key, int fallback) {
  if (!json || !key) return fallback;
  const char *hit = strstr(json, key);
  if (!hit) return fallback;
  hit = strchr(hit, ':');
  if (!hit) return fallback;
  while (*++hit && isspace((unsigned char)*hit)) {}
  char *end = NULL;
  long value = strtol(hit, &end, 10);
  if (end == hit || value < 0 || value > 120) return fallback;
  return (int)value;
}

static void load_consent_age_thresholds(int *age_gate_age, int *teen_age) {
  int gate = 16;
  int teen = 18;
  char json[2048] = {0};
  FILE *file = fopen(DATA_DIR "/consentformMeta.json", "rb");
  if (file) {
    const size_t got = fread(json, 1, sizeof(json) - 1, file);
    fclose(file);
    json[got] = '\0';
    gate = json_int_or_default(json, "\"ageGateAge\"", gate);
    teen = json_int_or_default(json, "\"teenAge\"", teen);
  }
  if (gate < 1 || gate > 120) gate = 16;
  if (teen < gate || teen > 120) teen = 18;
  if (age_gate_age) *age_gate_age = gate;
  if (teen_age) *teen_age = teen;
}

static Result show_dob_number(char *output, size_t output_size,
                              const char *header, const char *subtext,
                              const char *guide, int min_len, int max_len) {
  if (!output || output_size == 0) return (Result)1;
  output[0] = '\0';
  SwkbdConfig keyboard;
  Result rc = swkbdCreate(&keyboard, 0);
  if (R_SUCCEEDED(rc)) {
    swkbdConfigMakePresetDefault(&keyboard);
    swkbdConfigSetType(&keyboard, SwkbdType_NumPad);
    swkbdConfigSetHeaderText(&keyboard, header);
    swkbdConfigSetSubText(&keyboard, subtext);
    swkbdConfigSetGuideText(&keyboard, guide);
    swkbdConfigSetStringLenMin(&keyboard, (u32)min_len);
    swkbdConfigSetStringLenMax(&keyboard, (u32)max_len);
    swkbdConfigSetBlurBackground(&keyboard, true);
    rc = swkbdShow(&keyboard, output, output_size);
    swkbdClose(&keyboard);
  }
  return rc;
}

static void show_consent_age(jobject self, jlong callback) {

  if (reuse_persisted_consent_age(self, callback))
    return;

  time_t now = time(NULL);
  struct tm current = {0};
  if (!localtime_r(&now, &current)) {
    current.tm_year = 126;
    current.tm_mon = 7;
  }
  const long current_year = (long)current.tm_year + 1900;
  const long current_month = (long)current.tm_mon + 1;

  char year_input[8] = "";
  Result rc = show_dob_number(year_input, sizeof(year_input),
                              "Date of birth - Year",
                              "Enter your birth year. Example: 2004",
                              "YYYY", 4, 4);
  const long birth_year = R_SUCCEEDED(rc) ? parse_decimal_strict(year_input) : -1;
  if (birth_year < current_year - 120 || birth_year > current_year) {
    queue_java_string_callback("onShowConsentComplete", self, callback, "{}");
    return;
  }

  char month_subtext[96];
  snprintf(month_subtext, sizeof(month_subtext),
           "Birth year: %ld. Enter birth month (1-12).", birth_year);
  char month_input[4] = "";
  rc = show_dob_number(month_input, sizeof(month_input),
                       "Date of birth - Month", month_subtext,
                       "MM", 1, 2);
  const long birth_month = R_SUCCEEDED(rc) ? parse_decimal_strict(month_input) : -1;
  if (birth_month < 1 || birth_month > 12 ||
      (birth_year == current_year && birth_month > current_month)) {
    queue_java_string_callback("onShowConsentComplete", self, callback, "{}");
    return;
  }

  long age = current_year - birth_year;
  if (current_month < birth_month) age--;
  if (age < 0 || age > 120) {
    queue_java_string_callback("onShowConsentComplete", self, callback, "{}");
    return;
  }

  int age_gate_age = 16;
  int teen_age = 18;
  load_consent_age_thresholds(&age_gate_age, &teen_age);
  const int under_age = age < age_gate_age;
  const int teen = age >= age_gate_age && age < teen_age;

  persist_consent_age(age, birth_year, birth_month);

  char result[160];
  snprintf(result, sizeof(result),
           "{\"age\":%ld,\"underAge\":%s,\"teen\":%s,\"underAgeUser\":%s,\"teenUser\":%s}",
           age, under_age ? "true" : "false", teen ? "true" : "false",
           under_age ? "true" : "false", teen ? "true" : "false");
  queue_java_string_callback("onShowConsentComplete", self, callback, result);
}

static void queue_java_data_callback(const char *callback, jobject self,
                                     jlong argument, const void *data, int len) {
  if (len < 0) return;
  void *copy = NULL;
  if (data && len > 0) {
    copy = malloc((size_t)len);
    if (!copy) return;
    memcpy(copy, data, (size_t)len);
  }
  PendingJavaCallback pending = {
      .callback = callback, .self = self, .argument = argument,
      .boolean_argument = -1, .data = copy, .data_length = len, .status = 0};
  if (!enqueue_pending_callback(pending)) free(copy);
}

#if PVZ2_REFLOURISHED

static int queue_java_http_cached_sequence_take(jobject self, jlong argument,
                                                const void *data, int len,
                                                void *owner) {
  if (len < 0 || (len > 0 && (!data || !owner))) { free(owner); return 0; }
  PendingJavaCallback sequence[3] = {
    {.callback="HttpReceivedResponse", .self=self, .argument=argument,
     .boolean_argument=-1, .data=NULL, .data_length=0, .status=0},
    {.callback="HttpReceivedData", .self=self, .argument=argument,
     .boolean_argument=-1, .data=data, .data_length=len, .status=0, .data_owner=owner},
    {.callback="HttpTransactionComplete", .self=self, .argument=argument,
     .boolean_argument=-1, .data=NULL, .data_length=0, .status=0}
  };
  if (enqueue_pending_callback_batch(sequence, 3)) return 1;
  free(owner);
  return 0;
}
#endif

static void queue_java_http_callback(jobject self, jlong argument, int status,
                                     const void *data, int len) {
  if (len < 0) return;
  void *copy = NULL;
  if (len > 0) {
    copy = malloc((size_t)len);
    if (!copy) return;
    memcpy(copy, data, (size_t)len);
  }
  PendingJavaCallback pending =
      {"onHTTPResponse", self, argument, -3, copy, len, status};
  if (!enqueue_pending_callback(pending)) free(copy);
}

static void queue_java_download_callback(jobject self, jlong callback,
                                         int status, const char *path) {
  char *copy = strdup(path ? path : "");
  if (!copy) return;
  PendingJavaCallback pending =
      {"onDownloadResponse", self, callback, -5, copy, 0, status};
  if (!enqueue_pending_callback(pending)) free(copy);
}

static void dispatch_java_callbacks(void) {
  PendingJavaCallback callbacks[MAX_PENDING_JAVA_CALLBACKS];
  int count = 0;

  mutexLock(&pending_callback_mutex);
  count = pending_callback_count;
  if (count > 0)
    memcpy(callbacks, pending_callbacks, (size_t)count * sizeof(*callbacks));
  pending_callback_count = 0;
  mutexUnlock(&pending_callback_mutex);

  for (int i = 0; i < count; i++) {
    PendingJavaCallback *callback = &callbacks[i];
    void *native = jni_registered(callback->callback);
    if (!native) {
      (void)0;
      release_pending_callback_payload(callback);
      continue;
    }

    (void)0;
    if (callback->boolean_argument >= 0) {
      ((void (*)(JNIEnv, jobject, jlong, jboolean))native)(
          fake_env, callback->self, callback->argument,
          callback->boolean_argument);
    } else if (callback->boolean_argument == -2) {
      jstring value = jni_make_string((const char *)callback->data);
      ((void (*)(JNIEnv, jobject, jlong, jstring))native)(
          fake_env, callback->self, callback->argument, value);
      jni_free_wrapper(value);
    } else if (callback->boolean_argument == -3) {
      jbyteArray data = jni_make_bytearray_copy(callback->data,
                                                callback->data_length);
      jobject headers = jni_make_object_class("java/util/HashMap");
      ((void (*)(JNIEnv, jobject, jlong, jint, jbyteArray, jobject))native)(
          fake_env, callback->self, callback->argument, callback->status, data,
          headers);
      jni_free_wrapper(data);
      jni_free_wrapper(headers);
    } else if (callback->boolean_argument == -5) {
      jstring path = jni_make_string((const char *)callback->data);
      ((void (*)(JNIEnv, jobject, jlong, jint, jstring))native)(
          fake_env, callback->self, callback->argument, callback->status, path);
      jni_free_wrapper(path);
    } else if (callback->data) {
      jbyteArray bytes = jni_make_bytearray_copy(callback->data,
                                                 callback->data_length);
      ((void (*)(JNIEnv, jobject, jlong, jbyteArray, jint))native)(
          fake_env, callback->self, callback->argument, bytes,
          callback->data_length);
      jni_free_wrapper(bytes);
    } else {
      ((void (*)(JNIEnv, jobject, jlong))native)(
          fake_env, callback->self, callback->argument);
    }
    release_pending_callback_payload(callback);
  }
}

typedef struct {
  unsigned char *data;
  size_t size;
  size_t capacity;
} HttpBuffer;

static int http_response_header_copy(const HttpBuffer *headers,
                                     const char *name,
                                     char *out, size_t out_size) {
  if (!headers || !headers->data || !headers->size || !name || !*name ||
      !out || out_size < 2)
    return 0;
  const size_t name_len = strlen(name);
  const char *p = (const char *)headers->data;
  const char *const end = p + headers->size;
  int found = 0;
  out[0] = 0;
  while (p < end) {
    const char *line_end = p;
    while (line_end < end && *line_end != '\n') ++line_end;
    const char *value = p;
    const char *colon = NULL;
    for (const char *q = p; q < line_end; ++q) {
      if (*q == ':') { colon = q; break; }
    }
    if (colon && (size_t)(colon - p) == name_len &&
        !strncasecmp(p, name, name_len)) {
      value = colon + 1;
      while (value < line_end && (*value == ' ' || *value == '\t')) ++value;
      const char *value_end = line_end;
      while (value_end > value &&
             (value_end[-1] == '\r' || value_end[-1] == ' ' ||
              value_end[-1] == '\t'))
        --value_end;
      size_t length = (size_t)(value_end - value);
      if (length >= out_size) length = out_size - 1;
      memcpy(out, value, length);
      out[length] = 0;
      found = 1;
    }
    p = line_end < end ? line_end + 1 : end;
  }
  return found;
}

static const char *bootstrap_ipv4(const char *host) {
  size_t length = strlen(host);
  while (length && host[length - 1] == '.') --length;

  if (length == sizeof("pvz2-live.ecs.popcap.com") - 1 &&
      !strncasecmp(host, "pvz2-live.ecs.popcap.com", length)) return "23.210.17.131";
  if (length == sizeof("prd1.personalization.centech.glulive.com") - 1 &&
      !strncasecmp(host, "prd1.personalization.centech.glulive.com", length))
    return "23.76.204.156";

  if (length == sizeof("prd1.cdn.pengine.revtech.glulive.com") - 1 &&
      !strncasecmp(host, "prd1.cdn.pengine.revtech.glulive.com", length))
    return "2.16.106.13";

  if (length == sizeof("pvz2.prod.gems.gluops.com") - 1 &&
      !strncasecmp(host, "pvz2.prod.gems.gluops.com", length))
    return "34.196.244.66";
  if (length == sizeof("syn-dir.sn.eamobile.com") - 1 &&
      !strncasecmp(host, "syn-dir.sn.eamobile.com", length))
    return "52.5.25.187";

  if (length == sizeof("gpis-prod.revtech.glulive.com") - 1 &&
      !strncasecmp(host, "gpis-prod.revtech.glulive.com", length))
    return "3.211.47.68";
  return NULL;
}

static uint16_t dns_read_u16(const unsigned char *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static int dns_skip_name(const unsigned char *packet, size_t packet_size, size_t *offset) {
  size_t pos = *offset;
  size_t labels = 0;
  while (pos < packet_size) {
    unsigned char n = packet[pos++];
    if (n == 0) {
      *offset = pos;
      return 1;
    }
    if ((n & 0xc0) == 0xc0) {
      if (pos >= packet_size) return 0;
      *offset = pos + 1;
      return 1;
    }
    if ((n & 0xc0) != 0 || n > 63 || pos + n > packet_size) return 0;
    pos += n;
    if (++labels > 127) return 0;
  }
  return 0;
}

static int dns_query_ipv4_server(const char *host, uint32_t server_be,
                                 struct in_addr *address) {
  unsigned char query[512];
  unsigned char reply[1500];
  memset(query, 0, sizeof(query));

  static uint16_t s_dns_id = 0x4e58;
  uint16_t id = ++s_dns_id;
  query[0] = (unsigned char)(id >> 8);
  query[1] = (unsigned char)id;
  query[2] = 0x01;
  query[5] = 0x01;

  size_t q = 12;
  const char *label = host;
  for (const char *p = host;; ++p) {
    if (*p != '.' && *p != '\0') continue;
    size_t len = (size_t)(p - label);
    if (!len || len > 63 || q + 1 + len + 5 > sizeof(query)) return 0;
    query[q++] = (unsigned char)len;
    memcpy(query + q, label, len);
    q += len;
    if (!*p) break;
    label = p + 1;
  }
  query[q++] = 0;
  query[q++] = 0; query[q++] = 1;
  query[q++] = 0; query[q++] = 1;

  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return 0;

  struct timeval tv;
  tv.tv_sec = 1;
  tv.tv_usec = 0;
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = (uint16_t)((53u << 8) | (53u >> 8));
  dst.sin_addr.s_addr = server_be;

  ssize_t sent = sendto(fd, query, q, 0, (struct sockaddr *)&dst, sizeof(dst));
  if (sent != (ssize_t)q) {
    close(fd);
    return 0;
  }
  ssize_t got = recvfrom(fd, reply, sizeof(reply), 0, NULL, NULL);
  close(fd);
  if (got < 12) return 0;

  size_t n = (size_t)got;
  if (dns_read_u16(reply) != id || !(reply[2] & 0x80) || (reply[3] & 0x0f) != 0)
    return 0;

  uint16_t qd = dns_read_u16(reply + 4);
  uint16_t an = dns_read_u16(reply + 6);
  uint16_t ns = dns_read_u16(reply + 8);
  uint16_t ar = dns_read_u16(reply + 10);
  size_t off = 12;

  for (uint16_t i = 0; i < qd; ++i) {
    if (!dns_skip_name(reply, n, &off) || off + 4 > n) return 0;
    off += 4;
  }

  unsigned total = (unsigned)an + (unsigned)ns + (unsigned)ar;
  for (unsigned i = 0; i < total; ++i) {
    if (!dns_skip_name(reply, n, &off) || off + 10 > n) return 0;
    uint16_t type = dns_read_u16(reply + off);
    uint16_t klass = dns_read_u16(reply + off + 2);
    uint16_t rdlen = dns_read_u16(reply + off + 8);
    off += 10;
    if (off + rdlen > n) return 0;
    if (type == 1 && klass == 1 && rdlen == 4) {
      memcpy(&address->s_addr, reply + off, 4);
      return 1;
    }
    off += rdlen;
  }
  return 0;
}

static int dns_public_ipv4(const char *host, struct in_addr *address) {

  static const unsigned char servers[][4] = {{1,1,1,1}, {8,8,8,8}};
  for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]); ++i) {
    uint32_t server_be;
    memcpy(&server_be, servers[i], sizeof(server_be));
    if (dns_query_ipv4_server(host, server_be, address)) return 1;
  }
  return 0;
}

static int parse_ipv4(const char *text, struct in_addr *address) {
  unsigned char octets[4];
  for (int i = 0; i < 4; i++) {
    unsigned value = 0;
    if (*text < '0' || *text > '9') return 0;
    do {
      value = value * 10 + (unsigned)(*text++ - '0');
      if (value > 255) return 0;
    } while (*text >= '0' && *text <= '9');
    octets[i] = (unsigned char)value;
    if (i != 3) {
      if (*text++ != '.') return 0;
    }
  }
  if (*text) return 0;
  memcpy(&address->s_addr, octets, sizeof(octets));
  return 1;
}

#define BIONIC_AF_UNSPEC 0
#define BIONIC_AF_INET   2
#define BIONIC_AF_INET6  10

#define BIONIC_EAI_FAMILY  5
#define BIONIC_EAI_MEMORY  6
#define BIONIC_EAI_NONAME  8
#define BIONIC_EAI_SERVICE 9

typedef struct {
  uint16_t sin_family;
  uint16_t sin_port;
  uint32_t sin_addr;
  unsigned char sin_zero[8];
} BionicSockaddrIn;

typedef struct {
  uint16_t sin6_family;
  uint16_t sin6_port;
  uint32_t sin6_flowinfo;
  unsigned char sin6_addr[16];
  uint32_t sin6_scope_id;
} BionicSockaddrIn6;

typedef struct BionicAddrinfo {
  int ai_flags;
  int ai_family;
  int ai_socktype;
  int ai_protocol;
  uint32_t ai_addrlen;
  char *ai_canonname;
  void *ai_addr;
  struct BionicAddrinfo *ai_next;
} BionicAddrinfo;

_Static_assert(sizeof(BionicSockaddrIn) == 16,
               "Bionic sockaddr_in must be 16 bytes");
_Static_assert(sizeof(BionicSockaddrIn6) == 28,
               "Bionic sockaddr_in6 must be 28 bytes");
_Static_assert(offsetof(BionicAddrinfo, ai_canonname) == 24,
               "Bionic addrinfo ai_canonname offset");
_Static_assert(offsetof(BionicAddrinfo, ai_addr) == 32,
               "Bionic addrinfo ai_addr offset");
_Static_assert(sizeof(BionicAddrinfo) == 48,
               "Bionic AArch64 addrinfo must be 48 bytes");

int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result) {
  if (!result || !node) return EAI_NONAME;
  *result = NULL;
  (void)0;
  if (hints && hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET)
    return EAI_FAMILY;

  struct in_addr address;
  const char *target = bootstrap_ipv4(node);
  char dynamic_target[16];
  if (target) {
    if (!parse_ipv4(target, &address)) return EAI_NONAME;
  } else {
    (void)0;
    if (!dns_public_ipv4(node, &address)) {
      (void)0;
      return EAI_NONAME;
    }
    const unsigned char *b = (const unsigned char *)&address.s_addr;
    snprintf(dynamic_target, sizeof(dynamic_target), "%u.%u.%u.%u",
             (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3]);
    target = dynamic_target;
    (void)0;
  }

  unsigned long port = 0;
  if (service && *service) {
    char *end = NULL;
    port = strtoul(service, &end, 10);
    if (!end || *end || port > 65535) return EAI_SERVICE;
  }
  struct addrinfo *info = calloc(1, sizeof(*info));
  struct sockaddr_in *socket_address = calloc(1, sizeof(*socket_address));
  if (!info || !socket_address) {
    free(info);
    free(socket_address);
    return EAI_MEMORY;
  }
  socket_address->sin_family = AF_INET;
  socket_address->sin_port = (uint16_t)((port << 8) | (port >> 8));
  socket_address->sin_addr = address;
  info->ai_family = AF_INET;
  info->ai_socktype = hints ? hints->ai_socktype : 0;
  info->ai_protocol = hints ? hints->ai_protocol : 0;
  info->ai_addrlen = sizeof(*socket_address);
  info->ai_addr = (struct sockaddr *)socket_address;
  *result = info;
  (void)0;
  return 0;
}

void __wrap_freeaddrinfo(struct addrinfo *info) {
  while (info) {
    struct addrinfo *next = info->ai_next;
    free(info->ai_addr);
    free(info->ai_canonname);
    free(info);
    info = next;
  }
}

int bionic_getaddrinfo_fake(const char *node, const char *service, const struct addrinfo *hints_host,
                       struct addrinfo **result_host) {
  const BionicAddrinfo *hints = (const BionicAddrinfo *)(const void *)hints_host;
  BionicAddrinfo **result = (BionicAddrinfo **)(void *)result_host;
  if (!result || !node) return BIONIC_EAI_NONAME;
  *result = NULL;

  const int family = hints ? hints->ai_family : BIONIC_AF_UNSPEC;
  (void)0;
  if (family != BIONIC_AF_UNSPEC && family != BIONIC_AF_INET)
    return BIONIC_EAI_FAMILY;

  struct in_addr address;
  const char *target = bootstrap_ipv4(node);
  char dynamic_target[16];
  if (target) {
    if (!parse_ipv4(target, &address)) return BIONIC_EAI_NONAME;
  } else {
    (void)0;
    if (!dns_public_ipv4(node, &address)) {
      (void)0;
      return BIONIC_EAI_NONAME;
    }
    const unsigned char *b = (const unsigned char *)&address.s_addr;
    snprintf(dynamic_target, sizeof(dynamic_target), "%u.%u.%u.%u",
             (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3]);
    target = dynamic_target;
    (void)0;
  }

  unsigned long port = 0;
  if (service && *service) {
    char *endp = NULL;
    port = strtoul(service, &endp, 10);
    if (!endp || *endp || port > 65535) return BIONIC_EAI_SERVICE;
  }

  BionicAddrinfo *info = calloc(1, sizeof(*info));
  BionicSockaddrIn *socket_address = calloc(1, sizeof(*socket_address));
  if (!info || !socket_address) {
    free(info);
    free(socket_address);
    return BIONIC_EAI_MEMORY;
  }

  socket_address->sin_family = BIONIC_AF_INET;
  socket_address->sin_port = htons((uint16_t)port);
  socket_address->sin_addr = address.s_addr;
  info->ai_flags = hints ? hints->ai_flags : 0;
  info->ai_family = BIONIC_AF_INET;
  info->ai_socktype = hints ? hints->ai_socktype : 0;
  info->ai_protocol = hints ? hints->ai_protocol : 0;
  info->ai_addrlen = (uint32_t)sizeof(*socket_address);
  info->ai_canonname = NULL;
  info->ai_addr = socket_address;
  info->ai_next = NULL;
  *result = info;

  (void)0;
  (void)0;
  return 0;
}

void bionic_freeaddrinfo_fake(struct addrinfo *info_host) {
  BionicAddrinfo *info = (BionicAddrinfo *)(void *)info_host;
  while (info) {
    BionicAddrinfo *next = info->ai_next;
    free(info->ai_addr);
    free(info->ai_canonname);
    free(info);
    info = next;
  }
}

#define BIONIC_SOCK_NONBLOCK 00004000
#define BIONIC_SOCK_CLOEXEC 02000000
#define BIONIC_SOL_SOCKET 1
#define BIONIC_SO_DEBUG 1
#define BIONIC_SO_REUSEADDR 2
#define BIONIC_SO_TYPE 3
#define BIONIC_SO_ERROR 4
#define BIONIC_SO_DONTROUTE 5
#define BIONIC_SO_BROADCAST 6
#define BIONIC_SO_SNDBUF 7
#define BIONIC_SO_RCVBUF 8
#define BIONIC_SO_KEEPALIVE 9
#define BIONIC_SO_OOBINLINE 10
#define BIONIC_SO_LINGER 13
#define BIONIC_SO_REUSEPORT 15
#define BIONIC_SO_RCVLOWAT 18
#define BIONIC_SO_SNDLOWAT 19
#define BIONIC_SO_RCVTIMEO 20
#define BIONIC_SO_SNDTIMEO 21

static int bionic_errno_from_host(int e) {

  switch (e) {
    case 95:  return 95;
    case 104: return 104;
    case 105: return 105;
    case 106: return 97;
    case 107: return 91;
    case 108: return 88;
    case 109: return 92;
    case 111: return 111;
    case 112: return 98;
    case 113: return 103;
    case 114: return 101;
    case 115: return 100;
    case 116: return 110;
    case 117: return 112;
    case 118: return 113;
    case 119: return 115;
    case 120: return 114;
    case 121: return 89;
    case 122: return 90;
    case 123: return 93;
    case 125: return 99;
    case 126: return 102;
    case 127: return 106;
    case 128: return 107;
    default: return e;
  }
}

static void bionic_translate_errno_after_failure(int rc) {
  if (rc < 0) errno = bionic_errno_from_host(errno);
}

static int bionic_host_sockopt(int level, int opt) {
  if (level != BIONIC_SOL_SOCKET) return opt;
  switch (opt) {
    case BIONIC_SO_DEBUG: return SO_DEBUG;
    case BIONIC_SO_REUSEADDR: return SO_REUSEADDR;
    case BIONIC_SO_TYPE: return SO_TYPE;
    case BIONIC_SO_ERROR: return SO_ERROR;
    case BIONIC_SO_DONTROUTE: return SO_DONTROUTE;
    case BIONIC_SO_BROADCAST: return SO_BROADCAST;
    case BIONIC_SO_SNDBUF: return SO_SNDBUF;
    case BIONIC_SO_RCVBUF: return SO_RCVBUF;
    case BIONIC_SO_KEEPALIVE: return SO_KEEPALIVE;
    case BIONIC_SO_OOBINLINE: return SO_OOBINLINE;
    case BIONIC_SO_LINGER: return SO_LINGER;
#ifdef SO_REUSEPORT
    case BIONIC_SO_REUSEPORT: return SO_REUSEPORT;
#endif
    case BIONIC_SO_RCVLOWAT: return SO_RCVLOWAT;
    case BIONIC_SO_SNDLOWAT: return SO_SNDLOWAT;
    case BIONIC_SO_RCVTIMEO: return SO_RCVTIMEO;
    case BIONIC_SO_SNDTIMEO: return SO_SNDTIMEO;
    default: return opt;
  }
}

static int bionic_socketpair_loopback(int sv[2]) {
  int listener = -1, client = -1, server = -1;
  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);
  int one = 1;
  if (!sv) { errno = EINVAL; return -1; }
  sv[0] = sv[1] = -1;
  listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener < 0) goto fail;
  (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
  if (getsockname(listener, (struct sockaddr *)&addr, &addrlen) < 0) goto fail;
  if (listen(listener, 1) < 0) goto fail;
  client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (client < 0) goto fail;
  if (connect(client, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
  server = accept(listener, NULL, NULL);
  if (server < 0) goto fail;
  close(listener);
  sv[0] = server;
  sv[1] = client;
  (void)0;
  return 0;
fail:
  {
    int saved = errno;
    if (listener >= 0) close(listener);
    if (client >= 0) close(client);
    if (server >= 0) close(server);
    errno = bionic_errno_from_host(saved);
    (void)0;
    return -1;
  }
}

int bionic_pipe_fake(int fds[2]) { return bionic_socketpair_loopback(fds); }
int bionic_socketpair_fake(int domain, int type, int protocol, int sv[2]) {
  (void)domain; (void)type; (void)protocol;
  return bionic_socketpair_loopback(sv);
}
#define BIONIC_EAFNOSUPPORT 97

static int bionic_host_af_from_bionic(int family) {
  if (family == BIONIC_AF_UNSPEC) return AF_UNSPEC;
  if (family == BIONIC_AF_INET) return AF_INET;
#ifdef AF_INET6
  if (family == BIONIC_AF_INET6) return AF_INET6;
#endif
  return -1;
}

static int bionic_sockaddr_to_host(const void *address, uint32_t address_len,
                                            struct sockaddr_storage *host_storage,
                                            socklen_t *host_len) {
  if (!address || !host_storage || !host_len || address_len < sizeof(uint16_t)) {
    errno = EINVAL;
    return -1;
  }

  uint16_t family = 0;
  memcpy(&family, address, sizeof(family));
  memset(host_storage, 0, sizeof(*host_storage));

  if (family == BIONIC_AF_INET) {
    if (address_len < sizeof(BionicSockaddrIn)) {
      errno = EINVAL;
      return -1;
    }
    const BionicSockaddrIn *source = (const BionicSockaddrIn *)address;
    struct sockaddr_in host;
    memset(&host, 0, sizeof(host));
    host.sin_family = AF_INET;
    host.sin_port = source->sin_port;
    memcpy(&host.sin_addr.s_addr, &source->sin_addr, sizeof(source->sin_addr));
    memcpy(host_storage, &host, sizeof(host));
    *host_len = (socklen_t)sizeof(host);
    return 0;
  }

#ifdef AF_INET6
  if (family == BIONIC_AF_INET6) {
    if (address_len < sizeof(BionicSockaddrIn6)) {
      errno = EINVAL;
      return -1;
    }
    const BionicSockaddrIn6 *source = (const BionicSockaddrIn6 *)address;
    struct sockaddr_in6 host;
    memset(&host, 0, sizeof(host));
    host.sin6_family = AF_INET6;
    host.sin6_port = source->sin6_port;
    host.sin6_flowinfo = source->sin6_flowinfo;
    memcpy(&host.sin6_addr, source->sin6_addr, sizeof(source->sin6_addr));
    host.sin6_scope_id = source->sin6_scope_id;
    memcpy(host_storage, &host, sizeof(host));
    *host_len = (socklen_t)sizeof(host);
    return 0;
  }
#endif

  errno = BIONIC_EAFNOSUPPORT;
  return -1;
}

static int bionic_host_sockaddr_to_bionic(const struct sockaddr *host, socklen_t host_len,
                                            void *address, uint32_t *address_len) {
  if (!host || !address_len) {
    errno = EINVAL;
    return -1;
  }

  const uint32_t capacity = *address_len;
  if (host->sa_family == AF_INET && host_len >= sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *source = (const struct sockaddr_in *)(const void *)host;
    BionicSockaddrIn out;
    memset(&out, 0, sizeof(out));
    out.sin_family = BIONIC_AF_INET;
    out.sin_port = source->sin_port;
    memcpy(&out.sin_addr, &source->sin_addr.s_addr, sizeof(out.sin_addr));
    *address_len = (uint32_t)sizeof(out);
    if (!address || capacity < sizeof(out)) {
      errno = EINVAL;
      return -1;
    }
    memcpy(address, &out, sizeof(out));
    return 0;
  }

#ifdef AF_INET6
  if (host->sa_family == AF_INET6 && host_len >= sizeof(struct sockaddr_in6)) {
    const struct sockaddr_in6 *source = (const struct sockaddr_in6 *)(const void *)host;
    BionicSockaddrIn6 out;
    memset(&out, 0, sizeof(out));
    out.sin6_family = BIONIC_AF_INET6;
    out.sin6_port = source->sin6_port;
    out.sin6_flowinfo = source->sin6_flowinfo;
    memcpy(out.sin6_addr, &source->sin6_addr, sizeof(out.sin6_addr));
    out.sin6_scope_id = source->sin6_scope_id;
    *address_len = (uint32_t)sizeof(out);
    if (!address || capacity < sizeof(out)) {
      errno = EINVAL;
      return -1;
    }
    memcpy(address, &out, sizeof(out));
    return 0;
  }
#endif

  errno = BIONIC_EAFNOSUPPORT;
  return -1;
}

int bionic_socket_fake(int domain, int type, int protocol) {
  int want_nonblock = (type & BIONIC_SOCK_NONBLOCK) != 0;
  int base_type = type & ~(BIONIC_SOCK_NONBLOCK | BIONIC_SOCK_CLOEXEC);
  const int host_domain = bionic_host_af_from_bionic(domain);
  if (host_domain < 0) {
    errno = BIONIC_EAFNOSUPPORT;
    return -1;
  }
  int fd = socket(host_domain, base_type, protocol);
  if (fd >= 0 && want_nonblock) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }
  bionic_translate_errno_after_failure(fd);
  return fd;
}
int bionic_bind_fake(int fd, const struct sockaddr *a, socklen_t n) {
  struct sockaddr_storage host;
  socklen_t host_len = 0;
  if (bionic_sockaddr_to_host(a, (uint32_t)n, &host, &host_len) < 0) return -1;
  int r = bind(fd, (const struct sockaddr *)(const void *)&host, host_len);
  bionic_translate_errno_after_failure(r);
  return r;
}
int bionic_connect_fake(int fd, const struct sockaddr *a, socklen_t n) {
  struct sockaddr_storage host;
  socklen_t host_len = 0;
  if (bionic_sockaddr_to_host(a, (uint32_t)n, &host, &host_len) < 0) return -1;
  int r = connect(fd, (const struct sockaddr *)(const void *)&host, host_len);
  if (r < 0)
    bionic_translate_errno_after_failure(r);
  return r;
}
int bionic_listen_fake(int fd, int backlog) {
  int r = listen(fd, backlog); bionic_translate_errno_after_failure(r); return r;
}
int bionic_accept_fake(int fd, struct sockaddr *a, socklen_t *n) {
  if (!a || !n) {
    int r = accept(fd, NULL, NULL);
    bionic_translate_errno_after_failure(r);
    return r;
  }
  struct sockaddr_storage host;
  socklen_t host_len = sizeof(host);
  int r = accept(fd, (struct sockaddr *)(void *)&host, &host_len);
  if (r < 0) {
    bionic_translate_errno_after_failure(r);
    return r;
  }
  uint32_t out_len = (uint32_t)*n;
  if (bionic_host_sockaddr_to_bionic((const struct sockaddr *)(const void *)&host,
                                      host_len, a, &out_len) < 0) {
    close(r);
    return -1;
  }
  *n = (socklen_t)out_len;
  return r;
}
int bionic_getsockname_fake(int fd, struct sockaddr *a, socklen_t *n) {
  if (!a || !n) { errno = EINVAL; return -1; }
  struct sockaddr_storage host;
  socklen_t host_len = sizeof(host);
  int r = getsockname(fd, (struct sockaddr *)(void *)&host, &host_len);
  if (r < 0) { bionic_translate_errno_after_failure(r); return r; }
  uint32_t out_len = (uint32_t)*n;
  r = bionic_host_sockaddr_to_bionic((const struct sockaddr *)(const void *)&host,
                                      host_len, a, &out_len);
  *n = (socklen_t)out_len;
  return r;
}
int bionic_getpeername_fake(int fd, struct sockaddr *a, socklen_t *n) {
  if (!a || !n) { errno = EINVAL; return -1; }
  struct sockaddr_storage host;
  socklen_t host_len = sizeof(host);
  int r = getpeername(fd, (struct sockaddr *)(void *)&host, &host_len);
  if (r < 0) { bionic_translate_errno_after_failure(r); return r; }
  uint32_t out_len = (uint32_t)*n;
  r = bionic_host_sockaddr_to_bionic((const struct sockaddr *)(const void *)&host,
                                      host_len, a, &out_len);
  *n = (socklen_t)out_len;
  return r;
}
int bionic_getsockopt_fake(int fd, int level, int opt, void *v, socklen_t *n) {
  int host_opt = bionic_host_sockopt(level, opt);
  int host_level = level == BIONIC_SOL_SOCKET ? SOL_SOCKET : level;
  int r = getsockopt(fd, host_level, host_opt, v, n);
  if (r == 0 && level == BIONIC_SOL_SOCKET &&
      opt == BIONIC_SO_ERROR && v && n && *n >= sizeof(int)) {
    int *socket_error = (int *)v;
    *socket_error = bionic_errno_from_host(*socket_error);
  }
  bionic_translate_errno_after_failure(r);
  return r;
}
int bionic_setsockopt_fake(int fd, int level, int opt, const void *v, socklen_t n) {
  int host_opt = bionic_host_sockopt(level, opt);
  int host_level = level == BIONIC_SOL_SOCKET ? SOL_SOCKET : level;
  int r = setsockopt(fd, host_level, host_opt, v, n);
  bionic_translate_errno_after_failure(r);
  return r;
}
int bionic_shutdown_fake(int fd, int how) {
  int r = shutdown(fd, how); bionic_translate_errno_after_failure(r); return r;
}
long bionic_send_fake(int fd, const void *b, size_t n, int f) {
  long r = (long)send(fd, b, n, f); bionic_translate_errno_after_failure((int)r); return r;
}
long bionic_recv_fake(int fd, void *b, size_t n, int f) {
  long r = (long)recv(fd, b, n, f); bionic_translate_errno_after_failure((int)r); return r;
}
long bionic_sendto_fake(int fd, const void *b, size_t n, int f,
                         const struct sockaddr *a, socklen_t alen) {
  struct sockaddr_storage host;
  socklen_t host_len = 0;
  if (bionic_sockaddr_to_host(a, (uint32_t)alen, &host, &host_len) < 0) return -1;
  long r = (long)sendto(fd, b, n, f, (const struct sockaddr *)(const void *)&host, host_len);
  bionic_translate_errno_after_failure((int)r);
  return r;
}
long bionic_recvfrom_fake(int fd, void *b, size_t n, int f,
                           struct sockaddr *a, socklen_t *alen) {
  if (!a || !alen) {
    long r = (long)recvfrom(fd, b, n, f, NULL, NULL);
    bionic_translate_errno_after_failure((int)r);
    return r;
  }
  struct sockaddr_storage host;
  socklen_t host_len = sizeof(host);
  long r = (long)recvfrom(fd, b, n, f, (struct sockaddr *)(void *)&host, &host_len);
  if (r < 0) { bionic_translate_errno_after_failure((int)r); return r; }
  uint32_t out_len = (uint32_t)*alen;
  if (bionic_host_sockaddr_to_bionic((const struct sockaddr *)(const void *)&host,
                                      host_len, a, &out_len) < 0) return -1;
  *alen = (socklen_t)out_len;
  return r;
}
int bionic_poll_fake(struct pollfd *fds, nfds_t n, int timeout) {
  int r = poll(fds, n, timeout); bionic_translate_errno_after_failure(r); return r;
}
int bionic_select_fake(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv) {
  int out = select(n, r, w, e, tv); bionic_translate_errno_after_failure(out); return out;
}
int bionic_gethostname_fake(char *name, size_t n) {
  int r = gethostname(name, n); bionic_translate_errno_after_failure(r); return r;
}
unsigned long bionic_inet_addr_fake(const char *text) { return (unsigned long)inet_addr(text); }
const char *bionic_inet_ntop_fake(int af, const void *src, char *dst, socklen_t n) {
  const int host_af = bionic_host_af_from_bionic(af);
  if (host_af < 0) { errno = BIONIC_EAFNOSUPPORT; return NULL; }
  const char *r = inet_ntop(host_af, src, dst, n);
  if (!r) errno = bionic_errno_from_host(errno);
  return r;
}
int bionic_inet_pton_fake(int af, const char *src, void *dst) {
  const int host_af = bionic_host_af_from_bionic(af);
  if (host_af < 0) { errno = BIONIC_EAFNOSUPPORT; return -1; }
  int r = inet_pton(host_af, src, dst);
  bionic_translate_errno_after_failure(r);
  return r;
}

static size_t http_write(void *ptr, size_t size, size_t count, void *opaque) {
  HttpBuffer *buffer = opaque;
  const size_t bytes = size * count;
  if (!bytes || bytes > SIZE_MAX - buffer->size) return 0;
  const size_t needed = buffer->size + bytes;
  if (needed > buffer->capacity) {
    size_t cap = buffer->capacity ? buffer->capacity : 4096;
    while (cap < needed) {
      if (cap > SIZE_MAX / 2) return 0;
      cap *= 2;
    }
    unsigned char *data = realloc(buffer->data, cap);
    if (!data) return 0;
    buffer->data = data; buffer->capacity = cap;
  }
  memcpy(buffer->data + buffer->size, ptr, bytes);
  buffer->size = needed;
  return bytes;
}



static jstring read_asset_string_contract(jobject argument,
                                          int missing_returns_null,
                                          int trace_result) {
  const char *name = jni_cstr(argument);
  if (!name || !*name)
    return missing_returns_null ? NULL : jni_make_string("");
  static const char prefix[] = "file:///android_asset/";
  if (!strncmp(name, prefix, sizeof(prefix) - 1)) name += sizeof(prefix) - 1;

  void *asset = AAssetManager_open_fake(NULL, name, 0);
  if (!asset) {
    if (trace_result)
      (void)0;
    return missing_returns_null ? NULL : jni_make_string("");
  }

  const long length = AAsset_getLength_fake(asset);
  if (length < 0 || length > INT_MAX) {
    AAsset_close_fake(asset);
    return missing_returns_null ? NULL : jni_make_string("");
  }
  char *text = malloc((size_t)length + 1u);
  if (!text) {
    AAsset_close_fake(asset);
    return missing_returns_null ? NULL : jni_make_string("");
  }
  const int got = AAsset_read_fake(asset, text, (size_t)length);
  AAsset_close_fake(asset);
  if (got != length) {
    free(text);
    return missing_returns_null ? NULL : jni_make_string("");
  }

  text[length] = '\0';
  if (trace_result)
    (void)0;
  jstring result = jni_make_string(text);
  free(text);
  return result;
}

static jstring read_asset_as_string(jobject argument) {
  return read_asset_string_contract(
      argument, 0, PVZ2_ENABLE_ASSET_TRACE || PVZ2_ENABLE_VERBOSE_RUNTIME_LOG);
}

static jstring nimble_utility_read_file(jobject argument) {
  return read_asset_string_contract(argument, 1, 0);
}

static jstring read_shared_property(jobject argument) {
  (void)argument;
  return jni_make_string("");
}

typedef struct {
  char *scope;
  char *key;
  char *value;
} PropertyEntry;

static PropertyEntry property_store[64];
static PropertyEntry string_store[32];

#define JAVA_STORE_PATH     DATA_DIR "/No_Backup/java_properties_v1.bin"
#define JAVA_STORE_TMP_PATH DATA_DIR "/No_Backup/java_properties_v1.bin.tmp"
#define JAVA_STORE_MAGIC    "PVZ2JPS1"
#define JAVA_STORE_VERSION  1u
#define JAVA_STORE_HEADER_SIZE 24u
#define JAVA_STORE_RECORD_SIZE 16u
#define JAVA_STORE_MAX_FILE (1024u * 1024u)

static int java_store_loaded;
static int java_store_loading;
static int java_store_preexisting = -1;
static int java_store_deferred_dirty;
static u64 java_store_deferred_due_tick;

#define LEGACY_PLAYER_ID "53776974-6368-4076-9A32-4C6F63616C31"

static uint32_t java_store_read_u32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void java_store_write_u32(unsigned char *p, uint32_t value) {
  p[0] = (unsigned char)value;
  p[1] = (unsigned char)(value >> 8);
  p[2] = (unsigned char)(value >> 16);
  p[3] = (unsigned char)(value >> 24);
}

static uint32_t java_store_fnv1a(const unsigned char *data, size_t size) {
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < size; i++) {
    hash ^= data[i];
    hash *= 16777619u;
  }
  return hash;
}

static const char *store_get_raw(PropertyEntry *store, int count,
                                 const char *scope, const char *key) {
  if (!scope) scope = "";
  if (!key) return NULL;
  for (int i = 0; i < count; i++)
    if (store[i].scope && !strcmp(store[i].scope, scope) &&
        !strcmp(store[i].key, key))
      return store[i].value;
  return NULL;
}

static int store_set_raw(PropertyEntry *store, int count, const char *scope,
                         const char *key, const char *value) {
  if (!scope) scope = "";
  if (!key || !value) return -1;
  for (int i = 0; i < count; i++) {
    if (store[i].scope && !strcmp(store[i].scope, scope) &&
        !strcmp(store[i].key, key)) {
      if (!strcmp(store[i].value, value)) return 0;
      char *copy = strdup(value);
      if (!copy) return -1;
      free(store[i].value);
      store[i].value = copy;
      return 1;
    }
  }
  for (int i = 0; i < count; i++) {
    if (store[i].scope) continue;
    char *scope_copy = strdup(scope);
    char *key_copy = strdup(key);
    char *value_copy = strdup(value);
    if (!scope_copy || !key_copy || !value_copy) {
      free(scope_copy); free(key_copy); free(value_copy);
      return -1;
    }
    store[i].scope = scope_copy;
    store[i].key = key_copy;
    store[i].value = value_copy;
    return 1;
  }
  return -1;
}

static int store_remove_raw(PropertyEntry *store, int count, const char *scope,
                            const char *key) {
  if (!scope) scope = "";
  if (!key) return 0;
  for (int i = 0; i < count; ++i) {
    if (!store[i].scope || strcmp(store[i].scope, scope) ||
        strcmp(store[i].key, key))
      continue;
    free(store[i].scope);
    free(store[i].key);
    free(store[i].value);
    memset(&store[i], 0, sizeof(store[i]));
    return 1;
  }
  return 0;
}

static int identity_remove_legacy_game_identity_bundle(void) {
  const char *pcpid = store_get_raw(property_store, 64, "config", "pcpid");
  if (!pcpid || strcasecmp(pcpid, LEGACY_PLAYER_ID))
    return 0;

  static const struct {
    int kind;
    const char *scope;
    const char *key;
  } targets[] = {
      {0, "config", "pcpid"},
      {0, "config", "pcpid_1"},
      {0, "config", "pcpid_2"},
      {0, "config", "pcpid_3"},
      {0, "config", "pcpid_4"},
      {0, "config", "pcpid_5"},
      {0, "tagsIDs", "userID"},
      {1, "", "UserID"},
  };

  int removed = 0;
  for (unsigned i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
    PropertyEntry *store = targets[i].kind ? string_store : property_store;
    const int count = targets[i].kind ? 32 : 64;
    const int did_remove = store_remove_raw(store, count, targets[i].scope,
                                            targets[i].key);
    if (did_remove > 0) removed++;
  }
  return removed;
}

static void java_store_ensure_loaded(void);

static int java_store_save(void) {
  if (!java_store_loaded || java_store_loading) return 0;

  size_t payload_size = 0;
  uint32_t entry_count = 0;
  PropertyEntry *stores[2] = { property_store, string_store };
  const int capacities[2] = { 64, 32 };
  for (unsigned kind = 0; kind < 2; kind++) {
    for (int i = 0; i < capacities[kind]; i++) {
      const PropertyEntry *entry = &stores[kind][i];
      if (!entry->scope || !entry->key || !entry->value) continue;
      const size_t scope_len = strlen(entry->scope);
      const size_t key_len = strlen(entry->key);
      const size_t value_len = strlen(entry->value);
      if (scope_len > UINT32_MAX || key_len > UINT32_MAX || value_len > UINT32_MAX ||
          payload_size > JAVA_STORE_MAX_FILE - JAVA_STORE_RECORD_SIZE ||
          scope_len > JAVA_STORE_MAX_FILE - payload_size - JAVA_STORE_RECORD_SIZE ||
          key_len > JAVA_STORE_MAX_FILE - payload_size - JAVA_STORE_RECORD_SIZE - scope_len ||
          value_len > JAVA_STORE_MAX_FILE - payload_size - JAVA_STORE_RECORD_SIZE - scope_len - key_len) {
        return 0;
      }
      payload_size += JAVA_STORE_RECORD_SIZE + scope_len + key_len + value_len;
      entry_count++;
    }
  }

  if (payload_size > JAVA_STORE_MAX_FILE - JAVA_STORE_HEADER_SIZE) return 0;
  const size_t total_size = JAVA_STORE_HEADER_SIZE + payload_size;
  unsigned char *blob = calloc(1, total_size ? total_size : 1);
  if (!blob) return 0;
  memcpy(blob, JAVA_STORE_MAGIC, 8);
  java_store_write_u32(blob + 8, JAVA_STORE_VERSION);
  java_store_write_u32(blob + 12, entry_count);
  java_store_write_u32(blob + 16, (uint32_t)payload_size);

  size_t at = JAVA_STORE_HEADER_SIZE;
  for (unsigned kind = 0; kind < 2; kind++) {
    for (int i = 0; i < capacities[kind]; i++) {
      const PropertyEntry *entry = &stores[kind][i];
      if (!entry->scope || !entry->key || !entry->value) continue;
      const uint32_t scope_len = (uint32_t)strlen(entry->scope);
      const uint32_t key_len = (uint32_t)strlen(entry->key);
      const uint32_t value_len = (uint32_t)strlen(entry->value);
      java_store_write_u32(blob + at, kind); at += 4;
      java_store_write_u32(blob + at, scope_len); at += 4;
      java_store_write_u32(blob + at, key_len); at += 4;
      java_store_write_u32(blob + at, value_len); at += 4;
      memcpy(blob + at, entry->scope, scope_len); at += scope_len;
      memcpy(blob + at, entry->key, key_len); at += key_len;
      memcpy(blob + at, entry->value, value_len); at += value_len;
    }
  }
  java_store_write_u32(blob + 20,
                       java_store_fnv1a(blob + JAVA_STORE_HEADER_SIZE, payload_size));

  FILE *file = fopen_fake(JAVA_STORE_TMP_PATH, "wb");
  int committed = 0;
  if (file) {
    const size_t written = fwrite_fake(blob, 1, total_size, file);
    const int flushed = fflush(file) == 0;
    const int fd = fileno(file);
    const int synced = fd < 0 || fsync(fd) == 0;
    const int closed = fclose_fake(file) == 0;
    if (written == total_size && flushed && synced && closed &&
        rename_fake(JAVA_STORE_TMP_PATH, JAVA_STORE_PATH) == 0)
      committed = 1;
  }
  if (!committed)
    unlink_fake(JAVA_STORE_TMP_PATH);
  else
    java_store_deferred_dirty = 0;
  free(blob);
  return committed;
}

static void java_store_schedule_deferred_save(void) {
  const u64 hz = armGetSystemTickFreq();
  java_store_deferred_dirty = 1;
  java_store_deferred_due_tick = armGetSystemTick() + (hz ? hz / 4u : 0);
}

static void java_store_pump_deferred_save(void) {
  if (!java_store_deferred_dirty || !java_store_loaded || java_store_loading)
    return;
  const u64 now = armGetSystemTick();
  if ((s64)(now - java_store_deferred_due_tick) < 0) return;
  if (!java_store_save()) {
    const u64 hz = armGetSystemTickFreq();
    java_store_deferred_due_tick = now + (hz ? hz / 2u : 1u);
  }
}

void pvz2_java_store_flush_deferred(void) {
  if (java_store_deferred_dirty)
    (void)java_store_save();
}

static void java_store_ensure_loaded(void) {
  if (java_store_loaded || java_store_loading) return;
  java_store_loading = 1;

  FILE *file = fopen_fake(JAVA_STORE_PATH, "rb");
  if (!file) {
    java_store_preexisting = 0;
    java_store_loaded = 1;
    java_store_loading = 0;
    return;
  }

  long length = -1;
  if (fseek(file, 0, SEEK_END) == 0)
    length = ftell(file);
  if (length >= 0) fseek(file, 0, SEEK_SET);
  unsigned char *blob = NULL;
  size_t got = 0;
  if (length >= (long)JAVA_STORE_HEADER_SIZE &&
      length <= (long)JAVA_STORE_MAX_FILE) {
    blob = malloc((size_t)length);
    if (blob) got = fread_fake(blob, 1, (size_t)length, file);
  }
  fclose_fake(file);

  int valid = blob && got == (size_t)length &&
              !memcmp(blob, JAVA_STORE_MAGIC, 8) &&
              java_store_read_u32(blob + 8) == JAVA_STORE_VERSION;
  uint32_t entry_count = 0;
  uint32_t payload_size = 0;
  if (valid) {
    entry_count = java_store_read_u32(blob + 12);
    payload_size = java_store_read_u32(blob + 16);
    valid = entry_count <= 96 &&
            payload_size == (uint32_t)((size_t)length - JAVA_STORE_HEADER_SIZE) &&
            java_store_read_u32(blob + 20) ==
                java_store_fnv1a(blob + JAVA_STORE_HEADER_SIZE, payload_size);
  }

  size_t at = JAVA_STORE_HEADER_SIZE;
  if (valid) {
    for (uint32_t i = 0; i < entry_count; i++) {
      if (at > (size_t)length - JAVA_STORE_RECORD_SIZE) { valid = 0; break; }
      const uint32_t kind = java_store_read_u32(blob + at); at += 4;
      const uint32_t scope_len = java_store_read_u32(blob + at); at += 4;
      const uint32_t key_len = java_store_read_u32(blob + at); at += 4;
      const uint32_t value_len = java_store_read_u32(blob + at); at += 4;
      const size_t data_len = (size_t)scope_len + key_len + value_len;
      if (kind > 1 || scope_len > 4096 || key_len > 4096 || value_len > 65536 ||
          data_len > (size_t)length - at) { valid = 0; break; }
      at += data_len;
    }
    if (at != (size_t)length) valid = 0;
  }

  if (valid) {
    at = JAVA_STORE_HEADER_SIZE;
    for (uint32_t i = 0; i < entry_count; i++) {
      const uint32_t kind = java_store_read_u32(blob + at); at += 4;
      const uint32_t scope_len = java_store_read_u32(blob + at); at += 4;
      const uint32_t key_len = java_store_read_u32(blob + at); at += 4;
      const uint32_t value_len = java_store_read_u32(blob + at); at += 4;
      char *scope = malloc((size_t)scope_len + 1);
      char *key = malloc((size_t)key_len + 1);
      char *value = malloc((size_t)value_len + 1);
      if (!scope || !key || !value) {
        free(scope); free(key); free(value);
        valid = 0;
        break;
      }
      memcpy(scope, blob + at, scope_len); scope[scope_len] = 0; at += scope_len;
      memcpy(key, blob + at, key_len); key[key_len] = 0; at += key_len;
      memcpy(value, blob + at, value_len); value[value_len] = 0; at += value_len;
      const int changed = kind == 0
          ? store_set_raw(property_store, 64, scope, key, value)
          : store_set_raw(string_store, 32, scope, key, value);
      free(scope); free(key); free(value);
      if (changed < 0) { valid = 0; break; }
    }
  }
  free(blob);
  java_store_preexisting = valid ? 1 : 0;
  java_store_loaded = 1;
  java_store_loading = 0;
  if (valid) {
    const int identity_removed = identity_remove_legacy_game_identity_bundle();
    if (identity_removed > 0) {
      java_store_save();
      (void)0;
    }

    const char *age = store_get_raw(property_store, 64, "agegate", "age");
    const char *age_up = store_get_raw(property_store, 64, "agegate", "ageUpToAdult");
    if (age && *age && !age_up &&
        store_set_raw(property_store, 64, "agegate", "ageUpToAdult", "false") > 0) {
      java_store_save();
    }
  }
}

void pvz2_java_store_ensure_loaded(void) {
  java_store_ensure_loaded();
}

static const char *store_get(PropertyEntry *store, int count,
                             const char *scope, const char *key) {
  java_store_ensure_loaded();
  return store_get_raw(store, count, scope, key);
}

static void store_set(PropertyEntry *store, int count, const char *scope,
                      const char *key, const char *value) {
  java_store_ensure_loaded();
  if (store_set_raw(store, count, scope, key, value) > 0)
    java_store_save();
}

static unsigned nimble_persistence_scope_requests;
static unsigned nimble_persistence_method_calls;
static unsigned nimble_persistence_accepted_writes;
static unsigned nimble_persistence_sync_calls;
static unsigned nimble_persistence_faults;
static int nimble_persistence_dirty;
static u64 nimble_persistence_save_due_tick;

static void nimble_persistence_flag_change(void) {
  nimble_persistence_dirty = 1;
  const u64 hz = armGetSystemTickFreq();
  nimble_persistence_save_due_tick = armGetSystemTick() + hz / 2u;
}

static void nimble_persistence_pump_auto_sync(void) {
  if (!nimble_persistence_dirty || !nimble_persistence_save_due_tick) return;
  if (armGetSystemTick() < nimble_persistence_save_due_tick) return;
  nimble_persistence_sync_calls++;
  const int committed = java_store_save();
  if (committed) {
    nimble_persistence_dirty = 0;
    nimble_persistence_save_due_tick = 0;
  } else {
    nimble_persistence_faults++;
    const u64 hz = armGetSystemTickFreq();
    nimble_persistence_save_due_tick = armGetSystemTick() + hz / 2u;
  }
  (void)0;
  (void)0;
}

int pvz2_nimble_persistence_preflight_ok(void) {
  return nimble_persistence_scope_requests > 0 &&
      nimble_persistence_method_calls > 0 &&
      nimble_persistence_faults == 0 &&
      !nimble_persistence_dirty;
}

void pvz2_nimble_persistence_log_summary(void) {
  (void)0;
  (void)0;
}

static jobject nimble_persistence_for_component(jobject component_argument,
                                                jobject storage_argument) {
  const char *component = jni_cstr(component_argument);
  const char *storage = jni_object_string(storage_argument);
  if (!component || !*component || !storage ||
      (strcmp(storage, "DOCUMENT") && strcmp(storage, "CACHE"))) {
    nimble_persistence_faults++;
    (void)0;
    (void)0;
    return NULL;
  }

  char scope[256];
  const int written = snprintf(scope, sizeof(scope),
                               "nimble.persistence.%s.%s",
                               storage, component);
  if (written < 0 || (size_t)written >= sizeof(scope)) {
    nimble_persistence_faults++;
    (void)0;
    (void)0;
    return NULL;
  }

  jobject persistence = jni_make_object_class_string(
      "com/ea/nimble/Persistence", scope);
  if (!persistence) {
    nimble_persistence_faults++;
    (void)0;
    (void)0;
    return NULL;
  }
  nimble_persistence_scope_requests++;
  (void)0;
  (void)0;
  return persistence;
}

static const char *nimble_persistence_serialize(jobject object,
                                                char *scalar_buffer,
                                                size_t scalar_buffer_size,
                                                const char **type_name) {
  if (type_name) *type_name = "unsupported";
  if (!object || !scalar_buffer || scalar_buffer_size < 32) return NULL;

  const char *text = jni_cstr(object);
  if (!text) {
    const char *class_name = jni_object_class_name(object);
    if (class_name &&
        (!strcmp(class_name, "java/lang/String") ||
         !strcmp(class_name, "java.lang.String")))
      text = jni_object_string(object);
  }
  if (text) {
    if (type_name) *type_name = "String";
    return text;
  }

  const char *class_name = jni_object_class_name(object);
  const jlong value = jni_object_long(object);
  if (class_name &&
      (!strcmp(class_name, "java/lang/Boolean") ||
       !strcmp(class_name, "java.lang.Boolean"))) {
    snprintf(scalar_buffer, scalar_buffer_size, "%s",
             value ? "true" : "false");
    if (type_name) *type_name = "Boolean";
    return scalar_buffer;
  }
  if (class_name &&
      (!strcmp(class_name, "java/lang/Integer") ||
       !strcmp(class_name, "java.lang.Integer") ||
       !strcmp(class_name, "java/lang/Long") ||
       !strcmp(class_name, "java.lang.Long"))) {
    snprintf(scalar_buffer, scalar_buffer_size, "%lld", (long long)value);
    if (type_name) *type_name = strstr(class_name, "Long") ? "Long" : "Integer";
    return scalar_buffer;
  }
  return NULL;
}

#define EA_ID_SCOPE "ea.playerIdentity"

static PropertyEntry ea_player_id_map[32];
static int ea_identity_legacy_alias_seen;
static int identity_legacy_persistence_scanned;
static int identity_persona_persistence_scanned;

static void nimble_queue_empty_broadcast_action(const char *action);
static unsigned nimble_queue_serializable_broadcast(jobject action_object, jobject extras);
static void synergy_id_manager_on_startup_finished(void);

static int ea_identity_is_synthetic(const char *value) {
  if (!value || !*value) return 0;

  if (!strcasecmp(value, LEGACY_PLAYER_ID))
    return 1;

  char install[37] = {0};
  FILE *file = fopen(DATA_DIR "/No_Backup/device_uuid", "rb");
  if (!file) return 0;
  const size_t size = fread(install, 1, 36, file);
  fclose(file);
  if (size != 36) return 0;
  install[36] = 0;
  return !strcasecmp(value, install);
}

static int ea_identity_value_ok(const char *value) {
  if (!value || !*value || strlen(value) >= 160) return 0;
  return !ea_identity_is_synthetic(value);
}

static const char *ea_identity_get(const char *key) {
  return store_get(string_store, 32, EA_ID_SCOPE, key);
}

static int ea_identity_store_map_value(const char *key, const char *value,
                                       const char *source) {

  if (!key || !*key) return 0;
  const char *old = store_get_raw(ea_player_id_map, 32, "", key);
  const char *safe_old = old ? old : "";
  const char *safe_new = value ? value : "";
  if (!strcmp(safe_old, safe_new)) {
    (void)0;
    return 0;
  }

  int changed = 0;
  if (*safe_new) {
    if (!ea_identity_value_ok(safe_new)) {
      (void)0;
      return 0;
    }
    changed = store_set_raw(ea_player_id_map, 32, "", key, safe_new) > 0;
  } else {
    changed = store_remove_raw(ea_player_id_map, 32, "", key);
  }

  if (!changed) return 0;
  (void)0;
  nimble_queue_empty_broadcast_action("nimble.notification.playerIdMapChange");
  return 1;
}

static const char *ea_identity_get_map_value(const char *key) {
  return key ? store_get_raw(ea_player_id_map, 32, "", key) : NULL;
}

static jobject ea_identity_make_player_id_map(void) {
  const char *keys[32];
  const char *values[32];
  int used = 0;
  for (int i = 0; i < 32 && used < 32; ++i) {
    const PropertyEntry *entry = &ea_player_id_map[i];
    if (!entry->scope || !entry->key || !entry->value || !*entry->value)
      continue;
    keys[used] = entry->key;
    values[used] = entry->value;
    used++;
  }
  (void)0;
  return jni_make_string_map(keys, values, used);
}

static void compat_persist_game_specified_player_id(const char *value) {
  static const char scope[] =
      "nimble.persistence.DOCUMENT.com.ea.nimble.applicationEnvironment";
  static const char key[] =
      "nimble_applicationenvironment_game_specified_id";
  java_store_ensure_loaded();

  const int stored = value
      ? store_set_raw(property_store, 64, scope, key, value)
      : store_remove_raw(property_store, 64, scope, key);
  if (stored < 0) {
    nimble_persistence_faults++;
    (void)0;
    return;
  }
  nimble_persistence_accepted_writes++;
  if (stored > 0) nimble_persistence_flag_change();
  (void)0;
}

static void set_game_specified_player_id(const char *value,
                                                   const char *source) {
  if (value && *value && !ea_identity_value_ok(value)) {
    (void)0;
    return;
  }
  (void)ea_identity_store_map_value("gamePlayerId", value, source);

  compat_persist_game_specified_player_id(value);
}

static void compat_application_environment_restore(void) {
  static const char scope[] =
      "nimble.persistence.DOCUMENT.com.ea.nimble.applicationEnvironment";
  static const char key[] =
      "nimble_applicationenvironment_game_specified_id";
  const char *value = store_get(property_store, 64, scope, key);
  if (!value || !*value) {
    (void)0;
    return;
  }
  if (!ea_identity_value_ok(value)) {
    (void)0;
    return;
  }
  (void)0;
  (void)ea_identity_store_map_value("gamePlayerId", value,
                                    "DOCUMENT-restore");
}

static int synergy_store_nullable(PropertyEntry *store, int count,
                                  const char *scope, const char *key,
                                  const char *value) {
  return (value && *value)
      ? store_set_raw(store, count, scope, key, value)
      : store_remove_raw(store, count, scope, key);
}

static void synergy_id_manager_save(void) {
  static const char doc_scope[] =
      "nimble.persistence.DOCUMENT.com.ea.nimble.synergyidmanager.anonymousId";
  static const char cache_scope[] =
      "nimble.persistence.CACHE.com.ea.nimble.synergyidmanager";
  java_store_ensure_loaded();
  int ok = 1;
  if (store_set_raw(property_store, 64, doc_scope, "dataVersion", "1.0.0") < 0)
    ok = 0;
  if (synergy_store_nullable(property_store, 64, doc_scope, "anonymousId",
                             synergy_id_manager_anonymous_id) < 0)
    ok = 0;
  if (store_set_raw(property_store, 64, cache_scope, "dataVersion", "1.0.0") < 0)
    ok = 0;
  if (synergy_store_nullable(property_store, 64, cache_scope, "currentId",
                             synergy_current_id) < 0)
    ok = 0;
  if (synergy_store_nullable(property_store, 64, cache_scope, "authenticator",
                             synergy_authenticator) < 0)
    ok = 0;
  const int committed = ok ? java_store_save() : 0;
  if (!committed) nimble_persistence_faults++;
  (void)0;
}

static void synergy_queue_id_change(const char *action,
                                    const char *previous,
                                    const char *current) {
  const char *keys[] = {"previousSynergyId", "currentSynergyId"};
  const char *values[] = {previous ? previous : "", current ? current : ""};
  jobject extras = jni_make_string_map(keys, values, 2);
  jobject action_object = jni_make_string(action);
  if (extras && action_object)
    (void)nimble_queue_serializable_broadcast(action_object, extras);
  if (action_object) jni_free_wrapper(action_object);
}

static void synergy_id_manager_set_current(const char *value) {
  char previous[sizeof(synergy_current_id)];
  snprintf(previous, sizeof(previous), "%s", synergy_current_id);
  if (value && *value)
    snprintf(synergy_current_id, sizeof(synergy_current_id), "%s", value);
  else
    synergy_current_id[0] = 0;
  synergy_id_manager_save();
  if (strcmp(previous, synergy_current_id)) {
    synergy_queue_id_change(
        "nimble.synergyidmanager.notification.synergy_id_changed",
        previous, synergy_current_id);
    (void)0;
  }
}

static void synergy_id_manager_set_anonymous(const char *value) {
  char previous[sizeof(synergy_id_manager_anonymous_id)];
  snprintf(previous, sizeof(previous), "%s", synergy_id_manager_anonymous_id);
  if (value && *value)
    snprintf(synergy_id_manager_anonymous_id,
             sizeof(synergy_id_manager_anonymous_id), "%s", value);
  else if (!synergy_id_manager_anonymous_id[0])
    synergy_id_manager_anonymous_id[0] = 0;
  else
    return;
  synergy_id_manager_save();
  if (strcmp(previous, synergy_id_manager_anonymous_id)) {
    synergy_queue_id_change(
        "nimble.synergyidmanager.notification.anonymous_synergy_id_changed",
        previous, synergy_id_manager_anonymous_id);
    (void)0;
  }

  if (!synergy_authenticator[0])
    synergy_id_manager_set_current(synergy_id_manager_anonymous_id);
}

static void synergy_id_manager_wakeup(void) {
  static const char doc_scope[] =
      "nimble.persistence.DOCUMENT.com.ea.nimble.synergyidmanager.anonymousId";
  static const char cache_scope[] =
      "nimble.persistence.CACHE.com.ea.nimble.synergyidmanager";
  java_store_ensure_loaded();
  const char *anon = store_get(property_store, 64, doc_scope, "anonymousId");
  const char *current = store_get(property_store, 64, cache_scope, "currentId");
  const char *auth = store_get(property_store, 64, cache_scope, "authenticator");
  snprintf(synergy_id_manager_anonymous_id,
           sizeof(synergy_id_manager_anonymous_id), "%s", anon ? anon : "");
  snprintf(synergy_current_id,
           sizeof(synergy_current_id), "%s", current ? current : "");
  snprintf(synergy_authenticator,
           sizeof(synergy_authenticator), "%s", auth ? auth : "");
  (void)0;
  if (!synergy_current_id[0] && synergy_id_manager_anonymous_id[0])
    synergy_id_manager_set_current(synergy_id_manager_anonymous_id);
}

static void synergy_id_manager_on_startup_finished(void) {
  if (!synergy_environment_live || !synergy_anonymous_id[0])
    return;
  (void)0;
  synergy_id_manager_set_anonymous(synergy_anonymous_id);
  if (!synergy_current_id[0])
    synergy_id_manager_set_current(synergy_id_manager_anonymous_id);
}

static const char *ea_identity_effective_player_id(void) {

  const char *value = ea_identity_get_map_value("gamePlayerId");
  if (ea_identity_value_ok(value)) return value;
  value = ea_identity_get("ServerPlayerId");
  return ea_identity_value_ok(value) ? value : NULL;
}

static void persist_consent_age(long age, long birth_year, long birth_month) {
  char age_text[16];
  char year_text[16];
  char month_text[16];
  snprintf(age_text, sizeof(age_text), "%ld", age);
  snprintf(year_text, sizeof(year_text), "%ld", birth_year);
  snprintf(month_text, sizeof(month_text), "%ld", birth_month);
  java_store_ensure_loaded();
  int changed = 0;
  if (store_set_raw(property_store, 64, "agegate", "age", age_text) > 0) changed = 1;
  if (store_set_raw(property_store, 64, "agegate", "birthYear", year_text) > 0) changed = 1;
  if (store_set_raw(property_store, 64, "agegate", "birthMonth", month_text) > 0) changed = 1;

  if (store_set_raw(property_store, 64, "agegate", "ageUpToAdult", "false") > 0) changed = 1;
  if (changed) java_store_save();
}

static int reuse_persisted_consent_age(jobject self, jlong callback) {
  java_store_ensure_loaded();
  const char *year_text =
      store_get_raw(property_store, 64, "agegate", "birthYear");
  const char *month_text =
      store_get_raw(property_store, 64, "agegate", "birthMonth");
  if (!year_text || !month_text || !*year_text || !*month_text)
    return 0;

  const long birth_year = parse_decimal_strict(year_text);
  const long birth_month = parse_decimal_strict(month_text);
  time_t now = time(NULL);
  struct tm current = {0};
  if (!localtime_r(&now, &current)) {
    current.tm_year = 126;
    current.tm_mon = 7;
  }
  const long current_year = (long)current.tm_year + 1900;
  const long current_month = (long)current.tm_mon + 1;
  if (birth_year < current_year - 120 || birth_year > current_year ||
      birth_month < 1 || birth_month > 12 ||
      (birth_year == current_year && birth_month > current_month))
    return 0;

  long age = current_year - birth_year;
  if (current_month < birth_month) age--;
  if (age < 0 || age > 120)
    return 0;

  int age_gate_age = 16;
  int teen_age = 18;
  load_consent_age_thresholds(&age_gate_age, &teen_age);
  const int under_age = age < age_gate_age;
  const int teen = age >= age_gate_age && age < teen_age;

  persist_consent_age(age, birth_year, birth_month);

  char result[160];
  snprintf(result, sizeof(result),
           "{\"age\":%ld,\"underAge\":%s,\"teen\":%s,"
           "\"underAgeUser\":%s,\"teenUser\":%s}",
           age, under_age ? "true" : "false", teen ? "true" : "false",
           under_age ? "true" : "false", teen ? "true" : "false");
  queue_java_string_callback("onShowConsentComplete", self, callback, result);
  return 1;
}

static jobjectArray read_properties(jobject scope_argument, jobject keys) {
  const char *scope = jni_cstr(scope_argument);
  if (!scope) scope = "";
  const int count = jni_object_array_length(keys);
  const char **values = calloc((size_t)count * 2 + 1, sizeof(*values));
  if (!values) return NULL;
  int used = 0;
  for (int i = 0; i < count; i++) {
    const char *key = jni_cstr(jni_object_array_get(keys, i));
    const char *value = key ? store_get(property_store, 64, scope, key) : NULL;
    if (!value) continue;
    values[used++] = key;
    values[used++] = value;
  }
  jobjectArray result = jni_make_string_array(values, used);
  free(values);
  return result;
}

static void write_properties(jobject scope_argument, jobject values) {
  const char *scope = jni_cstr(scope_argument);
  if (!scope) scope = "";
  const int count = jni_object_array_length(values) & ~1;
  java_store_ensure_loaded();
  int changed = 0;
  for (int i = 0; i < count; i += 2) {
    const char *key = jni_cstr(jni_object_array_get(values, i));
    const char *value = jni_cstr(jni_object_array_get(values, i + 1));
    if (store_set_raw(property_store, 64, scope, key, value) > 0) changed = 1;
  }
  if (changed) java_store_save();
}

static jstring get_string_store(jobject key_argument) {
  const char *key = jni_cstr(key_argument);
  const char *value = key ? store_get(string_store, 32, "", key) : NULL;
  if (!value && key && !strcmp(key, "LocationISOCode")) {

    value = get_switch_locale().country;
  }
  return value ? jni_make_string(value) : NULL;
}

static void set_string_store(jobject key_argument, jobject value_argument) {
  const char *key = jni_cstr(key_argument);
  const char *value = jni_cstr(value_argument);
  java_store_ensure_loaded();
  if (store_set_raw(string_store, 32, "", key, value) > 0)
    java_store_schedule_deferred_save();
}

typedef enum {
  HTTP_ANDROID,
  HTTP_GLU,
  HTTP_DOWNLOAD,
  HTTP_SYNERGY_DIRECTOR,
  HTTP_SYNERGY_BOOTSTRAP_DIRECTION,
  HTTP_SYNERGY_BOOTSTRAP_DEVICE_ID,
  HTTP_SYNERGY_BOOTSTRAP_ANON_UID,
  HTTP_MTX,
  HTTP_ACCOUNT_REGISTER
} HttpKind;
typedef struct {
  CURL *curl;
  struct curl_slist *headers;
  HttpBuffer response, response_headers;
  HttpKind kind;
  jobject self;
  jlong callback;
  char *url, *method, *body, *destination;
  int body_length;
  u64 startup_profile_start_tick;
} HttpRequest;


#define MAX_HTTP_REQUESTS 16
static CURLM *http_multi;
static HttpRequest *http_requests[MAX_HTTP_REQUESTS];
static int http_request_count;
static int curl_ready;

#if PVZ2_ENABLE_STARTUP_PROFILER
static const char *startup_profile_http_kind(HttpKind kind) {
  switch (kind) {
    case HTTP_ANDROID: return "android";
    case HTTP_GLU: return "glu";
    case HTTP_DOWNLOAD: return "download";
    case HTTP_SYNERGY_DIRECTOR: return "synergy-director";
    case HTTP_SYNERGY_BOOTSTRAP_DIRECTION: return "synergy-direction";
    case HTTP_SYNERGY_BOOTSTRAP_DEVICE_ID: return "synergy-device-id";
    case HTTP_SYNERGY_BOOTSTRAP_ANON_UID: return "synergy-anon";
    case HTTP_MTX: return "mtx";
    case HTTP_ACCOUNT_REGISTER: return "account";
    default: return "unknown";
  }
}

static void startup_profile_safe_url(const char *url, char *out, size_t cap) {
  if (!out || !cap) return;
  if (!url) { snprintf(out, cap, "?"); return; }
  size_t n = 0;
  while (url[n] && url[n] != '?' && url[n] != '#' && n + 1 < cap) {
    out[n] = url[n];
    ++n;
  }
  out[n] = 0;
}

#endif

void pvz2_startup_profile_snapshot(int loading_state) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (!startup_profile_running) return;
  (void)0;
#else
  (void)loading_state;
#endif
}

static void http_pump(void);

static void http_request_free(HttpRequest *request) {
  if (!request) return;
  if (request->curl) curl_easy_cleanup(request->curl);
  curl_slist_free_all(request->headers);
  free(request->response.data);
  free(request->response_headers.data);
  free(request->url); free(request->method); free(request->body);
  free(request->destination); free(request);
}

static void ea_identity_prepare_joust_request(const HttpRequest *request,
                                              const char *url, const void *body,
                                              int body_length,
                                              char *url_out, size_t url_cap,
                                              char *body_out, size_t body_cap,
                                              const char **effective_url,
                                              const void **effective_body,
                                              int *effective_body_length) {
  *effective_url = url;
  *effective_body = body;
  *effective_body_length = body_length;
  if (!request || request->kind != HTTP_ANDROID || !url ||
      !strstr(url, "/joust/v1/"))
    return;
  const char *authoritative = ea_identity_effective_player_id();
  if (!ea_identity_value_ok(authoritative)) return;

  const char *parameter = strstr(url, "playerId=");
  if (parameter) {
    const char *value = parameter + strlen("playerId=");
    const char *after = strchr(value, '&');
    if (!after) after = url + strlen(url);
    const size_t prefix = (size_t)(value - url);
    if (prefix < url_cap) {
      const int written = snprintf(url_out, url_cap, "%.*s%s%s",
                                   (int)prefix, url, authoritative, after);
      if (written > 0 && (size_t)written < url_cap) {
        *effective_url = url_out;
        (void)0;
      }
    }
  }

  if (body && body_length > 0 && body_cap > 0 &&
      strstr(url, "/joust/v1/registerForTournament")) {
    const char *text = (const char *)body;
    const char marker[] = "\"playerId\":\"";
    const char *start = NULL;
    for (int i = 0; i + (int)sizeof(marker) - 1 <= body_length; ++i) {
      if (!memcmp(text + i, marker, sizeof(marker) - 1)) {
        start = text + i + sizeof(marker) - 1;
        break;
      }
    }
    if (start) {
      const char *limit = text + body_length;
      const char *finish = start;
      while (finish < limit && *finish != '"') ++finish;
      if (finish < limit) {
        const size_t prefix = (size_t)(start - text);
        const size_t suffix = (size_t)(limit - finish);
        const size_t needed = prefix + strlen(authoritative) + suffix;
        if (needed < body_cap) {
          memcpy(body_out, text, prefix);
          memcpy(body_out + prefix, authoritative, strlen(authoritative));
          memcpy(body_out + prefix + strlen(authoritative), finish, suffix);
          *effective_body = body_out;
          *effective_body_length = (int)needed;
          (void)0;
        }
      }
    }
  }
}

static int http_request_start(HttpRequest *request, const char *url,
                              const char *method, const char *raw_headers,
                              const void *body, int body_length, long timeout_ms) {
  if (!request || !url || !*url || body_length < 0 ||
      http_request_count >= MAX_HTTP_REQUESTS)
    return 0;
  char identity_url[2048];
  char identity_body[512];
  const char *effective_url = url;
  const void *effective_body = body;
  int effective_body_length = body_length;
  ea_identity_prepare_joust_request(request, url, body, body_length,
                                    identity_url, sizeof(identity_url),
                                    identity_body, sizeof(identity_body),
                                    &effective_url, &effective_body,
                                    &effective_body_length);
  if (!curl_ready && curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 0;
  curl_ready = 1;
  if (!http_multi && !(http_multi = curl_multi_init())) return 0;

  request->url = strdup(effective_url);
  request->method = strdup(method && *method ? method : "GET");
  request->body_length = effective_body_length;
  if (effective_body_length > 0) {
    request->body = malloc((size_t)effective_body_length);
    if (request->body) memcpy(request->body, effective_body, (size_t)effective_body_length);
  }
  if (!request->url || !request->method ||
      (effective_body_length > 0 && !request->body))
    return 0;
  ((void)0);
  request->curl = curl_easy_init();
  if (!request->curl) return 0;

  while (raw_headers && *raw_headers) {
    const char *end = strchr(raw_headers, '\n');
    const size_t length = end ? (size_t)(end - raw_headers) : strlen(raw_headers);
    if (length) {
      char line[512];
      const size_t copy = length < sizeof(line) - 1 ? length : sizeof(line) - 1;
      memcpy(line, raw_headers, copy); line[copy] = 0;
      request->headers = curl_slist_append(request->headers, line);
    }
    if (!end) break;
    raw_headers = end + 1;
  }

  CURL *curl = request->curl;
  curl_easy_setopt(curl, CURLOPT_URL, request->url);
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request->method);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request->headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &request->response);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, http_write);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &request->response_headers);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, PVZ2_USER_AGENT);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 30000L);

  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "identity");
  curl_easy_setopt(curl, CURLOPT_HTTP_CONTENT_DECODING, 0L);
  curl_easy_setopt(curl, CURLOPT_VERBOSE, 0L);

  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  if (effective_body_length > 0) {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request->body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)effective_body_length);
  }
  curl_easy_setopt(curl, CURLOPT_PRIVATE, request);
  if (curl_multi_add_handle(http_multi, curl) != CURLM_OK) return 0;
  request->startup_profile_start_tick = armGetSystemTick();
  http_requests[http_request_count++] = request;
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (startup_profile_running) {
    char safe_url[384];
    startup_profile_safe_url(request->url, safe_url, sizeof(safe_url));
    (void)0;
  }
#endif
  return 1;
}

static void account_log_callback_url(const char *url) {
  if (!url || !*url) {
    (void)0;
    return;
  }

  char safe[256];
  size_t n = 0;
  while (url[n] && url[n] != '?' && url[n] != '#') {
    if (n + 1 >= sizeof(safe)) break;
    safe[n] = url[n];
    n++;
  }
  safe[n] = '\0';
  (void)0;
}

static void switch_ea_login_webview(const char *url,
                                    const char *redirect_url) {
  if (!url || strncmp(url, "https://", 8) != 0) {
    (void)0;
    return;
  }
  const AppletType applet_type = appletGetAppletType();
  (void)0;
  if (applet_type != AppletType_Application) {
    (void)0;
    return;
  }
  WebCommonConfig config;
  WebCommonReply reply;

  Result rc = webPageCreate(&config, url);
  if (R_FAILED(rc)) {
    (void)0;
    return;
  }

  static const char *const whitelist = "^https://.*$";
  Result whitelist_rc = webConfigSetWhitelist(&config, whitelist);
  (void)0;
  if (R_FAILED(whitelist_rc)) return;

  (void)0;

  memset(&reply, 0, sizeof(reply));

  rc = webConfigShow(&config, &reply);
  if (R_FAILED(rc)) {
    (void)0;
    return;
  }
  WebExitReason reason = WebExitReason_UnknownE;
  webReplyGetExitReason(&reply, &reason);
  char callback[1024] = {0};
  size_t callback_size = 0;
  if (R_SUCCEEDED(webReplyGetLastUrl(&reply, callback, sizeof(callback),
                                     &callback_size))) {
    account_log_callback_url(callback);
  }
  (void)0;
  (void)0;
}

static const char *json_value_start(const char *begin, const char *end,
                                    const char *key) {
  char needle[96];
  if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle))
    return NULL;
  const char *p = begin;
  while (p && p < end) {
    p = strstr(p, needle);
    if (!p || p >= end) return NULL;
    p += strlen(needle);
    while (p < end && isspace((unsigned char)*p)) ++p;
    if (p >= end || *p != ':') continue;
    ++p;
    while (p < end && isspace((unsigned char)*p)) ++p;
    return p < end ? p : NULL;
  }
  return NULL;
}

static int json_copy_string_at(const char *value, const char *end,
                               char *out, size_t capacity) {
  if (!value || value >= end || *value != '"' || capacity == 0) return 0;
  ++value;
  size_t used = 0;
  while (value < end && *value) {
    if (*value == '"') {
      out[used] = 0;
      return 1;
    }
    unsigned char c = (unsigned char)*value++;
    if (c == '\\' && value < end) {
      const char escaped = *value++;
      switch (escaped) {
        case '"': c = '"'; break;
        case '\\': c = '\\'; break;
        case '/': c = '/'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'n': c = '\n'; break;
        case 'r': c = '\r'; break;
        case 't': c = '\t'; break;
        case 'u':

          c = '?';
          for (int i = 0; i < 4 && value < end; ++i) ++value;
          break;
        default: c = (unsigned char)escaped; break;
      }
    }
    if (used + 1 < capacity) out[used++] = (char)c;
  }
  out[used < capacity ? used : capacity - 1] = 0;
  return 0;
}

static int json_copy_string(const char *begin, const char *end,
                            const char *const *keys, int key_count,
                            char *out, size_t capacity) {
  for (int i = 0; i < key_count; ++i) {
    const char *value = json_value_start(begin, end, keys[i]);
    if (value && json_copy_string_at(value, end, out, capacity)) return 1;
  }
  if (capacity) out[0] = 0;
  return 0;
}

static int json_number(const char *begin, const char *end,
                       const char *const *keys, int key_count, double *out) {
  for (int i = 0; i < key_count; ++i) {
    const char *value = json_value_start(begin, end, keys[i]);
    if (!value || value >= end) continue;
    char *after = NULL;
    const double number = strtod(value, &after);
    if (after != value && after <= end) {
      *out = number;
      return 1;
    }
  }
  return 0;
}

static int json_boolean(const char *begin, const char *end,
                        const char *const *keys, int key_count, int *out) {
  for (int i = 0; i < key_count; ++i) {
    const char *value = json_value_start(begin, end, keys[i]);
    if (!value || value >= end) continue;
    if ((size_t)(end - value) >= 4 && !strncmp(value, "true", 4)) {
      *out = 1; return 1;
    }
    if ((size_t)(end - value) >= 5 && !strncmp(value, "false", 5)) {
      *out = 0; return 1;
    }
  }
  return 0;
}

static void capture_director_identity(const unsigned char *data, size_t length) {
  if (!data || !length || length > 4 * 1024 * 1024) return;
  char *json = malloc(length + 1);
  if (!json) return;
  memcpy(json, data, length);
  json[length] = 0;

  const char *end = json + length;
  const char *sell_keys[] = {"sellId"};
  const char *product_keys[] = {"productId"};
  char text[64];
  double number = 0;

  if (json_copy_string(json, end, sell_keys, 1, text, sizeof(text)) && text[0]) {
    snprintf(director_sell_id, sizeof(director_sell_id), "%s", text);
  } else if (json_number(json, end, sell_keys, 1, &number) && number >= 0) {
    snprintf(director_sell_id, sizeof(director_sell_id), "%.0f", number);
  }

  text[0] = 0;
  number = 0;
  if (json_copy_string(json, end, product_keys, 1, text, sizeof(text)) && text[0]) {
    snprintf(director_product_id, sizeof(director_product_id), "%s", text);
  } else if (json_number(json, end, product_keys, 1, &number) && number >= 0) {
    snprintf(director_product_id, sizeof(director_product_id), "%.0f", number);
  }

  free(json);
}

static const char *json_object_start(const char *begin, const char *at) {
  int depth = 0;
  for (const char *p = at; p > begin; ) {
    --p;
    if (*p == '}') ++depth;
    else if (*p == '{') {
      if (!depth) return p;
      --depth;
    }
  }
  return begin;
}

static const char *json_object_end(const char *start, const char *limit) {
  int depth = 0;
  int quoted = 0;
  int escaped = 0;
  for (const char *p = start; p < limit; ++p) {
    const char c = *p;
    if (quoted) {
      if (escaped) escaped = 0;
      else if (c == '\\') escaped = 1;
      else if (c == '"') quoted = 0;
      continue;
    }
    if (c == '"') quoted = 1;
    else if (c == '{') ++depth;
    else if (c == '}' && --depth == 0) return p + 1;
  }
  return limit;
}

typedef struct {
  char sku[256], sell_id[256], title[256], description[512];
  char formatted_price[128], metadata_url[512];
  JniCatalogItem item;
} ParsedCatalogItem;

static void catalog_sku_from_desc2(const char *desc2, const char *sell_id,
                                   char *out, size_t capacity) {
  if (!desc2 || !*desc2 || !capacity) return;
  char marker[320];
  snprintf(marker, sizeof(marker), "skuAlias_%s=", sell_id ? sell_id : "");
  const char *value = strstr(desc2, marker);
  if (!value) return;
  value += strlen(marker);
  size_t used = 0;
  while (value[used] && value[used] != ';' && value[used] != ',' &&
         !isspace((unsigned char)value[used]) && used + 1 < capacity) {
    out[used] = value[used];
    ++used;
  }
  out[used] = 0;
}

static jobject parse_catalog_response(const unsigned char *data, size_t length,
                                      int *item_count) {
  if (item_count) *item_count = 0;
  if (!data || !length || length > 4 * 1024 * 1024) return NULL;
  char *json = malloc(length + 1);
  if (!json) return NULL;
  memcpy(json, data, length);
  json[length] = 0;

  ParsedCatalogItem parsed[128];
  JniCatalogItem items[128];
  int count = 0;
  const char *cursor = json;
  const char *limit = json + length;
  while (count < (int)(sizeof(parsed) / sizeof(parsed[0]))) {
    const char *sell_key = strstr(cursor, "\"sellId\"");
    if (!sell_key || sell_key >= limit) break;
    const char *object = json_object_start(json, sell_key);
    const char *end = json_object_end(object, limit);
    if (end <= object) break;

    ParsedCatalogItem *entry = &parsed[count];
    memset(entry, 0, sizeof(*entry));
    const char *sell_keys[] = {"sellId", "sellID", "id"};
    const char *sku_keys[] = {"sku", "itemSku", "productId"};
    const char *title_keys[] = {"title", "name"};
    const char *description_keys[] = {"description", "desc", "desc1"};
    const char *price_text_keys[] = {"formattedPrice", "formatted_price",
                                     "priceWithCurrencyAndFormat"};
    const char *metadata_keys[] = {"packUrl", "metaDataUrl", "metadataUrl",
                                   "metadata"};
    json_copy_string(object, end, sell_keys, 3, entry->sell_id,
                     sizeof(entry->sell_id));
    if (!entry->sell_id[0]) { cursor = end; continue; }
    json_copy_string(object, end, sku_keys, 3, entry->sku, sizeof(entry->sku));
    json_copy_string(object, end, title_keys, 2, entry->title, sizeof(entry->title));
    json_copy_string(object, end, description_keys, 3, entry->description,
                     sizeof(entry->description));
    json_copy_string(object, end, price_text_keys, 3, entry->formatted_price,
                     sizeof(entry->formatted_price));
    json_copy_string(object, end, metadata_keys, 4, entry->metadata_url,
                     sizeof(entry->metadata_url));

    char desc2[1024] = {0};
    const char *desc2_keys[] = {"desc2"};
    json_copy_string(object, end, desc2_keys, 1, desc2, sizeof(desc2));
    if (!entry->sku[0]) catalog_sku_from_desc2(desc2, entry->sell_id,
                                               entry->sku, sizeof(entry->sku));
    if (!entry->sku[0]) {
      strncpy(entry->sku, entry->sell_id, sizeof(entry->sku) - 1);
      entry->sku[sizeof(entry->sku) - 1] = 0;
    }

    double price = 0;
    const char *price_keys[] = {"price", "priceDecimal", "amount"};
    json_number(object, end, price_keys, 3, &price);
    int consumable = 0;
    const char *consumable_keys[] = {"consumable"};
    json_boolean(object, end, consumable_keys, 1, &consumable);
    char offer_type[64] = {0};
    const char *offer_keys[] = {"offerType", "itemType", "type"};
    json_copy_string(object, end, offer_keys, 3, offer_type, sizeof(offer_type));
    const int subscription = !strcasecmp(offer_type, "Subscription");
    int is_free = 0;
    const char *free_keys[] = {"isFree", "free"};
    if (!json_boolean(object, end, free_keys, 2, &is_free)) is_free = price <= 0;

    entry->item.sku = entry->sku;
    entry->item.sell_id = entry->sell_id;
    entry->item.title = entry->title;
    entry->item.description = entry->description;
    entry->item.formatted_price = entry->formatted_price;
    entry->item.metadata_url = entry->metadata_url;
    entry->item.price = (float)price;
    entry->item.item_type = subscription ? 2 : (consumable ? 0 : 1);
    entry->item.is_free = is_free;

    int duplicate = 0;
    for (int i = 0; i < count; ++i)
      if (!strcmp(parsed[i].sell_id, entry->sell_id)) duplicate = 1;
    if (!duplicate) items[count++] = entry->item;
    cursor = end;
  }

  jobject list = jni_make_catalog_list(items, count);
  if (item_count) *item_count = count;
  free(json);
  return list;
}

static int copy_json_array(const unsigned char *data, size_t length,
                           const char *key, char *out, size_t capacity) {
  if (out && capacity) out[0] = 0;
  if (!data || !length || length > 4 * 1024 * 1024 || !key ||
      !out || capacity < 2)
    return 0;

  char *json = malloc(length + 1);
  if (!json) return 0;
  memcpy(json, data, length);
  json[length] = 0;
  const char *begin = json;
  const char *limit = json + length;
  const char *start = json_value_start(begin, limit, key);
  int found = 0;
  if (start && *start == '[') {
    int depth = 0;
    int quoted = 0;
    int escaped = 0;
    const char *end = start;
    for (; end < limit; ++end) {
      const char c = *end;
      if (quoted) {
        if (escaped) escaped = 0;
        else if (c == '\\') escaped = 1;
        else if (c == '"') quoted = 0;
        continue;
      }
      if (c == '"') quoted = 1;
      else if (c == '[') ++depth;
      else if (c == ']' && --depth == 0) {
        ++end;
        const size_t copy = (size_t)(end - start) < capacity - 1 ?
                            (size_t)(end - start) : capacity - 1;
        memcpy(out, start, copy);
        out[copy] = 0;
        found = 1;
        break;
      }
    }
  }
  free(json);
  return found;
}

static int parse_synergy_product(const unsigned char *data, size_t length,
                                 char *out, size_t capacity) {
  if (out && capacity) out[0] = 0;
  if (!data || !length || length > 4 * 1024 * 1024 || !out || capacity < 8)
    return 0;

  char *json = malloc(length + 1);
  if (!json) return 0;
  memcpy(json, data, length);
  json[length] = 0;

  const char *begin = json;
  const char *limit = json + length;
  const char *server_data = json_value_start(begin, limit, "serverData");
  int found = 0;
  if (server_data && *server_data == '[') {
    const char *cursor = server_data + 1;
    while (cursor < limit && *cursor != ']') {
      while (cursor < limit && (*cursor == ',' || isspace((unsigned char)*cursor)))
        ++cursor;
      if (cursor >= limit || *cursor == ']') break;
      if (*cursor != '{') { ++cursor; continue; }

      const char *object_end = json_object_end(cursor, limit);
      if (object_end <= cursor) break;
      char key[128];
      char value[1024];
      const char *key_names[] = {"key"};
      const char *value_names[] = {"value"};
      if (json_copy_string(cursor, object_end, key_names, 1,
                           key, sizeof(key)) &&
          !strcmp(key, "synergy.product") &&
          json_copy_string(cursor, object_end, value_names, 1,
                           value, sizeof(value)) &&
          (!strncmp(value, "https://", 8) || !strncmp(value, "http://", 7))) {
        snprintf(out, capacity, "%s", value);
        found = 1;
        break;
      }
      cursor = object_end;
    }
  }
  free(json);
  return found;
}

static int append_url_parameter(char *url, size_t capacity, size_t *used,
                                int *first, const char *key, const char *value) {
  static const char hex[] = "0123456789ABCDEF";
  if (!url || !used || !first || !key || !value || *used >= capacity)
    return 0;
  int count = snprintf(url + *used, capacity - *used, "%c%s=",
                       *first ? '?' : '&', key);
  if (count < 0 || (size_t)count >= capacity - *used) return 0;
  *used += (size_t)count;
  for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
    const unsigned char c = *p;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      if (*used + 1 >= capacity) return 0;
      url[(*used)++] = (char)c;
    } else {
      if (*used + 3 >= capacity) return 0;
      url[(*used)++] = '%';
      url[(*used)++] = hex[c >> 4];
      url[(*used)++] = hex[c & 15];
    }
  }
  url[*used] = 0;
  *first = 0;
  return 1;
}

static const char *synergy_application_bundle_id(void) {
  return PVZ2_PACKAGE_NAME;
}

static const char *synergy_device_manufacturer(void) {
  return "Nintendo";
}

static const char *synergy_device_model(void) {
  return "Nintendo Switch";
}

static const char *synergy_device_brand(void) {
  return "Nintendo";
}

static const char *synergy_device_codename(void) {
  return "NX";
}

static const char *synergy_device_fingerprint(void) {

  return "Horizon";
}

static const char *synergy_device_string(void) {

  return "NintendoNintendo Switch";
}

static int synergy_json_scalar_string(const unsigned char *data, size_t length,
                                      const char *key, char *out,
                                      size_t capacity) {
  if (out && capacity) out[0] = 0;
  if (!data || !length || length > 4u * 1024u * 1024u || !key || !out ||
      capacity < 2)
    return 0;
  char *json = malloc(length + 1u);
  if (!json) return 0;
  memcpy(json, data, length);
  json[length] = 0;
  const char *limit = json + length;
  const char *value = json_value_start(json, limit, key);
  int found = 0;
  if (value && value < limit) {
    if (*value == '"') {
      found = json_copy_string_at(value, limit, out, capacity);
    } else {
      const char *end = value;
      while (end < limit && *end && *end != ',' && *end != '}' &&
             !isspace((unsigned char)*end))
        ++end;
      size_t n = (size_t)(end - value);
      if (n > 0 && n < capacity) {
        int numeric = 1;
        for (size_t i = 0; i < n; ++i) {
          if ((i == 0 && value[i] == '-') || isdigit((unsigned char)value[i]))
            continue;
          numeric = 0;
          break;
        }
        if (numeric) {
          memcpy(out, value, n);
          out[n] = 0;
          found = 1;
        }
      }
    }
  }
  free(json);
  return found;
}

static int synergy_server_url(const unsigned char *data, size_t length,
                              const char *wanted_key, char *out,
                              size_t capacity) {
  if (out && capacity) out[0] = 0;
  if (!data || !length || length > 4u * 1024u * 1024u || !wanted_key ||
      !out || capacity < 8)
    return 0;
  char *json = malloc(length + 1u);
  if (!json) return 0;
  memcpy(json, data, length);
  json[length] = 0;
  const char *limit = json + length;
  const char *server_data = json_value_start(json, limit, "serverData");
  int found = 0;
  if (server_data && *server_data == '[') {
    const char *cursor = server_data + 1;
    while (cursor < limit && *cursor != ']') {
      while (cursor < limit && (*cursor == ',' || isspace((unsigned char)*cursor)))
        ++cursor;
      if (cursor >= limit || *cursor == ']') break;
      if (*cursor != '{') { ++cursor; continue; }
      const char *object_end = json_object_end(cursor, limit);
      if (object_end <= cursor) break;
      char key[160];
      char value[1024];
      const char *key_names[] = {"key"};
      const char *value_names[] = {"value"};
      if (json_copy_string(cursor, object_end, key_names, 1,
                           key, sizeof(key)) &&
          !strcmp(key, wanted_key) &&
          json_copy_string(cursor, object_end, value_names, 1,
                           value, sizeof(value)) &&
          (!strncmp(value, "https://", 8) || !strncmp(value, "http://", 7))) {
        snprintf(out, capacity, "%s", value);
        found = 1;
        break;
      }
      cursor = object_end;
    }
  }
  free(json);
  return found;
}

static int synergy_json_copy_string_value(const unsigned char *data,
                                          size_t length, const char *key,
                                          char *out, size_t capacity) {
  if (out && capacity) out[0] = 0;
  if (!data || !length || length > 4u * 1024u * 1024u || !key || !out ||
      capacity < 2)
    return 0;
  char *json = malloc(length + 1u);
  if (!json) return 0;
  memcpy(json, data, length);
  json[length] = 0;
  const char *keys[] = {key};
  const int found = json_copy_string(json, json + length, keys, 1,
                                     out, capacity);
  free(json);
  return found;
}

static void synergy_capture_direction_response(const unsigned char *data,
                                               size_t length) {
  free(synergy_direction_json);
  synergy_direction_json = NULL;
  synergy_direction_json_length = 0;
  if (!data || !length || length > 4u * 1024u * 1024u) return;
  synergy_direction_json = malloc(length + 1u);
  if (!synergy_direction_json) return;
  memcpy(synergy_direction_json, data, length);
  synergy_direction_json[length] = 0;
  synergy_direction_json_length = length;
  struct timespec now;
  if (clock_gettime(CLOCK_REALTIME, &now) == 0)
    synergy_direction_timestamp_ms =
        (long long)now.tv_sec * 1000LL + (long long)now.tv_nsec / 1000000LL;
  else
    synergy_direction_timestamp_ms = (long long)time(NULL) * 1000LL;
  const SwitchLocaleInfo locale = get_switch_locale();
  snprintf(synergy_direction_language, sizeof(synergy_direction_language),
           "%s", locale.locale);
}

#define SYNERGY_BOOTSTRAP_CACHE_SCOPE "pvz2_rf_nx.synergyBootstrap"
#define SYNERGY_BOOTSTRAP_CACHE_MAX_AGE_SECONDS (7LL * 24LL * 60LL * 60LL)

static int synergy_parse_direction_state(const unsigned char *data,
                                         size_t length) {
  synergy_hw_id[0] = 0;
  synergy_bootstrap_sell_id[0] = 0;
  synergy_user_url[0] = 0;
  synergy_json_scalar_string(data, length, "sellId", synergy_bootstrap_sell_id,
                             sizeof(synergy_bootstrap_sell_id));
  return synergy_json_scalar_string(data, length, "hwId", synergy_hw_id,
                                    sizeof(synergy_hw_id)) &&
         synergy_server_url(data, length, "synergy.user", synergy_user_url,
                            sizeof(synergy_user_url));
}

static int synergy_restore_bootstrap_cache(void) {
  const char *version = store_get_raw(property_store, 64,
                                      SYNERGY_BOOTSTRAP_CACHE_SCOPE, "version");
  const char *locale = store_get_raw(property_store, 64,
                                     SYNERGY_BOOTSTRAP_CACHE_SCOPE, "locale");
  const char *saved_epoch = store_get_raw(property_store, 64,
                                          SYNERGY_BOOTSTRAP_CACHE_SCOPE,
                                          "savedEpoch");
  const char *direction = store_get_raw(property_store, 64,
                                        SYNERGY_BOOTSTRAP_CACHE_SCOPE,
                                        "directionJson");
  const char *device_id = store_get_raw(property_store, 64,
                                        SYNERGY_BOOTSTRAP_CACHE_SCOPE,
                                        "eaDeviceId");
  if (!version || strcmp(version, GAME_VERSION) || !locale || !saved_epoch ||
      !direction || !*direction || !device_id || !*device_id)
    return 0;

  const SwitchLocaleInfo current_locale = get_switch_locale();
  if (strcmp(locale, current_locale.locale)) return 0;

  char *end = NULL;
  const long long stored = strtoll(saved_epoch, &end, 10);
  const long long now = (long long)time(NULL);
  if (!end || *end || stored <= 0 || now <= 0 || stored > now + 300 ||
      now - stored > SYNERGY_BOOTSTRAP_CACHE_MAX_AGE_SECONDS)
    return 0;

  const size_t length = strlen(direction);
  if (!length || length > 4u * 1024u * 1024u) return 0;

  synergy_capture_direction_response((const unsigned char *)direction, length);
  if (!synergy_direction_json ||
      !synergy_parse_direction_state((const unsigned char *)direction, length)) {
    free(synergy_direction_json);
    synergy_direction_json = NULL;
    synergy_direction_json_length = 0;
    return 0;
  }

  snprintf(synergy_ea_device_id, sizeof(synergy_ea_device_id), "%s", device_id);
  synergy_direction_ready = 1;
  synergy_device_id_done = 1;
  return 1;
}

static void synergy_save_bootstrap_cache(void) {
  if (!synergy_direction_json || !synergy_direction_json_length ||
      !synergy_ea_device_id[0])
    return;

  const SwitchLocaleInfo locale = get_switch_locale();
  char saved_epoch[32];
  snprintf(saved_epoch, sizeof(saved_epoch), "%lld", (long long)time(NULL));

  int changed = 0;
  const struct {
    const char *key;
    const char *value;
  } entries[] = {
      {"version", GAME_VERSION},
      {"locale", locale.locale},
      {"savedEpoch", saved_epoch},
      {"directionJson", synergy_direction_json},
      {"eaDeviceId", synergy_ea_device_id},
  };

  for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
    const int rc = store_set_raw(property_store, 64,
                                 SYNERGY_BOOTSTRAP_CACHE_SCOPE,
                                 entries[i].key, entries[i].value);
    if (rc < 0) return;
    if (rc > 0) changed = 1;
  }
  if (changed) (void)java_store_save();
}

static int synergy_direction_scalar(const char *key, char *out,
                                    size_t capacity) {
  return synergy_direction_json &&
         synergy_json_scalar_string((const unsigned char *)synergy_direction_json,
                                    synergy_direction_json_length, key, out, capacity);
}

static int synergy_direction_string(const char *key, char *out,
                                    size_t capacity) {
  return synergy_direction_json &&
         synergy_json_copy_string_value((const unsigned char *)synergy_direction_json,
                                        synergy_direction_json_length, key, out, capacity);
}

static int synergy_direction_server_url(const char *key, char *out,
                                        size_t capacity) {
  return synergy_direction_json &&
         synergy_server_url((const unsigned char *)synergy_direction_json,
                            synergy_direction_json_length, key, out, capacity);
}

static int synergy_direction_int(const char *key, int fallback) {
  char value[64];
  if (!synergy_direction_scalar(key, value, sizeof(value))) return fallback;
  char *end = NULL;
  long parsed = strtol(value, &end, 10);
  if (!end || *end || parsed < INT_MIN || parsed > INT_MAX) return fallback;
  return (int)parsed;
}

static int synergy_direction_feature_disabled(const char *wanted) {
  if (!synergy_direction_json || !wanted || !*wanted) return 0;
  const char *begin = synergy_direction_json;
  const char *limit = begin + synergy_direction_json_length;
  const char *array = json_value_start(begin, limit, "disabledFeatures");
  if (!array || *array != '[') return 0;
  const char *cursor = array + 1;
  while (cursor < limit && *cursor != ']') {
    while (cursor < limit && (*cursor == ',' || isspace((unsigned char)*cursor)))
      ++cursor;
    if (cursor >= limit || *cursor == ']') break;
    if (*cursor != '"') { ++cursor; continue; }
    char feature[256];
    if (json_copy_string_at(cursor, limit, feature, sizeof(feature)) &&
        !strcmp(feature, wanted))
      return 1;
    ++cursor;
    while (cursor < limit && *cursor != '"' && *cursor != ',' && *cursor != ']')
      ++cursor;
    if (cursor < limit && *cursor == '"') ++cursor;
  }
  return 0;
}

static int synergy_start_synergy_getdeviceid(void);
static int synergy_start_synergy_getanonuid(void);

static void synergy_direction_complete(const HttpRequest *request,
                                                CURLcode code, long status,
                                                int ok) {
  synergy_direction_in_flight = 0;
  synergy_direction_ready = 1;
  const unsigned char *data = request ? request->response.data : NULL;
  const size_t length = request ? request->response.size : 0u;
  (void)0;
  if (ok) synergy_capture_direction_response(data, length);
  (void)0;

  if (!ok || !synergy_parse_direction_state(data, length)) {
    synergy_update_in_progress = 0;
    (void)0;
    (void)0;
    (void)0;
    return;
  }

  (void)0;
  synergy_device_id_pending = 1;
  (void)0;
  (void)0;
}

static int synergy_start_synergy_getdeviceid(void) {
  if (!synergy_device_id_pending ||
      synergy_device_id_in_flight ||
      synergy_device_id_done)
    return 0;
  if (!synergy_user_url[0] || !synergy_hw_id[0] ||
      !synergy_session_id[0]) {
    (void)0;
    synergy_device_id_pending = 0;
    return 0;
  }

  const SwitchLocaleInfo locale = get_switch_locale();
  const char *android_id = device_uuid();
  if (!android_id || !*android_id) {
    (void)0;
    synergy_device_id_pending = 0;
    return 0;
  }

  char url[4096];
  const int base_len = snprintf(url, sizeof(url), "%s%s",
                                synergy_user_url,
                                "/user/api/android/getDeviceID");
  if (base_len < 0 || base_len >= (int)sizeof(url)) return 0;
  size_t used = (size_t)base_len;
  int first = 1;

  if (!append_url_parameter(url, sizeof(url), &used, &first, "appVer", GAME_VERSION) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "appLang", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "localization", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLanguage", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLocale", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "hwId", synergy_hw_id) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "apiVer", "1.0.0") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "androidId", android_id)) {
    (void)0;
    return 0;
  }

  char headers[768];
  const int header_length = snprintf(
      headers, sizeof(headers),
      "Content-Type: application/json\n"
      "SDK-VERSION: 1.64.0.27\n"
      "SDK-TYPE: Nimble\n"
      "EAM-SESSION: %s\n",
      synergy_session_id);
  HttpRequest *request = calloc(1, sizeof(*request));
  if (header_length < 0 || header_length >= (int)sizeof(headers) || !request) {
    http_request_free(request);
    return 0;
  }
  request->kind = HTTP_SYNERGY_BOOTSTRAP_DEVICE_ID;
  if (!http_request_start(request, url, "GET", headers, NULL, 0, 30000)) {
    http_request_free(request);
    (void)0;
    return 0;
  }
  synergy_device_id_pending = 0;
  synergy_device_id_in_flight = 1;
  (void)0;
  (void)0;
  (void)0;
  (void)0;
  return 1;
}

static void synergy_device_id_complete(const HttpRequest *request,
                                               CURLcode code, long status,
                                               int ok) {
  synergy_device_id_in_flight = 0;
  const unsigned char *data = request ? request->response.data : NULL;
  const size_t length = request ? request->response.size : 0u;
  if (ok) {
    const int have_device_id = synergy_json_copy_string_value(
        data, length, "deviceId", synergy_ea_device_id,
        sizeof(synergy_ea_device_id));
    synergy_device_id_done = 1;
    (void)0;

    if (have_device_id && synergy_ea_device_id[0]) {
      synergy_save_bootstrap_cache();
      synergy_anon_pending = 1;
      (void)0;
    } else {
      synergy_update_in_progress = 0;
      (void)0;
    }
    (void)0;
    return;
  }

  synergy_device_id_done = 1;
  synergy_update_in_progress = 0;
  (void)0;
  (void)0;
  (void)0;
}

static void synergy_queue_startup_finished_success(void) {
  const char *keys[] = {"result"};
  const char *values[] = {"1"};
  jobject extras = jni_make_string_map(keys, values, 1);
  jobject action = jni_make_string(
      "nimble.environment.notification.startup_requests_finished");
  if (!extras || !action) {
    (void)0;
    if (action) jni_free_wrapper(action);
    return;
  }
  if (synergy_main_application_active) {
    (void)nimble_queue_serializable_broadcast(action, extras);
    (void)0;
  } else {

    (void)0;

    synergy_environment_live = 2;
  }
  jni_free_wrapper(action);
}

static void synergy_promote_environment_success(void) {
  if (!synergy_anonymous_id[0] || !synergy_direction_json ||
      !synergy_ea_device_id[0]) {
    synergy_update_in_progress = 0;
    (void)0;
    return;
  }

  synergy_environment_live = 1;
  synergy_update_in_progress = 0;
  (void)0;

  (void)0;

  nimble_queue_empty_broadcast_action(
      "nimble.environment.notification.startup_environment_data_changed");
  (void)0;
  synergy_queue_startup_finished_success();
  (void)0;
}

static int synergy_start_synergy_getanonuid(void) {
  if (!synergy_anon_pending || synergy_anon_in_flight ||
      synergy_anon_done)
    return 0;
  if (!synergy_user_url[0] || !synergy_hw_id[0] ||
      !synergy_ea_device_id[0] || !synergy_session_id[0]) {
    (void)0;
    synergy_anon_pending = 0;
    synergy_update_in_progress = 0;
    return 0;
  }

  if (synergy_id_manager_anonymous_id[0]) {
    snprintf(synergy_anonymous_id,
             sizeof(synergy_anonymous_id), "%s",
             synergy_id_manager_anonymous_id);
    synergy_anon_pending = 0;
    synergy_anon_done = 1;
    (void)0;
    synergy_promote_environment_success();
    return 1;
  }

  const SwitchLocaleInfo locale = get_switch_locale();
  char url[4096];
  const int base_len = snprintf(url, sizeof(url), "%s%s",
                                synergy_user_url,
                                "/user/api/android/getAnonUid");
  if (base_len < 0 || base_len >= (int)sizeof(url)) return 0;
  size_t used = (size_t)base_len;
  int first = 1;
  if (!append_url_parameter(url, sizeof(url), &used, &first, "appVer", GAME_VERSION) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "appLang", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "localization", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLanguage", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLocale", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "apiVer", "1.0.0") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "updatePriority", "false") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "hwId", synergy_hw_id) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "eadeviceid", synergy_ea_device_id)) {
    (void)0;
    return 0;
  }

  char headers[768];
  const int header_length = snprintf(
      headers, sizeof(headers),
      "Content-Type: application/json\n"
      "SDK-VERSION: 1.64.0.27\n"
      "SDK-TYPE: Nimble\n"
      "EAM-SESSION: %s\n",
      synergy_session_id);
  HttpRequest *request = calloc(1, sizeof(*request));
  if (header_length < 0 || header_length >= (int)sizeof(headers) || !request) {
    http_request_free(request);
    return 0;
  }
  request->kind = HTTP_SYNERGY_BOOTSTRAP_ANON_UID;
  if (!http_request_start(request, url, "GET", headers, NULL, 0, 30000)) {
    http_request_free(request);
    (void)0;
    return 0;
  }
  synergy_anon_pending = 0;
  synergy_anon_in_flight = 1;
  (void)0;
  (void)0;
  (void)0;
  (void)0;
  return 1;
}

static void synergy_anon_complete(const HttpRequest *request,
                                          CURLcode code, long status,
                                          int ok) {
  synergy_anon_in_flight = 0;
  synergy_anon_done = 1;
  const unsigned char *data = request ? request->response.data : NULL;
  const size_t length = request ? request->response.size : 0u;
  if (ok) {

    const int have_uid = synergy_json_scalar_string(
        data, length, "uid", synergy_anonymous_id,
        sizeof(synergy_anonymous_id));
    (void)0;
    if (have_uid && synergy_anonymous_id[0]) {
      synergy_promote_environment_success();
      return;
    }
    synergy_update_in_progress = 0;
    (void)0;
    (void)0;
    return;
  }

  synergy_update_in_progress = 0;
  (void)0;
  (void)0;
}

static int synergy_generate_synergy_session_id(void) {

  char uuid[37];
  if (!stock_generate_uuid_v4(uuid, "SynergyNetwork session")) return 0;
  size_t out = 0;
  for (size_t i = 0; uuid[i] && out < sizeof(synergy_session_id) - 1u; ++i) {
    if (uuid[i] == '-') continue;
    synergy_session_id[out++] =
        (char)tolower((unsigned char)uuid[i]);
  }
  synergy_session_id[out] = 0;
  if (out != 32u) {
    synergy_session_id[0] = 0;
    return 0;
  }
  return 1;
}

static int synergy_start_synergy_getdirection(void) {
  if (synergy_direction_in_flight || synergy_direction_ready)
    return 0;
  const SwitchNetworkInfo net = get_switch_network_info();
  if (!net.is_connected) {
    synergy_direction_pending = 1;
    (void)0;
    return 0;
  }

  if (!synergy_session_id[0] &&
      !synergy_generate_synergy_session_id()) {
    (void)0;
    return 0;
  }

  const SwitchLocaleInfo locale = get_switch_locale();
  char url[4096];
  size_t used = (size_t)snprintf(
      url, sizeof(url),
      "https://syn-dir.sn.eamobile.com/director/api/android/getDirectionByPackage");
  int first = 1;
  if (used >= sizeof(url) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "appVer", GAME_VERSION) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "appLang", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "localization", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLanguage", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceLocale", locale.locale) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "packageId", synergy_application_bundle_id()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceString", synergy_device_string()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceCodename", synergy_device_codename()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "manufacturer", synergy_device_manufacturer()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "model", synergy_device_model()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "brand", synergy_device_brand()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "fingerprint", synergy_device_fingerprint()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "serverEnvironment", "live") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "sdkVersion", "1.64.0.27") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "apiVer", "1.0.0")) {
    (void)0;
    return 0;
  }

  char headers[512];
  const int header_length = snprintf(
      headers, sizeof(headers),
      "Content-Type: application/json\n"
      "SDK-VERSION: 1.64.0.27\n"
      "SDK-TYPE: Nimble\n"
      "EAM-SESSION: %s\n", synergy_session_id);
  HttpRequest *request = calloc(1, sizeof(*request));
  if (header_length < 0 || header_length >= (int)sizeof(headers) || !request) {
    http_request_free(request);
    return 0;
  }
  request->kind = HTTP_SYNERGY_BOOTSTRAP_DIRECTION;
  if (!http_request_start(request, url, "GET", headers, NULL, 0, 30000)) {
    http_request_free(request);
    (void)0;
    return 0;
  }
  synergy_direction_pending = 0;
  synergy_direction_in_flight = 1;
  (void)0;
  (void)0;
  (void)0;
  (void)0;
  return 1;
}

static void synergy_java_setup(void) {

  java_store_ensure_loaded();
  const char *cached = store_get(
      property_store, 64,
      "nimble.persistence.CACHE.com.ea.nimble.synergyEnvironment",
      "environmentData");
  synergy_cache_blocked = cached != NULL;
  (void)0;
  if (synergy_cache_blocked) {
    (void)0;
    return;
  }
  (void)0;
  if (!synergy_session_id[0])
    (void)synergy_generate_synergy_session_id();
  synergy_bootstrap_cache_ready = synergy_restore_bootstrap_cache();
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (startup_profile_running)
    (void)0;
#endif
}

static void synergy_java_restore(void) {
  (void)0;
  if (synergy_cache_blocked) return;
  synergy_update_in_progress = 1;

  {
    const char *keys[] = {"result"};
    const char *values[] = {"1"};
    jobject extras = jni_make_string_map(keys, values, 1);
    jobject action = jni_make_string(
        "nimble.environment.notification.startup_requests_started");
    if (extras && action)
      (void)nimble_queue_serializable_broadcast(action, extras);
    if (action) jni_free_wrapper(action);
    (void)0;
  }
  if (synergy_bootstrap_cache_ready) {
    synergy_anon_pending = 1;
    if (synergy_start_synergy_getanonuid()) return;
    synergy_bootstrap_cache_ready = 0;
  }
  synergy_direction_pending = 1;
  (void)synergy_start_synergy_getdirection();
}

static const char *synergy_sell_id(void) {
  return "com.ea.pvz2";
}

static int start_synergy_director_request(void) {
  const char *uuid = ea_identity_effective_player_id();

  const char *device_string = "sdk_gphone64_x86_64";
  const char *device_codename = "emu64xa";
  const char *manufacturer = "Google";
  const char *model = "sdk_gphone64_x86_64";
  const char *brand = "google";
  const char *fingerprint =
      "google/sdk_gphone64_x86_64/emu64xa:34/UE1A.230829.036.A1/11053244:userdebug/dev-keys";
  char url[2048];
  size_t used = (size_t)snprintf(
      url, sizeof(url),
      "https://syn-dir.sn.eamobile.com/director/api/android/getDirectionByPackage");
  int first = 1;
  if (used >= sizeof(url) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "packageId",
                            PVZ2_PACKAGE_NAME) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceString",
                            device_string) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "deviceCodename",
                            device_codename) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "manufacturer",
                            manufacturer) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "model",
                            model) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "brand",
                            brand) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "fingerprint",
                            fingerprint) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "serverEnvironment",
                            "production") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "sdkVersion",
                            "1.64.0.27") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "apiVer", "1.0.0")) {
    catalog_http_in_flight = 0;
    publish_empty_catalog_result("Director URL could not be built");
    (void)0;
    return 0;
  }

  char headers[512];
  const int header_length = snprintf(
      headers, sizeof(headers),
      "Accept: application/json\n"
      "SDK-VERSION: 1.64.0.27\n"
      "SDK-TYPE: Nimble\n"
      "EA-SELL-ID: %s\n"
      "EAM-USER-ID: %s\n", synergy_sell_id(), uuid ? uuid : "0");
  HttpRequest *request = calloc(1, sizeof(*request));
  if (header_length < 0 || header_length >= (int)sizeof(headers) ||
      !request || !http_request_start(request, url, "GET", headers, NULL, 0, 30000)) {
    http_request_free(request);
    catalog_http_in_flight = 0;
    publish_empty_catalog_result("Director request could not be started");
    (void)0;
    return 0;
  }
  request->kind = HTTP_SYNERGY_DIRECTOR;
  catalog_http_in_flight = 1;
  return 1;
}

static void start_mtx_catalog_request(void) {
  const char *uuid = ea_identity_effective_player_id();
  const SwitchLocaleInfo locale = get_switch_locale();
  char url[2048];
  const size_t product_length = strlen(synergy_product_url);
  const int url_length = snprintf(
      url, sizeof(url), "%s%sproduct/api/core/getAvailableItems",
      synergy_product_url,
      product_length && synergy_product_url[product_length - 1] == '/' ? "" : "/");
  size_t used = url_length > 0 ? (size_t)url_length : 0;
  int first = 1;
  if (url_length < 0 || url_length >= (int)sizeof(url) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "masterSellId",
                            synergy_sell_id()) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "typeSubstr", "1") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "apiVer", "1.0.0") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "ver", GAME_VERSION) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "uid", uuid ? uuid : "0") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "sdkVer", "1.64.0.27") ||
      !append_url_parameter(url, sizeof(url), &used, &first, "langCode", locale.language) ||
      !append_url_parameter(url, sizeof(url), &used, &first, "includeOfferType", "true")) {
    catalog_http_in_flight = 0;
    publish_empty_catalog_result("catalog URL could not be built");
    (void)0;
    return;
  }

  char headers[512];
  const int header_length = snprintf(
      headers, sizeof(headers),
      "Accept: application/json\n"
      "SDK-VERSION: 1.64.0.27\n"
      "SDK-TYPE: Nimble\n"
      "EAM-USER-ID: %s\n"
      "EA-SELL-ID: %s\n", uuid ? uuid : "0", synergy_sell_id());
  (void)0;
  HttpRequest *request = calloc(1, sizeof(*request));
  if (header_length < 0 || header_length >= (int)sizeof(headers) ||
      !request || !http_request_start(request, url, "GET", headers, NULL, 0, 30000)) {
    http_request_free(request);
    catalog_http_in_flight = 0;
    publish_empty_catalog_result("catalog request could not be started");
    (void)0;
    return;
  }
  request->kind = HTTP_MTX;
  catalog_http_in_flight = 1;
}

static int buffer_contains_literal(const void *data, int length, const char *literal) {
  if (!data || length <= 0 || !literal || !*literal) return 0;
  const size_t needle_length = strlen(literal);
  if (!needle_length || needle_length > (size_t)length) return 0;
  const unsigned char *bytes = (const unsigned char *)data;
  for (size_t i = 0; i + needle_length <= (size_t)length; i++)
    if (!memcmp(bytes + i, literal, needle_length)) return 1;
  return 0;
}

static int is_player_savedelta_sync(const char *url, const char *method,
                                    const void *body, int body_length) {
  return url && method && !strcmp(method, "POST") &&
      !strcmp(url, "https://pvz2-prd.popcap.com/PvZ2Web") &&
      buffer_contains_literal(body, body_length, "\"execute\":\"savedelta\"") &&
      buffer_contains_literal(body, body_length, "\"objclass\":\"PlayerInfo\"");
}

#if PVZ2_REFLOURISHED

#define RF_MAIN_TAR_URL "https://reflourished.ducnguyen.org/cdn/1.4.2.main.tar"
#define RF_MAIN_TAR_CACHE DATA_DIR "/No_Backup/rf_http_1.4.2.main_tar_v1.cache"
#define RF_MAIN_TAR_CACHE_TMP DATA_DIR "/No_Backup/rf_http_1.4.2.main_tar_v1.cache.tmp"
static const unsigned char rf_main_tar_cache_magic[8] =
    {'R','F','H','T','C','1',0,0};

static int rf_main_tar_request(const char *url, const char *method, int body_length) {
  return url && method && body_length == 0 && !strcmp(method, "GET") &&
      !strcmp(url, RF_MAIN_TAR_URL);
}

static unsigned char *rf_main_tar_cache_read_fsp(size_t *size_out) {
  if (size_out) *size_out = 0;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs || strncmp(RF_MAIN_TAR_CACHE, "sdmc:", 5)) return NULL;
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, RF_MAIN_TAR_CACHE + 5, FsOpenMode_Read, &file)))
    return NULL;
  s64 signed_size = 0;
  if (R_FAILED(fsFileGetSize(&file, &signed_size)) || signed_size < 20 ||
      (uint64_t)signed_size > 20u + 131072u + 33554432u) {
    fsFileClose(&file);
    return NULL;
  }
  const size_t size = (size_t)signed_size;
  unsigned char *blob = (unsigned char *)malloc(size);
  if (!blob) { fsFileClose(&file); return NULL; }
  size_t off = 0;
  while (off < size) {
    const size_t chunk = size - off > 8u * 1024u * 1024u
        ? 8u * 1024u * 1024u : size - off;
    u64 got = 0;
    const Result rc = fsFileRead(&file, (s64)off, blob + off, (u64)chunk,
                                 FsReadOption_None, &got);
    if (R_FAILED(rc) || got != (u64)chunk) {
      fsFileClose(&file); free(blob); return NULL;
    }
    off += chunk;
  }
  fsFileClose(&file);
  if (size_out) *size_out = size;
  return blob;
}

static int rf_main_tar_cache_replay(jobject self, jlong transaction) {
  size_t blob_size = 0;
  unsigned char *blob = rf_main_tar_cache_read_fsp(&blob_size);
  if (!blob) return 0;

  unsigned char magic[8];
  uint32_t status = 0, header_length = 0, body_length = 0;
  memcpy(magic, blob, sizeof(magic));
  memcpy(&status, blob + 8, sizeof(status));
  memcpy(&header_length, blob + 12, sizeof(header_length));
  memcpy(&body_length, blob + 16, sizeof(body_length));
  const size_t required = 20u + (size_t)header_length + (size_t)body_length;
  const int valid = !memcmp(magic, rf_main_tar_cache_magic, sizeof(magic)) &&
      status >= 200u && status < 400u && header_length <= 131072u &&
      body_length > 0u && body_length <= 33554432u && required == blob_size;

  if (!valid) {
    free(blob);
    remove_fake(RF_MAIN_TAR_CACHE);
    (void)0;
    return 0;
  }

  const unsigned char *headers = blob + 20u;
  const unsigned char *body = headers + header_length;

  jni_http_set_status(self, (int)status);
  jni_http_set_response_headers(self, headers, (size_t)header_length);
  if (!queue_java_http_cached_sequence_take(self, transaction, body,
                                            (int)body_length, blob)) {
    jni_http_set_status(self, 0);
    jni_http_set_response_headers(self, NULL, 0);
    (void)0;
    return 0;
  }
  (void)0;
  return 1;
}

static void rf_main_tar_cache_store(const HttpRequest *request, long status) {
  if (!request || !rf_main_tar_request(request->url, request->method,
                                       request->body_length) ||
      status < 200 || status >= 400 || request->response.size == 0 ||
      request->response.size > 33554432u ||
      request->response_headers.size > 131072u)
    return;

  FILE *f = fopen_fake(RF_MAIN_TAR_CACHE_TMP, "wb");
  if (!f) return;
  const uint32_t stored_status = (uint32_t)status;
  const uint32_t header_length = (uint32_t)request->response_headers.size;
  const uint32_t body_length = (uint32_t)request->response.size;
  int ok = fwrite(rf_main_tar_cache_magic, 1, sizeof(rf_main_tar_cache_magic), f) ==
               sizeof(rf_main_tar_cache_magic) &&
      fwrite(&stored_status, sizeof(stored_status), 1, f) == 1 &&
      fwrite(&header_length, sizeof(header_length), 1, f) == 1 &&
      fwrite(&body_length, sizeof(body_length), 1, f) == 1;
  if (ok && header_length)
    ok = fwrite(request->response_headers.data, 1, header_length, f) == header_length;
  if (ok)
    ok = fwrite(request->response.data, 1, body_length, f) == body_length;
  if (fclose_fake(f) != 0) ok = 0;
  if (ok && rename_fake(RF_MAIN_TAR_CACHE_TMP, RF_MAIN_TAR_CACHE) == 0) {
    (void)0;
  } else {
    remove_fake(RF_MAIN_TAR_CACHE_TMP);
    (void)0;
  }
}
#endif

static void start_http_transaction(jobject self) {
  const jlong transaction = jni_object_long(self);
  const char *url = jni_http_url(self);
  const char *method = jni_http_method(self);
  if (!transaction || !url || !*url) {
    (void)0;
    if (transaction) queue_java_callback("HttpTransactionError", self, transaction);
    return;
  }
  int request_body_len = 0;
  const void *request_body = jni_http_body(self, &request_body_len);
#if PVZ2_REFLOURISHED
  if (rf_main_tar_request(url, method, request_body_len) &&
      rf_main_tar_cache_replay(self, transaction))
    return;
#endif
  (void)0;
  HttpRequest *request = calloc(1, sizeof(*request));
  if (request) {
    request->kind = HTTP_ANDROID;
    request->self = self;
    request->callback = transaction;
  }
  if (!request || !http_request_start(request, url, method, jni_http_headers(self), request_body,
                                      request_body_len, jni_http_timeout(self))) {
    http_request_free(request);
    jni_http_set_status(self, 0);
    queue_java_callback("HttpTransactionError", self, transaction);
    return;
  }
}

static char *headers_from_pairs(jobject pairs) {
  const int count = jni_object_array_length(pairs) & ~1;
  size_t size = 1;
  for (int i = 0; i < count; i += 2) {
    const char *key = jni_cstr(jni_object_array_get(pairs, i));
    const char *value = jni_cstr(jni_object_array_get(pairs, i + 1));
    if (key && value) size += strlen(key) + strlen(value) + 3;
  }
  char *headers = malloc(size);
  if (!headers) return NULL;
  size_t used = 0;
  for (int i = 0; i < count; i += 2) {
    const char *key = jni_cstr(jni_object_array_get(pairs, i));
    const char *value = jni_cstr(jni_object_array_get(pairs, i + 1));
    if (!key || !value) continue;
    used += (size_t)snprintf(headers + used, size - used, "%s: %s\n", key, value);
  }
  headers[used] = 0;
  return headers;
}

static void start_glu_http(jobject self, const jvalue *argv) {
  const char *url = jni_cstr(argv[0].l);
  const char *method = jni_cstr(argv[1].l);
  const char *body = jni_cstr(argv[3].l);

  char *headers = headers_from_pairs(argv[2].l);
  HttpRequest *request = calloc(1, sizeof(*request));
  if (request) {
    request->kind = HTTP_GLU;
    request->self = self;
    request->callback = argv[5].j;
  }
  const int started = request && headers && http_request_start(
      request, url, method, headers, body, body ? (int)strlen(body) : 0, (long)argv[4].j);
  if (started) {
    (void)0;
  } else {
    http_request_free(request);
    queue_java_http_callback(self, argv[5].j, 0, NULL, 0);
  }
  free(headers);
}

static int download_destination_is_safe(const char *path) {
  static const char prefix[] = DATA_DIR "/payloads/";
  return path && !strncmp(path, prefix, sizeof(prefix) - 1) &&
      path[sizeof(prefix) - 1] && !strstr(path, "..");
}

static void start_glu_download(jobject self, const jvalue *argv) {
  const char *url = jni_cstr(argv[0].l);
  const char *destination = jni_cstr(argv[1].l);

  const jlong callback = argv[3].j;

  if (!url || strncmp(url, "https://", 8) ||
      !download_destination_is_safe(destination)) {
    (void)0;
    queue_java_download_callback(self, callback, 0, destination);
    return;
  }

  (void)0;
  HttpRequest *request = calloc(1, sizeof(*request));
  if (request) {
    request->kind = HTTP_DOWNLOAD;
    request->self = self;
    request->callback = callback;
  }
  if (!request || !(request->destination = strdup(destination)) ||
      !http_request_start(request, url, "GET", "", NULL, 0, 30000)) {
    http_request_free(request);
    queue_java_download_callback(self, callback, 0, destination);
    return;
  }
}

static int http_save_download(HttpRequest *request, long status) {
  int result = status >= 200 && status < 400;
  char temporary[768];
  if (result && request->destination &&
      snprintf(temporary, sizeof(temporary), "%s.tmp", request->destination) <
          (int)sizeof(temporary)) {
    FILE *file = fopen_fake(temporary, "wb");
    if (!file) {
      result = 0;
    } else {
      const size_t written = fwrite(request->response.data, 1, request->response.size, file);
      const int close_result = fclose_fake(file);
      if (written != request->response.size || close_result != 0 ||
          rename_fake(temporary, request->destination) != 0)
        result = 0;
    }
    if (!result) remove_fake(temporary);
  } else {
    result = 0;
  }
  (void)0;
  return result;
}

static void http_complete(HttpRequest *request, CURLcode code) {
  long status = 0;
  curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &status);
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (startup_profile_running) {
    const u64 now = armGetSystemTick();
    const unsigned long long duration = request->startup_profile_start_tick
        ? startup_profile_ticks_ms(now - request->startup_profile_start_tick) : 0;
    char safe_url[384];
    startup_profile_safe_url(request->url, safe_url, sizeof(safe_url));
    (void)0;
  }
#endif
  ((void)0);

  const int player_savedelta = request->kind == HTTP_ANDROID &&
      is_player_savedelta_sync(request->url, request->method, request->body,
                               request->body_length);
  const int ok = code == CURLE_OK && status >= 200 && status < 400 &&
      request->response.size <= INT_MAX;

  const int android_http_response = request->kind == HTTP_ANDROID &&
      code == CURLE_OK && status > 0 && request->response.size <= INT_MAX;

  if (ok && request->kind == HTTP_ANDROID && request->url &&
      !strncmp(request->url, "https://pvz2-live.ecs.popcap.com/",
               sizeof("https://pvz2-live.ecs.popcap.com/") - 1)) {
    char date_header[96];
    if (http_response_header_copy(&request->response_headers, "Date",
                                  date_header, sizeof(date_header))) {
      const time_t epoch = curl_getdate(date_header, NULL);
      if (epoch > 0)
        note_official_server_time((long long)epoch, date_header,
                                        request->url);
    }
  }

  if (request->kind == HTTP_ANDROID) {
    if (player_savedelta) {

      jni_http_set_status(request->self, 0);
      queue_java_callback("HttpTransactionError", request->self, request->callback);
    } else {
#if PVZ2_REFLOURISHED
      if (android_http_response && status >= 200 && status < 400)
        rf_main_tar_cache_store(request, status);
#endif
      jni_http_set_status(request->self, (int)status);
      jni_http_set_response_headers(request->self, request->response_headers.data,
                                    request->response_headers.size);
      if (android_http_response) {
        (void)0;
        queue_java_callback("HttpReceivedResponse", request->self, request->callback);
        if (request->response.size)
          queue_java_data_callback("HttpReceivedData", request->self, request->callback,
                                   request->response.data, (int)request->response.size);
        queue_java_callback("HttpTransactionComplete", request->self, request->callback);
      } else {
        (void)0;
        queue_java_callback("HttpTransactionError", request->self, request->callback);
      }
    }
  } else if (request->kind == HTTP_SYNERGY_BOOTSTRAP_DIRECTION) {
    synergy_direction_complete(request, code, status, ok);
  } else if (request->kind == HTTP_SYNERGY_BOOTSTRAP_DEVICE_ID) {
    synergy_device_id_complete(request, code, status, ok);
  } else if (request->kind == HTTP_SYNERGY_BOOTSTRAP_ANON_UID) {
    synergy_anon_complete(request, code, status, ok);
  } else if (request->kind == HTTP_SYNERGY_DIRECTOR) {
    char server_data[16384];
    if (!copy_json_array(request->response.data, request->response.size,
                         "serverData", server_data, sizeof(server_data)))
      snprintf(server_data, sizeof(server_data), "<missing>");
    (void)0;
    (void)0;
    if (ok) capture_director_identity(request->response.data, request->response.size);
    if (!ok || !parse_synergy_product(request->response.data,
                                      request->response.size,
                                      synergy_product_url,
                                      sizeof(synergy_product_url))) {
      catalog_http_in_flight = 0;
      (void)0;
      publish_local_bootstrap_catalog("no synergy.product");
      return;
    }
    (void)0;
    start_mtx_catalog_request();
  } else if (request->kind == HTTP_MTX) {
    catalog_http_in_flight = 0;
    if (ok) {
      int item_count = 0;
      jobject list = parse_catalog_response(request->response.data,
                                            request->response.size, &item_count);
      if (list && item_count > 0) {
        catalog_items = list;
        catalog_refresh_ready_flag = 1;
        catalog_refresh_failed_flag = 0;
      } else if (list) {
        publish_local_bootstrap_catalog("catalog response contained zero items");
      } else {
        publish_local_bootstrap_catalog("catalog response could not be parsed");
      }
    } else {
      publish_local_bootstrap_catalog("catalog request unavailable");
    }
  } else if (request->kind == HTTP_GLU) {
    (void)0;
    queue_java_http_callback(request->self, request->callback, ok ? (int)status : 0,
                             request->response.data, ok ? (int)request->response.size : 0);
  } else if (request->kind == HTTP_ACCOUNT_REGISTER) {
    if (ok) {
      (void)0;
    } else {
      (void)0;
    }
  } else {
    const int saved = ok && http_save_download(request, status);
    queue_java_download_callback(request->self, request->callback, saved ? (int)status : 0,
                                 request->destination);
  }
}

static void http_pump(void) {
  nimble_persistence_pump_auto_sync();
  if (synergy_direction_pending &&
      !synergy_direction_in_flight &&
      !synergy_direction_ready)
    (void)synergy_start_synergy_getdirection();
  if (synergy_device_id_pending &&
      !synergy_device_id_in_flight &&
      !synergy_device_id_done)
    (void)synergy_start_synergy_getdeviceid();
  if (synergy_anon_pending &&
      !synergy_anon_in_flight &&
      !synergy_anon_done)
    (void)synergy_start_synergy_getanonuid();
  if (catalog_http_start_pending && !catalog_http_in_flight) {
    catalog_http_start_pending = 0;
    start_synergy_director_request();
  }
  if (!http_multi) return;
  int running = 0;
  CURLMcode multi;
  do { multi = curl_multi_perform(http_multi, &running); } while (multi == CURLM_CALL_MULTI_PERFORM);
  if (multi != CURLM_OK) {
    (void)0;
    return;
  }

  int messages = 0;
  CURLMsg *message;
  while ((message = curl_multi_info_read(http_multi, &messages))) {
    if (message->msg != CURLMSG_DONE) continue;
    char *private_data = NULL;
    curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &private_data);
    HttpRequest *request = (HttpRequest *)private_data;
    curl_multi_remove_handle(http_multi, message->easy_handle);
    if (!request) continue;
    http_complete(request, message->data.result);
    for (int i = 0; i < http_request_count; ++i) {
      if (http_requests[i] != request) continue;
      memmove(&http_requests[i], &http_requests[i + 1],
              (size_t)(http_request_count - i - 1) * sizeof(http_requests[0]));
      http_request_count--;
      break;
    }
    http_request_free(request);
  }
}

void pvz2_http_pump(void) {
  http_pump();
}

#if PVZ2_REFLOURISHED

typedef struct {
  int pending;
  int action;
  int length;
  unsigned char bytes[512];
} RfTextInputEvent;

static Mutex rf_text_input_lock;
static int rf_text_input_lock_ready;
static RfTextInputEvent rf_text_input_event;

enum {
  RF_KEYBOARD_IDLE = 0,
  RF_KEYBOARD_REQUESTED = 1,
  RF_KEYBOARD_BLOCKING = 2,
  RF_KEYBOARD_COMMIT_PENDING = 3,
};
static volatile int rf_keyboard_state;
static volatile int rf_keyboard_numeric;
static volatile int rf_keyboard_hide_after_commit;

static void rf_text_input_init(void) {
  if (!rf_text_input_lock_ready) {
    mutexInit(&rf_text_input_lock);
    rf_text_input_lock_ready = 1;
  }
}

static void rf_queue_text_input_event(int action, const char *text) {
  rf_text_input_init();
  if (!text) text = "";
  size_t length = strlen(text);
  if (length > sizeof(rf_text_input_event.bytes))
    length = sizeof(rf_text_input_event.bytes);
  mutexLock(&rf_text_input_lock);
  rf_text_input_event.pending = 1;
  rf_text_input_event.action = action;
  rf_text_input_event.length = (int)length;
  if (length) memcpy(rf_text_input_event.bytes, text, length);
  mutexUnlock(&rf_text_input_lock);
}

static size_t rf_ui_text_event_size(int length) {
  if (length < 0) length = 0;
  return 12u + (((size_t)length + 3u) & ~3u);
}

enum {
  RF_UI_KEY_EVENT_TYPE = 1,
  RF_UI_TEXT_EVENT_TYPE = 6,
  RF_ANDROID_KEY_ACTION_DOWN = 0,
  RF_ANDROID_KEY_ACTION_UP = 1,
  RF_ANDROID_KEYCODE_MOVE_END = 123,
  RF_TEXT_ACTION_COMMIT = 0,
  RF_TEXT_ACTION_BACKSPACE = 3,
  RF_TEXT_REPLACE_CLEAR_COUNT = 63,
};

static void rf_append_ui_key_event(unsigned char *buffer, size_t *offset,
                                   int key_code, int key_action,
                                   double timestamp) {
  const int type = RF_UI_KEY_EVENT_TYPE;
  const int unicode_char = 0;
  const int repeat_count = 0;
  const uint32_t marker = 0xdeadbeefu;
  put_bytes(buffer + *offset, &type, 4); *offset += 4;
  put_bytes(buffer + *offset, &key_code, 4); *offset += 4;
  put_bytes(buffer + *offset, &unicode_char, 4); *offset += 4;
  put_bytes(buffer + *offset, &key_action, 4); *offset += 4;
  put_bytes(buffer + *offset, &timestamp, 8); *offset += 8;
  put_bytes(buffer + *offset, &repeat_count, 4); *offset += 4;
  put_bytes(buffer + *offset, &marker, 4); *offset += 4;
}

static void rf_append_text_input_event(unsigned char *buffer, size_t *offset,
                                       int action, const unsigned char *text,
                                       int length) {
  const int type = RF_UI_TEXT_EVENT_TYPE;
  if (length < 0) length = 0;
  put_bytes(buffer + *offset, &type, 4); *offset += 4;
  put_bytes(buffer + *offset, &action, 4); *offset += 4;
  put_bytes(buffer + *offset, &length, 4); *offset += 4;
  if (length && text) {
    memcpy(buffer + *offset, text, (size_t)length);
    *offset += (size_t)length;
  }
  while ((*offset & 3u) != 0u) buffer[(*offset)++] = 0;
}

static int rf_emit_text_input_event(unsigned char *buffer, int capacity,
                                    size_t *offset, int *count) {
  if (!buffer || !offset || !count || capacity <= 0) return 0;
  rf_text_input_init();

  RfTextInputEvent event = {0};
  mutexLock(&rf_text_input_lock);
  if (rf_text_input_event.pending) event = rf_text_input_event;
  mutexUnlock(&rf_text_input_lock);
  if (!event.pending) return 0;

  const int replace_value = event.action == RF_TEXT_ACTION_COMMIT;
  const size_t commit_size = rf_ui_text_event_size(event.length);
  const size_t replace_prefix = replace_value
      ? (2u * 32u + (size_t)RF_TEXT_REPLACE_CLEAR_COUNT * 12u) : 0u;
  const size_t needed = replace_prefix + commit_size;
  if (*offset + needed > (size_t)capacity) {

    return 0;
  }

  if (replace_value) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const double timestamp = (double)ts.tv_sec + (double)ts.tv_nsec / 1.0e9;

    rf_append_ui_key_event(buffer, offset, RF_ANDROID_KEYCODE_MOVE_END,
                           RF_ANDROID_KEY_ACTION_DOWN, timestamp);
    rf_append_ui_key_event(buffer, offset, RF_ANDROID_KEYCODE_MOVE_END,
                           RF_ANDROID_KEY_ACTION_UP, timestamp);
    *count += 2;

    for (int i = 0; i < RF_TEXT_REPLACE_CLEAR_COUNT; ++i) {
      rf_append_text_input_event(buffer, offset, RF_TEXT_ACTION_BACKSPACE,
                                 NULL, 0);
      (*count)++;
    }
  }

  rf_append_text_input_event(buffer, offset, event.action, event.bytes,
                             event.length);
  (*count)++;

  mutexLock(&rf_text_input_lock);
  rf_text_input_event.pending = 0;
  mutexUnlock(&rf_text_input_lock);
  if (rf_keyboard_hide_after_commit) {
    rf_keyboard_hide_after_commit = 0;
    rf_keyboard_state = RF_KEYBOARD_IDLE;
  }
  (void)0;
  return 1;
}

void pvz2_rf_keyboard_pump_after_present(void) {
  if (rf_keyboard_state != RF_KEYBOARD_REQUESTED) return;

  const int numeric = rf_keyboard_numeric != 0;
  rf_keyboard_state = RF_KEYBOARD_BLOCKING;
  if (numeric) {
    software_keyboard_show_numeric_prompt("", 32, "Enter number",
                                "Enter the numeric value requested by the game.",
                                "Confirm to send it to Reflourished");
  } else {
    software_keyboard_show_prompt("", 63, "Enter text",
                        "Enter the text requested by the game.",
                        "Confirm to send it to Reflourished");
  }

  const int confirmed = software_keyboard_last_confirmed();
  const char *text = software_keyboard_text();
  if (confirmed) {

    rf_queue_text_input_event(0, text ? text : "");
    rf_keyboard_hide_after_commit = 1;
    rf_keyboard_state = RF_KEYBOARD_COMMIT_PENDING;
    (void)0;
  } else {
    rf_keyboard_hide_after_commit = 0;
    rf_keyboard_state = RF_KEYBOARD_IDLE;
    (void)0;
  }
}
#endif

static jboolean process_events(jobject buffer) {

  pump_java_timers();
  dispatch_java_callbacks();
  int capacity = 0;
  unsigned char *bytes = jni_buffer_data(buffer, &capacity);
  if (!bytes || capacity < 16) return 0;

  int count = 0;
  size_t offset = 16;
  const uint32_t marker = 0xdeadbeef;

#if PVZ2_REFLOURISHED
  (void)rf_emit_text_input_event(bytes, capacity, &offset, &count);
#endif

  if (back_edge_pressed() && offset + 16 <= (size_t)capacity) {
    const int type = 5;
    put_bytes(bytes + offset, &type, 4); offset += 4;
    for (int i = 0; i < 3; i++) { put_bytes(bytes + offset, &marker, 4); offset += 4; }
    count++;
  }

  PtrEvent events[16];
  const int room = ((size_t)capacity - offset) / 48;
  const int n = platform_poll_pointers(events, room < 16 ? room : 16);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const double timestamp = (double)ts.tv_sec + (double)ts.tv_nsec / 1.0e9;

  for (int i = 0; i < n; i++) {
    const int type = 0;
    const int touch_id = events[i].id;
    const int phase = events[i].phase == PTR_DOWN ? 0 :
                      events[i].phase == PTR_MOVE ? 1 : 3;

    const int values[] = { type, touch_id, (int)events[i].x, (int)events[i].y,
                           (int)events[i].previous_x, (int)events[i].previous_y, 1 };
    for (int j = 0; j < 7; j++) { put_bytes(bytes + offset, &values[j], 4); offset += 4; }
    put_bytes(bytes + offset, &timestamp, 8); offset += 8;
    put_bytes(bytes + offset, &phase, 4); offset += 4;
    put_bytes(bytes + offset, &marker, 4); offset += 4;
    put_bytes(bytes + offset, &marker, 4); offset += 4;
    count++;
  }

  put_bytes(bytes, &count, 4);
  return 0;
}

void account_email_prompt(void) {
  const u64 now = armGetSystemTick();
  const u64 hz = armGetSystemTickFreq();
  static u64 last_prompt;
  if (last_prompt && hz && now - last_prompt < hz / 2u) {
    (void)0;
    return;
  }
  last_prompt = now;

  (void)0;
  switch_ea_login_webview("https://www.ea.com/login", NULL);
  (void)0;
}

#define NIMBLE_JAVA_COMPONENT_CAPACITY 64
#define NIMBLE_JAVA_COMPONENT_ID_CAPACITY 128
static char nimble_java_component_ids[NIMBLE_JAVA_COMPONENT_CAPACITY]
                                     [NIMBLE_JAVA_COMPONENT_ID_CAPACITY];
static size_t nimble_java_component_count;
static int nimble_java_setup_started;
static int nimble_java_setup_completed;

typedef void (*fn_basenativecallback_native)(JNIEnv env, jobject receiver,
                                             jint callback_id, jobjectArray args);
static fn_basenativecallback_native basenativecallback_native;
static int basenativecallback_independent_setup_delivered;

#define NIMBLE_DIRECT_CALLBACK_CAPACITY 8
typedef struct {
  jobject receiver;
  jint callback_id;
  jobject error;
  unsigned long long sequence;
} NimblePendingDirectCallback;
static NimblePendingDirectCallback
    nimble_direct_callback_queue[NIMBLE_DIRECT_CALLBACK_CAPACITY];
static size_t nimble_direct_callback_head;
static size_t nimble_direct_callback_count;
static unsigned long long nimble_direct_callback_sequence;

#define NIMBLE_RECEIVER_CAPACITY 64
#define NIMBLE_RECEIVER_ACTION_CAPACITY 160
typedef struct {
  char action[NIMBLE_RECEIVER_ACTION_CAPACITY];
  jobject receiver;
  jint callback_id;
} NimbleReceiverRegistration;
static NimbleReceiverRegistration nimble_receivers[NIMBLE_RECEIVER_CAPACITY];
static size_t nimble_receiver_count;

void pvz2_set_basenativecallback_native(void *fn) {
  basenativecallback_native = (fn_basenativecallback_native)fn;
}

static void nimble_record_receiver(const char *action, jobject receiver, jint callback_id) {
  if (!action || !*action || !receiver) return;
  for (size_t i = 0; i < nimble_receiver_count; ++i) {
    if (nimble_receivers[i].receiver == receiver &&
        !strcmp(nimble_receivers[i].action, action))
      return;
  }
  if (nimble_receiver_count >= NIMBLE_RECEIVER_CAPACITY) {
    (void)0;
    (void)0;
    return;
  }
  NimbleReceiverRegistration *slot = &nimble_receivers[nimble_receiver_count++];
  snprintf(slot->action, sizeof(slot->action), "%s", action);
  slot->receiver = receiver;
  slot->callback_id = callback_id;
}

static size_t nimble_unregister_receiver(jobject receiver) {
  if (!receiver) return 0;
  size_t removed = 0;
  for (size_t i = 0; i < nimble_receiver_count; ) {
    if (nimble_receivers[i].receiver != receiver) {
      ++i;
      continue;
    }
    ++removed;
    for (size_t j = i + 1; j < nimble_receiver_count; ++j)
      nimble_receivers[j - 1] = nimble_receivers[j];
    --nimble_receiver_count;
  }
  return removed;
}

static int nimble_queue_integrity_unavailable(jobject receiver) {
  if (!receiver || nimble_direct_callback_count >= NIMBLE_DIRECT_CALLBACK_CAPACITY) {
    (void)0;
    (void)0;
    return 0;
  }
  const size_t index = (nimble_direct_callback_head +
                        nimble_direct_callback_count) %
                       NIMBLE_DIRECT_CALLBACK_CAPACITY;
  NimblePendingDirectCallback *slot = &nimble_direct_callback_queue[index];
  memset(slot, 0, sizeof(*slot));
  slot->receiver = receiver;
  slot->callback_id = (jint)jni_object_long(receiver);
  slot->error = jni_make_nimble_error(
      103,
      "requestIntegrityToken() resulted in exception\n"
      "Cause:Google Play Integrity unavailable on Horizon");
  if (!slot->error) {
    (void)0;
    (void)0;
    return 0;
  }
  slot->sequence = ++nimble_direct_callback_sequence;
  ++nimble_direct_callback_count;
  (void)0;
  (void)0;
  return 1;
}

static void nimble_pump_direct_callback(void) {
  if (!nimble_direct_callback_count) return;
  NimblePendingDirectCallback pending =
      nimble_direct_callback_queue[nimble_direct_callback_head];
  nimble_direct_callback_head = (nimble_direct_callback_head + 1) %
                                NIMBLE_DIRECT_CALLBACK_CAPACITY;
  --nimble_direct_callback_count;
  if (!basenativecallback_native) {
    (void)0;
    if (pending.error) jni_free_wrapper(pending.error);
    (void)0;
    return;
  }
  jobject values[2] = { NULL, pending.error };
  jobjectArray args = jni_make_object_array(values, 2);
  if (!args) {
    (void)0;
    if (pending.error) jni_free_wrapper(pending.error);
    (void)0;
    return;
  }
  (void)0;
  (void)0;
  basenativecallback_native(fake_env, pending.receiver, pending.callback_id, args);
  (void)0;
  (void)0;
  jni_free_wrapper(args);
  jni_free_wrapper(pending.error);
}

#define NIMBLE_BROADCAST_QUEUE_CAPACITY 32
typedef struct {
  char action[NIMBLE_RECEIVER_ACTION_CAPACITY];
  jobject extras;
  unsigned long long sequence;
} NimblePendingBroadcast;
static NimblePendingBroadcast nimble_broadcast_queue[NIMBLE_BROADCAST_QUEUE_CAPACITY];
static size_t nimble_broadcast_queue_head;
static size_t nimble_broadcast_queue_count;
static unsigned long long nimble_broadcast_sequence;

static int nimble_network_status_pending;
static int nimble_network_status_value = INT_MIN;
static jobject nimble_network_status_empty_extras;

static unsigned nimble_deliver_serializable_broadcast(const char *action, jobject extras) {
  if (!action || !*action) return 0;
  if (!strcmp(action, "nimble.environment.notification.startup_requests_finished")) {
    synergy_id_manager_startup_seen = 1;

    synergy_id_manager_on_startup_finished();
  }
  if (!basenativecallback_native) {
    (void)0;
    (void)0;
    return 0;
  }

  jobject action_object = jni_make_string(action);
  if (!action_object) {
    (void)0;
    (void)0;
    return 0;
  }
  jobject values[2] = { action_object, extras };
  jobjectArray args = jni_make_object_array(values, 2);
  if (!args) {
    (void)0;
    jni_free_wrapper(action_object);
    (void)0;
    return 0;
  }

  NimbleReceiverRegistration matches[NIMBLE_RECEIVER_CAPACITY];
  size_t match_count = 0;
  for (size_t i = 0; i < nimble_receiver_count &&
                     match_count < NIMBLE_RECEIVER_CAPACITY; ++i) {
    if (!strcmp(nimble_receivers[i].action, action))
      matches[match_count++] = nimble_receivers[i];
  }

  unsigned delivered = 0;
  for (size_t i = 0; i < match_count; ++i) {
    const NimbleReceiverRegistration *slot = &matches[i];
    basenativecallback_native(fake_env, slot->receiver, slot->callback_id, args);
    ++delivered;
  }
  jni_free_wrapper(args);
  jni_free_wrapper(action_object);
  return delivered;
}

static unsigned nimble_queue_serializable_broadcast(jobject action_object, jobject extras) {
  const char *action = jni_cstr(action_object);
  if (!action || !*action) {
    (void)0;
    (void)0;
    return 0;
  }
  if (nimble_broadcast_queue_count >= NIMBLE_BROADCAST_QUEUE_CAPACITY) {
    (void)0;
    (void)0;
    return 0;
  }

  const size_t index = (nimble_broadcast_queue_head + nimble_broadcast_queue_count) %
                       NIMBLE_BROADCAST_QUEUE_CAPACITY;
  NimblePendingBroadcast *slot = &nimble_broadcast_queue[index];
  snprintf(slot->action, sizeof(slot->action), "%s", action);
  slot->extras = extras;
  slot->sequence = ++nimble_broadcast_sequence;
  ++nimble_broadcast_queue_count;

  return 1;
}

static void nimble_queue_empty_broadcast_action(const char *action) {
  static jobject empty_extras;
  if (!action || !*action) return;
  if (!empty_extras) empty_extras = jni_make_string_map(NULL, NULL, 0);
  jobject action_object = jni_make_string(action);
  if (!action_object || !empty_extras) {
    (void)0;
    if (action_object) jni_free_wrapper(action_object);
    return;
  }
  (void)nimble_queue_serializable_broadcast(action_object, empty_extras);
  jni_free_wrapper(action_object);
}

static void nimble_queue_pending_network_status_change(void) {
  if (!nimble_network_status_pending || !nimble_java_setup_started) return;

  static const char action_text[] = "nimble.notification.networkStatusChange";
  if (!nimble_network_status_empty_extras)
    nimble_network_status_empty_extras = jni_make_string_map(NULL, NULL, 0);
  jobject action = jni_make_string(action_text);
  if (!action || !nimble_network_status_empty_extras) {
    (void)0;
    if (action) jni_free_wrapper(action);
    (void)0;
    return;
  }

  if (nimble_queue_serializable_broadcast(action, nimble_network_status_empty_extras)) {
    nimble_network_status_pending = 0;
  }
  jni_free_wrapper(action);
}

int pvz2_nimble_setup_ready(void) {
  return nimble_java_setup_completed;
}

void pvz2_nimble_set_main_application_active(int active) {
  synergy_main_application_active = active ? 1 : 0;
  if (active && synergy_environment_live == 2) {
    synergy_environment_live = 1;
    synergy_queue_startup_finished_success();
  }
}

void pvz2_nimble_network_status_changed(int status) {
  nimble_network_status_value = status;
  nimble_network_status_pending = 1;
  (void)0;
  (void)0;
  nimble_queue_pending_network_status_change();
}

void pvz2_nimble_broadcast_pump(void) {

  nimble_pump_direct_callback();
  if (!nimble_broadcast_queue_count) return;

  NimblePendingBroadcast pending = nimble_broadcast_queue[nimble_broadcast_queue_head];
  nimble_broadcast_queue_head = (nimble_broadcast_queue_head + 1) %
                                NIMBLE_BROADCAST_QUEUE_CAPACITY;
  --nimble_broadcast_queue_count;

  const unsigned delivered =
      nimble_deliver_serializable_broadcast(pending.action, pending.extras);
  (void)delivered;
}

static void compat_deliver_independent_setup_finished(void) {
  if (basenativecallback_independent_setup_delivered) return;
  if (!basenativecallback_native) {
    (void)0;
    (void)0;
    return;
  }

  static const char action_text[] =
      "nimble.notification.componentIndependentSetupFinished";
  jobject action = jni_make_string(action_text);
  jobject extras = jni_make_string_map(NULL, NULL, 0);
  jobject values[2] = { action, extras };
  jobjectArray args = (action && extras) ? jni_make_object_array(values, 2) : NULL;
  if (!args) {
    (void)0;
    if (extras) jni_free_wrapper(extras);
    if (action) jni_free_wrapper(action);
    (void)0;
    return;
  }

  basenativecallback_independent_setup_delivered = 1;
  basenativecallback_native(fake_env, NULL, 1, args);

  jni_free_wrapper(args);
  jni_free_wrapper(extras);
  jni_free_wrapper(action);
}

static void nimble_setup_java_component(const char *component_id) {
  if (!component_id || !*component_id) return;
  jobject component = jni_make_object_class_string(
      "com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent",
      component_id);
  if (!component) {
    (void)0;
    return;
  }
  const int identity_probe =
      !strcmp(component_id, "com.ea.nimble.cpp.authenticator.anonymous") ||
      !strcmp(component_id, "com.ea.nimble.cpp.nexusservice") ||
      !strcmp(component_id, "com.ea.nimble.cpp.nexus.eaaccount") ||
      !strcmp(component_id, "com.ea.nimble.cpp.nexus.jwk");
  (void)identity_probe;
  nimble_setup_cpp_component(component);
  jni_free_wrapper(component);
}

static int compat_eaaccount_restored;

static void compat_restore_eaaccount(void) {
  if (compat_eaaccount_restored) return;
  static const char component_id[] = "com.ea.nimble.cpp.nexus.eaaccount";

  jobject component = jni_make_object_class_string(
      "com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent",
      component_id);
  if (!component) {
    (void)0;
    (void)0;
    return;
  }

  if (!nimble_probe_native_component(component_id, "nexus.pre-restore")) {
    (void)0;
    (void)0;
    jni_free_wrapper(component);
    return;
  }

  (void)0;
  (void)0;
  nimble_restore_cpp_component(component);
  compat_eaaccount_restored = 1;
  (void)0;
  nimble_probe_native_component(component_id, "nexus.post-restore");
  pvz2_nimble_persistence_log_summary();
  (void)0;
  jni_free_wrapper(component);
}

static int compat_network_client_manager_restored;

static void compat_restore_network_client_manager(void) {
  if (compat_network_client_manager_restored) return;
  static const char component_id[] = "com.ea.nimble.cpp.networkclientmanager";

  jobject component = jni_make_object_class_string(
      "com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent",
      component_id);
  if (!component) {
    (void)0;
    (void)0;
    return;
  }

  if (!nimble_probe_native_component(component_id, "network.pre-restore")) {
    (void)0;
    (void)0;
    jni_free_wrapper(component);
    return;
  }

  (void)0;
  (void)0;
  nimble_restore_cpp_component(component);
  compat_network_client_manager_restored = 1;
  (void)0;
  nimble_probe_native_component(component_id, "network.post-restore");
  (void)0;
  jni_free_wrapper(component);
}

static void nimble_queue_java_component(jobject component_id_object) {
  const char *component_id = jni_cstr(component_id_object);
  if (!component_id || !*component_id) {
    (void)0;
    return;
  }
  for (size_t i = 0; i < nimble_java_component_count; ++i) {
    if (!strcmp(nimble_java_component_ids[i], component_id)) return;
  }
  if (nimble_java_component_count >= NIMBLE_JAVA_COMPONENT_CAPACITY) {
    (void)0;
    return;
  }
  char *slot = nimble_java_component_ids[nimble_java_component_count++];
  snprintf(slot, NIMBLE_JAVA_COMPONENT_ID_CAPACITY, "%s", component_id);
  if (nimble_java_setup_started) nimble_setup_java_component(slot);
}

static void nimble_audit_registered_native_components(void) {

  static const char *const component_ids[] = {
      "com.ea.nimble.cpp.networkservice",
      "com.ea.nimble.cpp.networkclientmanager",
      "com.ea.nimble.cpp.trackingservice",
      "com.ea.nimble.cpp.agecomplianceservice",
      "com.ea.nimble.cpp.nexus.jwk",
      "com.ea.nimble.cpp.nexusservice",
      "com.ea.nimble.cpp.authenticator.anonymous",
      "com.ea.nimble.cpp.nexus.eaaccount",
  };
  (void)component_ids;
}

jvalue pvz2_upcall(const char *cls, const char *name, const char *sig,
                   jobject self, va_list ap) {
  jvalue argv[12] = {{0}};
  parse_args(sig, ap, argv, 12);
  return pvz2_upcall_args(cls, name, sig, self, argv);
}

jvalue pvz2_upcall_args(const char *cls, const char *name, const char *sig,
                        jobject self, const jvalue *argv) {
  static const jvalue empty_argv[12] = {{0}};
  if (!argv) argv = empty_argv;

  if (!strcmp(name, "FrameworkInfo_SysGetMainExpansionFilePath")) {
    return (jvalue){.l = jni_make_string(DATA_DIR "/" OBB_NAME)};
  }

  if (has(name, "ResourceFolder"))
    return (jvalue){.l = jni_make_string(DATA_DIR "/assets")};
  if (has(name, "UserDataFolder") || has(name, "AppSupportDataFolder") ||
      has(name, "ExternalStorageDirectory") || has(name, "FilesDir") ||
      has(name, "StoragePath") || has(name, "DataDirectory"))
    return (jvalue){.l = jni_make_string(DATA_DIR)};
  if (has(name, "CacheDataFolder") || has(name, "CacheDir"))
    return (jvalue){.l = jni_make_string(DATA_DIR "/cache")};

  if (!strcmp(name, "Resources_GetAssetFileInfo") && argv[0].l) {

    const char *input = jni_cstr(argv[0].l);
    char asset_name[768];
    size_t w = 0;
    const char *src = input ? input : "";
    if (!strncmp(src, "ASSET:", 6)) src += 6;
    while (*src && w + 1 < sizeof(asset_name)) {
      char c = *src++;
      asset_name[w++] = c == '\\' ? '/' : c;
    }
    asset_name[w] = '\0';
    const size_t n = w;
    const int has_smf = n >= 4 && !strcmp(asset_name + n - 4, ".smf");
    const int has_rton = n >= 5 && !strcmp(asset_name + n - 5, ".rton");
    if (!has_smf && !has_rton && w + 4 < sizeof(asset_name)) {
      memcpy(asset_name + w, ".smf", 5);
      w += 4;
    }

    int info_len = 0;
    jlong *info = jni_longarray_data(argv[1].l, &info_len);
    if (info && info_len >= 2) {
      info[0] = 0;
      info[1] = 0;
    }
#if PVZ2_REFLOURISHED
    char cached_fd_path[800];
    uint64_t cached_fd_offset = 0, cached_fd_size = 0;
    if (rf_asset_fd_cache_lookup(asset_name, cached_fd_path,
                                 sizeof(cached_fd_path), &cached_fd_offset,
                                 &cached_fd_size)) {
      if (info && info_len >= 2) {
        info[0] = (jlong)cached_fd_offset;
        info[1] = (jlong)cached_fd_size;
      }
      (void)0;
      return (jvalue){.l = jni_make_string(cached_fd_path)};
    }
#endif

    char logical[800];
    char loose_path[1024];
    uint64_t loose_size = 0;
    snprintf(logical, sizeof(logical), "ASSET:%s", asset_name);
    if (resolve_asset_file_info(asset_name, loose_path, sizeof(loose_path),
                                &loose_size)) {
      if (info && info_len >= 2) info[1] = (jlong)loose_size;
#if PVZ2_REFLOURISHED
      (void)0;
#endif
      return (jvalue){.l = jni_make_string(logical)};
    }

    uint64_t raw_offset = 0;
    size_t raw_size = 0;
    if (obb_get_raw_file_info(asset_name, &raw_offset, &raw_size)) {
      if (info && info_len >= 2) {
        info[0] = (jlong)raw_offset;
        info[1] = (jlong)raw_size;
      }
#if PVZ2_REFLOURISHED
      rf_asset_fd_cache_store(asset_name, DATA_DIR "/" OBB_NAME,
                              raw_offset, raw_size);
      (void)0;
#endif
      return (jvalue){.l = jni_make_string(DATA_DIR "/" OBB_NAME)};
    }

#if PVZ2_REFLOURISHED

    char seekable_path[768];
    size_t seekable_size = 0;
    if (obb_materialize_seekable(asset_name, seekable_path, sizeof(seekable_path),
                                 &seekable_size)) {
      if (info && info_len >= 2) {
        info[0] = 0;
        info[1] = (jlong)seekable_size;
      }
      rf_asset_fd_cache_store(asset_name, seekable_path, 0, seekable_size);
      (void)0;
      return (jvalue){.l = jni_make_string(seekable_path)};
    }
    (void)0;
#endif

    return (jvalue){0};
  }
  if (!strcmp(name, "Resources_GetAssetFileSize") && argv[0].l) {
    const char *path = jni_cstr(argv[0].l);
    if (path && !strncmp(path, "ASSET:", 6)) {
      char resolved[1024];
      uint64_t size = 0;
      if (resolve_asset_file_info(path + 6, resolved, sizeof(resolved), &size))
        return (jvalue){.j = (jlong)size};
      return (jvalue){0};
    }
    FILE *f = fopen_fake(path, "rb");
    if (!f) return (jvalue){0};
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fclose_fake(f);
    return (jvalue){.j = size > 0 ? size : 0};
  }

  if (has(name, "PackageName") || has(name, "BundleName"))
    return (jvalue){.l = jni_make_string(PVZ2_PACKAGE_NAME)};
  if (has(name, "ProductVersionString"))
    return (jvalue){.l = jni_make_string(game_version())};
  if (has(name, "ProductVersion")) return (jvalue){.i = game_version_code()};
  if (has(name, "UserLocale"))
    return (jvalue){.l = jni_make_string(get_switch_locale().locale)};
  if (has(name, "Language"))
    return (jvalue){.l = jni_make_string(get_switch_locale().language)};
  if (has(name, "CountryCode"))
    return (jvalue){.l = jni_make_string(get_switch_locale().country)};
  if (has(name, "CurrencyCode")) return (jvalue){.l = jni_make_string("USD")};
  if (has(name, "CurrencySymbol")) return (jvalue){.l = jni_make_string("$")};
  if (has(name, "DeviceName") || has(name, "HardwareModel"))
    return (jvalue){.l = jni_make_string("Nintendo Switch")};
  if (has(name, "OSVersion")) return (jvalue){.l = jni_make_string("Horizon")};
  if (has(name, "DeviceID") || has(name, "AndroidID") || has(name, "InstallID"))
    return (jvalue){.l = jni_make_string(device_uuid())};
  if (has(cls, "csdk/glucentralservices/util/AndroidPlatform")) {
    if (!strcmp(name, "registerApplicationEvent")) {

      void *callback = jni_registered("onApplicationEvent");
      if (callback) {
        (void)0;
        ((void (*)(JNIEnv, jobject, jstring))callback)(
            fake_env, self, jni_make_string("applicationDidBecomeActive"));
      }
      return (jvalue){0};
    }
    if (!strcmp(name, "readAssetAsString"))
      return (jvalue){.l = read_asset_as_string(argv[0].l)};
    if (!strcmp(name, "readSharedProperty"))
      return (jvalue){.l = read_shared_property(argv[0].l)};
    if (!strcmp(name, "getDeviceTier")) return (jvalue){.i = 3};
    if (!strcmp(name, "getCpuCoreCount")) return (jvalue){.i = 4};
    if (!strcmp(name, "getGpuDeviceVendor"))
      return (jvalue){.l = jni_make_string("NVIDIA")};
    if (!strcmp(name, "getCpuName"))
      return (jvalue){.l = jni_make_string("ARM Cortex-A57")};
    if (!strcmp(name, "getScreenSize"))
      return (jvalue){.l = jni_make_string("1280x720")};
    if (!strcmp(name, "getETC2IfSupported"))
      return (jvalue){.l = jni_make_string(platform_etc2_supported() ? "true" : "false")};
    if (!strcmp(name, "getFromStringStore"))
      return (jvalue){.l = get_string_store(argv[0].l)};
    if (!strcmp(name, "setToStringStore")) {
      set_string_store(argv[0].l, argv[1].l);
      return (jvalue){0};
    }
    if (!strcmp(name, "readProperties"))
      return (jvalue){.l = read_properties(argv[0].l, argv[1].l)};
    if (!strcmp(name, "writeProperties")) {
      write_properties(argv[0].l, argv[1].l);
      return (jvalue){0};
    }
    if (!strcmp(name, "sendHTTPRequest")) {
      start_glu_http(self, argv);
      return (jvalue){0};
    }
    if (!strcmp(name, "downloadFile")) {
      start_glu_download(self, argv);
      return (jvalue){0};
    }
    if (!strcmp(name, "generateUUID")) {
      char uuid[37];
      stock_generate_uuid_v4(uuid, "AndroidPlatform.generateUUID");
      return (jvalue){.l = jni_make_string(uuid)};
    }
    if (!strcmp(name, "removePrivateData"))
      return (jvalue){.z = remove_private_data(argv[0].l)};
  }
  if (has(cls, "com/popcap/SexyAppFramework/SexyAppFrameworkActivity") ||
      has(cls, "com.popcap.SexyAppFramework.SexyAppFrameworkActivity")) {
    if (!strcmp(name, "Util_GetUUIDString") &&
        (!sig || !strcmp(sig, "()Ljava/lang/String;"))) {
      char uuid[37];
      const int generated = stock_generate_uuid_v4(
          uuid, "SexyAppFrameworkActivity.Util_GetUUIDString");
      if (generated && ea_identity_legacy_alias_seen) {
        (void)0;
      }

      return (jvalue){.l = jni_make_string(uuid)};
    }
    if (!strcmp(name, "Config_ConfigKeyExists")) {
      const char *key = jni_cstr(argv[0].l);
      return (jvalue){.z = key && store_get(property_store, 64, "config", key) ?
          JNI_TRUE : JNI_FALSE};
    }
    if (!strcmp(name, "Config_ConfigReadString")) {
      const char *key = jni_cstr(argv[0].l);
      const char *value = key ? store_get(property_store, 64, "config", key) : NULL;
      return (jvalue){.l = jni_make_string(value ? value : "")};
    }
    if (!strcmp(name, "Config_ConfigWriteString")) {
      const char *key = jni_cstr(argv[0].l);
      const char *value = jni_cstr(argv[1].l);
      store_set(property_store, 64, "config", key, value);
      return (jvalue){.z = JNI_TRUE};
    }
    if (!strcmp(name, "Config_ConfigWriteBoolean")) {
      const char *key = jni_cstr(argv[0].l);
      if (!key) return (jvalue){.z = JNI_FALSE};
      const char *value = argv[1].z ? "1" : "0";
      store_set(property_store, 64, "config", key, value);
      (void)0;
      return (jvalue){.z = JNI_TRUE};
    }
    if (!strcmp(name, "Config_ConfigReadBoolean")) {
      const char *key = jni_cstr(argv[0].l);
      const char *value = key ? store_get(property_store, 64, "config", key) : NULL;
      if (!value && sig && strstr(sig, "Ljava/lang/String;Z"))
        return (jvalue){.z = argv[1].z};
      return (jvalue){.z = value && strcmp(value, "0") && strcasecmp(value, "false")};
    }
    if (!strcmp(name, "Config_ConfigWriteInteger")) {
      const char *key = jni_cstr(argv[0].l);
      char value[32];
      snprintf(value, sizeof(value), "%d", argv[1].i);
      if (!key) return (jvalue){.z = JNI_FALSE};
      store_set(property_store, 64, "config", key, value);
      return (jvalue){.z = JNI_TRUE};
    }
    if (!strcmp(name, "Config_ConfigReadInteger")) {
      const char *key = jni_cstr(argv[0].l);
      const char *value = key ? store_get(property_store, 64, "config", key) : NULL;
      if (!value && sig && strstr(sig, "Ljava/lang/String;I"))
        return (jvalue){.i = argv[1].i};
      return (jvalue){.i = value ? (jint)strtol(value, NULL, 10) : 0};
    }
    if (!strcmp(name, "getHasCrashReport")) return (jvalue){.z = JNI_FALSE};
    if (!strcmp(name, "StartTracing") || !strcmp(name, "StopTracing") ||
        !strcmp(name, "UI_DidRecieveFocus"))
      return (jvalue){0};
    if (!strcmp(name, "Info_SysGetIntentExtraDataString"))
      return (jvalue){.l = jni_make_string("")};
  }
  if (!strcmp(name, "privateFilePath"))
    return (jvalue){.l = jni_make_string(DATA_DIR)};
  if (!strcmp(name, "getApplicationID"))
    return (jvalue){.l = jni_make_string(PVZ2_PACKAGE_NAME)};
  if (!strcmp(name, "getApplicationVersion"))
    return (jvalue){.l = jni_make_string(game_version())};
  if (!strcmp(name, "checkPrivateDirectoryExists")) return (jvalue){.z = JNI_TRUE};
  if (has(name, "Version") && sig && strstr(sig, "Ljava/lang/String;")) {
    (void)0;
    return (jvalue){.l = jni_make_string(game_version())};
  }

  if ((has(cls, "gluanalytics/AnalyticsFactory") ||
       has(cls, "gluanalytics.AnalyticsFactory")) &&
      !strcmp(name, "createAnalytics"))
    return (jvalue){.l = jni_make_object_class("com/glu/plugins/gluanalytics/Analytics")};

  if ((has(cls, "csdk/glucentralservices/util/AndroidPlatform") ||
       has(cls, "csdk.glucentralservices.util.AndroidPlatform")) &&
      !strcmp(name, "md5")) {
    md5_direct_buffers(argv[0].l, argv[1].l);
    return (jvalue){0};
  }

  if (has(cls, "csdk/gluads/GluAdsNativeBridge") &&
      !strcmp(name, "setAdvertisingListener"))
    return (jvalue){0};

  if (has(cls, "com/ea/nimble/NimbleApplicationConfiguration") ||
      has(cls, "com.ea.nimble.NimbleApplicationConfiguration")) {
    const char *key = jni_cstr(argv[0].l);
    const int jwt_key = key && !strcmp(key, "NimbleIdentityUseJWT");

    if (!strcmp(name, "configValueExists")) {
      (void)0;
      (void)0;
      return (jvalue){.z = jwt_key ? JNI_TRUE : JNI_FALSE};
    }

    if (jwt_key) {
      const char *ret = sig ? strrchr(sig, ')') : NULL;
      const char *rtype = ret ? ret + 1 : "";
      (void)0;
      (void)0;
      if (!strcmp(rtype, "Z"))
        return (jvalue){.z = JNI_TRUE};
      if (!strcmp(rtype, "I"))
        return (jvalue){.i = 1};
      if (!strcmp(rtype, "Ljava/lang/String;"))
        return (jvalue){.l = jni_make_string("true")};
      if (!strcmp(rtype, "Ljava/lang/Boolean;") ||
          !strcmp(rtype, "Ljava/lang/Object;") ||
          !strcmp(rtype, "Ljava/io/Serializable;"))
        return (jvalue){.l = jni_make_object_class_value("java/lang/Boolean", 1)};
    }
  }

  if ((has(cls, "com/ea/nimble/PersistenceService") ||
       has(cls, "com.ea.nimble.PersistenceService")) &&
      !strcmp(name, "getPersistenceForNimbleComponent") && sig &&
      !strcmp(sig, "(Ljava/lang/String;Lcom/ea/nimble/Persistence$Storage;)Lcom/ea/nimble/Persistence;")) {
    return (jvalue){.l =
        nimble_persistence_for_component(argv[0].l, argv[1].l)};
  }

  if ((has(cls, "com/ea/nimble/Persistence") ||
       has(cls, "com.ea.nimble.Persistence")) &&
      !has(cls, "PersistenceService") && !has(cls, "Persistence$Storage")) {
    const char *scope = jni_object_string(self);
    if (!scope || strncmp(scope, "nimble.persistence.", 19)) {
      nimble_persistence_faults++;
      (void)0;
      (void)0;
      return (jvalue){0};
    }

    if (!strcmp(name, "setEncryption") && sig && !strcmp(sig, "(Z)V")) {
      nimble_persistence_method_calls++;
      const int enabled = argv[0].z ? 1 : 0;
      const int previous = jni_object_long(self) ? 1 : 0;
      if (enabled != previous) {
        jni_object_set_long(self, enabled);
        nimble_persistence_flag_change();
      }
      (void)0;
      (void)0;
      return (jvalue){0};
    }

    if (!strcmp(name, "setBackUp") && sig && !strcmp(sig, "(Z)V")) {
      nimble_persistence_method_calls++;
      return (jvalue){0};
    }

    const char *key = jni_cstr(argv[0].l);

    if (!strcmp(name, "hasKey") && sig &&
        !strcmp(sig, "(Ljava/lang/String;)Z")) {
      nimble_persistence_method_calls++;
      const char *value = (scope && key)
          ? store_get(property_store, 64, scope, key) : NULL;
      (void)0;
      (void)0;
      return (jvalue){.z = value ? JNI_TRUE : JNI_FALSE};
    }

    if (!strcmp(name, "getStringValue") && sig &&
        !strcmp(sig, "(Ljava/lang/String;)Ljava/lang/String;")) {
      nimble_persistence_method_calls++;
      const char *value = (scope && key)
          ? store_get(property_store, 64, scope, key) : NULL;
      (void)0;
      (void)0;

      return (jvalue){.l = value ? jni_make_string(value) : NULL};
    }

    if (!strcmp(name, "setValue") && sig &&
        !strcmp(sig, "(Ljava/lang/String;Ljava/io/Serializable;)V")) {
      nimble_persistence_method_calls++;
      const size_t key_length = key ? strlen(key) : 0;
      if (!key || !*key || key_length > 4096u) {
        nimble_persistence_faults++;
        (void)0;
        (void)0;
        return (jvalue){0};
      }

      java_store_ensure_loaded();
      if (!argv[1].l) {

        const int stored = store_remove_raw(property_store, 64, scope, key);
        nimble_persistence_accepted_writes++;
        if (stored > 0) nimble_persistence_flag_change();
        (void)0;
        (void)0;
        return (jvalue){0};
      }

      char scalar_value[64];
      const char *type_name = NULL;
      const char *value = nimble_persistence_serialize(
          argv[1].l, scalar_value, sizeof(scalar_value), &type_name);
      const size_t value_length = value ? strlen(value) : 0;
      if (!value || value_length > 65536u) {
        nimble_persistence_faults++;
        (void)0;
        (void)0;
        return (jvalue){0};
      }
      const int stored = store_set_raw(property_store, 64, scope, key, value);
      if (stored < 0) {
        nimble_persistence_faults++;
      } else {
        nimble_persistence_accepted_writes++;
        if (stored > 0) nimble_persistence_flag_change();
      }
      (void)0;
      (void)0;
      return (jvalue){0};
    }

    if (!strcmp(name, "synchronize") && sig && !strcmp(sig, "()V")) {
      nimble_persistence_method_calls++;
      nimble_persistence_sync_calls++;
      java_store_ensure_loaded();
      const int committed = java_store_save();
      if (!committed) {
        nimble_persistence_faults++;
      } else {
        nimble_persistence_dirty = 0;
        nimble_persistence_save_due_tick = 0;
      }
      (void)0;
      (void)0;
      return (jvalue){0};
    }

    nimble_persistence_faults++;
    (void)0;
    (void)0;
    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/ApplicationEnvironment") ||
       has(cls, "com.ea.nimble.ApplicationEnvironment")) &&
      !strcmp(name, "isMainApplicationActive")) {
    (void)0;
    return (jvalue){.z = synergy_main_application_active ? JNI_TRUE : JNI_FALSE};
  }
  if ((has(cls, "com/ea/nimble/ApplicationEnvironment") ||
       has(cls, "com.ea.nimble.ApplicationEnvironment")) &&
      !strcmp(name, "getComponent"))
    return (jvalue){.l = jni_make_object_class("com/ea/nimble/IApplicationEnvironment")};
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment"))) {
    const SwitchLocaleInfo synergy_locale = get_switch_locale();
    const char *synergy_value = NULL;
    if (!strcmp(name, "getApplicationBundleId"))
      synergy_value = synergy_application_bundle_id();
    else if (!strcmp(name, "getApplicationVersion"))
      synergy_value = GAME_VERSION;
    else if (!strcmp(name, "getApplicationLanguageCode"))
      synergy_value = synergy_locale.locale;
    else if (!strcmp(name, "getShortApplicationLanguageCode"))
      synergy_value = synergy_locale.language;
    else if (!strcmp(name, "getAndroidId"))

      synergy_value = device_uuid();
    else if (!strcmp(name, "getGoogleAdvertisingId"))

      synergy_value = "";
    else if (!strcmp(name, "getDeviceString"))
      synergy_value = synergy_device_string();
    else if (!strcmp(name, "getDeviceCodename"))
      synergy_value = synergy_device_codename();
    else if (!strcmp(name, "getDeviceManufacturer"))
      synergy_value = synergy_device_manufacturer();
    else if (!strcmp(name, "getDeviceModel"))
      synergy_value = synergy_device_model();
    else if (!strcmp(name, "getDeviceBrand"))
      synergy_value = synergy_device_brand();
    else if (!strcmp(name, "getDeviceFingerprint"))
      synergy_value = synergy_device_fingerprint();
    if (synergy_value) {
      return (jvalue){.l = jni_make_string(synergy_value)};
    }

    if (!strcmp(name, "isDeviceRooted") && sig && !strcmp(sig, "()Z"))
      return (jvalue){.z = JNI_FALSE};
    if (!strcmp(name, "isAppCracked") && sig && !strcmp(sig, "()Z"))
      return (jvalue){.z = JNI_FALSE};
    if (!strcmp(name, "getCarrier") && sig &&
        !strcmp(sig, "()Ljava/lang/String;"))
      return (jvalue){.l = NULL};

  }
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "requestIntegrityToken")) {

    jobject callback = argv[1].l;
    nimble_queue_integrity_unavailable(callback);
    return (jvalue){0};
  }
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "getParameter")) {

    const char *key = jni_cstr(argv[0].l);
    const SwitchLocaleInfo network_locale = get_switch_locale();
    const char *value = "";
    if (key) {
      if (!strcmp(key, "platform")) value = "android";
      else if (!strcmp(key, "countryCode")) value = network_locale.country;
      else if (!strcmp(key, "deviceManufacturer")) value = "Nintendo";
      else if (!strcmp(key, "deviceProduct")) value = "Nintendo Switch";
      else if (!strcmp(key, "deviceModel")) value = "Nintendo Switch";
      else if (!strcmp(key, "deviceCodename")) value = "NX";
      else if (!strcmp(key, "cpuChipset")) value = "NVIDIA Tegra X1";
      else if (!strcmp(key, "cpuCoreCount")) value = "4";
      else if (!strcmp(key, "attributionData")) value = "";
    }
    (void)0;
    return (jvalue){.l = jni_make_string(value)};
  }
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "setPlayerId")) {

    const char *key = jni_cstr(argv[0].l);
    const char *value = jni_cstr(argv[1].l);
    (void)0;
    if (key && !strcmp(key, "alias_id") && ea_identity_is_synthetic(value)) {

      ea_identity_legacy_alias_seen = 1;
      (void)0;
      if (!identity_legacy_persistence_scanned) {
        identity_legacy_persistence_scanned = 1;
      }
    }
    if (key && !strcmp(key, "persona") && value && *value &&
        ea_identity_value_ok(value) && !identity_persona_persistence_scanned) {
      identity_persona_persistence_scanned = 1;
    }
    ea_identity_store_map_value(key, value, "stock-setPlayerId");
    return (jvalue){0};
  }
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "getPlayerIdMap"))
    return (jvalue){.l = ea_identity_make_player_id_map()};
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "getGameSpecifiedPlayerId")) {
    const char *value = ea_identity_get_map_value("gamePlayerId");
    (void)0;
    return (jvalue){.l = value ? jni_make_string(value) : NULL};
  }
  if ((has(cls, "com/ea/nimble/IApplicationEnvironment") ||
       has(cls, "com.ea.nimble.IApplicationEnvironment")) &&
      !strcmp(name, "setGameSpecifiedPlayerId")) {
    const char *value = jni_cstr(argv[0].l);
    set_game_specified_player_id(value,
                                          "stock-setGameSpecifiedPlayerId");
    return (jvalue){0};
  }
  if ((has(cls, "com/ea/nimble/SynergyEnvironment") ||
       has(cls, "com.ea.nimble.SynergyEnvironment")) &&
      !strcmp(name, "getComponent"))
    return (jvalue){.l = jni_make_object_class("com/ea/nimble/ISynergyEnvironment")};
  if ((has(cls, "com/ea/nimble/ISynergyEnvironment") ||
       has(cls, "com.ea.nimble.ISynergyEnvironment"))) {
    const int live = synergy_environment_live != 0;
    if (!strcmp(name, "isDataAvailable")) {
      static int last_logged = -1;
      if (last_logged != live) {
        (void)0;
        last_logged = live;
      }
      return (jvalue){.z = live ? JNI_TRUE : JNI_FALSE};
    }
    if (!strcmp(name, "isUpdateInProgress"))
      return (jvalue){.z = synergy_update_in_progress ? JNI_TRUE : JNI_FALSE};
    if (!strcmp(name, "getSynergyId")) {
      const char *value = live && synergy_anonymous_id[0]
          ? synergy_anonymous_id : NULL;
      static int last_logged_state = -1;
      const int state = value ? 1 : 0;
      if (last_logged_state != state) {
        (void)0;
        last_logged_state = state;
      }
      return (jvalue){.l = value ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getEADeviceId")) {
      const char *value = live && synergy_ea_device_id[0]
          ? synergy_ea_device_id : NULL;
      return (jvalue){.l = value ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getEAHardwareId")) {
      const char *value = live && synergy_hw_id[0]
          ? synergy_hw_id : NULL;
      return (jvalue){.l = value ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getSellId")) {
      const char *value = live && synergy_bootstrap_sell_id[0]
          ? synergy_bootstrap_sell_id : NULL;
      return (jvalue){.l = value ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getProductId")) {
      char value[128];
      return (jvalue){.l = live && synergy_direction_scalar(
          "productId", value, sizeof(value)) ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getGosMdmAppKey")) {
      char value[512];
      return (jvalue){.l = live && synergy_direction_string(
          "mdmAppKey", value, sizeof(value)) ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getNexusClientId")) {
      char value[512];
      const int present = live && synergy_direction_string(
          "clientId", value, sizeof(value));
      (void)0;
      return (jvalue){.l = present ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getNexusClientSecret")) {
      char value[1024];
      const int present = live && synergy_direction_string(
          "clientSecret", value, sizeof(value));
      (void)0;
      return (jvalue){.l = present ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getServerUrlWithKey")) {
      const char *key = jni_cstr(argv[0].l);
      char value[1024];
      const int present = live && key && synergy_direction_server_url(
          key, value, sizeof(value));
      (void)0;
      return (jvalue){.l = present ? jni_make_string(value) : NULL};
    }
    if (!strcmp(name, "getTrackingPostInterval"))
      return (jvalue){.i = live ? synergy_direction_int("telemetryFreq", -1) : -1};
    if (!strcmp(name, "getLatestAppVersionCheckResult")) {
      if (!live) return (jvalue){.i = 0};
      const int raw = synergy_direction_int("appUpgrade", 0);
      return (jvalue){.i = (raw == 1 || raw == 2) ? raw : 0};
    }
    if (!strcmp(name, "isFeatureDisabled")) {
      const char *key = jni_cstr(argv[0].l);
      return (jvalue){.z = live && key && synergy_direction_feature_disabled(key)
          ? JNI_TRUE : JNI_FALSE};
    }
    if (!strcmp(name, "getSynergyDirectorServerUrl")) {

      return (jvalue){.l = jni_make_string("https://syn-dir.sn.eamobile.com")};
    }
  }
  if ((has(cls, "com/ea/nimble/SynergyIdManager") ||
       has(cls, "com.ea.nimble.SynergyIdManager")) &&
      !strcmp(name, "getComponent"))
    return (jvalue){.l = jni_make_object_class("com/ea/nimble/ISynergyIdManager")};
  if ((has(cls, "com/ea/nimble/ISynergyIdManager") ||
       has(cls, "com.ea.nimble.ISynergyIdManager")) &&
      (!strcmp(name, "getSynergyId") || !strcmp(name, "getAnonymousSynergyId"))) {
    const char *value = NULL;
    if (!strcmp(name, "getSynergyId")) {
      if (synergy_current_id[0]) value = synergy_current_id;
      else if (synergy_id_manager_anonymous_id[0]) value = synergy_id_manager_anonymous_id;
      else if (synergy_environment_live && synergy_anonymous_id[0])
        value = synergy_anonymous_id;
    } else {
      if (synergy_id_manager_anonymous_id[0]) value = synergy_id_manager_anonymous_id;
      else if (synergy_environment_live && synergy_anonymous_id[0])
        value = synergy_anonymous_id;
    }
    (void)0;
    return (jvalue){.l = value ? jni_make_string(value) : NULL};
  }

  if ((has(cls, "com/ea/nimble/Network") || has(cls, "com.ea.nimble.Network")) &&
      !strcmp(name, "getHttpProxy")) {

    (void)0;
    return (jvalue){.l = NULL};
  }
  if ((has(cls, "com/ea/nimble/Network") || has(cls, "com.ea.nimble.Network")) &&
      !strcmp(name, "getComponent")) {
    return (jvalue){.l = jni_make_object_class("com/ea/nimble/INetwork")};
  }
  if ((has(cls, "com/ea/nimble/INetwork") || has(cls, "com.ea.nimble.INetwork")) &&
      !strcmp(name, "getStatus")) {
    const int ordinal = nimble_network_status_ordinal();
    return (jvalue){.l = jni_make_object_class_value(
        "com/ea/nimble/Network$Status", ordinal)};
  }
  if ((has(cls, "com/ea/nimble/INetwork") || has(cls, "com.ea.nimble.INetwork")) &&
      !strcmp(name, "isNetworkWifi")) {

    return (jvalue){.z = get_switch_network_info().android_net_type == 1 ?
        JNI_TRUE : JNI_FALSE};
  }
  if ((has(cls, "java/lang/Enum") || has(cls, "java.lang.Enum")) &&
      !strcmp(name, "ordinal"))
    return (jvalue){.i = (jint)jni_object_long(self)};

  if (has(cls, "GooglePlay/GooglePlayConnect")) {
    if (!strcmp(name, "Play_IsConnected")) {

      return (jvalue){.z = JNI_FALSE};
    }
    if (!strcmp(name, "Play_Connect") || !strcmp(name, "Play_Connect_Silent") ||
        !strcmp(name, "Play_Disconnect")) {
      return (jvalue){0};
    }
  }

  if ((has(cls, "cloud/Cloud") || has(cls, "cloud.Cloud") ||
       has(cls, "Account") || has(cls, "account") || has(cls, "Auth") ||
       has(cls, "auth")) &&
      strcmp(name, "Cloud_attemptSilentSync"))
    (void)0;

  if ((has(cls, "cloud/Cloud") || has(cls, "cloud.Cloud")) &&
      !strcmp(name, "Cloud_SetPcpId")) {

    (void)argv;
  }

  if ((has(cls, "cloud/Cloud") || has(cls, "cloud.Cloud")) &&
      !strcmp(name, "Cloud_GetPcpId")) {

    const char *pcpid = ea_identity_get_map_value("alias_id");
    if (!pcpid || !*pcpid || !ea_identity_value_ok(pcpid)) {
      (void)0;
      return (jvalue){.l = NULL};
    }
    (void)0;
    return (jvalue){.l = jni_make_string(pcpid)};
  }

  if (!strcmp(name, "Cloud_attemptSilentSync")) {

    void *auth_changed = jni_registered("Native_AuthStatusChanged");
#if PVZ2_REFLOURISHED
    static const uint32_t expected_auth_entry[4] = {
        0xd101c3ffu,
        0xa9054ff4u,
        0xa9067bfdu,
        0x910183fdu,
    };
#else
    static const uint32_t expected_auth_entry[4] = {
        0xd101c3ffu,
        0xa9057bfdu,
        0xa9064ff4u,
        0x910143fdu,
    };
#endif
    if (!auth_changed ||
        memcmp(auth_changed, expected_auth_entry, sizeof(expected_auth_entry)) != 0) {
      (void)0;
      return (jvalue){0};
    }

#if PVZ2_REFLOURISHED
    (void)0;
#else
    (void)0;
#endif
    ((void (*)(unsigned char))auth_changed)(0);
    (void)0;
    return (jvalue){0};
  }
  if (has(cls, "android/content/Context") && !strcmp(name, "getApplicationInfo"))
    return (jvalue){.l = jni_make_object_class("android/content/pm/ApplicationInfo")};
  if (has(cls, "android/media/AudioManager") &&
      (!strcmp(name, "isMusicActive") || !strcmp(name, "isBluetoothScoOn")))
    return (jvalue){.z = JNI_FALSE};
  if (has(cls, "AndroidSurfaceView") && !strcmp(name, "Graphics_SetFramerate"))
    return (jvalue){0};
  if (has(cls, "AndroidNotification")) {

    return (jvalue){0};
  }

  if ((!strcmp(cls, "java/lang/Object") || !strcmp(cls, "java.lang.Object")) &&
      !strcmp(name, "load")) {

    return (jvalue){0};
  }

  if (has(cls, "com.ea.nimble.Utility") && !strcmp(name, "readFile") &&
      sig && !strcmp(sig, "(Ljava/lang/String;)Ljava/lang/String;")) {
    return (jvalue){.l = nimble_utility_read_file(argv[0].l)};
  }
  if (has(cls, "com.ea.nimble.Utility") && !strcmp(name, "registerReceiver")) {
    const char *action = jni_cstr(argv[0].l);
    const char *receiver_class = jni_object_class_name(argv[1].l);
    const jlong callback_id = jni_object_long(argv[1].l);
    nimble_record_receiver(action, argv[1].l, (jint)callback_id);
    (void)receiver_class;
    return (jvalue){0};
  }
  if (has(cls, "com.ea.nimble.Utility") && !strcmp(name, "unregisterReceiver")) {
    const size_t removed = nimble_unregister_receiver(argv[0].l);
    (void)removed;
    return (jvalue){0};
  }
  if (has(cls, "com.ea.nimble.Utility") &&
      !strcmp(name, "sendBroadcastSerializable")) {
    nimble_queue_serializable_broadcast(argv[0].l, argv[1].l);
    return (jvalue){0};
  }

  if ((has(cls, "NimbleCppComponentRegistrar") &&
       !has(cls, "$NimbleCppComponent")) && !strcmp(name, "register")) {
    nimble_queue_java_component(argv[0].l);
    return (jvalue){0};
  }

  if (has(cls, "NimbleCppComponentRegistrar") &&
      !strcmp(name, "getComponentId")) {

    const char *component_id = jni_object_string(argv[0].l ? argv[0].l : self);
    return (jvalue){.l = jni_make_string(component_id ? component_id : "")};
  }

  if ((has(cls, "com/ea/nimble/Base") || has(cls, "com.ea.nimble.Base")) &&
      !strcmp(name, "setupNimble")) {
    nimble_java_setup_started = 1;
    for (size_t i = 0; i < nimble_java_component_count; ++i)
      nimble_setup_java_component(nimble_java_component_ids[i]);

    nimble_audit_registered_native_components();

    synergy_java_setup();
    compat_deliver_independent_setup_finished();
    compat_restore_eaaccount();
    compat_restore_network_client_manager();
    compat_application_environment_restore();
    synergy_id_manager_wakeup();
    synergy_java_restore();
    nimble_java_setup_completed = 1;
    (void)0;

    nimble_queue_pending_network_status_change();
    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/WebView") ||
       has(cls, "com.ea.nimble.WebView")) &&
      !strcmp(name, "showAuthView")) {
    const char *oauth_url = jni_cstr(argv[0].l);
    const char *redirect_url = jni_cstr(argv[1].l);
    (void)0;
    switch_ea_login_webview(oauth_url, redirect_url);
    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/Message") ||
       has(cls, "com.ea.nimble.Message")) &&
      !strcmp(name, "getComponent")) {

    return (jvalue){.l = jni_make_object_class("com/ea/nimble/IMessage")};
  }
  if (has(cls, "com/ea/nimble/IMessage") ||
      has(cls, "com.ea.nimble.IMessage")) {
    static unsigned message_calls;
    if (message_calls++ < 32) {
      (void)0;
    }

    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/tracking/Tracking") ||
       has(cls, "com.ea.nimble.tracking.Tracking")) &&
      !strcmp(name, "getComponent") && sig &&
      !strcmp(sig, "()Lcom/ea/nimble/tracking/ITracking;")) {

    static jobject tracking_component;
    jobject component = __atomic_load_n(&tracking_component, __ATOMIC_ACQUIRE);
    if (!component) {
      jobject created = jni_make_object_class("com/ea/nimble/tracking/ITracking");
      jobject expected = NULL;
      if (!__atomic_compare_exchange_n(&tracking_component, &expected, created,
                                       0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        jni_free_wrapper(created);
        component = expected;
      } else {
        component = created;
      }
    }
    return (jvalue){.l = component};
  }
  if ((has(cls, "com/ea/nimble/tracking/ITracking") ||
       has(cls, "com.ea.nimble.tracking.ITracking")) && sig &&
      ((!strcmp(name, "addCustomSessionData") &&
        !strcmp(sig, "(Ljava/lang/String;Ljava/lang/String;)V")) ||
       (!strcmp(name, "logEvent") &&
        !strcmp(sig, "(Ljava/lang/String;Ljava/util/Map;)V")))) {

    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/Log") || has(cls, "com.ea.nimble.Log")) &&
      !strcmp(name, "getComponent")) {
    return (jvalue){.l = jni_make_object_class("com/ea/nimble/ILog")};
  }

  if ((has(cls, "com/ea/nimble/ILog") || has(cls, "com.ea.nimble.ILog")) &&
      !strcmp(name, "getThresholdLevel")) {

    return (jvalue){.i = nimble_log_threshold_level};
  }
  if ((has(cls, "com/ea/nimble/ILog") || has(cls, "com.ea.nimble.ILog")) &&
      !strcmp(name, "setThresholdLevel")) {

    const jint requested = argv[0].i;
    const jint effective = requested < PVZ2_NIMBLE_LOG_MIN_LEVEL ?
        PVZ2_NIMBLE_LOG_MIN_LEVEL : requested;
    if (effective != nimble_log_threshold_level) {
      nimble_log_threshold_level = effective;
      (void)0;
    }
    return (jvalue){0};
  }
  if ((has(cls, "com/ea/nimble/ILog") || has(cls, "com.ea.nimble.ILog")) &&
      !strcmp(name, "writeWithTitle")) {

    return (jvalue){0};
  }

  if ((has(cls, "com/ea/nimble/mtx/NimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.NimbleMTX")) &&
      !strcmp(name, "getComponent")) {
    return (jvalue){.l = jni_make_object_class(
        "com/ea/nimble/mtx/INimbleMTX")};
  }
  if ((has(cls, "com/ea/nimble/mtx/INimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.INimbleMTX")) &&
      !strcmp(name, "refreshAvailableCatalogItems")) {

    pvz2_catalog_refresh_requested();
    return (jvalue){0};
  }
  if ((has(cls, "com/ea/nimble/mtx/INimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.INimbleMTX")) &&
      !strcmp(name, "getRecoveredTransactions")) {
    if (!catalog_empty_items)
      catalog_empty_items = jni_make_catalog_list(NULL, 0);
    return (jvalue){.l = catalog_empty_items};
  }
  if ((has(cls, "com/ea/nimble/mtx/INimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.INimbleMTX")) &&
      !strcmp(name, "getPendingTransactions")) {
    if (!catalog_empty_items)
      catalog_empty_items = jni_make_catalog_list(NULL, 0);
    return (jvalue){.l = catalog_empty_items};
  }
  if ((has(cls, "com/ea/nimble/mtx/INimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.INimbleMTX")) &&
      !strcmp(name, "purchaseItem")) {
    return (jvalue){.l = jni_make_object_class_value(
        "com/ea/nimble/Error", -1001)};
  }

  if ((has(cls, "com/ea/nimble/mtx/INimbleMTX") ||
       has(cls, "com.ea.nimble.mtx.INimbleMTX")) &&
      !strcmp(name, "getAvailableCatalogItems")) {
    return (jvalue){.l = catalog_items && pvz2_catalog_refresh_ready() ? catalog_items : NULL};
  }

  const int graphics_points_w = screen_width;
  const int graphics_points_h = screen_height;
  const float graphics_point_size = 1.0f;

  if (!strcmp(name, "Graphics_GetSafeRect")) {
    int n = 0, *v = jni_intarray_data(argv[0].l, &n);
    if (v && n >= 4) {

      v[0] = 0;
      v[1] = 0;
      v[2] = 0;
      v[3] = 0;
    }
    return (jvalue){0};
  }
#if PVZ2_REFLOURISHED
  if ((has(cls, "AndroidHttpProxy") || has(cls, "SexyAppFramework/AndroidHttpProxy")) &&
      !strcmp(name, "GetNetworkStatus") && sig && !strcmp(sig, "()I")) {
    const int status = pvz2_current_network_status();
    static int logged;
    if (!logged) {
      (void)0;
      logged = 1;
    }
    return (jvalue){.i = status};
  }
#endif

  if (!strcmp(name, "Graphics_GetScreenSizeInPixels")) {
    int n = 0, *v = jni_intarray_data(argv[0].l, &n);
    if (v && n >= 2) { v[0] = screen_width; v[1] = screen_height; }
    return (jvalue){0};
  }
  if (!strcmp(name, "Graphics_GetScreenSizeInPoints")) {
    int n = 0, *v = jni_intarray_data(argv[0].l, &n);
    if (v && n >= 2) { v[0] = graphics_points_w; v[1] = graphics_points_h; }
    return (jvalue){0};
  }
  if (!strcmp(name, "Graphics_GetPointSizeInPixels"))
    return (jvalue){.f = graphics_point_size};

  if (!strcmp(name, "Graphics_CanSetGLViewScaleFactor")) {
    return (jvalue){.z = JNI_TRUE};
  }
  if (!strcmp(name, "Graphics_SetGLViewScaleFactor")) {
    const float requested = argv[0].f;
    const float previous = s_graphics_view_scale_factor;
    if (requested > 0.10f && requested < 4.0f)
      s_graphics_view_scale_factor = requested;
    (void)previous;
    return (jvalue){0};
  }
  if (!strcmp(name, "Graphics_GetGLViewScaleFactor")) {
    if (!(s_graphics_view_scale_factor > 0.10f &&
          s_graphics_view_scale_factor < 4.0f))
      s_graphics_view_scale_factor = 1.0f;
    return (jvalue){.f = s_graphics_view_scale_factor};
  }
  if (has(name, "GLViewSysFBO"))
    return (jvalue){.i = 0};
#if PVZ2_REFLOURISHED
  if (has(name, "CurrentUIOrientation")) {
    static int logged;
    if (!logged) {
      (void)0;
      logged = 1;
    }
    return (jvalue){.i = s_rf_current_ui_orientation};
  }
  if (has(name, "ForceRotateToOrientation")) {

    return (jvalue){0};
  }
#else
  if (has(name, "CurrentUIOrientation"))
    return (jvalue){.i = 0};
#endif
  if (has(name, "IsTablet")) {

    const jboolean tablet = is_switch_handheld() ? JNI_TRUE : JNI_FALSE;
    return (jvalue){.z = tablet};
  }
  if (has(name, "IsSupportedUIOrientation"))
    return (jvalue){.z = JNI_TRUE};

  if (has(name, "BatteryLevel") || has(name, "BatteryPercentage") || has(name, "GetBatteryLevel")) {
    if (sig && (strstr(sig, ")F") || strstr(sig, ")D")))
      return (jvalue){.f = (float)get_switch_battery().percent / 100.0f};
    return (jvalue){.i = (jint)get_switch_battery().percent};
  }
  if (has(name, "IsBatteryCharging") || has(name, "IsCharging") || has(name, "IsPluggedIn") ||
      has(name, "PowerConnected") || has(name, "IsPowerConnected")) {
    return (jvalue){.z = get_switch_battery().is_charging ? JNI_TRUE : JNI_FALSE};
  }

  if (has(name, "MemoryTotal"))
    return (jvalue){.j = (jlong)get_switch_memory_info().total_ram};
  if (has(name, "MemoryAvailable") || has(name, "FreeMemory"))
    return (jvalue){.j = (jlong)get_switch_memory_info().avail_ram};
  if (has(name, "MemoryUsed"))
    return (jvalue){.j = (jlong)get_switch_memory_info().used_ram};

  if (has(name, "BlockSize"))
    return (jvalue){.j = (jlong)get_switch_storage_info().block_size};
  if (has(name, "BlockCount") || has(name, "TotalBlocks"))
    return (jvalue){.j = (jlong)get_switch_storage_info().total_blocks};
  if (has(name, "BlocksFree") || has(name, "FreeBlocks") || has(name, "AvailableBlocks"))
    return (jvalue){.j = (jlong)get_switch_storage_info().free_blocks};
  if (has(name, "TotalDiskSpace") || has(name, "TotalStorage"))
    return (jvalue){.j = (jlong)get_switch_storage_info().total_bytes};
  if (has(name, "FreeDiskSpace") || has(name, "AvailableDiskSpace") || has(name, "FreeStorage"))
    return (jvalue){.j = (jlong)get_switch_storage_info().free_bytes};
  if (has(name, "DoLowDiskSpaceCheck") || has(name, "CheckLowDiskSpace") || has(name, "LowDiskSpace")) {
    const u64 threshold = 50ULL * 1024 * 1024;
    SwitchStorageInfo st = get_switch_storage_info();
    int is_low = (st.free_bytes < threshold);
    (void)0;
    return (jvalue){.z = is_low ? JNI_TRUE : JNI_FALSE};
  }

  if (has(name, "IsOnline") || has(name, "IsConnected") || has(name, "IsNetworkConnected") ||
      has(name, "NetworkAvailable") || has(name, "NetworkConnected") || has(name, "HasConnection") ||
      has(name, "IsInternetAvailable")) {
    const SwitchNetworkInfo net = get_switch_network_info();
    return (jvalue){.z = net.is_connected ? JNI_TRUE : JNI_FALSE};
  }
  if (has(name, "NetworkType") || has(name, "GetNetworkType") || has(name, "GetConnectionType")) {
    if (sig && strstr(sig, "Ljava/lang/String;")) {
      return (jvalue){.l = jni_make_string(get_switch_network_info().type_name)};
    }
    return (jvalue){.i = (jint)get_switch_network_info().android_net_type};
  }

  if (has(name, "Billing") || has(name, "Purchase") || has(name, "Ads") ||
      has(name, "Reward") || has(name, "Facebook") || has(name, "SignIn"))
    return (jvalue){0};

  if (!strcmp(name, "scheduleEvent")) {

    if (!schedule_java_timer(self, argv[1].j, sig, argv)) {

      (void)0;
    }
    return (jvalue){0};
  }

  if (has(cls, "AndroidHttpTransaction")) {
    if (!strcmp(name, "SetTimeout")) {
      jni_http_set_timeout(self, argv[0].i);
      return (jvalue){0};
    }
    if (!strcmp(name, "SetRequestHeader")) {
      jni_http_set_header(self, jni_cstr(argv[0].l), jni_cstr(argv[1].l));
      return (jvalue){0};
    }
    if (!strcmp(name, "SetRequestBody")) {
      jni_http_set_body(self, argv[0].l);
      return (jvalue){0};
    }
    if (!strcmp(name, "GetStatusCode")) {
      return (jvalue){.i = jni_http_status(self)};
    }
    if (!strcmp(name, "GetResponseHeader")) {
      const char *header_name = jni_cstr(argv[0].l);
      const char *header_value = jni_http_get_response_header(self, header_name);
      return (jvalue){.l = jni_make_string(header_value)};
    }
    if (!strcmp(name, "Release") || !strcmp(name, "Cleanup")) {

      const jlong transaction = jni_object_long(self);
      if (transaction && jni_http_take_cleanup(self)) {
        (void)0;
        queue_java_callback("HttpTransactionCleanup", self, transaction);
      }
      return (jvalue){0};
    }
    if (!strcmp(name, "Start")) {
      start_http_transaction(self);
      return (jvalue){0};
    }
  }
  if (!strcmp(name, "requestCMPConsentInfo")) {
    queue_java_bool_callback("onRequestCMPConsentInfoComplete", self,
                             argv[0].j, JNI_FALSE);
    return (jvalue){0};
  }
  if (!strcmp(name, "showConsent")) {
    show_consent_age(self, argv[0].j);
    return (jvalue){0};
  }
  if (!strcmp(name, "Device_ShowKeyboard")) {
#if PVZ2_REFLOURISHED

    if (rf_keyboard_state == RF_KEYBOARD_IDLE) {
      rf_keyboard_numeric = 0;
      rf_keyboard_hide_after_commit = 0;
      rf_keyboard_state = RF_KEYBOARD_REQUESTED;
      (void)0;
    }
#endif
    return (jvalue){0};
  }
  if (!strcmp(name, "Device_ShowNumericKeyboard")) {
#if PVZ2_REFLOURISHED
    if (rf_keyboard_state == RF_KEYBOARD_IDLE) {
      rf_keyboard_numeric = 1;
      rf_keyboard_hide_after_commit = 0;
      rf_keyboard_state = RF_KEYBOARD_REQUESTED;
      (void)0;
    }
#endif
    return (jvalue){0};
  }
  if (!strcmp(name, "Device_IsKeyboardShowing")) {
#if PVZ2_REFLOURISHED
    return (jvalue){.z = (jboolean)(rf_keyboard_state != RF_KEYBOARD_IDLE ||
                                    software_keyboard_is_open())};
#else
    return (jvalue){.z = (jboolean)software_keyboard_is_open()};
#endif
  }
  if (!strcmp(name, "Device_HideKeyboard")) {
#if PVZ2_REFLOURISHED

    if (rf_keyboard_state != RF_KEYBOARD_COMMIT_PENDING) {
      rf_keyboard_state = RF_KEYBOARD_IDLE;
      rf_keyboard_hide_after_commit = 0;
    }
#endif
    software_keyboard_close();
    return (jvalue){0};
  }
  if (!strcmp(name, "UI_ProcessEvents") || !strcmp(name, "ProcessEvents"))
    return (jvalue){.z = process_events(argv[0].l)};
  if (!strcmp(name, "getClassLoader"))
    return (jvalue){.l = jni_find_class_c("java/lang/ClassLoader")};
  if (!strcmp(name, "loadClass")) {
    const char *class_name = jni_cstr(argv[0].l);
    return (jvalue){.l = jni_find_class_c(class_name ? class_name : "java/lang/Object")};
  }
  if (!strcmp(name, "GetActivity") || !strcmp(name, "GetAppFrameworkActivity"))
    return (jvalue){.l = jni_make_activity()};
  if (!strcmp(name, "isBluetoothA2dpOn")) return (jvalue){.z = 0};
  if (!strcmp(name, "getApplicationContext") || !strcmp(name, "getAssets") ||
      !strcmp(name, "getResources") || !strcmp(name, "getSystemService") ||
      !strcmp(name, "instance"))
    return (jvalue){.l = jni_make_object()};

  static const char *seen[128];
  static int seen_count;
  for (int i = 0; i < seen_count; i++) if (seen[i] == name) return typed_default(sig);
  if (seen_count < 128) seen[seen_count++] = name;
  (void)0;
  return typed_default(sig);
}
