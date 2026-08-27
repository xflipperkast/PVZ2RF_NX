/* libc_shim.c -- bionic-compatible libc wrappers for the 2.1.131 libs
 *
 * libGame.so and libc++_shared.so are linked against bionic. Where the
 * bionic and newlib ABIs differ (struct layouts, flag values, missing
 * functions) we provide converting wrappers here; everything that matches
 * is passed straight through from imports.c.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <dirent.h>
#include <malloc.h>
#include <wchar.h>
#include <wctype.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <zlib.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "libc_shim.h"
#include "obb.h"
#include "pvz2.h"
#include "imports.h"

extern void watchdog_set_suspended(int suspended);

// Redirect the engine's root-relative data files (it opens absolute paths like
// "/fusion.registry", "/highscores.lua") into the game directory so saves live
// with the game instead of cluttering the SD-card root. Defined below, next to
// the asset base it uses. Real pseudo-paths (/proc, /dev, /sys) are left alone.
static const char *remap_data_path(const char *path, char *buf, size_t bufsz);
static int path_would_crash_newlib(const char *path);
static void ensure_write_parent_dirs(const char *path);
/* ---------------------------------------------------------------------------
 * newlib file-table lock
 *
 * devkitPro's newlib is NOT safe against concurrent open/close from multiple
 * threads: _open_r/_close_r dispatch through devoptab_list[dev] and the fd
 * table without holding a lock, so two engine worker threads opening assets at
 * the same time can observe devoptab_list[dev] == NULL and fault dereferencing
 * ->open_r (+0x10) / ->stat_r (+0x40) / ->write_r (+0x20). That is exactly the
 * Data Abort (Fault Address 0x0, offset 0x10/0x20/0x40) this port kept hitting
 * during nativeLoad, and it became reliably reproducible once the condvar fix
 * let the worker threads actually run in parallel.
 *
 * Serialising the fd-table-mutating entry points (open/close family) removes the
 * race. Reads/writes on an already-open FILE are left unlocked -- newlib does
 * lock those per-stream, and locking them here would serialise all asset I/O.
 * Recursive so a shim that calls another shim can't self-deadlock.
 * ------------------------------------------------------------------------- */
static RMutex g_file_lock;

/* Startup resource I/O probe + read buffering.
 *
 * Hardware scope timings show the two remaining large startup blocks are both
 * resource-table work: ResourceManager::Init and LoadNetworkTables.  Keep file
 * semantics stock, but give read-only RTON/package streams a larger stdio
 * buffer and account the actual read/seek time so the next hardware run tells
 * us whether the bottleneck is SD I/O or CPU deserialization.
 *
 * The fd map is deliberately tiny and lock-free on the hot read path.  Entries
 * are created only while the startup profiler is active; counters use atomics
 * because PVZ2 may read resources from worker threads as well as the main
 * thread. */
#define STARTUP_IO_MAX_FD 256
#define STARTUP_IO_MAX_FILES 96
#define STARTUP_IO_PATH_LEN 128
#define STARTUP_IO_BUFFER_SIZE (256u * 1024u)

typedef struct {
  char path[STARTUP_IO_PATH_LEN];
  unsigned buffered;
  unsigned fopen_count;
  unsigned fread_calls;
  unsigned read_calls;
  unsigned seek_calls;
  unsigned long long fread_bytes;
  unsigned long long read_bytes;
  u64 fread_ticks;
  u64 read_ticks;
  u64 seek_ticks;
} StartupIoFile;

#if PVZ2_ENABLE_STARTUP_PROFILER
static StartupIoFile g_startup_io_files[STARTUP_IO_MAX_FILES];
static unsigned g_startup_io_file_count;
/* 0 = untracked; otherwise file-index + 1. */
static unsigned short g_startup_io_fd_map[STARTUP_IO_MAX_FD];
static unsigned g_startup_io_buffered_streams;

static int startup_io_path_is_resource(const char *path) {
  if (!path || !pvz2_startup_profile_active()) return 0;
  const char *ext = strrchr(path, '.');
  if (ext && (!strcasecmp(ext, ".rton") || !strcasecmp(ext, ".rsb") ||
              !strcasecmp(ext, ".rsg") || !strcasecmp(ext, ".pak") ||
              !strcasecmp(ext, ".json")))
    return 1;
  return strstr(path, "/Packages/") || strstr(path, "/packages/") ||
         strstr(path, "/" PVZ2_CDN_NAME "/");
}
#endif

static int startup_io_path_should_buffer(const char *path) {
  if (!path) return 0;
  const char *ext = strrchr(path, '.');
  if (ext && (!strcasecmp(ext, ".rton") || !strcasecmp(ext, ".rsb") ||
              !strcasecmp(ext, ".rsg") || !strcasecmp(ext, ".pak") ||
              !strcasecmp(ext, ".json")))
    return 1;
  return strstr(path, "/Packages/") || strstr(path, "/packages/");
}

#if PVZ2_ENABLE_STARTUP_PROFILER
static unsigned startup_io_get_or_add_file(const char *path, int buffered) {
  unsigned result = STARTUP_IO_MAX_FILES;
  rmutexLock(&g_file_lock);
  for (unsigned i = 0; i < g_startup_io_file_count; ++i) {
    if (!strncmp(g_startup_io_files[i].path, path,
                 sizeof(g_startup_io_files[i].path))) {
      result = i;
      break;
    }
  }
  if (result == STARTUP_IO_MAX_FILES &&
      g_startup_io_file_count < STARTUP_IO_MAX_FILES) {
    result = g_startup_io_file_count++;
    snprintf(g_startup_io_files[result].path,
             sizeof(g_startup_io_files[result].path), "%s", path);
  }
  if (result < STARTUP_IO_MAX_FILES) {
    g_startup_io_files[result].fopen_count++;
    if (buffered) g_startup_io_files[result].buffered = 1;
  }
  rmutexUnlock(&g_file_lock);
  return result;
}
#endif

static void startup_io_register_fd(int fd, const char *path, int buffered) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (fd < 0 || fd >= STARTUP_IO_MAX_FD ||
      !startup_io_path_is_resource(path))
    return;
  const unsigned index = startup_io_get_or_add_file(path, buffered);
  if (index < STARTUP_IO_MAX_FILES)
    __atomic_store_n(&g_startup_io_fd_map[fd], (unsigned short)(index + 1),
                     __ATOMIC_RELEASE);
#else
  (void)fd; (void)path; (void)buffered;
#endif
}

static StartupIoFile *startup_io_file_for_fd(int fd) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (fd < 0 || fd >= STARTUP_IO_MAX_FD || !pvz2_startup_profile_active())
    return NULL;
  const unsigned short encoded =
      __atomic_load_n(&g_startup_io_fd_map[fd], __ATOMIC_ACQUIRE);
  if (!encoded || encoded > STARTUP_IO_MAX_FILES) return NULL;
  return &g_startup_io_files[encoded - 1];
#else
  (void)fd;
  return NULL;
#endif
}

static void startup_io_unregister_fd(int fd) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (fd < 0 || fd >= STARTUP_IO_MAX_FD) return;
  const unsigned short encoded =
      __atomic_exchange_n(&g_startup_io_fd_map[fd], 0, __ATOMIC_ACQ_REL);
  if (!encoded || encoded > STARTUP_IO_MAX_FILES) return;
  StartupIoFile *entry = &g_startup_io_files[encoded - 1];
  const u64 ticks = __atomic_load_n(&entry->fread_ticks, __ATOMIC_RELAXED) +
                    __atomic_load_n(&entry->read_ticks, __ATOMIC_RELAXED) +
                    __atomic_load_n(&entry->seek_ticks, __ATOMIC_RELAXED);
  const u64 hz = armGetSystemTickFreq();
  const unsigned long long ms = hz ? (unsigned long long)(ticks * 1000ULL / hz) : 0;
  const unsigned fread_calls = __atomic_load_n(&entry->fread_calls, __ATOMIC_RELAXED);
  const unsigned read_calls = __atomic_load_n(&entry->read_calls, __ATOMIC_RELAXED);
  const unsigned seek_calls = __atomic_load_n(&entry->seek_calls, __ATOMIC_RELAXED);
  if (pvz2_startup_profile_active() &&
      (ms >= 10 || fread_calls + read_calls + seek_calls >= 64)) {
    const char *base = strrchr(entry->path, '/');
    base = base ? base + 1 : entry->path;
    debugPrintf("STARTUPPROF +%llums RESOURCE-IO file=%s buffered=%u fread=%u/%llubytes read=%u/%llubytes seek=%u io_ms=%llums\n",
                pvz2_startup_profile_elapsed_ms(), base, entry->buffered,
                fread_calls,
                __atomic_load_n(&entry->fread_bytes, __ATOMIC_RELAXED),
                read_calls,
                __atomic_load_n(&entry->read_bytes, __ATOMIC_RELAXED),
                seek_calls, ms);
  }
#else
  (void)fd;
#endif
}

static inline void file_lock_acquire(void) {
#if PVZ2_ENABLE_STARTUP_PROFILER
  const int profile = pvz2_startup_profile_active();
  const u64 begin = profile ? armGetSystemTick() : 0;
#endif
  rmutexLock(&g_file_lock);
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (profile) {
    const u64 ticks = armGetSystemTick() - begin;
    const u64 hz = armGetSystemTickFreq();
    const unsigned long long ms = hz ? (unsigned long long)((ticks * 1000ULL) / hz) : 0;
    if (ms >= 25)
      debugPrintf("STARTUPPROF +%llums FILE-LOCK-WAIT duration=%llums\n",
                  pvz2_startup_profile_elapsed_ms(), ms);
  }
#endif
}

#define FILE_LOCK()   file_lock_acquire()
#define FILE_UNLOCK() rmutexUnlock(&g_file_lock)

#if PVZ2_REFLOURISHED
/* RF v18: the Reflourished startup loader opens the real files under
 * No_Backup/CDN.1.4.2 through Resources_GetAssetFileInfo and then parses them
 * via raw POSIX read/lseek/mmap.  Several of those parsers issue very small
 * reads/seeks.  Going through newlib/fsdev for every operation made the same
 * 3.5 MiB of bootstrap RTONs take seconds on surface creation, and they are
 * opened again after main.tar activates.
 *
 * Keep the exact file bytes and POSIX-style seek position, but serve eligible
 * read-only versioned-CDN RTONs from a bounded RAM snapshot.  Snapshots are
 * populated with fsp-srv reads from the real SD file.  A size/mtime change or
 * any real write/rename/unlink invalidates the cached version, so downloaded
 * content is never fabricated or held stale intentionally. */
#define RF_CDN_MEMFD_BASE            0x60000000
#define RF_CDN_MEMFD_MAX_HANDLES     64
#define RF_CDN_MEMFD_MAX_ENTRIES     32
#define RF_CDN_MEMFD_PATH_LEN        384
#define RF_CDN_MEMFD_MAX_FILE        (8u * 1024u * 1024u)
#define RF_CDN_TRANSIENT_MAX_FILE    (64u * 1024u * 1024u)
#define RF_CDN_MEMFD_MAX_BYTES       (64u * 1024u * 1024u)

static const char g_rf_cdn_memfd_root[] = DATA_DIR "/No_Backup/CDN.1.4.2/";

typedef struct {
  int used;
  int valid;
  int transient;
  char path[RF_CDN_MEMFD_PATH_LEN];
  uint8_t *data;
  size_t size;
  int64_t modified;
  unsigned readers;
  u64 last_use;
} RfCdnMemEntry;

typedef struct {
  int used;
  unsigned entry;
  size_t pos;
  /* v24: tar.full is consumed as ~36k sequential 512-byte reads. Keep the
   * transient diagnostics local to this already-private fd and publish once on
   * close instead of taking timer + global atomic overhead on every RAM read. */
  unsigned long long transient_reads;
  unsigned long long transient_seeks;
} RfCdnMemHandle;

typedef struct {
  FILE *stream;
  int fd;
} RfCdnMemStream;

static RMutex g_rf_cdn_mem_lock;
static RfCdnMemEntry g_rf_cdn_mem_entries[RF_CDN_MEMFD_MAX_ENTRIES];
static RfCdnMemHandle g_rf_cdn_mem_handles[RF_CDN_MEMFD_MAX_HANDLES];
static RfCdnMemStream g_rf_cdn_mem_streams[RF_CDN_MEMFD_MAX_HANDLES];
static size_t g_rf_cdn_mem_bytes;
static unsigned long long g_rf_cdn_mem_hits;
static unsigned long long g_rf_cdn_mem_misses;
static unsigned long long g_rf_cdn_mem_read_calls;
static unsigned long long g_rf_cdn_mem_seek_calls;
static unsigned long long g_rf_cdn_buffered_commits;
static unsigned long long g_rf_cdn_buffered_commit_bytes;
/* v22: distinguish ordinary close/fflush commits from explicit durability.
 * Horizon fsFileFlush is a physical-media barrier; POSIX close/stdio fflush do
 * not imply fsync durability, so only a real fsync request gets that barrier. */
static unsigned long long g_rf_cdn_fsync_calls;
static unsigned long long g_rf_cdn_close_commits;
static unsigned long long g_rf_cdn_stdio_commits;
static unsigned long long g_rf_cdn_commit_ticks;
static unsigned long long g_rf_cdn_durable_ticks;

/* RF v19: PVZ2's native TAR/content extractor uses open/write/fsync/close, not
 * stdio, for the hot CDN payload. v18 only accelerated fopen/fwrite, so the
 * measured write counters remained zero. Keep a separate bounded virtual
 * descriptor range for real CDN RTON writes. The exact bytes are committed to
 * the real SD file through fsp-srv on fsync/close; no synthetic content is
 * returned and readers continue to validate against the real file version. */
#define RF_CDN_WRITEFD_BASE          0x61000000
#define RF_CDN_WRITEFD_MAX_HANDLES   16
#define RF_CDN_WRITEFD_MAX_FILE      (8u * 1024u * 1024u)
#define RF_CDN_TRANSIENT_WRITE_MAX_FILE (64u * 1024u * 1024u)

typedef struct {
  int used;
  int append;
  int dirty;
  int error;
  int transient;
  int physical_committed; /* explicit fsync/fallback made temp file real on SD */
  char path[RF_CDN_MEMFD_PATH_LEN];
  uint8_t *data;
  size_t size;
  size_t pos;
  size_t capacity;
} RfCdnWriteHandle;

static RfCdnWriteHandle g_rf_cdn_write_handles[RF_CDN_WRITEFD_MAX_HANDLES];
static unsigned long long g_rf_cdn_writefd_opens;
static unsigned long long g_rf_cdn_writefd_writes;
static unsigned long long g_rf_cdn_writefd_write_bytes;
/* v23: tar.tmp and tar.full are temporary transport artifacts. Android treats
 * them as unlinkable temporary files; keeping their exact bytes in RAM avoids
 * a write/read round trip of the ~17 MiB expanded TAR without changing any
 * final RTON bytes. */
static unsigned long long g_rf_tar_tmp_bytes;
static unsigned long long g_rf_tar_tmp_direct_ticks;
static unsigned long long g_rf_tar_tmp_mem_sources;
static unsigned long long g_rf_tar_tmp_fsp_sources;
static unsigned long long g_rf_tar_full_bytes;
static unsigned long long g_rf_tar_full_publishes;
static unsigned long long g_rf_tar_transient_reads;
static unsigned long long g_rf_tar_transient_seeks;



static int rf_cdn_mem_path_key(const char *path, char *out, size_t out_size) {
  if (!path || !out || !out_size) return 0;
  const size_t root_len = sizeof(g_rf_cdn_memfd_root) - 1;
  if (strncmp(path, g_rf_cdn_memfd_root, root_len) != 0) return 0;
  const char *rel = path + root_len;
  while (*rel == '/') ++rel; /* RF sometimes emits CDN.1.4.2//file.rton. */
  if (!*rel || strchr(rel, '/')) return 0;
  const char *ext = strrchr(rel, '.');
  if (!ext || strcasecmp(ext, ".rton")) return 0;
  const int n = snprintf(out, out_size, "%s%s", g_rf_cdn_memfd_root, rel);
  return n > 0 && (size_t)n < out_size;
}

static int rf_cdn_transient_path_key(const char *path, char *out, size_t out_size) {
  if (!path || !out || !out_size) return 0;
  const size_t root_len = sizeof(g_rf_cdn_memfd_root) - 1;
  if (strncmp(path, g_rf_cdn_memfd_root, root_len) != 0) return 0;
  const char *rel = path + root_len;
  while (*rel == '/') ++rel;
  if (!*rel || strchr(rel, '/') || strstr(rel, "..")) return 0;
  if (strcmp(rel, "tar.tmp") && strcmp(rel, "tar.full") &&
      strncmp(rel, "tar.full.pvz2.", sizeof("tar.full.pvz2.") - 1))
    return 0;
  const int n = snprintf(out, out_size, "%s%s", g_rf_cdn_memfd_root, rel);
  return n > 0 && (size_t)n < out_size;
}

static int rf_cdn_is_tar_tmp_path(const char *path) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (!rf_cdn_transient_path_key(path, key, sizeof(key))) return 0;
  const char *name = strrchr(key, '/');
  return name && !strcmp(name + 1, "tar.tmp");
}

static int rf_cdn_is_tar_full_path(const char *path) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (!rf_cdn_transient_path_key(path, key, sizeof(key))) return 0;
  const char *name = strrchr(key, '/');
  return name && (!strcmp(name + 1, "tar.full") ||
                  !strncmp(name + 1, "tar.full.pvz2.", sizeof("tar.full.pvz2.") - 1));
}

static int rf_cdn_memfd_index(int fd) {
  const int index = fd - RF_CDN_MEMFD_BASE;
  return index >= 0 && index < RF_CDN_MEMFD_MAX_HANDLES ? index : -1;
}

static int rf_cdn_real_metadata(const char *path, size_t *size_out, int64_t *mtime_out);
static uint8_t *rf_cdn_read_real_file(const char *path, size_t expected);
static int rf_cdn_cache_invalidate_path(const char *path);
static int rf_cdn_cache_publish_transient_take(const char *path, uint8_t *data, size_t size);
static int rf_cdn_cache_publish_committed_take(const char *path, uint8_t *data, size_t size);

static int rf_cdn_writefd_index(int fd) {
  const int index = fd - RF_CDN_WRITEFD_BASE;
  return index >= 0 && index < RF_CDN_WRITEFD_MAX_HANDLES ? index : -1;
}

static int rf_cdn_writefd_reserve(RfCdnWriteHandle *h, size_t need) {
  const size_t limit = h && h->transient ? RF_CDN_TRANSIENT_WRITE_MAX_FILE : RF_CDN_WRITEFD_MAX_FILE;
  if (!h || need > limit) return 0;
  if (need <= h->capacity) return 1;
  size_t cap = h->capacity ? h->capacity : 4096u;
  while (cap < need) {
    /* v23 transient TARs are multi-megabyte sequential streams. Grow those
     * geometrically so a ~17 MiB tar.full does not realloc/copy at every
     * additional MiB. Final CDN RTON descriptors keep the older bounded
     * growth policy because individual files are much smaller. */
    size_t next = h->transient ? cap * 2u :
        (cap < (1024u * 1024u) ? cap * 2u : cap + 1024u * 1024u);
    if (next <= cap || next > limit) {
      cap = limit;
      break;
    }
    cap = next;
  }
  if (cap < need) return 0;
  uint8_t *grown = realloc(h->data, cap);
  if (!grown) return 0;
  h->data = grown;
  h->capacity = cap;
  return 1;
}

static int rf_cdn_writefd_commit(RfCdnWriteHandle *h, int durable) {
  if (!h || !h->used || h->error) { errno = EBADF; return -1; }
  if (!h->dirty) return 0;
  const u64 begin = armGetSystemTick();
  ensure_write_parent_dirs(h->path);
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs || strncmp(h->path, "sdmc:", 5)) { h->error = 1; errno = EIO; return -1; }
  const char *fsp = h->path + 5;
  (void)fsFsCreateFile(fs, fsp, 0, 0);
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, fsp, FsOpenMode_Write | FsOpenMode_Append, &file))) {
    h->error = 1; errno = EIO; return -1;
  }
  int ok = R_SUCCEEDED(fsFileSetSize(&file, (s64)h->size));
  if (ok && h->size)
    ok = R_SUCCEEDED(fsFileWrite(&file, 0, h->data, (u64)h->size,
                                 durable ? FsWriteOption_Flush : FsWriteOption_None));
  if (ok && durable && !h->size) ok = R_SUCCEEDED(fsFileFlush(&file));
  fsFileClose(&file);
  const u64 elapsed = armGetSystemTick() - begin;
  __atomic_fetch_add(&g_rf_cdn_commit_ticks, elapsed, __ATOMIC_RELAXED);
  if (durable) __atomic_fetch_add(&g_rf_cdn_durable_ticks, elapsed, __ATOMIC_RELAXED);
  if (!ok) { h->error = 1; errno = EIO; return -1; }
  if (h->transient) {
    /* A real fsync on tar.tmp is authoritative: from this point preserve the
     * physical file path and let the later unlink remove it normally. This is
     * a correctness fallback; the normal non-fsync startup path stays RAM-only. */
    h->physical_committed = 1;
  } else {
    __atomic_fetch_add(&g_rf_cdn_buffered_commits, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_rf_cdn_buffered_commit_bytes, (unsigned long long)h->size, __ATOMIC_RELAXED);
  }
  h->dirty = 0;
  rf_cdn_cache_invalidate_path(h->path);
  return 0;
}

static int rf_cdn_writefd_open(const char *path, int host_flags) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  int transient = 0;
  if (!rf_cdn_mem_path_key(path, key, sizeof(key))) {
    if (!rf_cdn_transient_path_key(path, key, sizeof(key)) || !rf_cdn_is_tar_tmp_path(key))
      return -1;
    transient = 1;
  }
  if ((host_flags & 3) != O_WRONLY) return -1;

  size_t existing_size = 0;
  int64_t modified = 0;
  const int exists = transient ? 0 : rf_cdn_real_metadata(key, &existing_size, &modified);
  (void)modified;
  if ((host_flags & O_CREAT) && (host_flags & O_EXCL) && exists) { errno = EEXIST; return -2; }
  if (!transient && !exists && !(host_flags & O_CREAT)) { errno = ENOENT; return -2; }

  RfCdnWriteHandle prepared;
  memset(&prepared, 0, sizeof(prepared));
  prepared.used = 1;
  prepared.append = !!(host_flags & O_APPEND);
  prepared.transient = transient;
  snprintf(prepared.path, sizeof(prepared.path), "%s", key);

  if (transient) {
    if (!(host_flags & O_CREAT) && !(host_flags & O_TRUNC)) {
      errno = ENOENT;
      return -2;
    }
    if (host_flags & O_APPEND) return -1; /* temp TAR writer uses truncating wb/open */
    prepared.dirty = 1;
  } else if (exists && !(host_flags & O_TRUNC)) {
    if (existing_size > RF_CDN_WRITEFD_MAX_FILE || !rf_cdn_writefd_reserve(&prepared, existing_size)) {
      free(prepared.data); errno = ENOMEM; return -2;
    }
    uint8_t *old = rf_cdn_read_real_file(key, existing_size);
    if (!old) { free(prepared.data); return -2; }
    memcpy(prepared.data, old, existing_size);
    free(old);
    prepared.size = existing_size;
    prepared.pos = prepared.append ? existing_size : 0;
  } else if ((host_flags & O_TRUNC) || (!exists && (host_flags & O_CREAT))) {
    /* Match open(O_TRUNC/O_CREAT): the real file exists and is empty immediately. */
    ensure_write_parent_dirs(key);
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (!fs) return -2;
    const char *fsp = key + 5;
    (void)fsFsCreateFile(fs, fsp, 0, 0);
    FsFile file;
    if (R_FAILED(fsFsOpenFile(fs, fsp, FsOpenMode_Write | FsOpenMode_Append, &file))) return -2;
    const int ok = R_SUCCEEDED(fsFileSetSize(&file, 0));
    fsFileClose(&file);
    if (!ok) { errno = EIO; return -2; }
    /* O_TRUNC/O_CREAT changed real file metadata even before payload bytes.
     * Keep the virtual descriptor dirty so a subsequent explicit fsync() can
     * issue the required durability barrier for an empty file too. */
    prepared.dirty = 1;
  }

  rf_cdn_cache_invalidate_path(key);
  rmutexLock(&g_rf_cdn_mem_lock);
  int slot = -1;
  for (unsigned i = 0; i < RF_CDN_WRITEFD_MAX_HANDLES; ++i) {
    if (!g_rf_cdn_write_handles[i].used) { slot = (int)i; break; }
  }
  if (slot >= 0) {
    g_rf_cdn_write_handles[slot] = prepared;
    ++g_rf_cdn_writefd_opens;
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  if (slot < 0) { free(prepared.data); errno = EMFILE; return -2; }
  return RF_CDN_WRITEFD_BASE + slot;
}

static ssize_t rf_cdn_writefd_write(int fd, const void *buf, size_t count, int *handled) {
  *handled = 0;
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return -1;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return -1;
  *handled = 1;
  if (!buf && count) { errno = EFAULT; return -1; }
  if (h->error) { errno = EIO; return -1; }
  if (h->append) h->pos = h->size;
  const size_t limit = h->transient ? RF_CDN_TRANSIENT_WRITE_MAX_FILE : RF_CDN_WRITEFD_MAX_FILE;
  if (h->pos > limit || count > limit - h->pos ||
      !rf_cdn_writefd_reserve(h, h->pos + count)) {
    h->error = 1; errno = ENOSPC; return -1;
  }
  if (h->pos > h->size) memset(h->data + h->size, 0, h->pos - h->size);
  if (count) memcpy(h->data + h->pos, buf, count);
  h->pos += count;
  if (h->pos > h->size) h->size = h->pos;
  h->dirty = 1;
  if (h->transient) {
    __atomic_fetch_add(&g_rf_tar_tmp_bytes, (unsigned long long)count, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&g_rf_cdn_writefd_writes, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_rf_cdn_writefd_write_bytes, (unsigned long long)count, __ATOMIC_RELAXED);
  }
  return (ssize_t)count;
}

static off_t rf_cdn_writefd_seek(int fd, off_t offset, int whence, int *handled) {
  *handled = 0;
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return (off_t)-1;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return (off_t)-1;
  *handled = 1;
  int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)h->pos :
                 whence == SEEK_END ? (int64_t)h->size : INT64_MIN;
  if (base == INT64_MIN) { errno = EINVAL; return (off_t)-1; }
  const int64_t next = base + (int64_t)offset;
  const size_t limit = h->transient ? RF_CDN_TRANSIENT_WRITE_MAX_FILE : RF_CDN_WRITEFD_MAX_FILE;
  if (next < 0 || (uint64_t)next > limit) { errno = EINVAL; return (off_t)-1; }
  h->pos = (size_t)next;
  return (off_t)next;
}

static int rf_cdn_writefd_size(int fd, size_t *size_out) {
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return 0;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return 0;
  if (size_out) *size_out = h->size;
  return 1;
}

static int rf_cdn_writefd_truncate(int fd, off_t length, int *handled) {
  *handled = 0;
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return -1;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return -1;
  *handled = 1;
  const size_t limit = h->transient ? RF_CDN_TRANSIENT_WRITE_MAX_FILE : RF_CDN_WRITEFD_MAX_FILE;
  if (length < 0 || (uint64_t)length > limit) { errno = EINVAL; return -1; }
  const size_t new_size = (size_t)length;
  if (new_size > h->size) {
    if (!rf_cdn_writefd_reserve(h, new_size)) { h->error = 1; errno = ENOSPC; return -1; }
    memset(h->data + h->size, 0, new_size - h->size);
  }
  h->size = new_size;
  if (h->pos > new_size) h->pos = new_size;
  h->dirty = 1;
  return 0;
}

static int rf_cdn_writefd_fsync(int fd, int *handled) {
  *handled = 0;
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return -1;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return -1;
  *handled = 1;
  __atomic_fetch_add(&g_rf_cdn_fsync_calls, 1ULL, __ATOMIC_RELAXED);
  return rf_cdn_writefd_commit(h, 1);
}

static int rf_cdn_writefd_close(int fd, int *handled) {
  *handled = 0;
  const int i = rf_cdn_writefd_index(fd);
  if (i < 0) return -1;
  RfCdnWriteHandle *h = &g_rf_cdn_write_handles[i];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) return -1;
  *handled = 1;
  const int was_dirty = h->dirty;
  uint8_t *data = h->data;
  const size_t size = h->size;
  int published = 0;
  int rc = 0;
  if (h->transient && !h->error && data && !h->physical_committed) {
    published = rf_cdn_cache_publish_transient_take(h->path, data, size);
    if (!published) rc = rf_cdn_writefd_commit(h, 0); /* memory pressure fallback */
  } else if (h->transient) {
    /* If an explicit fsync already materialized tar.tmp, do not mask the real
     * file with a transient cache entry. Commit any later dirty bytes and let
     * the native unlink path remove the physical temporary normally. */
    rc = rf_cdn_writefd_commit(h, 0);
  } else {
    rc = rf_cdn_writefd_commit(h, 0);
    if (was_dirty && rc == 0)
      __atomic_fetch_add(&g_rf_cdn_close_commits, 1ULL, __ATOMIC_RELAXED);
    if (rc == 0 && data)
      published = rf_cdn_cache_publish_committed_take(h->path, data, size);
  }
  __atomic_store_n(&h->used, 0, __ATOMIC_RELEASE);
  h->data = NULL; h->size = h->pos = h->capacity = 0;
  if (!published) free(data);
  return rc;
}

int pvz2_rf_memfd_is_virtual(int fd) {
  const int i = rf_cdn_memfd_index(fd);
  if (i < 0) return 0;
  rmutexLock(&g_rf_cdn_mem_lock);
  const int used = g_rf_cdn_mem_handles[i].used;
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return used;
}

static int rf_cdn_real_metadata(const char *path, size_t *size_out,
                                int64_t *mtime_out) {
  if (size_out) *size_out = 0;
  if (mtime_out) *mtime_out = 0;
  if (!path || strncmp(path, "sdmc:", 5) != 0) return 0;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return 0;
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, path + 5, FsOpenMode_Read, &file))) return 0;
  s64 signed_size = 0;
  const Result size_rc = fsFileGetSize(&file, &signed_size);
  fsFileClose(&file);
  if (R_FAILED(size_rc) || signed_size < 0 ||
      (uint64_t)signed_size > RF_CDN_MEMFD_MAX_FILE)
    return 0;
  FsTimeStampRaw ts;
  memset(&ts, 0, sizeof(ts));
  int64_t modified = 0;
  if (R_SUCCEEDED(fsFsGetFileTimeStampRaw(fs, path + 5, &ts)) && ts.is_valid)
    modified = (int64_t)ts.modified;
  if (size_out) *size_out = (size_t)signed_size;
  if (mtime_out) *mtime_out = modified;
  return 1;
}

static uint8_t *rf_cdn_read_real_file(const char *path, size_t expected) {
  if (!path || strncmp(path, "sdmc:", 5) != 0) return NULL;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return NULL;
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, path + 5, FsOpenMode_Read, &file))) return NULL;
  uint8_t *data = malloc(expected ? expected : 1);
  if (!data) {
    fsFileClose(&file);
    return NULL;
  }
  size_t off = 0;
  while (off < expected) {
    const size_t chunk = expected - off > 8u * 1024u * 1024u
        ? 8u * 1024u * 1024u : expected - off;
    u64 got = 0;
    const Result rc = fsFileRead(&file, (s64)off, data + off, (u64)chunk,
                                 FsReadOption_None, &got);
    if (R_FAILED(rc) || got != (u64)chunk) {
      fsFileClose(&file);
      free(data);
      return NULL;
    }
    off += chunk;
  }
  fsFileClose(&file);
  return data;
}

static void rf_cdn_cache_free_entry_locked(unsigned i) {
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
  if (!e->used || e->readers) return;
  if (e->data) free(e->data);
  if (g_rf_cdn_mem_bytes >= e->size) g_rf_cdn_mem_bytes -= e->size;
  else g_rf_cdn_mem_bytes = 0;
  memset(e, 0, sizeof(*e));
}

static void rf_cdn_cache_trim_locked(size_t need) {
  while (g_rf_cdn_mem_bytes + need > RF_CDN_MEMFD_MAX_BYTES) {
    int victim = -1;
    u64 oldest = UINT64_MAX;
    for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
      RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
      const u64 last_use = __atomic_load_n(&e->last_use, __ATOMIC_RELAXED);
      if (e->used && e->readers == 0 && !(e->transient && e->valid) && last_use <= oldest) {
        victim = (int)i;
        oldest = last_use;
      }
    }
    if (victim < 0) break;
    rf_cdn_cache_free_entry_locked((unsigned)victim);
  }
}

static int rf_cdn_cache_invalidate_path(const char *path) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  int transient_key = 0;
  if (!rf_cdn_mem_path_key(path, key, sizeof(key))) {
    if (!rf_cdn_transient_path_key(path, key, sizeof(key))) return 0;
    transient_key = 1;
  }
  int removed_transient = 0;
  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (!e->used || strcmp(e->path, key)) continue;
    if (transient_key && e->transient) removed_transient = 1;
    e->valid = 0;
    if (!e->readers) rf_cdn_cache_free_entry_locked(i);
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return removed_transient;
}

/* v23: publish exact temporary transport bytes without touching SD. tar.tmp
 * and tar.full are created only to feed the next stage of the same CDN install
 * and are removed immediately afterward. Keeping them in this descriptor cache
 * is equivalent to Android's temporary file semantics, while avoiding the
 * write/read SD round trip. */
static int rf_cdn_cache_publish_transient_take(const char *path, uint8_t *data,
                                               size_t size) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (!data || !rf_cdn_transient_path_key(path, key, sizeof(key)) ||
      size > RF_CDN_TRANSIENT_MAX_FILE)
    return 0;
  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (!e->used || strcmp(e->path, key)) continue;
    e->valid = 0;
    if (!e->readers) rf_cdn_cache_free_entry_locked(i);
  }
  rf_cdn_cache_trim_locked(size);
  int slot = -1;
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    if (!g_rf_cdn_mem_entries[i].used) { slot = (int)i; break; }
  }
  if (slot < 0 || g_rf_cdn_mem_bytes + size > RF_CDN_MEMFD_MAX_BYTES) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    return 0;
  }
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[slot];
  memset(e, 0, sizeof(*e));
  e->used = 1;
  e->valid = 1;
  e->transient = 1;
  snprintf(e->path, sizeof(e->path), "%s", key);
  e->data = data;
  e->size = size;
  e->last_use = armGetSystemTick();
  g_rf_cdn_mem_bytes += size;
  if (rf_cdn_is_tar_full_path(key)) {
    __atomic_fetch_add(&g_rf_tar_full_publishes, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rf_tar_full_bytes, (unsigned long long)size, __ATOMIC_RELAXED);
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return 1;
}

/* v21: once the low-level TAR extractor has committed an exact RTON image to
 * the real file, keep that already-produced byte buffer as the next read-cache
 * version instead of freeing it and immediately reading the same file back from
 * SD.  The real size/mtime are queried after commit, so the normal memfd open
 * validation remains tied to the actual filesystem version.  Ownership of
 * `data` transfers only on success. */
static int rf_cdn_cache_publish_committed_take(const char *path, uint8_t *data,
                                               size_t size) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (!data || !rf_cdn_mem_path_key(path, key, sizeof(key)) ||
      size > RF_CDN_MEMFD_MAX_FILE)
    return 0;
  size_t real_size = 0;
  int64_t modified = 0;
  if (!rf_cdn_real_metadata(key, &real_size, &modified) || real_size != size)
    return 0;

  rmutexLock(&g_rf_cdn_mem_lock);
  /* Invalidate the prior version. A pinned reader may finish using it while
   * this new exact version occupies a separate slot. */
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (!e->used || strcmp(e->path, key)) continue;
    e->valid = 0;
    if (!e->readers) rf_cdn_cache_free_entry_locked(i);
  }

  rf_cdn_cache_trim_locked(size);
  int slot = -1;
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    if (!g_rf_cdn_mem_entries[i].used) { slot = (int)i; break; }
  }
  if (slot < 0) {
    u64 oldest = UINT64_MAX;
    for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
      RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
      const u64 last_use = __atomic_load_n(&e->last_use, __ATOMIC_RELAXED);
      if (e->readers == 0 && last_use <= oldest) {
        slot = (int)i;
        oldest = last_use;
      }
    }
    if (slot >= 0) rf_cdn_cache_free_entry_locked((unsigned)slot);
  }
  if (slot < 0 || g_rf_cdn_mem_bytes + size > RF_CDN_MEMFD_MAX_BYTES) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    return 0;
  }

  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[slot];
  memset(e, 0, sizeof(*e));
  e->used = 1;
  e->valid = 1;
  snprintf(e->path, sizeof(e->path), "%s", key);
  e->data = data;
  e->size = size;
  e->modified = modified;
  e->last_use = armGetSystemTick();
  g_rf_cdn_mem_bytes += size;
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return 1;
}

static int rf_cdn_memfd_alloc_handle_locked(unsigned entry) {
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_HANDLES; ++i) {
    if (g_rf_cdn_mem_handles[i].used) continue;
    g_rf_cdn_mem_handles[i].used = 1;
    g_rf_cdn_mem_handles[i].entry = entry;
    g_rf_cdn_mem_handles[i].pos = 0;
    g_rf_cdn_mem_handles[i].transient_reads = 0;
    g_rf_cdn_mem_handles[i].transient_seeks = 0;
    ++g_rf_cdn_mem_entries[entry].readers;
    g_rf_cdn_mem_entries[entry].last_use = armGetSystemTick();
    return RF_CDN_MEMFD_BASE + (int)i;
  }
  return -1;
}

static int rf_cdn_memfd_open(const char *path) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (rf_cdn_transient_path_key(path, key, sizeof(key))) {
    rmutexLock(&g_rf_cdn_mem_lock);
    for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
      RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
      if (e->used && e->valid && e->transient && !strcmp(e->path, key)) {
        const int fd = rf_cdn_memfd_alloc_handle_locked(i);
        if (fd >= 0) ++g_rf_cdn_mem_hits;
        rmutexUnlock(&g_rf_cdn_mem_lock);
        return fd;
      }
    }
    rmutexUnlock(&g_rf_cdn_mem_lock);
    return -1;
  }
  if (!rf_cdn_mem_path_key(path, key, sizeof(key))) return -1;
  size_t size = 0;
  int64_t modified = 0;
  if (!rf_cdn_real_metadata(key, &size, &modified)) return -1;

  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (e->used && e->valid && e->size == size && e->modified == modified &&
        !strcmp(e->path, key)) {
      const int fd = rf_cdn_memfd_alloc_handle_locked(i);
      if (fd >= 0) ++g_rf_cdn_mem_hits;
      rmutexUnlock(&g_rf_cdn_mem_lock);
      return fd;
    }
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);

  const u64 begin = armGetSystemTick();
  uint8_t *fresh = rf_cdn_read_real_file(key, size);
  if (!fresh) return -1;

  rmutexLock(&g_rf_cdn_mem_lock);
  /* Another thread may have populated the exact version while we read it. */
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (e->used && e->valid && e->size == size && e->modified == modified &&
        !strcmp(e->path, key)) {
      free(fresh);
      const int fd = rf_cdn_memfd_alloc_handle_locked(i);
      if (fd >= 0) ++g_rf_cdn_mem_hits;
      rmutexUnlock(&g_rf_cdn_mem_lock);
      return fd;
    }
  }

  rf_cdn_cache_trim_locked(size);
  int slot = -1;
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    if (!g_rf_cdn_mem_entries[i].used) { slot = (int)i; break; }
  }
  if (slot < 0) {
    /* Reclaim an invalid/LRU unpinned slot even when the byte cap itself did
     * not require trimming. */
    u64 oldest = UINT64_MAX;
    for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
      RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
      const u64 last_use = __atomic_load_n(&e->last_use, __ATOMIC_RELAXED);
      if (e->readers == 0 && last_use <= oldest) {
        slot = (int)i;
        oldest = last_use;
      }
    }
    if (slot >= 0) rf_cdn_cache_free_entry_locked((unsigned)slot);
  }
  if (slot < 0 || g_rf_cdn_mem_bytes + size > RF_CDN_MEMFD_MAX_BYTES) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    free(fresh);
    return -1;
  }

  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[slot];
  memset(e, 0, sizeof(*e));
  e->used = 1;
  e->valid = 1;
  snprintf(e->path, sizeof(e->path), "%s", key);
  e->data = fresh;
  e->size = size;
  e->modified = modified;
  e->last_use = armGetSystemTick();
  g_rf_cdn_mem_bytes += size;
  ++g_rf_cdn_mem_misses;
  const int fd = rf_cdn_memfd_alloc_handle_locked((unsigned)slot);
  rmutexUnlock(&g_rf_cdn_mem_lock);

  const u64 hz = armGetSystemTickFreq();
  const unsigned long long ms = hz ?
      (unsigned long long)((armGetSystemTick() - begin) * 1000ULL / hz) : 0;
  if (ms >= 10) {
    const char *name = strrchr(key, '/');
    debugPrintf("RF CDN memfd load file=%s bytes=%zu ms=%llu\n",
                name ? name + 1 : key, size, ms);
  }
  return fd;
}

static ssize_t rf_cdn_memfd_read(int fd, void *buf, size_t count, int *handled) {
  *handled = 0;
  const int hi = rf_cdn_memfd_index(fd);
  if (hi < 0) return -1;
  RfCdnMemHandle *h = &g_rf_cdn_mem_handles[hi];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) ||
      h->entry >= RF_CDN_MEMFD_MAX_ENTRIES)
    return -1;
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[h->entry];
  *handled = 1;
  const size_t pos = h->pos;
  if (!e->used || pos >= e->size) return 0;
  size_t n = e->size - pos;
  if (n > count) n = count;
  if (n) memcpy(buf, e->data + pos, n);
  h->pos = pos + n;
  if (e->transient) {
    ++h->transient_reads;
  } else {
    __atomic_store_n(&e->last_use, armGetSystemTick(), __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_rf_cdn_mem_read_calls, 1ULL, __ATOMIC_RELAXED);
  }
  return (ssize_t)n;
}

static off_t rf_cdn_memfd_seek(int fd, off_t offset, int whence, int *handled) {
  *handled = 0;
  const int hi = rf_cdn_memfd_index(fd);
  if (hi < 0) return (off_t)-1;
  RfCdnMemHandle *h = &g_rf_cdn_mem_handles[hi];
  if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) ||
      h->entry >= RF_CDN_MEMFD_MAX_ENTRIES)
    return (off_t)-1;
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[h->entry];
  int64_t base = 0;
  if (whence == SEEK_SET) base = 0;
  else if (whence == SEEK_CUR) base = (int64_t)h->pos;
  else if (whence == SEEK_END) base = (int64_t)e->size;
  else {
    *handled = 1;
    errno = EINVAL;
    return (off_t)-1;
  }
  const int64_t next = base + (int64_t)offset;
  *handled = 1;
  if (next < 0) {
    errno = EINVAL;
    return (off_t)-1;
  }
  h->pos = (size_t)next;
  if (e->transient) {
    ++h->transient_seeks;
  } else {
    __atomic_store_n(&e->last_use, armGetSystemTick(), __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_rf_cdn_mem_seek_calls, 1ULL, __ATOMIC_RELAXED);
  }
  return (off_t)next;
}

static int rf_cdn_memfd_close(int fd, int *handled) {
  *handled = 0;
  const int hi = rf_cdn_memfd_index(fd);
  if (hi < 0) return -1;
  rmutexLock(&g_rf_cdn_mem_lock);
  RfCdnMemHandle *h = &g_rf_cdn_mem_handles[hi];
  if (!h->used || h->entry >= RF_CDN_MEMFD_MAX_ENTRIES) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    return -1;
  }
  const unsigned entry = h->entry;
  const unsigned long long transient_reads = h->transient_reads;
  const unsigned long long transient_seeks = h->transient_seeks;
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[entry];
  if (e->transient) {
    if (transient_reads) {
      __atomic_fetch_add(&g_rf_cdn_mem_read_calls, transient_reads, __ATOMIC_RELAXED);
      __atomic_fetch_add(&g_rf_tar_transient_reads, transient_reads, __ATOMIC_RELAXED);
    }
    if (transient_seeks) {
      __atomic_fetch_add(&g_rf_cdn_mem_seek_calls, transient_seeks, __ATOMIC_RELAXED);
      __atomic_fetch_add(&g_rf_tar_transient_seeks, transient_seeks, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&e->last_use, armGetSystemTick(), __ATOMIC_RELAXED);
  }
  memset(h, 0, sizeof(*h));
  if (e->readers) --e->readers;
  if (!e->valid && !e->readers) rf_cdn_cache_free_entry_locked(entry);
  *handled = 1;
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return 0;
}

static int rf_cdn_memfd_snapshot(int fd, const uint8_t **data_out,
                                 size_t *size_out, size_t *pos_out) {
  const int hi = rf_cdn_memfd_index(fd);
  if (hi < 0) return 0;
  rmutexLock(&g_rf_cdn_mem_lock);
  RfCdnMemHandle *h = &g_rf_cdn_mem_handles[hi];
  if (!h->used || h->entry >= RF_CDN_MEMFD_MAX_ENTRIES) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    return 0;
  }
  RfCdnMemEntry *e = &g_rf_cdn_mem_entries[h->entry];
  if (data_out) *data_out = e->data;
  if (size_out) *size_out = e->size;
  if (pos_out) *pos_out = h->pos;
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return 1;
}

static int rf_cdn_memstream_register(FILE *stream, int fd) {
  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_HANDLES; ++i) {
    if (!g_rf_cdn_mem_streams[i].stream) {
      g_rf_cdn_mem_streams[i].stream = stream;
      g_rf_cdn_mem_streams[i].fd = fd;
      rmutexUnlock(&g_rf_cdn_mem_lock);
      return 1;
    }
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return 0;
}

static int rf_cdn_memstream_lookup(FILE *stream, int remove) {
  int fd = -1;
  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_HANDLES; ++i) {
    if (g_rf_cdn_mem_streams[i].stream == stream) {
      fd = g_rf_cdn_mem_streams[i].fd;
      if (remove) memset(&g_rf_cdn_mem_streams[i], 0,
                         sizeof(g_rf_cdn_mem_streams[i]));
      break;
    }
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return fd;
}

static int rf_cdn_transient_stat_path(const char *path, size_t *size_out) {
  char key[RF_CDN_MEMFD_PATH_LEN];
  if (!rf_cdn_transient_path_key(path, key, sizeof(key))) return 0;
  int found = 0;
  rmutexLock(&g_rf_cdn_mem_lock);
  for (unsigned i = 0; i < RF_CDN_MEMFD_MAX_ENTRIES; ++i) {
    RfCdnMemEntry *e = &g_rf_cdn_mem_entries[i];
    if (e->used && e->valid && e->transient && !strcmp(e->path, key)) {
      if (size_out) *size_out = e->size;
      found = 1;
      break;
    }
  }
  rmutexUnlock(&g_rf_cdn_mem_lock);
  return found;
}

int dup_fake(int fd) {
  if (!pvz2_rf_memfd_is_virtual(fd)) return dup(fd);
  const int hi = rf_cdn_memfd_index(fd);
  rmutexLock(&g_rf_cdn_mem_lock);
  if (hi < 0 || !g_rf_cdn_mem_handles[hi].used) {
    rmutexUnlock(&g_rf_cdn_mem_lock);
    errno = EBADF;
    return -1;
  }
  const unsigned entry = g_rf_cdn_mem_handles[hi].entry;
  const size_t pos = g_rf_cdn_mem_handles[hi].pos;
  const int out = rf_cdn_memfd_alloc_handle_locked(entry);
  if (out >= 0) g_rf_cdn_mem_handles[rf_cdn_memfd_index(out)].pos = pos;
  rmutexUnlock(&g_rf_cdn_mem_lock);
  if (out < 0) errno = EMFILE;
  return out;
}

void pvz2_rf_memfd_stats(unsigned long long *hits,
                         unsigned long long *misses,
                         unsigned long long *reads,
                         unsigned long long *seeks,
                         size_t *bytes) {
  rmutexLock(&g_rf_cdn_mem_lock);
  if (hits) *hits = g_rf_cdn_mem_hits;
  if (misses) *misses = g_rf_cdn_mem_misses;
  if (reads) *reads = g_rf_cdn_mem_read_calls;
  if (seeks) *seeks = g_rf_cdn_mem_seek_calls;
  if (bytes) *bytes = g_rf_cdn_mem_bytes;
  rmutexUnlock(&g_rf_cdn_mem_lock);
}
void pvz2_rf_cdn_write_stats(unsigned long long *files,
                              unsigned long long *bytes) {
  if (files) *files = __atomic_load_n(&g_rf_cdn_buffered_commits, __ATOMIC_RELAXED);
  if (bytes) *bytes = __atomic_load_n(&g_rf_cdn_buffered_commit_bytes, __ATOMIC_RELAXED);
}
void pvz2_rf_cdn_commit_stats(unsigned long long *fsync_calls,
                              unsigned long long *close_commits,
                              unsigned long long *stdio_commits,
                              unsigned long long *commit_ms,
                              unsigned long long *durable_ms) {
  if (fsync_calls) *fsync_calls = __atomic_load_n(&g_rf_cdn_fsync_calls, __ATOMIC_RELAXED);
  if (close_commits) *close_commits = __atomic_load_n(&g_rf_cdn_close_commits, __ATOMIC_RELAXED);
  if (stdio_commits) *stdio_commits = __atomic_load_n(&g_rf_cdn_stdio_commits, __ATOMIC_RELAXED);
  const u64 hz = armGetSystemTickFreq();
  const unsigned long long ticks = __atomic_load_n(&g_rf_cdn_commit_ticks, __ATOMIC_RELAXED);
  const unsigned long long durable_ticks = __atomic_load_n(&g_rf_cdn_durable_ticks, __ATOMIC_RELAXED);
  if (commit_ms) *commit_ms = hz ? (ticks * 1000ULL / hz) : 0;
  if (durable_ms) *durable_ms = hz ? (durable_ticks * 1000ULL / hz) : 0;
}

void pvz2_rf_tar_stats(unsigned long long *tmp_bytes,
                       unsigned long long *tmp_fsp_ms,
                       unsigned long long *tmp_mem_sources,
                       unsigned long long *tmp_fsp_sources,
                       unsigned long long *full_bytes,
                       unsigned long long *full_publishes,
                       unsigned long long *reads,
                       unsigned long long *seeks) {
  const u64 hz = armGetSystemTickFreq();
  const unsigned long long ticks = __atomic_load_n(&g_rf_tar_tmp_direct_ticks, __ATOMIC_RELAXED);
  if (tmp_bytes) *tmp_bytes = __atomic_load_n(&g_rf_tar_tmp_bytes, __ATOMIC_RELAXED);
  if (tmp_fsp_ms) *tmp_fsp_ms = hz ? ticks * 1000ULL / hz : 0ULL;
  if (tmp_mem_sources) *tmp_mem_sources = __atomic_load_n(&g_rf_tar_tmp_mem_sources, __ATOMIC_RELAXED);
  if (tmp_fsp_sources) *tmp_fsp_sources = __atomic_load_n(&g_rf_tar_tmp_fsp_sources, __ATOMIC_RELAXED);
  if (full_bytes) *full_bytes = __atomic_load_n(&g_rf_tar_full_bytes, __ATOMIC_RELAXED);
  if (full_publishes) *full_publishes = __atomic_load_n(&g_rf_tar_full_publishes, __ATOMIC_RELAXED);
  if (reads) *reads = __atomic_load_n(&g_rf_tar_transient_reads, __ATOMIC_RELAXED);
  if (seeks) *seeks = __atomic_load_n(&g_rf_tar_transient_seeks, __ATOMIC_RELAXED);
}
#else
int pvz2_rf_memfd_is_virtual(int fd) { (void)fd; return 0; }
int dup_fake(int fd) { return dup(fd); }
void pvz2_rf_memfd_stats(unsigned long long *h, unsigned long long *m,
                         unsigned long long *r, unsigned long long *s,
                         size_t *b) {
  if (h) *h = 0; if (m) *m = 0; if (r) *r = 0; if (s) *s = 0; if (b) *b = 0;
}
void pvz2_rf_cdn_write_stats(unsigned long long *f, unsigned long long *b) {
  if (f) *f = 0; if (b) *b = 0;
}
void pvz2_rf_cdn_commit_stats(unsigned long long *fs, unsigned long long *cl,
                              unsigned long long *st, unsigned long long *cm,
                              unsigned long long *dm) {
  if (fs) *fs = 0; if (cl) *cl = 0; if (st) *st = 0; if (cm) *cm = 0; if (dm) *dm = 0;
}
void pvz2_rf_tar_stats(unsigned long long *tb, unsigned long long *tm,
                       unsigned long long *ms, unsigned long long *fsp,
                       unsigned long long *fb, unsigned long long *fp,
                       unsigned long long *r, unsigned long long *s) {
  if (tb) *tb = 0; if (tm) *tm = 0; if (ms) *ms = 0; if (fsp) *fsp = 0;
  if (fb) *fb = 0; if (fp) *fp = 0; if (r) *r = 0; if (s) *s = 0;
}
#endif

/* Locked wrappers around the newlib entry points that resolve a path to a
 * device (FindDevice) or mutate the fd table. Serialising these removes the
 * concurrent-access corruption in newlib's device layer (devoptab_list[dev]
 * transiently NULL -> Data Abort in _open_r/_stat_r). Reads/writes on an
 * already-open FILE are deliberately NOT wrapped -- newlib locks those per
 * stream and serialising them would throttle all asset I/O. */
static inline FILE *fopen_L(const char *p, const char *m) {
  FILE_LOCK();
  FILE *f = fopen(p, m);
  FILE_UNLOCK();
  return f;
}

static inline int open_L(const char *p, int fl, int mode) {
  FILE_LOCK();
  int fd = open(p, fl, mode);
  FILE_UNLOCK();
  return fd;
}

static inline int stat_L(const char *p, struct stat *s) {
  FILE_LOCK();
  int r = stat(p, s);
  FILE_UNLOCK();
  return r;
}

static inline int mkdir_L(const char *p, mode_t m) {
  FILE_LOCK(); int r = mkdir(p, m); FILE_UNLOCK(); return r;
}

/* os_shims.c owns the Android-path mkdir wrapper. For our private SD sandbox
 * bypass newlib's shared devoptab/fd lock and create the real directory through
 * fsp-srv. This same helper is also used by fopen's parent creation during RF
 * CDN extraction. Non-sandbox paths retain the proven locked newlib fallback. */
int pvz2_mkdir_native_locked(const char *path, unsigned int mode) {
  (void)mode;
  if (path && !strncmp(path, "sdmc:", 5)) {
    const size_t data_len = sizeof(DATA_DIR) - 1;
    if (!strncmp(path, DATA_DIR, data_len) &&
        (path[data_len] == '\0' || path[data_len] == '/')) {
      FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
      if (fs) {
        FsDirEntryType type;
        const char *fs_path = path + 5;
        if (R_SUCCEEDED(fsFsGetEntryType(fs, fs_path, &type))) {
          if (type == FsDirEntryType_Dir) return 0;
          errno = EEXIST;
          return -1;
        }
        if (R_SUCCEEDED(fsFsCreateDirectory(fs, fs_path))) return 0;
        /* A worker may have created it between the probe and create. */
        if (R_SUCCEEDED(fsFsGetEntryType(fs, fs_path, &type)) &&
            type == FsDirEntryType_Dir)
          return 0;
      }
    }
  }
  return mkdir_L(path, (mode_t)mode);
}
static inline int lstat_L(const char *p, struct stat *s) {
  FILE_LOCK(); int r = lstat(p, s); FILE_UNLOCK(); return r;
}
static inline int access_L(const char *p, int m) {
  FILE_LOCK(); int r = access(p, m); FILE_UNLOCK(); return r;
}
static inline int remove_L(const char *p) {
  FILE_LOCK(); int r = remove(p); FILE_UNLOCK(); return r;
}
static inline int unlink_L(const char *p) {
  FILE_LOCK(); int r = unlink(p); FILE_UNLOCK(); return r;
}
static inline int fclose_L(FILE *f) {
  FILE_LOCK(); int r = fclose(f); FILE_UNLOCK(); return r;
}
static inline DIR *opendir_L(const char *p) {
  FILE_LOCK(); DIR *d = opendir(p); FILE_UNLOCK(); return d;
}
static inline int closedir_L(DIR *d) {
  FILE_LOCK(); int r = closedir(d); FILE_UNLOCK(); return r;
}
static inline int rmdir_L(const char *p) {
  FILE_LOCK(); int r = rmdir(p); FILE_UNLOCK(); return r;
}

#define LOCAL_PROFILES_PATH DATA_DIR "/No_Backup/local_profiles"
#define PP_DAT_PATH         DATA_DIR "/No_Backup/pp.dat"
#define LOCAL_PROFILES_LASTGOOD_PATH DATA_DIR "/No_Backup/local_profiles.lastgood"
#define LOCAL_PROFILES_LASTGOOD_TMP  DATA_DIR "/No_Backup/local_profiles.lastgood.tmp"
#define LOCAL_PROFILES_RECOVER_TMP   DATA_DIR "/No_Backup/local_profiles.recover.tmp"
#define JAVA_PROPERTIES_PATH         DATA_DIR "/No_Backup/java_properties_v1.bin"
#define PROFILE_MIGRATION_MARKER     DATA_DIR "/No_Backup/fix67_profile_migration_v1.ready"

/* Recognize the historical marker to suppress a pending rollback. Leave
 * .pre_java_store files available for manual recovery. */

static int g_local_profiles_lastgood_saved;
static int g_profile_startup_recovery_done;

static int path_is_local_profiles(const char *path) {
  return path && !strcmp(path, LOCAL_PROFILES_PATH);
}

static int path_is_profile_bundle_trigger(const char *path) {
  return path && (!strcmp(path, PP_DAT_PATH) || path_is_local_profiles(path));
}

static int path_is_java_properties(const char *path) {
  return path && (!strcmp(path, JAVA_PROPERTIES_PATH) ||
                  !strcmp(path, JAVA_PROPERTIES_PATH ".tmp"));
}


/* Android/Linux permits unlinking an open file: the directory entry vanishes
 * immediately while existing descriptors keep the old inode alive. PVZ2's
 * stock CDN TAR worker relies on exactly that behavior for tar.full: libtar
 * keeps the archive descriptor open, then the caller removes tar.full before
 * the TAR object is closed. Horizon's SD filesystem cannot unlink/truncate
 * that still-open file, so the second CDN package fails fopen("tar.full",
 * "wb") with EIO and all later packages fail behind it.
 *
 * Preserve the stock logical path while rotating the Switch backing filename
 * after every logical remove. Old generations may remain open until process
 * exit, just like an unlinked inode on Android, but are no longer reachable by
 * the logical tar.full name. This is filesystem-semantics emulation only; it
 * does not alter CDN success/accounting state. */
#define CDN_TAR_FULL_ANDROID "/No_Backup/" PVZ2_CDN_NAME "/tar.full"
static unsigned g_cdn_tar_full_generation;

static int path_is_cdn_tar_full_logical(const char *path) {
  if (!path) return 0;
  if (!strcmp(path, CDN_TAR_FULL_ANDROID)) return 1;
  return !strcmp(path, DATA_DIR CDN_TAR_FULL_ANDROID);
}

static unsigned cdn_tar_full_generation_load(void) {
  return __atomic_load_n(&g_cdn_tar_full_generation, __ATOMIC_RELAXED);
}

static unsigned cdn_tar_full_generation_advance(void) {
  return __atomic_add_fetch(&g_cdn_tar_full_generation, 1u, __ATOMIC_RELAXED);
}

/* These helpers are called while g_file_lock is held.  Use raw newlib calls so
 * the copy is one serialized file-table transaction and cannot recurse through
 * the public shims. */
static int file_nonempty_locked(const char *path, off_t *size_out) {
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
    return 0;
  if (size_out) *size_out = st.st_size;
  return 1;
}

static int copy_file_locked(const char *source, const char *destination) {
  FILE *in = fopen(source, "rb");
  if (!in) return -1;
  FILE *out = fopen(destination, "wb");
  if (!out) { fclose(in); return -1; }

  unsigned char *buffer = malloc(64 * 1024);
  int ok = buffer != NULL;
  while (ok) {
    const size_t got = fread(buffer, 1, 64 * 1024, in);
    if (got && fwrite(buffer, 1, got, out) != got) { ok = 0; break; }
    if (got < 64 * 1024) {
      if (ferror(in)) ok = 0;
      break;
    }
  }
  free(buffer);
  if (ok && fflush(out) != 0) ok = 0;
  const int out_fd = fileno(out);
  if (ok && out_fd >= 0) (void)fsync(out_fd);
  if (fclose(out) != 0) ok = 0;
  if (fclose(in) != 0) ok = 0;
  if (!ok) remove(destination);
  return ok ? 0 : -1;
}

static int replace_file_locked(const char *source_tmp, const char *destination) {
  if (rename(source_tmp, destination) == 0) return 0;
  remove(destination);
  return rename(source_tmp, destination);
}


/* Save snapshots are not restored automatically. Clear only the obsolete
 * migration marker; backup files remain available for manual recovery. */
static void clear_profile_migration_marker_locked(void) {
  if (file_nonempty_locked(PROFILE_MIGRATION_MARKER, NULL)) {
    remove(PROFILE_MIGRATION_MARKER);
  }
}

/* Preserve the profile-list file that was valid at process start.  Only the
 * first replacement per launch is copied, avoiding double I/O on the many
 * ordinary local_profiles saves performed by menus and level completion. */
static void backup_local_profiles_locked(void) {
  if (g_local_profiles_lastgood_saved) return;
  off_t size = 0;
  if (!file_nonempty_locked(LOCAL_PROFILES_PATH, &size)) return;

  remove(LOCAL_PROFILES_LASTGOOD_TMP);
  if (copy_file_locked(LOCAL_PROFILES_PATH, LOCAL_PROFILES_LASTGOOD_TMP) != 0)
    return;
  remove(LOCAL_PROFILES_LASTGOOD_PATH);
  if (rename(LOCAL_PROFILES_LASTGOOD_TMP, LOCAL_PROFILES_LASTGOOD_PATH) == 0) {
    g_local_profiles_lastgood_saved = 1;
  } else {
    remove(LOCAL_PROFILES_LASTGOOD_TMP);
  }
}

static void recover_profile_bundle_if_needed(void) {
  if (g_profile_startup_recovery_done) return;
  pvz2_java_store_ensure_loaded();
  FILE_LOCK();
  if (g_profile_startup_recovery_done) {
    FILE_UNLOCK();
    return;
  }

  clear_profile_migration_marker_locked();

  off_t backup_size = 0;
  const int primary_ok = file_nonempty_locked(LOCAL_PROFILES_PATH, NULL);
  const int backup_ok = file_nonempty_locked(LOCAL_PROFILES_LASTGOOD_PATH, &backup_size);
  if (!primary_ok && backup_ok) {
    remove(LOCAL_PROFILES_RECOVER_TMP);
    if (copy_file_locked(LOCAL_PROFILES_LASTGOOD_PATH, LOCAL_PROFILES_RECOVER_TMP) == 0 &&
        replace_file_locked(LOCAL_PROFILES_RECOVER_TMP, LOCAL_PROFILES_PATH) == 0) {
    } else {
      remove(LOCAL_PROFILES_RECOVER_TMP);
    }
  }
  g_profile_startup_recovery_done = 1;
  FILE_UNLOCK();
}

ssize_t write_fake(int fd, const void *buf, size_t count) {
#if PVZ2_REFLOURISHED
  int handled = 0;
  const ssize_t result = rf_cdn_writefd_write(fd, buf, count, &handled);
  if (handled) return result;
#endif
  return write(fd, buf, count);
}

int fsync_fake(int fd) {
#if PVZ2_REFLOURISHED
  int handled = 0;
  const int result = rf_cdn_writefd_fsync(fd, &handled);
  if (handled) return result;
#endif
  return fsync(fd);
}

int ftruncate_fake(int fd, off_t length) {
#if PVZ2_REFLOURISHED
  int handled = 0;
  const int result = rf_cdn_writefd_truncate(fd, length, &handled);
  if (handled) return result;
#endif
  return ftruncate(fd, length);
}

ssize_t read_fake(int fd, void *buf, size_t count) {
#if PVZ2_REFLOURISHED
  int rf_mem_handled = 0;
  const ssize_t rf_mem_result = rf_cdn_memfd_read(fd, buf, count, &rf_mem_handled);
  if (rf_mem_handled) return rf_mem_result;
#endif
  StartupIoFile *entry = startup_io_file_for_fd(fd);
  const u64 begin = entry ? armGetSystemTick() : 0;
  const ssize_t result = read(fd, buf, count);
  if (entry) {
    __atomic_fetch_add(&entry->read_calls, 1u, __ATOMIC_RELAXED);
    if (result > 0)
      __atomic_fetch_add(&entry->read_bytes, (unsigned long long)result,
                         __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->read_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
  }
  return result;
}

off_t lseek_fake(int fd, off_t offset, int whence) {
#if PVZ2_REFLOURISHED
  int rf_write_handled = 0;
  const off_t rf_write_result = rf_cdn_writefd_seek(fd, offset, whence, &rf_write_handled);
  if (rf_write_handled) return rf_write_result;
  int rf_mem_handled = 0;
  const off_t rf_mem_result = rf_cdn_memfd_seek(fd, offset, whence, &rf_mem_handled);
  if (rf_mem_handled) return rf_mem_result;
#endif
  StartupIoFile *entry = startup_io_file_for_fd(fd);
  const u64 begin = entry ? armGetSystemTick() : 0;
  const off_t result = lseek(fd, offset, whence);
  if (entry) {
    __atomic_fetch_add(&entry->seek_calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->seek_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
  }
  return result;
}

/* CRITICAL: every function that ALLOCATES or RELEASES a newlib file handle must
 * hold the same lock. devkitPro's __alloc_handle()/__release_handle() are NOT
 * thread-safe: alloc scans the handle table for a free slot while release
 * mutates it. The engine calls close()/opendir()/closedir() from worker threads,
 * so an unlocked close racing a locked open let a handle be read mid-mutation ->
 * handle->device is garbage -> devoptab_list[dev] == NULL -> Data Abort
 * dereferencing ->open_r (+0x10) / ->write_r (+0x20) / ->seek_r (+0x30) /
 * ->stat_r (+0x40). That is the family of crashes this port kept hitting.
 * Reads/writes on an ALREADY-open handle are left unlocked: they only touch
 * their own slot, and newlib locks per-stream. */
int close_fake(int fd) {
#if PVZ2_REFLOURISHED
  int rf_write_handled = 0;
  const int rf_write_result = rf_cdn_writefd_close(fd, &rf_write_handled);
  if (rf_write_handled) return rf_write_result;
  int rf_mem_handled = 0;
  const int rf_mem_result = rf_cdn_memfd_close(fd, &rf_mem_handled);
  if (rf_mem_handled) return rf_mem_result;
#endif
  startup_io_unregister_fd(fd);
  FILE_LOCK(); int r = close(fd); FILE_UNLOCK(); return r;
}
FILE *fdopen_fake(int fd, const char *mode) {
#if PVZ2_REFLOURISHED
  if (pvz2_rf_memfd_is_virtual(fd)) {
    const uint8_t *data = NULL;
    size_t size = 0, pos = 0;
    if ((!mode || (!strchr(mode, 'w') && !strchr(mode, 'a'))) &&
        rf_cdn_memfd_snapshot(fd, &data, &size, &pos)) {
      FILE *f = fmemopen((void *)data, size, mode ? mode : "rb");
      if (f) {
        (void)fseeko(f, (off_t)pos, SEEK_SET);
        if (rf_cdn_memstream_register(f, fd)) return f;
        fclose(f);
      }
    }
    errno = EBADF;
    return NULL;
  }
#endif
  FILE_LOCK(); FILE *f = fdopen(fd, mode); FILE_UNLOCK(); return f;
}
FILE *freopen_fake(const char *path, const char *mode, FILE *f) {
  char rbuf[600];
  if (path) {
    path = remap_data_path(path, rbuf, sizeof rbuf);
    if (path_would_crash_newlib(path)) return NULL;
  }
  FILE_LOCK(); FILE *r = freopen(path, mode, f); FILE_UNLOCK(); return r;
}
FILE *tmpfile_fake(void) {
  FILE_LOCK(); FILE *f = tmpfile(); FILE_UNLOCK(); return f;
}
int mkstemp_fake(char *tmpl) {
  FILE_LOCK(); int fd = mkstemp(tmpl); FILE_UNLOCK(); return fd;
}



// ---------------------------------------------------------------------------
// fortify (_chk) wrappers: ignore the object-size argument
// ---------------------------------------------------------------------------

void *__memcpy_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return memcpy(dst, src, n);
}

void *__memmove_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return memmove(dst, src, n);
}

char *__strcat_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen;
  return strcat(dst, src);
}

char *__strchr_chk_fake(const char *s, int c, size_t slen) {
  (void)slen;
  return strchr(s, c);
}

char *__strcpy_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen;
  return strcpy(dst, src);
}

size_t __strlen_chk_fake(const char *s, size_t slen) {
  (void)slen;
  return strlen(s);
}

char *__strncat_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return strncat(dst, src, n);
}

char *__strncpy_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return strncpy(dst, src, n);
}

char *__strncpy_chk2_fake(char *dst, const char *src, size_t n, size_t dstlen, size_t srclen) {
  (void)dstlen; (void)srclen;
  return strncpy(dst, src, n);
}

int __vsnprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen;
  return vsnprintf(s, maxlen, fmt, va);
}

int __vsprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen;
  return vsprintf(s, fmt, va);
}

// ---------------------------------------------------------------------------
// misc bionic functions
// ---------------------------------------------------------------------------

int __system_property_get_fake(const char *name, char *value) {
  if (!value) return 0;
  const char *result = "";
  if (name) {
    if (!strcmp(name, "ro.build.version.sdk")) result = "25";
    else if (!strcmp(name, "ro.build.version.release")) result = "7.1.2";
    else if (!strcmp(name, "ro.product.cpu.abi")) result = "arm64-v8a";
  }
  strcpy(value, result);
  if (*result) debugPrintf("android property %s=%s\n", name, result);
  return (int)strlen(result);
}

unsigned long getauxval_fake(unsigned long type) {
  /* Android libraries use AT_HWCAP/AT_HWCAP2 to choose their own optimized
   * AArch64 implementations. Returning zero forced generic OpenSSL/native
   * paths even though Horizon is running on the Switch Cortex-A57. The target
   * itself is built with +crc+crypto, so advertise only the ARMv8.0 features
   * we already require and never claim ARMv8.1 LSE/ATOMICS. */
  enum {
    BIONIC_AT_PAGESZ = 6, BIONIC_AT_HWCAP = 16, BIONIC_AT_CLKTCK = 17,
    BIONIC_AT_SECURE = 23, BIONIC_AT_HWCAP2 = 26
  };
  enum {
    A64_HWCAP_FP = 1u << 0, A64_HWCAP_ASIMD = 1u << 1,
    A64_HWCAP_AES = 1u << 3, A64_HWCAP_PMULL = 1u << 4,
    A64_HWCAP_SHA1 = 1u << 5, A64_HWCAP_SHA2 = 1u << 6,
    A64_HWCAP_CRC32 = 1u << 7
  };
  switch (type) {
    case BIONIC_AT_PAGESZ: return 0x1000u;
    case BIONIC_AT_CLKTCK: return 100u;
    case BIONIC_AT_SECURE: return 0u;
    case BIONIC_AT_HWCAP:
      return A64_HWCAP_FP | A64_HWCAP_ASIMD | A64_HWCAP_AES |
             A64_HWCAP_PMULL | A64_HWCAP_SHA1 | A64_HWCAP_SHA2 |
             A64_HWCAP_CRC32;
    case BIONIC_AT_HWCAP2:
      return 0u;
    default:
      return 0u;
  }
}

int gettid_fake(void) {
  u64 thread_id = 1;
  if (R_SUCCEEDED(svcGetThreadId(&thread_id, CUR_THREAD_HANDLE)) && thread_id)
    return (int)(thread_id & 0x7fffffff);
  return 1;
}

#define ARM64_SYS_GETTID 178
#define ARM64_SYS_FUTEX  98
#define ARM64_SYS_SCHED_SETAFFINITY 122
#define ARM64_SYS_GETRANDOM 278

/*  Android/OpenSSL on arm64 may seed its CSPRNG through the Linux
 * getrandom(2) ABI (directly or via syscall(278)). Horizon has no Linux kernel
 * syscall, but libnx exposes the Switch cryptographic RNG service. Bridge only
 * this entropy primitive to the real service; never synthesize seed bytes. */
ssize_t getrandom_fake(void *buf, size_t buflen, unsigned int flags) {
  enum { BIONIC_GRND_NONBLOCK = 0x1u, BIONIC_GRND_RANDOM = 0x2u };
  static unsigned trace_count;

  if (flags & ~(BIONIC_GRND_NONBLOCK | BIONIC_GRND_RANDOM)) {
    errno = EINVAL;
    return -1;
  }
  if (!buf && buflen) {
    errno = EFAULT;
    return -1;
  }
  if (!buflen) return 0;

  const Result rc = csrngGetRandomBytes(buf, buflen);
  if (trace_count < 16) {
    ++trace_count;
    (void)0;
  }
  if (R_FAILED(rc)) {
    errno = EIO;
    return -1;
  }
  return (ssize_t)buflen;
}

// futex(2) emulation over libnx mutex+condvar.
//
// THE DEADLOCK: bionic implements C++ std::mutex / std::condition_variable /
// atomic waits on top of syscall(SYS_futex). We returned ENOSYS, so every futex
// WAIT failed instead of blocking and every futex WAKE failed to wake anyone --
// waiters parked forever and the engine's threading never made progress. That is
// the "reaches STAGE 14/15 then freezes with no crash report" hang.
//
// Wait queues are hashed by uaddr into buckets; FUTEX_WAKE wakes the whole bucket
// (waiters re-check *uaddr, so over-broad wakes are harmless). The bucket mutex
// serializes compare-and-sleep against wakers so no wake is lost. Infinite waits
// are capped at 16ms and return as if woken: under load a wake can be missed, and
// a bounded re-poll recovers safely since the waiter re-checks *uaddr anyway.
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_WAIT_BITSET    9
#define FUTEX_WAKE_BITSET   10
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_CMD_MASK       0x7f  // strip option bits, preserve base command
#define FUTEX_BUCKETS        256

static Mutex   futex_lock[FUTEX_BUCKETS];   // libnx Mutex/CondVar are u32; 0 == ready
static CondVar futex_cond[FUTEX_BUCKETS];
static volatile unsigned futex_wait_bitset_trace_count;

static long futex_impl(volatile int32_t *uaddr, int op, int val, const struct timespec *to) {
  if (!uaddr) { errno = EINVAL; return -1; }
  const int cmd = op & FUTEX_CMD_MASK;
  const unsigned h = (unsigned)(((uintptr_t)uaddr >> 4) & (FUTEX_BUCKETS - 1));

  if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
    long ret = 0;
    mutexLock(&futex_lock[h]);
    if (*uaddr != val) {
      errno = EAGAIN; ret = -1;          // value already changed: don't sleep
    } else if (to) {
      u64 wait_ns = 0;
      if (to->tv_sec < 0 || to->tv_nsec < 0 || to->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        ret = -1;
      } else if (cmd == FUTEX_WAIT_BITSET) {
        /* Linux/Android FUTEX_WAIT_BITSET uses an ABSOLUTE deadline.
         * Without FUTEX_CLOCK_REALTIME it is CLOCK_MONOTONIC; with the
         * flag it is CLOCK_REALTIME. The timeout is an absolute deadline. */
        const clockid_t clock_id = (op & FUTEX_CLOCK_REALTIME) ?
            CLOCK_REALTIME : CLOCK_MONOTONIC;
        struct timespec now;
        clock_gettime(clock_id, &now);
        const int64_t deadline_ns = (int64_t)to->tv_sec * 1000000000LL +
                                    (int64_t)to->tv_nsec;
        const int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL +
                               (int64_t)now.tv_nsec;
        if (deadline_ns <= now_ns) {
          errno = BIONIC_ETIMEDOUT;
          ret = -1;
        } else {
          wait_ns = (u64)(deadline_ns - now_ns);
        }
        const unsigned trace_index =
            __sync_fetch_and_add(&futex_wait_bitset_trace_count, 1);
        if (trace_index < 8) {
          debugPrintf("futex WAIT_BITSET: clock=%s deadline=%lld.%09ld now=%lld.%09ld rel=%llums%s\n",
                      clock_id == CLOCK_REALTIME ? "realtime" : "monotonic",
                      (long long)to->tv_sec, to->tv_nsec,
                      (long long)now.tv_sec, now.tv_nsec,
                      (unsigned long long)(wait_ns / 1000000ULL),
                      ret ? " expired" : "");
        }
      } else {
        /* FUTEX_WAIT keeps Linux's relative-timeout semantics. */
        wait_ns = (u64)to->tv_sec * 1000000000ULL + (u64)to->tv_nsec;
      }
      if (ret == 0 &&
          R_FAILED(condvarWaitTimeout(&futex_cond[h], &futex_lock[h], wait_ns))) {
        errno = BIONIC_ETIMEDOUT; ret = -1;
      }
    } else {
#if COND_WAIT_CAP_MS <= 0
      // No cap: block until FUTEX_WAKE actually signals us. Zero idle cpu.
      // (UINT64_MAX == wait forever; same call we already use, so no API risk.)
      condvarWaitTimeout(&futex_cond[h], &futex_lock[h], UINT64_MAX);
#else
      // capped "infinite" wait: caller re-checks *uaddr, so a bounded re-poll
      // is safe and recovers any missed wake instead of hanging forever.
      condvarWaitTimeout(&futex_cond[h], &futex_lock[h],
                         (u64)COND_WAIT_CAP_MS * 1000000ULL);
#endif
    }
    mutexUnlock(&futex_lock[h]);
    return ret;
  }

  if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
    mutexLock(&futex_lock[h]);
    condvarWakeAll(&futex_cond[h]);
    mutexUnlock(&futex_lock[h]);
    return val > 0 ? val : 0;            // approximate count woken
  }

  errno = BIONIC_ENOSYS;
  return -1;
}

long syscall_fake(long number, ...) {
  switch (number) {
    case ARM64_SYS_GETTID:
      return gettid_fake();
    case ARM64_SYS_FUTEX: {
      va_list va; va_start(va, number);
      volatile int32_t *uaddr    = va_arg(va, volatile int32_t *);
      const int op               = va_arg(va, int);
      const int val              = va_arg(va, int);
      const struct timespec *to  = va_arg(va, const struct timespec *);
      va_end(va);
      return futex_impl(uaddr, op, val, to);
    }
    case ARM64_SYS_SCHED_SETAFFINITY:
      return 0; // affinity is advisory on Switch; keep Wwise initialization alive
    case ARM64_SYS_GETRANDOM: {
      va_list va; va_start(va, number);
      void *buf = va_arg(va, void *);
      const size_t buflen = va_arg(va, size_t);
      const unsigned int flags = va_arg(va, unsigned int);
      va_end(va);
      return (long)getrandom_fake(buf, buflen, flags);
    }
  }
  debugPrintf("libc: syscall(%ld) -> ENOSYS\n", number);
  errno = BIONIC_ENOSYS;
  return -1;
}

void sincosf_fake(float x, float *s, float *c) {
  *s = sinf(x);
  *c = cosf(x);
}

int sched_get_priority_max_fake(int policy) {
  return (policy == 1 || policy == 2) ? 99 : 0;
}

int sched_get_priority_min_fake(int policy) {
  return (policy == 1 || policy == 2) ? 1 : 0;
}

void android_set_abort_message_fake(const char *msg) {
  debugPrintf("abort message: %s\n", msg ? msg : "(null)");
  debugLogFlush();
}

size_t __ctype_get_mb_cur_max_fake(void) {
  return 1;
}

int __register_atfork_fake(void) {
  return 0;
}

int __cxa_thread_atexit_impl_fake(void (*fn)(void *), void *arg, void *dso) {
  // threads never exit cleanly in this port; leak instead of running dtors
  (void)fn; (void)arg; (void)dso;
  return 0;
}

// bionic sysconf constants
#define BIONIC_SC_PAGESIZE 39
#define BIONIC_SC_PAGE_SIZE 40
#define BIONIC_SC_NPROCESSORS_CONF 96
#define BIONIC_SC_NPROCESSORS_ONLN 97
#define BIONIC_SC_PHYS_PAGES 98

long sysconf_fake(int name) {
  switch (name) {
    case BIONIC_SC_PAGESIZE:
    case BIONIC_SC_PAGE_SIZE:
      return 0x1000;
    case BIONIC_SC_NPROCESSORS_CONF:
    case BIONIC_SC_NPROCESSORS_ONLN:
      return 3;
    case BIONIC_SC_PHYS_PAGES:
      return (3ll * 1024 * 1024 * 1024) / 0x1000;
    default:
      debugPrintf("libc: sysconf(%d) -> -1\n", name);
      return -1;
  }
}

long pathconf_fake(const char *path, int name) {
  (void)path; (void)name;
  return -1;
}

// ---------------------------------------------------------------------------
// open() flag translation (bionic/linux -> newlib)
// ---------------------------------------------------------------------------

#define LINUX_O_CREAT  0100
#define LINUX_O_EXCL   0200
#define LINUX_O_TRUNC  01000
#define LINUX_O_APPEND 02000
#define LINUX_O_NONBLOCK 04000

static int convert_open_flags(int flags) {
  int out = flags & 3; // O_RDONLY/O_WRONLY/O_RDWR match
  if (flags & LINUX_O_CREAT)  out |= O_CREAT;
  if (flags & LINUX_O_EXCL)   out |= O_EXCL;
  if (flags & LINUX_O_TRUNC)  out |= O_TRUNC;
  if (flags & LINUX_O_APPEND) out |= O_APPEND;
  return out;
}

static const char *package_case_variant(const char *path, char *out,
                                        size_t out_size) {
  const char *segment = path ? strstr(path, "/packages/") : NULL;
  if (!segment) return NULL;
  const size_t prefix = (size_t)(segment - path);
  if (prefix >= out_size) return NULL;
  memcpy(out, path, prefix);
  snprintf(out + prefix, out_size - prefix, "/Packages/%s", segment + 10);
  return out;
}

int open_fake(const char *path, int flags, ...) {
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_is_profile_bundle_trigger(path) && (flags & 3) == O_RDONLY)
    recover_profile_bundle_if_needed();
  if (path_would_crash_newlib(path)) {
    debugPrintf("open(%s) -> refused (unsafe device-root path)\n", path ? path : "(null)");
    return -1;
  }
  int mode = 0666;
  if (flags & LINUX_O_CREAT) {
    va_list va;
    va_start(va, flags);
    mode = va_arg(va, int);
    va_end(va);
  }
#if PVZ2_REFLOURISHED
  const int host_flags = convert_open_flags(flags);
  if ((host_flags & 3) == O_RDONLY && !(host_flags & (O_CREAT | O_TRUNC))) {
    const int rf_memfd = rf_cdn_memfd_open(path);
    if (rf_memfd >= 0) return rf_memfd;
  } else {
    const int rf_writefd = rf_cdn_writefd_open(path, host_flags);
    if (rf_writefd >= 0) return rf_writefd;
    if (rf_writefd == -2) return -1;
    rf_cdn_cache_invalidate_path(path);
  }
#endif
  int fd = open_L(path, convert_open_flags(flags), mode);
  if (fd < 0) {
    char variant[600];
    const char *mapped = package_case_variant(path, variant, sizeof(variant));
    if (mapped) fd = open_L(mapped, convert_open_flags(flags), mode);
  }
  static unsigned open_failures;
  if (fd < 0) {
    const unsigned failure = ++open_failures;
    if (failure <= 32 || (failure % 512) == 0 ||
        path_is_local_profiles(path) || path_is_java_properties(path))
      debugPrintf("open(%s, 0x%x) -> %d failure=%u\n",
                  path, flags, fd, failure);
  } else if (PVZ2_ENABLE_VERBOSE_RUNTIME_LOG ||
             path_is_local_profiles(path) || path_is_java_properties(path)) {
    (void)0;
  }
  if (fd >= 0 && (convert_open_flags(flags) & 3) == O_RDONLY)
    startup_io_register_fd(fd, path, 0);
  return fd;
}

/* Stock ContentDownloader gunzips /No_Backup/CDN.13.3/tar.tmp
 * with zlib gzopen().  Unlike fopen/open, gzopen used to bypass the Android
 * path remapper, so it looked for /No_Backup at the Switch filesystem root
 * and returned NULL.  Keep stock gzread/gzclose authoritative; only translate
 * the pathname into this port's data sandbox. */
#define RF_GZIP_MEMORY_MAGIC UINT64_C(0x5246475a4d454d31) /* "RFGZMEM1" */
typedef struct {
  uint64_t magic;
  z_stream stream;
  uint8_t *owned_input;
  int pinned_fd;
  int eof;
  int error;
} RfGzipMemoryFile;

static RfGzipMemoryFile *rf_gzip_memory_file(void *opaque) {
  if (!opaque) return NULL;
  RfGzipMemoryFile *m = (RfGzipMemoryFile *)opaque;
  return m->magic == RF_GZIP_MEMORY_MAGIC ? m : NULL;
}

static void *rf_gzip_memory_open_tar_tmp(const char *path) {
  const uint8_t *input = NULL;
  size_t size = 0;
  int pinned_fd = rf_cdn_memfd_open(path);
  uint8_t *owned = NULL;
  if (pinned_fd >= 0) {
    if (!rf_cdn_memfd_snapshot(pinned_fd, &input, &size, NULL)) {
      int handled = 0;
      (void)rf_cdn_memfd_close(pinned_fd, &handled);
      return NULL;
    }
    __atomic_fetch_add(&g_rf_tar_tmp_mem_sources, 1ULL, __ATOMIC_RELAXED);
  } else {
    int64_t modified = 0;
    if (!rf_cdn_real_metadata(path, &size, &modified) || !size ||
        size > RF_CDN_TRANSIENT_MAX_FILE)
      return NULL;
    (void)modified;
    const u64 begin = armGetSystemTick();
    owned = rf_cdn_read_real_file(path, size);
    __atomic_fetch_add(&g_rf_tar_tmp_direct_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
    if (!owned) return NULL;
    input = owned;
    __atomic_fetch_add(&g_rf_tar_tmp_fsp_sources, 1ULL, __ATOMIC_RELAXED);
  }

  if (size > UINT_MAX) {
    if (pinned_fd >= 0) { int handled = 0; (void)rf_cdn_memfd_close(pinned_fd, &handled); }
    free(owned);
    return NULL;
  }
  RfGzipMemoryFile *m = calloc(1, sizeof(*m));
  if (!m) {
    if (pinned_fd >= 0) { int handled = 0; (void)rf_cdn_memfd_close(pinned_fd, &handled); }
    free(owned);
    return NULL;
  }
  m->magic = RF_GZIP_MEMORY_MAGIC;
  m->owned_input = owned;
  m->pinned_fd = pinned_fd;
  m->stream.next_in = (Bytef *)input;
  m->stream.avail_in = (uInt)size;
  if (inflateInit2(&m->stream, 15 + 16) != Z_OK) {
    m->magic = 0;
    if (pinned_fd >= 0) { int handled = 0; (void)rf_cdn_memfd_close(pinned_fd, &handled); }
    free(owned);
    free(m);
    return NULL;
  }
  return m;
}

void *gzopen_fake(const char *path, const char *mode) {
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_would_crash_newlib(path)) {
    errno = ENOENT;
    return NULL;
  }

  /* RF v23: ContentDownloader's tar.tmp is a ~4.9 MiB gzip immediately
   * expanded into tar.full. Decode from the exact in-RAM transient image (or a
   * one-shot direct FSP read when the producer used another path) so zlib never
   * performs hundreds of fsdev reads on this startup-critical temporary file. */
  if ((!mode || mode[0] == 'r') && rf_cdn_is_tar_tmp_path(path)) {
    void *mem = rf_gzip_memory_open_tar_tmp(path);
    if (mem) return mem;
  }

  /* Generic gz files retain the proven v22r1 locked newlib descriptor path.
   * Only RF tar.tmp takes the in-memory branch above. */
  int flags = O_RDONLY;
  if (mode && mode[0] == 'w') flags = O_WRONLY | O_CREAT | O_TRUNC;
  else if (mode && mode[0] == 'a') flags = O_WRONLY | O_CREAT | O_APPEND;
  const int fd = open_L(path, flags, 0666);
  if (fd < 0) return NULL;

  gzFile file = gzdopen(fd, mode ? mode : "rb");
  if (!file) close_fake(fd); /* gzdopen owns fd only on success. */
  return (void *)file;
}

int gzread_fake(void *opaque, void *buf, unsigned len) {
  RfGzipMemoryFile *m = rf_gzip_memory_file(opaque);
  if (!m) return gzread((gzFile)opaque, buf, len);
  if (!buf && len) return -1;
  if (!len || m->eof) return 0;
  m->stream.next_out = (Bytef *)buf;
  m->stream.avail_out = (uInt)len;
  while (m->stream.avail_out) {
    const uInt before_in = m->stream.avail_in;
    const uInt before_out = m->stream.avail_out;
    const int z = inflate(&m->stream, Z_NO_FLUSH);
    if (z == Z_STREAM_END) { m->eof = 1; break; }
    if (z != Z_OK) { m->error = z; break; }
    if (m->stream.avail_in == before_in && m->stream.avail_out == before_out) {
      m->error = Z_BUF_ERROR;
      break;
    }
    if (!m->stream.avail_in && m->stream.avail_out) {
      m->error = Z_DATA_ERROR;
      break;
    }
  }
  const unsigned produced = len - (unsigned)m->stream.avail_out;
  return produced ? (int)produced : (m->error ? -1 : 0);
}

int gzclose_fake(void *opaque) {
  if (!opaque) return Z_STREAM_ERROR;
  RfGzipMemoryFile *m = rf_gzip_memory_file(opaque);
  if (m) {
    const int z = inflateEnd(&m->stream);
    if (m->pinned_fd >= 0) {
      int handled = 0;
      (void)rf_cdn_memfd_close(m->pinned_fd, &handled);
    }
    free(m->owned_input);
    m->magic = 0;
    free(m);
    return z == Z_OK ? Z_OK : z;
  }
  /* gzclose closes its owned fd internally. Serialize that fd-table mutation
   * with the same lock used by close_fake/open_fake. */
  FILE_LOCK();
  const int rc = gzclose((gzFile)opaque);
  const int saved_errno = errno;
  FILE_UNLOCK();
  errno = saved_errno;
  return rc;
}

/* The stock TAR extractor applies POSIX mode bits after writing each member.
 * Switch SD filesystems do not have Android's permission model, but the path
 * must still be translated so a cosmetic chmod cannot turn an otherwise good
 * extraction into an error.  Require that the target exists; then treat
 * unsupported permission metadata as success. */
int chmod_fake(const char *path, unsigned int mode) {
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_would_crash_newlib(path)) {
    errno = ENOENT;
    return -1;
  }
  struct stat st;
  if (stat_L(path, &st) != 0) {
    return -1;
  }
  FILE_LOCK();
  (void)chmod(path, (mode_t)mode);
  const int native_errno = errno;
  FILE_UNLOCK();
  /* FAT/exFAT permission bits are not semantically meaningful for PVZ2.
   * Once the mapped target is proven to exist, a metadata-only chmod failure
   * must not invalidate the extracted payload. */
  const int rc = 0;
  if (rc == 0) errno = native_errno;
  return rc;
}

int openat_fake(int dirfd, const char *path, int flags, ...) {
  /* Android's TAR installer may use openat() relative to a directory fd.
   * Paths are remapped into the Switch data sandbox before opening. */
  (void)dirfd;
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_is_profile_bundle_trigger(path) && (flags & 3) == O_RDONLY)
    recover_profile_bundle_if_needed();
  if (path_would_crash_newlib(path)) {
    return -1;
  }
  int mode = 0666;
  if (flags & LINUX_O_CREAT) {
    va_list va;
    va_start(va, flags);
    mode = va_arg(va, int);
    va_end(va);
  }
#if PVZ2_REFLOURISHED
  const int host_flags = convert_open_flags(flags);
  if ((host_flags & 3) == O_RDONLY && !(host_flags & (O_CREAT | O_TRUNC))) {
    const int rf_memfd = rf_cdn_memfd_open(path);
    if (rf_memfd >= 0) return rf_memfd;
  } else {
    const int rf_writefd = rf_cdn_writefd_open(path, host_flags);
    if (rf_writefd >= 0) return rf_writefd;
    if (rf_writefd == -2) return -1;
    rf_cdn_cache_invalidate_path(path);
  }
#endif
  int fd = open_L(path, convert_open_flags(flags), mode);
  if (fd < 0) {
    char variant[600];
    const char *mapped = package_case_variant(path, variant, sizeof(variant));
    if (mapped) fd = open_L(mapped, convert_open_flags(flags), mode);
  }
  return fd;
}

int unlinkat_fake(int dirfd, const char *path, int flags) {
  (void)dirfd;
  (void)flags;
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_would_crash_newlib(path)) return -1;
#if PVZ2_REFLOURISHED
  if (rf_cdn_cache_invalidate_path(path)) {
    /* A crash or older build may have left a physical copy behind. The RAM
     * transient is the live Android file, but unlink semantics remove the
     * directory entry too; clean any stale backing file best-effort. */
    (void)unlink(path);
    return 0;
  }
#endif
  const int rc = unlink(path);
  return rc;
}

// ---------------------------------------------------------------------------
// struct stat conversion (bionic aarch64 layout)
// ---------------------------------------------------------------------------

struct bionic_timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

struct bionic_stat {
  uint64_t st_dev;
  uint64_t st_ino;
  uint32_t st_mode;
  uint32_t st_nlink;
  uint32_t st_uid;
  uint32_t st_gid;
  uint64_t st_rdev;
  uint64_t __pad1;
  int64_t st_size;
  int32_t st_blksize;
  int32_t __pad2;
  int64_t st_blocks;
  struct bionic_timespec st_atim;
  struct bionic_timespec st_mtim;
  struct bionic_timespec st_ctim;
  uint32_t __unused4;
  uint32_t __unused5;
};


/* During loading state 3 the stock content-refresh listener scans several
 * thousand possible hotpackage level names synchronously. Most do not exist.
 * The exact stock caller at libPVZ2+0x2405078 consumes only stat() success and,
 * when requested, the file-vs-directory mode bits. Build one read-only snapshot
 * of hotpackagestorage and answer that exact startup call site from RAM. The
 * index is not used by other callers or after state 3, so later downloads keep
 * normal filesystem semantics. */
typedef struct {
  char *path;
  s8 type;
} StartupHotIndexEntry;

typedef struct {
  StartupHotIndexEntry *entries;
  size_t count;
  size_t capacity;
  size_t directories;
  size_t files;
} StartupHotIndexBuild;

static StartupHotIndexEntry *g_startup_hot_index;
static size_t g_startup_hot_index_count;
static int g_startup_hot_index_state; /* 0=unbuilt, 1=building, 2=ready, -1=failed */
static unsigned g_startup_hot_index_hits;
static unsigned g_startup_hot_index_misses;

static int startup_hot_index_push(StartupHotIndexBuild *build,
                                  const char *path, s8 type) {
  if (build->count == build->capacity) {
    size_t next = build->capacity ? build->capacity * 2 : 1024;
    if (next < build->capacity ||
        next > SIZE_MAX / sizeof(StartupHotIndexEntry)) return 0;
    StartupHotIndexEntry *grown = realloc(
        build->entries, next * sizeof(StartupHotIndexEntry));
    if (!grown) return 0;
    build->entries = grown;
    build->capacity = next;
  }
  char *copy = strdup(path);
  if (!copy) return 0;
  build->entries[build->count].path = copy;
  build->entries[build->count].type = type;
  build->count++;
  return 1;
}

static int startup_hot_index_scan_dir(FsFileSystem *fs, const char *dir_path,
                                      StartupHotIndexBuild *build) {
  FsDir dir;
  Result rc = fsFsOpenDirectory(fs, dir_path,
      FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
  if (R_FAILED(rc)) return 0;

  /* Fix23: amortize fsp-srv directory IPC.  The old batch of 16 turned the
   * 689-entry one-shot index into many small service reads.  This worker has a
   * dedicated 512 KiB stack, so 64 entries is comfortably bounded while
   * cutting directory-read round trips substantially. */
  FsDirectoryEntry entries[64];
  int ok = 1;
  while (ok) {
    s64 total = 0;
    rc = fsDirRead(&dir, &total, 64, entries);
    if (R_FAILED(rc)) { ok = 0; break; }
    if (total <= 0) break;
    for (s64 i = 0; i < total; ++i) {
      const char *name = entries[i].name;
      if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) continue;
      char child[FS_MAX_PATH];
      const int length = snprintf(child, sizeof(child), "%s/%s", dir_path, name);
      if (length <= 0 || (size_t)length >= sizeof(child)) { ok = 0; break; }
      if (!startup_hot_index_push(build, child, entries[i].type)) {
        ok = 0;
        break;
      }
      if (entries[i].type == FsDirEntryType_Dir) {
        build->directories++;
        if (!startup_hot_index_scan_dir(fs, child, build)) { ok = 0; break; }
      } else {
        build->files++;
      }
    }
  }
  fsDirClose(&dir);
  return ok;
}

static int startup_hot_entry_compare(const void *lhs, const void *rhs) {
  const StartupHotIndexEntry *a = (const StartupHotIndexEntry *)lhs;
  const StartupHotIndexEntry *b = (const StartupHotIndexEntry *)rhs;
  return strcasecmp(a->path, b->path);
}

static void startup_hot_index_build_free(StartupHotIndexBuild *build) {
  if (!build) return;
  for (size_t i = 0; i < build->count; ++i) free(build->entries[i].path);
  free(build->entries);
  memset(build, 0, sizeof(*build));
}

static int startup_hot_index_build(FsFileSystem *fs) {
  static const char hot_fs_root[] = DATA_DIR "/No_Backup/hotpackagestorage";
  const char *root = hot_fs_root;
  if (!strncmp(root, "sdmc:", 5)) root += 5;

  StartupHotIndexBuild build;
  memset(&build, 0, sizeof(build));
  int ok = startup_hot_index_push(&build, root, FsDirEntryType_Dir) &&
           startup_hot_index_scan_dir(fs, root, &build);
  if (ok && build.count) {
    qsort(build.entries, build.count, sizeof(StartupHotIndexEntry),
          startup_hot_entry_compare);
    size_t out = 1;
    for (size_t i = 1; i < build.count; ++i) {
      if (strcasecmp(build.entries[i].path, build.entries[out - 1].path)) {
        if (out != i) build.entries[out] = build.entries[i];
        out++;
      } else {
        free(build.entries[i].path);
      }
    }
    build.count = out;
  }

  if (ok) {
    g_startup_hot_index = build.entries;
    g_startup_hot_index_count = build.count;
    __atomic_store_n(&g_startup_hot_index_state, 2, __ATOMIC_RELEASE);
  } else {
    startup_hot_index_build_free(&build);
    __atomic_store_n(&g_startup_hot_index_state, -1, __ATOMIC_RELEASE);
  }

  return ok;
}

static void *startup_hot_index_prebuild_worker(void *unused) {
  (void)unused;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) {
    __atomic_store_n(&g_startup_hot_index_state, -1, __ATOMIC_RELEASE);
    return NULL;
  }
  (void)startup_hot_index_build(fs);
  return NULL;
}

void startup_hot_index_prebuild_async(void) {
  int expected = 0;
  if (!__atomic_compare_exchange_n(&g_startup_hot_index_state, &expected, 1,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return;

  pthread_t worker;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  /* Directory recursion is shallow, but devkitPro's default pthread stack is
   * intentionally small. Give this one-shot metadata worker comfortable room
   * without using the 2 MiB bionic worker size needed by native PVZ2 threads. */
  pthread_attr_setstacksize(&attr, 512u * 1024u);
  const int rc = pthread_create(&worker, &attr,
                                startup_hot_index_prebuild_worker, NULL);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    __atomic_store_n(&g_startup_hot_index_state, 0, __ATOMIC_RELEASE);
    return;
  }
  (void)pthread_detach(worker);
}

static int startup_hot_index_ready(FsFileSystem *fs) {
  int state = __atomic_load_n(&g_startup_hot_index_state, __ATOMIC_ACQUIRE);
  if (state == 2) return 1;
  if (state == -1 || state == 1) return 0;
  int expected = 0;
  if (!__atomic_compare_exchange_n(&g_startup_hot_index_state, &expected, 1,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return expected == 2;
  return startup_hot_index_build(fs);
}

static const StartupHotIndexEntry *startup_hot_index_find(const char *fs_path) {
  size_t lo = 0, hi = g_startup_hot_index_count;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const int cmp = strcasecmp(g_startup_hot_index[mid].path, fs_path);
    if (cmp < 0) lo = mid + 1;
    else hi = mid;
  }
  if (lo < g_startup_hot_index_count &&
      !strcasecmp(g_startup_hot_index[lo].path, fs_path))
    return &g_startup_hot_index[lo];
  return NULL;
}

/* Returns 1 when the exact startup stat was handled from the snapshot. */
static int startup_hot_index_stat(const char *path, struct bionic_stat *out,
                                  int *result) {
  static const char hot_root[] = DATA_DIR "/No_Backup/hotpackagestorage";
  const size_t hot_len = sizeof(hot_root) - 1;
  if (!path || strncmp(path, hot_root, hot_len) ||
      (path[hot_len] != '\0' && path[hot_len] != '/')) return 0;
  if (pvz2_startup_profile_loading_state() != 3) return 0;

  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs || !startup_hot_index_ready(fs)) return 0;
  const char *fs_path = !strncmp(path, "sdmc:", 5) ? path + 5 : path;
  const StartupHotIndexEntry *entry = startup_hot_index_find(fs_path);
  if (!entry) {
    errno = ENOENT;
    *result = -1;
    ++g_startup_hot_index_misses;
#if PVZ2_ENABLE_STARTUP_PROFILER
    const unsigned misses = g_startup_hot_index_misses;
    if (pvz2_startup_profile_active() &&
        (misses == 1 || misses == 1024 || misses == 2048 ||
         misses == 3072 || misses == 4096))
      debugPrintf("STARTUPPROF +%llums HOT-INDEX misses=%u hits=%u\n",
                  pvz2_startup_profile_elapsed_ms(), misses,
                  g_startup_hot_index_hits);
#endif
    return 1;
  }

  memset(out, 0, sizeof(*out));
  out->st_nlink = 1;
  out->st_blksize = 4096;
  out->st_mode = entry->type == FsDirEntryType_Dir ?
      (S_IFDIR | 0777) : (S_IFREG | 0666);
  *result = 0;
  ++g_startup_hot_index_hits;
  return 1;
}

/* Content metadata probes are extremely hot during title loading.  Routing
 * those probes through newlib stat() forces them through g_file_lock, which is
 * also shared by open/close operations from worker threads.  The game can then
 * spend seconds blocked on a simple missing-file check.  Query the already
 * mounted SD filesystem through libnx/fsp-srv instead; this does not touch
 * newlib's fd/device table and therefore does not need g_file_lock. */
static int direct_content_stat(const char *path, struct bionic_stat *out,
                               int *handled) {
  /* RF stores its downloaded bootstrap under No_Backup/CDN.1.4.2, while the
   * inherited base runtime originally accelerated only assets/CDN.9.6 and
   * hotpackagestorage. During RF startup that pushed thousands of real stat()
   * probes back through newlib's process-wide devoptab/fd lock. Every path
   * inside our private DATA_DIR is on the same mounted SD filesystem, so query
   * it directly through fsp-srv. This is a real metadata lookup: no existence,
   * size, type or timestamp is fabricated. Non-sandbox mounts retain newlib. */
  static const char data_root[] = DATA_DIR;
  *handled = 0;
  if (!path || strncmp(path, "sdmc:", 5) != 0) return -1;
  const size_t data_len = sizeof(data_root) - 1;
  if (strncmp(path, data_root, data_len) != 0 ||
      (path[data_len] != '\0' && path[data_len] != '/'))
    return -1;

  *handled = 1;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) {
    *handled = 0;
    return -1;
  }

  const char *fs_path = path + 5; /* strip the sdmc: mount prefix */
  FsDirEntryType type;
#if PVZ2_ENABLE_STARTUP_PROFILER
  const u64 begin = armGetSystemTick();
#endif
  Result rc = fsFsGetEntryType(fs, fs_path, &type);
  if (R_FAILED(rc)) {
    errno = ENOENT;
#if PVZ2_ENABLE_STARTUP_PROFILER
    if (pvz2_startup_profile_active()) {
      const u64 ticks = armGetSystemTick() - begin;
      const unsigned long long ms =
          (unsigned long long)((ticks * 1000ULL) / armGetSystemTickFreq());
      if (ms >= 25)
        debugPrintf("STARTUPPROF +%llums SLOW-METADATA duration=%llums result=missing path=%s\n",
                    pvz2_startup_profile_elapsed_ms(), ms, fs_path);
    }
#endif
    return -1;
  }

  memset(out, 0, sizeof(*out));
  out->st_nlink = 1;
  out->st_blksize = 4096;
  if (type == FsDirEntryType_Dir) {
    out->st_mode = S_IFDIR | 0777;
  } else {
    out->st_mode = S_IFREG | 0666;
    FsFile file;
    if (R_SUCCEEDED(fsFsOpenFile(fs, fs_path, FsOpenMode_Read, &file))) {
      s64 size = 0;
      if (R_SUCCEEDED(fsFileGetSize(&file, &size)) && size >= 0) {
        out->st_size = size;
        out->st_blocks = (size + 511) / 512;
      }
      fsFileClose(&file);
    }
  }

  FsTimeStampRaw ts;
  memset(&ts, 0, sizeof(ts));
  if (R_SUCCEEDED(fsFsGetFileTimeStampRaw(fs, fs_path, &ts)) && ts.is_valid) {
    out->st_atim.tv_sec = (int64_t)ts.accessed;
    out->st_mtim.tv_sec = (int64_t)ts.modified;
    out->st_ctim.tv_sec = (int64_t)ts.created;
  }

#if PVZ2_ENABLE_STARTUP_PROFILER
  if (pvz2_startup_profile_active()) {
    const u64 ticks = armGetSystemTick() - begin;
    const unsigned long long ms =
        (unsigned long long)((ticks * 1000ULL) / armGetSystemTickFreq());
    if (ms >= 25)
      debugPrintf("STARTUPPROF +%llums SLOW-METADATA duration=%llums result=found path=%s\n",
                  pvz2_startup_profile_elapsed_ms(), ms, fs_path);
  }
#endif
  return 0;
}

static void convert_stat(const struct stat *in, struct bionic_stat *out) {
  memset(out, 0, sizeof(*out));
  out->st_dev = in->st_dev;
  out->st_ino = in->st_ino;
  out->st_mode = in->st_mode;
  out->st_nlink = in->st_nlink;
  out->st_uid = in->st_uid;
  out->st_gid = in->st_gid;
  out->st_rdev = in->st_rdev;
  out->st_size = in->st_size;
  out->st_blksize = in->st_blksize;
  out->st_blocks = in->st_blocks;
  out->st_atim.tv_sec = in->st_atime;
  out->st_mtim.tv_sec = in->st_mtime;
  out->st_ctim.tv_sec = in->st_ctime;
}

int stat_fake(const char *path, struct bionic_stat *st) {
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
#if PVZ2_ENABLE_STARTUP_PROFILER
  const uintptr_t caller = (uintptr_t)__builtin_return_address(0);
  const uintptr_t caller_off = pvz2_startup_profile_native_offset(caller);
  const int exact_startup_stat = pvz2_startup_profile_active() &&
                                 caller_off == 0x240507c &&
                                 pvz2_startup_profile_loading_state() == 3;
  const u64 exact_stat_begin = exact_startup_stat ? armGetSystemTick() : 0;
#endif
  if (path_would_crash_newlib(path)) {
    errno = ENOENT;
    return -1;
  }

#if PVZ2_REFLOURISHED
  size_t rf_transient_size = 0;
  if (rf_cdn_transient_stat_path(path, &rf_transient_size)) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0644;
    st->st_nlink = 1;
    st->st_size = (int64_t)rf_transient_size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((rf_transient_size + 511u) / 512u);
    return 0;
  }
#endif

  const uintptr_t startup_caller = (uintptr_t)__builtin_return_address(0);
  const uintptr_t startup_caller_off =
      pvz2_startup_profile_native_offset(startup_caller);
  if (startup_caller_off == 0x240507c &&
      pvz2_startup_profile_loading_state() == 3) {
    int indexed_result = -1;
    if (startup_hot_index_stat(path, st, &indexed_result)) return indexed_result;
  }

  int handled = 0;
  const int direct = direct_content_stat(path, st, &handled);
  if (handled) {
#if PVZ2_ENABLE_STARTUP_PROFILER
    if (exact_startup_stat) {
      const u64 ticks = armGetSystemTick() - exact_stat_begin;
      const u64 hz = armGetSystemTickFreq();
      const unsigned long long ms = hz ? (unsigned long long)((ticks * 1000ULL) / hz) : 0;
      if (ms >= 25)
        debugPrintf("STARTUPPROF +%llums STAT-SLOW duration=%llums caller=+0x%lx route=direct result=%d path=%s\n",
                    pvz2_startup_profile_elapsed_ms(), ms,
                    (unsigned long)caller_off, direct, path ? path : "(null)");
    }
#endif
    return direct;
  }

  struct stat real;
  const int ret = stat_L(path, &real);
  if (ret == 0) {
    convert_stat(&real, st);
  }
#if PVZ2_ENABLE_STARTUP_PROFILER
  if (exact_startup_stat) {
    const u64 ticks = armGetSystemTick() - exact_stat_begin;
    const u64 hz = armGetSystemTickFreq();
    const unsigned long long ms = hz ? (unsigned long long)((ticks * 1000ULL) / hz) : 0;
    if (ms >= 25)
      debugPrintf("STARTUPPROF +%llums STAT-SLOW duration=%llums caller=+0x%lx route=newlib result=%d path=%s\n",
                  pvz2_startup_profile_elapsed_ms(), ms,
                  (unsigned long)caller_off, ret, path ? path : "(null)");
  }
#endif
  return ret;
}

int fstat_fake(int fd, struct bionic_stat *st) {
#if PVZ2_REFLOURISHED
  size_t rf_write_size = 0;
  if (rf_cdn_writefd_size(fd, &rf_write_size)) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0644;
    st->st_nlink = 1;
    st->st_size = (int64_t)rf_write_size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((rf_write_size + 511u) / 512u);
    return 0;
  }
  if (pvz2_rf_memfd_is_virtual(fd)) {
    size_t size = 0;
    if (!rf_cdn_memfd_snapshot(fd, NULL, &size, NULL)) { errno = EBADF; return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (int64_t)size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((size + 511u) / 512u);
    return 0;
  }
#endif
  struct stat real;
  const int ret = fstat(fd, &real);
  if (ret == 0)
    convert_stat(&real, st);
  return ret;
}

int lstat_fake(const char *path, struct bionic_stat *st) {
  return stat_fake(path, st);
}

// ---------------------------------------------------------------------------
// dirent conversion (bionic dirent64 layout)
// ---------------------------------------------------------------------------

struct bionic_dirent {
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[256];
};

/* Each DIR gets its own dirent buffer (see readdir_fake for why not __thread).
 * FakeDir is what opendir_fake hands the engine; dir_ok() validates it so a
 * stale/wild DIR* fails safe instead of faulting. */
#define FAKEDIR_MAGIC 0xD1E2C7A9u

typedef struct {
  uint32_t magic;
  DIR *d;
  struct bionic_dirent ent;
} FakeDir;

static FakeDir *dir_ok(void *p) {
  FakeDir *f = p;
  return (f && f->magic == FAKEDIR_MAGIC && f->d) ? f : NULL;
}

void *opendir_fake(const char *path) {
  char rbuf[600];
  path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path_would_crash_newlib(path)) return NULL;

  FILE_LOCK();
  DIR *d = opendir(path);            /* allocates a handle: must hold the lock */
  FILE_UNLOCK();
  if (!d) return NULL;

  FakeDir *f = calloc(1, sizeof(*f));
  if (!f) { FILE_LOCK(); closedir(d); FILE_UNLOCK(); return NULL; }
  f->magic = FAKEDIR_MAGIC;
  f->d = d;
  return f;
}

int closedir_fake(void *p) {
  FakeDir *f = dir_ok(p);
  if (!f) return -1;
  FILE_LOCK();
  int r = closedir(f->d);            /* releases a handle: must hold the lock */
  FILE_UNLOCK();
  f->d = NULL;
  f->magic = 0;                      /* poison: a later use fails dir_ok() */
  free(f);
  return r;
}


void *readdir_fake(void *dirp) {
  /* Per-DIR storage, NOT a shared static and NOT __thread.
   *
   * The original used one `static struct bionic_dirent` for all callers; the
   * engine calls readdir() from worker threads, so concurrent callers clobbered
   * each other's result. __thread is NOT an option here either: we hijack
   * TPIDR_EL0 for the engine's bionic TLS block, which is the same register the
   * AArch64 C TLS model uses -- a __thread variable would read/write into that
   * 0x400-byte block and corrupt the stack guard. So each DIR carries its own
   * dirent (see FakeDir), which is what POSIX per-DIR semantics want anyway. */
  FakeDir *fd = dir_ok(dirp);
  if (!fd) return NULL;

  FILE_LOCK();
  struct dirent *e = readdir(fd->d);     /* device layer: same lock as open/close */
  FILE_UNLOCK();

  if (!e)
    return NULL;
  memset(&fd->ent, 0, sizeof(fd->ent));
  fd->ent.d_ino = e->d_ino;
  fd->ent.d_reclen = sizeof(fd->ent);
  fd->ent.d_type = e->d_type;
  snprintf(fd->ent.d_name, sizeof(fd->ent.d_name), "%s", e->d_name);
  return &fd->ent;
}

// ---------------------------------------------------------------------------
// locale: ignore the locale argument and use the C locale versions
// ---------------------------------------------------------------------------

void *newlocale_fake(int mask, const char *locale, void *base) {
  (void)mask; (void)locale; (void)base;
  return (void *)1;
}

void freelocale_fake(void *loc) {
  (void)loc;
}

void *uselocale_fake(void *loc) {
  (void)loc;
  return (void *)1;
}

#define WRAP_ISW_L(fn) int fn##_l_fake(int wc, void *loc) { (void)loc; return fn(wc); }
WRAP_ISW_L(iswalpha)
WRAP_ISW_L(iswblank)
WRAP_ISW_L(iswcntrl)
WRAP_ISW_L(iswdigit)
WRAP_ISW_L(iswlower)
WRAP_ISW_L(iswprint)
WRAP_ISW_L(iswpunct)
WRAP_ISW_L(iswspace)
WRAP_ISW_L(iswupper)
WRAP_ISW_L(iswxdigit)
WRAP_ISW_L(towlower)
WRAP_ISW_L(towupper)

int strcoll_l_fake(const char *a, const char *b, void *loc) {
  (void)loc;
  return strcoll(a, b);
}

size_t strxfrm_l_fake(char *dst, const char *src, size_t n, void *loc) {
  (void)loc;
  return strxfrm(dst, src, n);
}

size_t strftime_l_fake(char *s, size_t max, const char *fmt, const void *tm, void *loc) {
  (void)loc;
  return strftime(s, max, fmt, (const struct tm *)tm);
}

long double strtold_l_fake(const char *s, char **end, void *loc) {
  (void)loc;
  return strtold(s, end);
}

long long strtoll_l_fake(const char *s, char **end, int base, void *loc) {
  (void)loc;
  return strtoll(s, end, base);
}

unsigned long long strtoull_l_fake(const char *s, char **end, int base, void *loc) {
  (void)loc;
  return strtoull(s, end, base);
}

int wcscoll_l_fake(const wchar_t *a, const wchar_t *b, void *loc) {
  (void)loc;
  return wcscoll(a, b);
}

size_t wcsxfrm_l_fake(wchar_t *dst, const wchar_t *src, size_t n, void *loc) {
  (void)loc;
  return wcsxfrm(dst, src, n);
}

size_t mbsnrtowcs_fake(wchar_t *dst, const char **src, size_t nms, size_t len, void *ps) {
  (void)ps;
  // ascii-ish naive conversion
  size_t i = 0;
  const char *s = *src;
  while (i < nms && s[i] && (!dst || i < len)) {
    if (dst) dst[i] = (unsigned char)s[i];
    i++;
  }
  if (dst && i < len) {
    dst[i] = 0;
    *src = NULL;
  }
  return i;
}

size_t wcsnrtombs_fake(char *dst, const wchar_t **src, size_t nwc, size_t len, void *ps) {
  (void)ps;
  size_t i = 0;
  const wchar_t *s = *src;
  while (i < nwc && s[i] && (!dst || i < len)) {
    if (dst) dst[i] = (char)s[i];
    i++;
  }
  if (dst && i < len) {
    dst[i] = 0;
    *src = NULL;
  }
  return i;
}

// ---------------------------------------------------------------------------
// memory
// ---------------------------------------------------------------------------

int posix_memalign_fake(void **out, size_t align, size_t size) {
  void *p = memalign(align, size);
  if (!p)
    return ENOMEM;
  *out = p;
  return 0;
}

// ---------------------------------------------------------------------------
// filesystem odds and ends
// ---------------------------------------------------------------------------

char *realpath_fake(const char *path, char *resolved) {
  if (!resolved)
    resolved = pvz2_heap_malloc(0x1000);
  strcpy(resolved, path);
  return resolved;
}

int strerror_r_fake(int err, char *buf, size_t len) {
  snprintf(buf, len, "%s", strerror(err));
  return 0;
}

int statvfs_fake(const char *path, void *buf) {
  (void)path;
  memset(buf, 0, 0x70);
  return 0;
}

// ---------------------------------------------------------------------------
// stdio over the fake bionic __sF (stdin/stdout/stderr)
// libc++_shared initializes std::cout/cerr against &__sF[1]/&__sF[2];
// these wrappers absorb accesses to those fake FILEs and forward the rest
// ---------------------------------------------------------------------------

uint8_t fake_sF[3][0x100]; // referenced by imports.c too

static int is_fake_file(const void *f) {
  const uint8_t *p = f;
  const uint8_t *base = (const uint8_t *)fake_sF;
  return p >= base && p < base + sizeof(fake_sF);
}

#if PVZ2_REFLOURISHED
#define RF_CDN_BUFFERED_FILE_MAGIC 0x524643444e425746ULL /* "RFCDNBWF" */
#define RF_CDN_BUFFERED_MAX_FILE RF_CDN_TRANSIENT_MAX_FILE

typedef struct {
  uint64_t magic;
  char path[RF_CDN_MEMFD_PATH_LEN];
  uint8_t *data;
  size_t size;
  size_t capacity;
  size_t pos;
  int error;
  int eof;
  int append;
  int dirty;
  int transient;
} RfCdnBufferedFile;

static RfCdnBufferedFile *rf_cdn_buffered_file(FILE *f) {
  if (!f) return NULL;
  RfCdnBufferedFile *bf = (RfCdnBufferedFile *)f;
  return bf->magic == RF_CDN_BUFFERED_FILE_MAGIC ? bf : NULL;
}

static int rf_cdn_buffered_path_key(const char *path, char *key, size_t key_size,
                                      int *transient_out) {
  if (transient_out) *transient_out = 0;
  if (rf_cdn_mem_path_key(path, key, key_size)) return 1;
  if (rf_cdn_transient_path_key(path, key, key_size)) {
    if (transient_out) *transient_out = 1;
    return 1;
  }
  return 0;
}

static int rf_cdn_buffered_reserve(RfCdnBufferedFile *bf, size_t need) {
  if (!bf || need > RF_CDN_BUFFERED_MAX_FILE) return 0;
  if (need <= bf->capacity) return 1;
  size_t cap = bf->capacity ? bf->capacity : 4096u;
  while (cap < need) {
    const size_t next = bf->transient ? cap * 2u :
        (cap < (1024u * 1024u) ? cap * 2u : cap + 1024u * 1024u);
    if (next <= cap || next > RF_CDN_BUFFERED_MAX_FILE) {
      cap = RF_CDN_BUFFERED_MAX_FILE;
      break;
    }
    cap = next;
  }
  if (cap < need) return 0;
  uint8_t *grown = realloc(bf->data, cap);
  if (!grown) return 0;
  bf->data = grown;
  bf->capacity = cap;
  return 1;
}

static int rf_cdn_buffered_commit(RfCdnBufferedFile *bf) {
  if (!bf || bf->magic != RF_CDN_BUFFERED_FILE_MAGIC || bf->error) return -1;
  if (!bf->dirty) return 0;
  if (bf->transient) return 0; /* published atomically when writer closes */
  const u64 begin = armGetSystemTick();
  ensure_write_parent_dirs(bf->path);
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs || strncmp(bf->path, "sdmc:", 5)) { bf->error = 1; return -1; }
  const char *fsp = bf->path + 5;
  (void)fsFsCreateFile(fs, fsp, 0, 0);
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, fsp, FsOpenMode_Write | FsOpenMode_Append, &file))) {
    bf->error = 1;
    return -1;
  }
  int ok = R_SUCCEEDED(fsFileSetSize(&file, (s64)bf->size));
  if (ok && bf->size)
    ok = R_SUCCEEDED(fsFileWrite(&file, 0, bf->data, (u64)bf->size,
                                 FsWriteOption_None));
  /* v22: fflush/fclose do not imply fsync. fsFileWrite has transferred the
   * exact bytes into Horizon's filesystem service; avoid an extra physical SD
   * durability barrier unless native code explicitly calls fsync(). */
  fsFileClose(&file);
  const u64 elapsed = armGetSystemTick() - begin;
  __atomic_fetch_add(&g_rf_cdn_commit_ticks, elapsed, __ATOMIC_RELAXED);
  if (!ok) { bf->error = 1; errno = EIO; return -1; }
  __atomic_fetch_add(&g_rf_cdn_buffered_commits, 1ULL, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_rf_cdn_buffered_commit_bytes,
                     (unsigned long long)bf->size, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_rf_cdn_stdio_commits, 1ULL, __ATOMIC_RELAXED);
  bf->dirty = 0;
  return 0;
}

static int rf_cdn_buffered_truncate_real(const char *path) {
  ensure_write_parent_dirs(path);
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs || !path || strncmp(path, "sdmc:", 5)) return 0;
  const char *fsp = path + 5;
  (void)fsFsCreateFile(fs, fsp, 0, 0);
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, fsp, FsOpenMode_Write | FsOpenMode_Append, &file)))
    return 0;
  const int ok = R_SUCCEEDED(fsFileSetSize(&file, 0));
  fsFileClose(&file);
  return ok;
}

static FILE *rf_cdn_buffered_open(const char *path, const char *mode) {
  if (!path || !mode || strchr(mode, '+')) return NULL;
  const int write_mode = mode[0] == 'w';
  const int append_mode = mode[0] == 'a';
  if (!write_mode && !append_mode) return NULL;
  char key[RF_CDN_MEMFD_PATH_LEN];
  int transient = 0;
  if (!rf_cdn_buffered_path_key(path, key, sizeof(key), &transient)) return NULL;
  if (transient && append_mode) return NULL;
  if (write_mode && !transient && !rf_cdn_buffered_truncate_real(key)) return NULL;

  RfCdnBufferedFile *bf = calloc(1, sizeof(*bf));
  if (!bf) return NULL;
  bf->magic = RF_CDN_BUFFERED_FILE_MAGIC;
  bf->append = append_mode;
  bf->dirty = 0;
  bf->transient = transient;
  snprintf(bf->path, sizeof(bf->path), "%s", key);
  rf_cdn_cache_invalidate_path(key);

  if (append_mode) {
    size_t existing_size = 0;
    int64_t modified = 0;
    if (rf_cdn_real_metadata(key, &existing_size, &modified)) {
      (void)modified;
      if (existing_size > RF_CDN_BUFFERED_MAX_FILE ||
          !rf_cdn_buffered_reserve(bf, existing_size)) {
        free(bf);
        return NULL;
      }
      uint8_t *existing = rf_cdn_read_real_file(key, existing_size);
      if (!existing) { free(bf->data); free(bf); return NULL; }
      memcpy(bf->data, existing, existing_size);
      free(existing);
      bf->size = existing_size;
      bf->pos = existing_size;
    }
  }
  return (FILE *)bf;
}

static size_t rf_cdn_buffered_write(RfCdnBufferedFile *bf, const void *ptr,
                                    size_t size, size_t n) {
  if (!bf || !ptr || !size || !n || bf->error) return 0;
  if (n > SIZE_MAX / size) { bf->error = 1; errno = EOVERFLOW; return 0; }
  const size_t bytes = size * n;
  /* ISO C append mode writes each operation at EOF even if the caller sought
   * elsewhere in between. Keep that contract for RF's buffered extractor. */
  if (bf->append) bf->pos = bf->size;
  if (bf->pos > RF_CDN_BUFFERED_MAX_FILE ||
      bytes > RF_CDN_BUFFERED_MAX_FILE - bf->pos ||
      !rf_cdn_buffered_reserve(bf, bf->pos + bytes)) {
    bf->error = 1;
    errno = ENOSPC;
    return 0;
  }
  if (bf->pos > bf->size)
    memset(bf->data + bf->size, 0, bf->pos - bf->size);
  memcpy(bf->data + bf->pos, ptr, bytes);
  bf->pos += bytes;
  if (bf->pos > bf->size) bf->size = bf->pos;
  bf->dirty = 1;
  bf->eof = 0;
  return n;
}

static int rf_cdn_buffered_seek(RfCdnBufferedFile *bf, int64_t off, int whence) {
  if (!bf || bf->error) return -1;
  int64_t base = 0;
  if (whence == SEEK_SET) base = 0;
  else if (whence == SEEK_CUR) base = (int64_t)bf->pos;
  else if (whence == SEEK_END) base = (int64_t)bf->size;
  else { errno = EINVAL; return -1; }
  const int64_t next = base + off;
  if (next < 0 || (uint64_t)next > RF_CDN_BUFFERED_MAX_FILE) {
    errno = EINVAL;
    return -1;
  }
  bf->pos = (size_t)next;
  bf->eof = 0;
  return 0;
}

static int rf_cdn_buffered_vprintf(RfCdnBufferedFile *bf, const char *fmt,
                                   va_list va) {
  if (!bf || !fmt) return -1;
  char stack[1024];
  va_list first;
  va_copy(first, va);
  const int needed = vsnprintf(stack, sizeof(stack), fmt, first);
  va_end(first);
  if (needed < 0) { bf->error = 1; return -1; }
  if ((size_t)needed < sizeof(stack)) {
    return rf_cdn_buffered_write(bf, stack, 1, (size_t)needed) ==
        (size_t)needed ? needed : -1;
  }
  char *heap = malloc((size_t)needed + 1u);
  if (!heap) { bf->error = 1; errno = ENOMEM; return -1; }
  va_list second;
  va_copy(second, va);
  const int wrote = vsnprintf(heap, (size_t)needed + 1u, fmt, second);
  va_end(second);
  int rc = -1;
  if (wrote == needed &&
      rf_cdn_buffered_write(bf, heap, 1, (size_t)needed) == (size_t)needed)
    rc = needed;
  free(heap);
  return rc;
}

static int rf_cdn_buffered_close(RfCdnBufferedFile *bf) {
  if (!bf) return EOF;
  int rc = 0;
  int published = 0;
  if (bf->transient && !bf->error && bf->data) {
    published = rf_cdn_cache_publish_transient_take(bf->path, bf->data, bf->size);
    if (!published) {
      /* Memory-pressure fallback: preserve exact file semantics by committing
       * the temporary file normally rather than pretending success. */
      bf->transient = 0;
      rc = rf_cdn_buffered_commit(bf);
    }
  } else {
    rc = rf_cdn_buffered_commit(bf);
  }
  bf->magic = 0;
  if (!published) free(bf->data);
  bf->data = NULL;
  free(bf);
  return rc == 0 ? 0 : EOF;
}
#endif

/* Android's notification-channel shim prints this status line even though
 * Switch has no notification manager.  AndroidNotification is already a
 * no-op in pvz2_upcall_args(); keep this platform-only diagnostic from
 * polluting the runtime log while preserving all other stdio output. */
static int is_switch_notification_status(const char *s) {
  static const char warning[] = "SharedNotificationManagerRequired";
  const size_t warning_len = sizeof(warning) - 1;
  if (!s) return 0;
  while (*s && isspace((unsigned char)*s)) ++s;
  if (strncmp(s, warning, warning_len) != 0) return 0;
  s += warning_len;
  while (*s && isspace((unsigned char)*s)) ++s;
  return *s == '\0';
}

static void emit_stdio_log(const char *s) {
  if (!is_switch_notification_status(s))
    debugPrintf("stdio: %s", s ? s : "(null)");
}

size_t fwrite_fake(const void *ptr, size_t size, size_t n, FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_write(rf_bf, ptr, size, n);
#endif
  if (is_fake_file(f)) {
#if DEBUG_LOG
    static char buf[0x400];
    const size_t total = size * n < sizeof(buf) - 1 ? size * n : sizeof(buf) - 1;
    memcpy(buf, ptr, total);
    buf[total] = '\0';
    emit_stdio_log(buf);
#endif
    return n;
  }
  return fwrite(ptr, size, n, f);
}

// Optional I/O timing instrumentation. Sampling the clock around every read is
// measurable hot-path work, so normal builds compile it out.

// libnx's gettimeofday resolves to the time service at ~1-second granularity
// (sub-second often 0). The engine measures its per-frame delta with it, so a
// coarse clock makes motion freeze then lurch once per second. Back it with the
// fine-grained monotonic clock, seeded once from wall-clock so the absolute
// value stays approximately correct.
static int64_t g_tod_wall_base_us = 0;
static u64 g_tod_tick_base = 0;
/* 0 = not seeded, 1 = one thread is seeding, 2 = published.  gettimeofday can
 * be called from multiple native workers during startup; make the wall/tick
 * pair a genuine one-time snapshot rather than letting two initializers race. */
static volatile int g_tod_seed_state = 0;

/* Android exposes its monotonic clock through a vDSO-style fast path.  Routing
 * every bionic CLOCK_MONOTONIC query through newlib is unnecessary overhead in
 * animation/resource code.  Horizon already exposes the architectural system
 * counter directly, which is exactly what startup_trace uses. */
static int monotonic_timespec_fast(struct timespec *ts) {
  if (!ts) return 0;
  const u64 hz = armGetSystemTickFreq();
  const u64 tick = armGetSystemTick();
  if (!hz) return clock_gettime(CLOCK_MONOTONIC, ts);
  const u64 sec = tick / hz;
  const u64 rem = tick - sec * hz;
  ts->tv_sec = (time_t)sec;
  ts->tv_nsec = (long)((rem * 1000000000ULL) / hz);
  return 0;
}

int gettimeofday_fake(struct timeval *tv, void *tz) {
  (void)tz;
  if (!tv) return 0;
  const u64 hz = armGetSystemTickFreq();
  const u64 tick = armGetSystemTick();
  if (__atomic_load_n(&g_tod_seed_state, __ATOMIC_ACQUIRE) != 2) {
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_tod_seed_state, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      struct timespec real;
      clock_gettime(CLOCK_REALTIME, &real);
      const int64_t wall =
          (int64_t)real.tv_sec * 1000000LL + real.tv_nsec / 1000;
      g_tod_tick_base = tick;
      g_tod_wall_base_us = wall;
      __atomic_store_n(&g_tod_seed_state, 2, __ATOMIC_RELEASE);
    } else {
      while (__atomic_load_n(&g_tod_seed_state, __ATOMIC_ACQUIRE) != 2)
        __asm__ volatile("yield" ::: "memory");
    }
  }
  if (!hz) {
    struct timespec real;
    clock_gettime(CLOCK_REALTIME, &real);
    tv->tv_sec = real.tv_sec;
    tv->tv_usec = real.tv_nsec / 1000;
    return 0;
  }
  const u64 base_tick = g_tod_tick_base;
  const u64 delta = tick - base_tick;
  const u64 sec = delta / hz;
  const u64 rem = delta - sec * hz;
  const int64_t wall_base = g_tod_wall_base_us;
  const int64_t now_us = wall_base + (int64_t)sec * 1000000LL +
                         (int64_t)((rem * 1000000ULL) / hz);
  tv->tv_sec = (time_t)(now_us / 1000000LL);
  tv->tv_usec = (long)(now_us % 1000000LL);
  return 0;
}

// Android/bionic and newlib disagree on CLOCK_* ids: bionic CLOCK_MONOTONIC == 1
// but newlib's 1 is CLOCK_REALTIME (newlib CLOCK_MONOTONIC == 4). The engine and
// BASS were built against bionic and pass bionic ids, so forwarding them raw
// handed them the coarse REALTIME clock when they asked for the fine-grained
// MONOTONIC one -- quantizing the engine's per-frame delta (juddery pacing) and
// scrambling BASS's update-thread timing. Translate ids here.
int clock_gettime_fake(int bionic_clk, struct timespec *ts) {
  /* All of these bionic clocks are monotonic/boot clocks for the game's
   * purposes and can use the architectural counter with no service/libc hop. */
  if (bionic_clk == 1 || bionic_clk == 4 || bionic_clk == 6 || bionic_clk == 7)
    return monotonic_timespec_fast(ts);

  clockid_t clk;
  switch (bionic_clk) {
    case 0: clk = CLOCK_REALTIME;  break; // bionic CLOCK_REALTIME
#ifdef CLOCK_PROCESS_CPUTIME_ID
    case 2: clk = CLOCK_PROCESS_CPUTIME_ID; break;
#endif
#ifdef CLOCK_THREAD_CPUTIME_ID
    case 3: clk = CLOCK_THREAD_CPUTIME_ID; break;
#endif
    case 5: clk = CLOCK_REALTIME;  break; // REALTIME_COARSE
    default: return monotonic_timespec_fast(ts);
  }
  return clock_gettime(clk, ts);
}

size_t fread_fake(void *ptr, size_t size, size_t n, FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { rf_bf->eof = 1; return 0; }
#endif
  if (is_fake_file(f))
    return 0;
  const int fd = fileno(f);
  StartupIoFile *entry = startup_io_file_for_fd(fd);
  const u64 begin = entry ? armGetSystemTick() : 0;
  const size_t result = fread(ptr, size, n, f);
  if (entry) {
    __atomic_fetch_add(&entry->fread_calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->fread_bytes,
                       (unsigned long long)(result * size), __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->fread_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
  }
  return result;
}

int fputc_fake(int c, FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { const unsigned char ch = (unsigned char)c; return rf_cdn_buffered_write(rf_bf, &ch, 1, 1) == 1 ? c : EOF; }
#endif
  if (is_fake_file(f))
    return c;
  return fputc(c, f);
}

int fputs_fake(const char *s, FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) {
    const size_t len = s ? strlen(s) : 0;
    return (!len || rf_cdn_buffered_write(rf_bf, s, 1, len) == len) ? 0 : EOF;
  }
#endif
  if (is_fake_file(f)) {
    emit_stdio_log(s);
    return 0;
  }
  return fputs(s, f);
}

/* Never send the title's worker-thread stdout through libnx's console
 * renderer: ConsoleSwRenderer_drawChar re-enters VI and is not thread-safe. */
int vprintf_fake(const char *fmt, va_list va) {
  char buf[0x800];
  int ret = vsnprintf(buf, sizeof(buf), fmt, va);
  emit_stdio_log(buf);
  return ret;
}

int printf_fake(const char *fmt, ...) {
  va_list va;
  va_start(va, fmt);
  int ret = vprintf_fake(fmt, va);
  va_end(va);
  return ret;
}

int puts_fake(const char *s) {
  emit_stdio_log(s);
  return 0;
}

/* ---------------------------------------------------------------------------
 * The engine's libc++ wires std::cout/cerr/clog to &__sF[n] -- which for us is
 * `fake_sF`, a plain byte buffer, NOT a newlib FILE. Any libc function handed
 * one of those would parse our buffer as a real FILE and dereference garbage
 * (the _write function pointer, the fd, the buffer pointers). These were still
 * mapped straight to newlib:
 *
 *   vfprintf setvbuf rewind getc fseeko ftello clearerr fileno
 *
 * fileno was the nastiest: it would return a garbage fd read out of our buffer,
 * and a subsequent close(fd) on that value corrupts newlib's handle table --
 * the very failure this port has been chasing. Route them all through the
 * is_fake_file() check; real FILEs still get the real implementation.
 * ------------------------------------------------------------------------- */

int setvbuf_fake(FILE *f, char *buf, int mode, size_t size) {
#if PVZ2_REFLOURISHED
  if (rf_cdn_buffered_file(f)) return 0;
#endif
  if (is_fake_file(f)) return 0;          /* nothing to buffer */
  return setvbuf(f, buf, mode, size);
}

void rewind_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { (void)rf_cdn_buffered_seek(rf_bf, 0, SEEK_SET); return; }
#endif
  if (is_fake_file(f)) return;
  rewind(f);
}

int fseeko_fake(FILE *f, off_t off, int whence) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_seek(rf_bf, (int64_t)off, whence);
#endif
  if (is_fake_file(f)) return -1;
  StartupIoFile *entry = startup_io_file_for_fd(fileno(f));
  const u64 begin = entry ? armGetSystemTick() : 0;
  const int result = fseeko(f, off, whence);
  if (entry) {
    __atomic_fetch_add(&entry->seek_calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->seek_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
  }
  return result;
}

off_t ftello_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return (off_t)rf_bf->pos;
#endif
  if (is_fake_file(f)) return -1;
  return ftello(f);
}

void clearerr_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { rf_bf->error = 0; rf_bf->eof = 0; return; }
#endif
  if (is_fake_file(f)) return;
  clearerr(f);
}


int fflush_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_commit(rf_bf);
#endif
  if (is_fake_file(f) || f == NULL)
    return 0;
  return fflush(f);
}

int fclose_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_close(rf_bf);
#endif
  if (is_fake_file(f))
    return 0;
#if PVZ2_REFLOURISHED
  const int rf_memfd = rf_cdn_memstream_lookup(f, 1);
  if (rf_memfd >= 0) {
    const int rc = fclose(f);
    (void)close_fake(rf_memfd);
    return rc;
  }
#endif
  const int fd = fileno(f);
  startup_io_unregister_fd(fd);
  return fclose_L(f);
}

int ferror_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_bf->error != 0;
#endif
  if (is_fake_file(f))
    return 0;
  return ferror(f);
}

int fileno_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  if (rf_cdn_buffered_file(f)) { errno = EBADF; return -1; }
#endif
  if (is_fake_file(f))
    return ((const uint8_t *)f - &fake_sF[0][0]) / 0x100;
#if PVZ2_REFLOURISHED
  const int rf_memfd = rf_cdn_memstream_lookup(f, 0);
  if (rf_memfd >= 0) return rf_memfd;
#endif
  return fileno(f);
}

int fprintf_fake(FILE *f, const char *fmt, ...) {
  va_list va;
  va_start(va, fmt);
  int ret;
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { ret = rf_cdn_buffered_vprintf(rf_bf, fmt, va); va_end(va); return ret; }
#endif
  if (is_fake_file(f)) {
#if DEBUG_LOG
    static char buf[0x400];
    ret = vsnprintf(buf, sizeof(buf), fmt, va);
    emit_stdio_log(buf);
#else
    ret = 0;
#endif
  } else {
    ret = vfprintf(f, fmt, va);
  }
  va_end(va);
  return ret;
}

int vfprintf_fake(FILE *f, const char *fmt, va_list va) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_vprintf(rf_bf, fmt, va);
#endif
  if (is_fake_file(f)) {
#if DEBUG_LOG
    char buf[0x400];   /* was `static` -- shared across engine worker threads */
    int ret = vsnprintf(buf, sizeof(buf), fmt, va);
    emit_stdio_log(buf);
    return ret;
#else
    return 0;
#endif
  }
  return vfprintf(f, fmt, va);
}

int fseek_fake(FILE *f, long off, int whence) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_cdn_buffered_seek(rf_bf, (int64_t)off, whence);
#endif
  if (is_fake_file(f))
    return -1;
  StartupIoFile *entry = startup_io_file_for_fd(fileno(f));
  const u64 begin = entry ? armGetSystemTick() : 0;
  const int result = fseek(f, off, whence);
  if (entry) {
    __atomic_fetch_add(&entry->seek_calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&entry->seek_ticks, armGetSystemTick() - begin,
                       __ATOMIC_RELAXED);
  }
  return result;
}

int getc_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { rf_bf->eof = 1; return EOF; }
#endif
  if (is_fake_file(f))
    return -1; // EOF
  return getc(f);
}

int ungetc_fake(int c, FILE *f) {
#if PVZ2_REFLOURISHED
  if (rf_cdn_buffered_file(f)) return EOF;
#endif
  if (is_fake_file(f))
    return -1;
  return ungetc(c, f);
}

void setbuf_fake(FILE *f, char *buf) {
#if PVZ2_REFLOURISHED
  if (rf_cdn_buffered_file(f)) return;
#endif
  if (is_fake_file(f))
    return;
  setbuf(f, buf);
}

// The game reads small config and score files through these.
// fopen_fake hands back a real newlib FILE*, so the only special case is the
// trio of fake std streams, which never carry readable content.
long ftell_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return (long)rf_bf->pos;
#endif
  if (is_fake_file(f))
    return -1;
  return ftell(f);
}

int feof_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) return rf_bf->eof;
#endif
  if (is_fake_file(f))
    return 1; // a fake stream is always "at end" for read loops
  return feof(f);
}

int fgetc_fake(FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { rf_bf->eof = 1; return EOF; }
#endif
  if (is_fake_file(f))
    return -1; // EOF
  return fgetc(f);
}

char *fgets_fake(char *s, int n, FILE *f) {
#if PVZ2_REFLOURISHED
  RfCdnBufferedFile *rf_bf = rf_cdn_buffered_file(f);
  if (rf_bf) { rf_bf->eof = 1; return NULL; }
#endif
  if (is_fake_file(f))
    return NULL;
  return fgets(s, n, f);
}

int fscanf_fake(FILE *f, const char *fmt, ...) {
#if PVZ2_REFLOURISHED
  if (rf_cdn_buffered_file(f)) return EOF;
#endif
  va_list va;
  va_start(va, fmt);
  int ret;
  if (is_fake_file(f))
    ret = -1; // EOF: nothing to parse from a std stream
  else
    ret = vfscanf(f, fmt, va);
  va_end(va);
  return ret;
}

// ---------------------------------------------------------------------------
// AAsset emulation: serve "APK assets" from the encrypted OBB, falling back
// to loose files in the game directory.
// ---------------------------------------------------------------------------

#define ASSET_MAGIC 0xA55E7A11u   /* "ASSETALL" -- validates AAsset* handles */

typedef struct {
  uint32_t magic;  // ASSET_MAGIC while live; anything else => wild/stale pointer
  uint8_t *mem;    // decoded/read-only buffer (NULL for a loose-file asset)
  size_t size;
  size_t pos;
  FILE *f;         // loose-file backing (NULL for a memory asset)
  uintptr_t obb_hot_token; /* nonzero when mem is borrowed from OBB hot cache */
} Asset;

/* Validate an AAsset* handed back by the engine. Returns NULL if the pointer is
 * not one of ours (wild/garbage), so every AAsset_* entry point can fail safe
 * instead of dereferencing junk. */
static Asset *asset_ok(void *p) {
  Asset *a = p;
  return (a && a->magic == ASSET_MAGIC) ? a : NULL;
}

void *AAssetManager_fromJava_fake(void *env, void *mgr) {
  (void)env; (void)mgr;
  return (void *)1; // any non-NULL token
}

// --- asset path resolution -------------------------------------------------
// The engine asks for paths relative to the Android assets/ root, e.g.
// "data/shaders/gles2/x.fx". We map those onto the extracted files under the
// game directory, trying each ASSET_ROOTS prefix ("assets" first, since that's
// where an unpacked APK puts them). Using an absolute base makes this immune to
// the process working directory.

/* MUST be an absolute device path. Every path we hand newlib is anchored to
 * this, and a colon-less path makes newlib's FindDevice() fall back to an unset
 * default device -> devoptab_list[dev] == NULL -> Data Abort in _open_r. */
static char g_asset_base[512] = DATA_DIR;   /* DATA_DIR */

void set_asset_base(const char *dir) {
  if (!dir || !*dir) return;
  strncpy(g_asset_base, dir, sizeof(g_asset_base) - 1);
  g_asset_base[sizeof(g_asset_base) - 1] = 0;
  size_t n = strlen(g_asset_base);
  while (n > 1 && g_asset_base[n - 1] == '/') g_asset_base[--n] = 0; // drop trailing '/'
  debugPrintf("asset base = %s\n", g_asset_base);
}

static int file_exists(const char *p) {
  /* MUST guard: this is called in a loop from resolve_asset_path() on paths
   * built from the asset roots. A path that resolves to a bare device root
   * ("sdmc:", "sdmc:/switch") makes newlib's _stat_r null-deref its devoptab
   * (Data Abort at devoptab->stat, +0x40) instead of returning an error. */
  if (path_would_crash_newlib(p)) return 0;

  /* These probes are extremely common while AssetManager resolves packaged
   * files.  Going through newlib stat() takes the global fd/devoptab path and
   * was needlessly serialising resource workers.  For sdmc paths ask fs-srv
   * directly; this is the same filesystem backing newlib, but without its fd
   * table or g_file_lock.  Keep newlib as the fallback for romfs/relative
   * paths so behaviour outside the installed data root is unchanged. */
  if (!strncmp(p, "sdmc:", 5)) {
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (fs) {
      FsDirEntryType type;
      const Result rc = fsFsGetEntryType(fs, p + 5, &type);
      return R_SUCCEEDED(rc) && type != FsDirEntryType_Dir;
    }
  }
  struct stat st;
  return stat_L(p, &st) == 0 && S_ISREG(st.st_mode);
}

int resolve_asset_path(const char *rel, char *out, size_t out_size) {
  if (!rel || !out || out_size == 0) return 0;
  while (rel[0] == '.' && rel[1] == '/') rel += 2;          // strip leading "./"

  if (rel[0] == '/' || strchr(rel, ':')) {                  // already a host path
    if (file_exists(rel)) { snprintf(out, out_size, "%s", rel); return 1; }
    return 0;
  }

  static const char *roots[] = ASSET_ROOTS;
  const int nroots = (int)(sizeof(roots) / sizeof(roots[0]));
  for (int i = 0; i < nroots; i++) {
    if (strcmp(roots[i], ".") == 0)
      snprintf(out, out_size, "%s/%s", g_asset_base, rel);
    else
      snprintf(out, out_size, "%s/%s/%s", g_asset_base, roots[i], rel);
    if (file_exists(out)) return 1;

    /* Horizon is case-sensitive; Android's asset namespace is not. */
    if (!strncmp(rel, "packages/", 9)) {
      char variant[600];
      if (strcmp(roots[i], ".") == 0)
        snprintf(variant, sizeof(variant), "%s/Packages/%s",
                 g_asset_base, rel + 9);
      else
        snprintf(variant, sizeof(variant), "%s/%s/Packages/%s",
                 g_asset_base, roots[i], rel + 9);
      if (file_exists(variant)) {
        snprintf(out, out_size, "%s", variant);
        return 1;
      }
    }
  }
  return 0;
}

int resolve_asset_file_info(const char *rel, char *out, size_t out_size,
                            uint64_t *size_out) {
  if (size_out) *size_out = 0;
  if (!resolve_asset_path(rel, out, out_size)) return 0;

  if (!strncmp(out, "sdmc:", 5)) {
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (!fs) return 0;
    FsFile file;
    if (R_FAILED(fsFsOpenFile(fs, out + 5, FsOpenMode_Read, &file))) return 0;
    s64 signed_size = 0;
    const Result rc = fsFileGetSize(&file, &signed_size);
    fsFileClose(&file);
    if (R_FAILED(rc) || signed_size < 0) return 0;
    if (size_out) *size_out = (uint64_t)signed_size;
    return 1;
  }

  struct stat st;
  if (stat_L(out, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return 0;
  if (size_out) *size_out = (uint64_t)st.st_size;
  return 1;
}

// Redirect an absolute, root-relative data path (e.g. "/fusion.registry") into
// the game directory. Leaves alone: non-absolute paths, anything already
// carrying a device ("sdmc:/..."), and real pseudo-paths (/proc, /dev, /sys)
// which must keep their original meaning.
static const char *remap_data_path(const char *path, char *buf, size_t bufsz) {
  if (!path) return path;

  if (!strncmp(path, "ASSET:", 6)) {
    path += 6;
    if (strcmp(path, "main.pak") == 0)
      snprintf(buf, bufsz, DATA_DIR "/" OBB_NAME);
    else if (strchr(path, ':'))
      return path;
    else if (path[0] == '/')
      snprintf(buf, bufsz, "%s%s", g_asset_base, path);
    else if (resolve_asset_path(path, buf, bufsz))
      return buf;
    else
      snprintf(buf, bufsz, "%s/assets/%s", g_asset_base, path);
    return buf;
  }

  /* Pseudo-filesystems the engine probes: leave alone (handled/failed above). */
  if (!strncmp(path, "/proc", 5) || !strncmp(path, "/dev", 4) ||
      !strncmp(path, "/sys", 4))
    return path;

  /* Android's /No_Backup is this port's one persistent-data directory.
   * tar.full additionally needs Linux unlink-on-open semantics; map its one
   * logical name onto a rotating physical generation. */
  if (!strcmp(path, CDN_TAR_FULL_ANDROID)) {
    const unsigned generation = cdn_tar_full_generation_load();
    snprintf(buf, bufsz, DATA_DIR CDN_TAR_FULL_ANDROID ".pvz2.%u", generation);
    return buf;
  }
  if (!strcmp(path, "/No_Backup") || !strncmp(path, "/No_Backup/", 11)) {
    snprintf(buf, bufsz, DATA_DIR "%s", path);
    return buf;
  }

  /* Already has a device prefix ("sdmc:/...", "romfs:/..."): use as-is. */
  if (strchr(path, ':'))
    return path;

  /* CRITICAL: never hand newlib a path with NO device prefix.
   * newlib's FindDevice() falls back to the DEFAULT device for a colon-less
   * path; in this environment that slot is unset, so devoptab_list[dev] is NULL
   * and _open_r faults dereferencing ->open_r (+0x10) instead of returning
   * ENOENT. The engine opens plenty of bare relative names ("events.data",
   * common relative names and cache paths. Anchor every one of
   * them under the game directory so the path always carries "sdmc:". */
  if (path[0] == '/')
    snprintf(buf, bufsz, "%s%s", g_asset_base, path);        /* "/foo" -> base + "/foo" */
  else
    snprintf(buf, bufsz, "%s/%s", g_asset_base, path);       /* "foo"  -> base + "/foo" */
  return buf;
}

int rename_fake(const char *oldp, const char *newp) {
  char a[600], b[600];
  const char *rold = remap_data_path(oldp, a, sizeof a);
  const char *rnew = remap_data_path(newp, b, sizeof b);
  if (path_would_crash_newlib(rold) || path_would_crash_newlib(rnew)) return -1;
#if PVZ2_REFLOURISHED
  rf_cdn_cache_invalidate_path(rold);
  rf_cdn_cache_invalidate_path(rnew);
#endif
  FILE_LOCK();                       /* device-layer op: same lock as open/close */
  if (path_is_local_profiles(rnew) && strcmp(rold, rnew))
    backup_local_profiles_locked();
  int rc = rename(rold, rnew);
  if (rc != 0) {
    // Switch fsdev (FAT32/exFAT) rename fails if the destination already
    // exists, unlike POSIX which atomically replaces it. The game's saves rely
    // on write-tmp-then-rename-over-the-old-file, so without this every save
    // after the first silently fails. Remove the old file and retry.
    remove(rnew);
    rc = rename(rold, rnew);
  }
  FILE_UNLOCK();
  if (PVZ2_ENABLE_VERBOSE_RUNTIME_LOG || rc != 0 ||
      path_is_local_profiles(rnew) || path_is_java_properties(rnew))
    debugPrintf("rename(%s -> %s) -> %d\n", rold, rnew, rc);
  return rc;
}

/* The HTTP payload is authoritative, but doing a
 * full synchronous install inside http_complete() stalled curl for 5-28 s per
 * archive and made main.tar hit its 30 s timeout. Queue only the two packages
 * Arena needs (main + levels_joust), let the whole CDN HTTP batch drain, then
 * install. main.tar is filtered to Arena/Joust configuration; levels_joust is
 * filtered to levels/joust/. This keeps stock HTTP callbacks and CDN state
 * authoritative while avoiding thousands of unrelated SD-card file creates. */


int remove_fake(const char *path) {
  const int tar_full_logical = path_is_cdn_tar_full_logical(path);
  char a[600];
  const char *p = remap_data_path(path, a, sizeof a);
  if (path_would_crash_newlib(p)) return -1;
#if PVZ2_REFLOURISHED
  const int removed_transient = rf_cdn_cache_invalidate_path(p);
#else
  const int removed_transient = 0;
#endif
  /* When a RAM transient existed, still remove any stale physical temp left by
   * an interrupted/older launch. The live logical unlink has already succeeded,
   * so a missing/busy stale backing file must not change Android semantics. */
  const int physical_rc = removed_transient ? ((void)remove_L(p), 0) : remove_L(p);

  if (tar_full_logical) {
    cdn_tar_full_generation_advance();
    /* Whether Horizon managed to delete the backing file or refused because
     * libtar still has it open, the logical name is now gone: subsequent
     * opens map to the next generation, matching POSIX unlink semantics. */
    return 0;
  }

  return physical_rc;
}

/* AndroidPlatform.removePrivateData() receives namespace directories such as
 * "tags", which must be cleared recursively under DATA_DIR. Missing namespaces
 * count as successfully cleared, matching Android's idempotent contract. */
static int remove_private_tree_L(const char *path, unsigned *files_removed,
                                 unsigned *dirs_removed) {
  struct stat st;
  if (lstat_L(path, &st) != 0) {
    return errno == ENOENT ? 0 : -1;
  }

  if (!S_ISDIR(st.st_mode)) {
    if (unlink_L(path) != 0) return -1;
    if (files_removed) ++*files_removed;
    return 0;
  }

  DIR *dir = opendir_L(path);
  if (!dir) return -1;
  int rc = 0;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
      continue;
    char child[768];
    const int n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
    if (n <= 0 || (size_t)n >= sizeof(child) ||
        remove_private_tree_L(child, files_removed, dirs_removed) != 0) {
      rc = -1;
      break;
    }
  }
  if (closedir_L(dir) != 0) rc = -1;
  if (rc == 0) {
    if (rmdir_L(path) != 0) return -1;
    if (dirs_removed) ++*dirs_removed;
  }
  return rc;
}

int remove_private_tree_fake(const char *path, unsigned *files_removed,
                             unsigned *dirs_removed) {
  char mapped[600];
  const char *p = remap_data_path(path, mapped, sizeof(mapped));
  const size_t base_len = sizeof(DATA_DIR) - 1;
  if (!p || path_would_crash_newlib(p) ||
      strncmp(p, DATA_DIR "/", base_len + 1) != 0 ||
      p[base_len + 1] == '\0')
    return -1;
  return remove_private_tree_L(p, files_removed, dirs_removed);
}
int unlink_fake(const char *path) {
  char a[600];
  const char *p = remap_data_path(path, a, sizeof a);
  if (path_would_crash_newlib(p)) return -1;
#if PVZ2_REFLOURISHED
  if (rf_cdn_cache_invalidate_path(p)) {
    (void)unlink_L(p);
    return 0;
  }
#endif
  const int rc = unlink_L(p);
  return rc;
}
int access_fake(const char *path, int mode) {
  char a[600];
  const char *p = remap_data_path(path, a, sizeof a);
  if (path_would_crash_newlib(p)) return -1;

#if PVZ2_REFLOURISHED
  if (mode == F_OK && rf_cdn_transient_stat_path(p, NULL)) return 0;
#endif

  /* Asset/resource discovery overwhelmingly uses access(F_OK). Avoid taking
   * the shared newlib device lock for those RF CDN existence probes. We still
   * ask Horizon for the real directory entry and only short-circuit F_OK;
   * permission-mode checks keep the libc path because they have different
   * semantics from simple existence. */
  if (mode == F_OK && p && !strncmp(p, "sdmc:", 5)) {
    const size_t data_len = sizeof(DATA_DIR) - 1;
    if (!strncmp(p, DATA_DIR, data_len) &&
        (p[data_len] == '\0' || p[data_len] == '/')) {
      FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
      if (fs) {
        FsDirEntryType type;
        const Result r = fsFsGetEntryType(fs, p + 5, &type);
        if (R_SUCCEEDED(r)) return 0;
        errno = ENOENT;
        return -1;
      }
    }
  }

  return access_L(p, mode);
}

// fopen with a large stream buffer for the big game archives: the engine's
// LZW streams issue many small reads/seeks, and fsdev round trips dominate
/* newlib's _open_r/_mkdir_r/_stat_r etc. DEREFERENCE A NULL DEVOPTAB (crash,
 * Data Abort at devoptab->fn) when handed a path that resolves to a bare device
 * root or a single top-level component -- e.g. "sdmc:", "sdmc:/", "sdmc:/switch"
 * (a "device:" prefix whose in-device path is empty or has no '/'). Instead of
 * returning an error like a sane libc, it faults. The engine hits exactly such
 * a path during nativeLoad. Reject these BEFORE calling newlib. Returns 1 if the
 * path is unsafe to hand to newlib. (Discovered via the colorsheep/cr3 ports,
 * which guard the same newlib bug.) */
static int path_would_crash_newlib(const char *path) {
  if (!path || !*path) return 1;
  const char *colon = strchr(path, ':');
  if (colon) {                       // has a "device:" prefix
    const char *in = colon + 1;      // path inside the device
    while (*in == '/') in++;
    if (!*in) return 1;              // "sdmc:" / "sdmc:/"  -> device root
    if (!strchr(in, '/')) return 1;  // "sdmc:/switch"     -> single top-level component
    return 0;
  }
  /* NO device prefix at all. remap_data_path() deliberately passes /proc, /dev
   * and /sys through unremapped (they're Linux-only pseudo-filesystems the
   * engine probes). newlib then resolves them against the DEFAULT device, whose
   * devoptab slot is NULL in this process -> _open_r/_stat_r do
   *     ldr x1,[devoptab_list + idx*8] ; ldr x1,[x1,#0x10]  -> Data Abort at 0x0
   * i.e. it crashes instead of returning ENOENT. The engine's fopen("/proc/...")
   * during nativeLoad is exactly this. Refuse device-less absolute paths so the
   * caller gets a clean NULL/-1 (the engine already handles a failed open here). */
  if (path[0] == '/') return 1;
  return 0;                          // relative path: newlib resolves via cwd, safe
}

/* Android creates application-data subdirectories lazily.  The native game
 * writes some nested RTON caches directly, without first issuing mkdir(). */
static void ensure_write_parent_dirs(const char *path) {
  const size_t base_len = sizeof(DATA_DIR) - 1;
  if (!path || strncmp(path, DATA_DIR "/", base_len + 1)) return;

  char parent[600];
  const size_t len = strlen(path);
  if (len >= sizeof(parent)) return;
  memcpy(parent, path, len + 1);

  for (char *slash = parent + base_len + 1; *slash; ++slash) {
    if (*slash != '/') continue;
    *slash = '\0';
    if (parent[base_len + 1] && pvz2_mkdir_native_locked(parent, 0777) != 0 && errno != EEXIST)
      debugPrintf("mkdir(%s) -> %d\n", parent, errno);
    *slash = '/';
  }
}

FILE *fopen_fake(const char *path, const char *mode) {
  /* Android mod loaders commonly discover module bases through /proc/self/maps.
   * Horizon has no procfs, but our ELF loader already owns the exact module
   * list. Expose a small Linux-compatible read-only view so Reflourished can
   * locate libPVZ2.so through its normal code path instead of hard-coding a
   * private RFLib data offset. */
  if (path && strcmp(path, "/proc/self/maps") == 0 &&
      (!mode || strchr(mode, 'r'))) {
    static char maps[4096];
    size_t used = 0;
    maps[0] = '\0';
    for (so_module *m = so_loaded_list(); m && used + 128 < sizeof(maps); m = m->next) {
      const unsigned long long begin = (unsigned long long)(uintptr_t)m->load_virtbase;
      const unsigned long long end = begin + (unsigned long long)m->load_size;
      const int n = snprintf(maps + used, sizeof(maps) - used,
          "%016llx-%016llx r-xp 00000000 00:00 0 %s\n",
          begin, end, m->name);
      if (n <= 0) break;
      if ((size_t)n >= sizeof(maps) - used) { used = sizeof(maps) - 1; break; }
      used += (size_t)n;
    }
    FILE *map_stream = fmemopen(maps, used, "r");
    if (map_stream) return map_stream;
  }

  // The Switch has no /proc/meminfo. The engine reads MemTotal from it to size
  // its asset tier; when the open fails it ends up seeing 0MB and drops to
  // LowRes graphics. Serve a synthetic meminfo with a healthy MemTotal so its
  // normal detection runs and it loads the full-resolution asset set.
  if (path && strcmp(path, "/proc/meminfo") == 0) {
    static const char meminfo[] =
        "MemTotal:       4194304 kB\n"
        "MemFree:        2097152 kB\n"
        "MemAvailable:   3145728 kB\n";
    FILE *m = fmemopen((void *)meminfo, sizeof(meminfo) - 1, "r");
    if (m) return m;
  }

  char rbuf[600];
  // newlib cannot host /dev/null; use a private, truncatable scratch file.
  if (path && strcmp(path, "/dev/null") == 0)
    snprintf(rbuf, sizeof rbuf, DATA_DIR "/No_Backup/dev_null");
  else
    path = remap_data_path(path, rbuf, sizeof rbuf);
  if (path && strcmp(path, "/dev/null") == 0)
    path = rbuf;
  if (path_is_profile_bundle_trigger(path) && mode && strchr(mode, 'r'))
    recover_profile_bundle_if_needed();

  /* Consent's Java layer asks for these two APK assets using the app-data root
   * instead of Android's AssetManager. Keep the one canonical packaged copy
   * under assets/ rather than requiring duplicate files on the SD card. */
  if (path && mode && strchr(mode, 'r')) {
    const char *consent_asset = NULL;
    if (!strcmp(path, DATA_DIR "/consentform.html"))
      consent_asset = DATA_DIR "/assets/consentform.html";
    else if (!strcmp(path, DATA_DIR "/consentformMeta.json"))
      consent_asset = DATA_DIR "/assets/consentformMeta.json";
    if (consent_asset) {
      snprintf(rbuf, sizeof(rbuf), "%s", consent_asset);
      path = rbuf;
    }
  }

  /* app_version is consumed by the startup experiment/resource bootstrap.
   * removePrivateData("tags") legitimately removes the whole namespace, so a
   * subsequent Android-style private-file read must be able to recreate its
   * parent directory before seeding the manifest version. This avoids
   * the recursive clear succeeded, then Tags2 immediately got ENOENT here. */
  if (path && mode && strchr(mode, 'r') &&
      !strcmp(path, DATA_DIR "/tags/app_version")) {
    ensure_write_parent_dirs(path);
    FILE *cached = fopen_L(path, "rb");
    int usable = 0;
    if (cached) {
      if (fseek(cached, 0, SEEK_END) == 0 && ftell(cached) > 0)
        usable = 1;
      fclose_L(cached);
    }
    if (!usable) {
      FILE *seed = fopen_L(path, "wb");
      if (seed) {
        const size_t written = fwrite(GAME_VERSION "\n", 1,
                                      sizeof(GAME_VERSION "\n") - 1, seed);
        fclose_L(seed);
        debugPrintf("fopen(%s) -> seeded manifest version %s (%zu bytes)\n",
                    path, GAME_VERSION, written);
      } else {
        debugPrintf("fopen(%s) -> FAILED to seed manifest version\n", path);
      }
    }
  }

  if (path && mode && strchr(mode, 'r') &&
      !strcmp(path, DATA_DIR "/version.txt")) {
    FILE *cached = fopen_L(path, "rb");
    int usable = 0;
    if (cached) {
      if (fseek(cached, 0, SEEK_END) == 0 && ftell(cached) > 0)
        usable = 1;
      fclose_L(cached);
    }
    if (!usable) {
      const char *config = GAME_VERSION "\n";
      FILE *seed = fopen_L(path, "wb");
      if (seed) {
        const size_t written = fwrite(config, 1, strlen(config), seed);
        fclose_L(seed);
        debugPrintf("fopen(%s) -> seeded local fallback (%zu bytes)\n",
                    path, written);
      }
    }
  }

  /* SDK_CONFIG_CONSENT is an Android/GooglePlay mobile-advertising policy.
   * Never reuse a cached live Android treatment on the Switch port; doing so
   * can re-enable an age-gate/CMP path whose Java UI lifecycle does not exist
   * on Horizon.  pvz2.c supplies the normal async TAG_NOT_FOUND service result
   * so the bundled no-mobile-ads consent metadata is used instead. */
  if (path && mode && strchr(mode, 'r') &&
      !strcmp(path, DATA_DIR "/tags/SDK_CONFIG_CONSENT")) {
    debugPrintf("fopen(%s, %s) -> ignore Android mobile consent cache on Switch\n",
                path, mode);
    return NULL;
  }

  /* Ignore the historical placeholder cache: it is not a personalization
   * payload and must be replaced through the normal request path. */
  if (path && mode && strchr(mode, 'r') &&
      (!strcmp(path, DATA_DIR "/tags/SDK_CONFIG_PIN") ||
       !strcmp(path, DATA_DIR "/tags/SDK_CONFIG_GLUCENTRALSERVICES"))) {
    FILE *cached = fopen_L(path, "rb");
    if (cached) {
      char value[16] = {0};
      const size_t length = fread(value, 1, sizeof(value) - 1, cached);
      fclose_L(cached);
      if ((length == 11 || length == 12) &&
          !memcmp(value, "{\"tags\":[]}", 11) &&
          (length == 11 || value[11] == '\n')) {
        debugPrintf("fopen(%s, %s) -> ignored legacy empty tag cache\n",
                    path, mode);
        return NULL;
      }
    }
  }

  /* Tags writes the Android version one fragment at a time. Persist the
   * manifest-derived value, but recreate the namespace first: the proper
   * removePrivateData implementation may have removed tags/ itself. */
  if (path && mode && (strchr(mode, 'w') || strchr(mode, 'a')) &&
      !strcmp(path, DATA_DIR "/tags/app_version")) {
    ensure_write_parent_dirs(path);
    FILE *version = fopen_L(path, "wb");
    if (version) {
      const size_t written = fwrite(GAME_VERSION "\n", 1,
                                    sizeof(GAME_VERSION "\n") - 1, version);
      fclose_L(version);
      FILE *sink = fopen_L(DATA_DIR "/No_Backup/dev_null", "wb");
      if (sink) {
        debugPrintf("fopen(%s, %s) -> preserved manifest version %s (%zu bytes)\n",
                    path, mode, GAME_VERSION, written);
        return sink;
      }
    } else {
      debugPrintf("fopen(%s, %s) -> FAILED to persist manifest version\n",
                  path, mode);
    }
  }

  // reject paths that would null-deref newlib's devoptab (see helper above)
  if (path_would_crash_newlib(path)) {
    debugPrintf("fopen(%s, %s) -> refused (unsafe device-root path)\n", path ? path : "(null)", mode);
    return NULL;
  }

  if (path && mode && (strchr(mode, 'w') || strchr(mode, 'a')))
    ensure_write_parent_dirs(path);

#if PVZ2_REFLOURISHED
  if (path && mode && strchr(mode, 'r') && !strchr(mode, 'w') && !strchr(mode, 'a')) {
    const int rf_memfd = rf_cdn_memfd_open(path);
    if (rf_memfd >= 0) {
      FILE *rf_stream = fdopen_fake(rf_memfd, mode);
      if (rf_stream) return rf_stream;
      (void)close_fake(rf_memfd);
    }
  }
#endif

#if PVZ2_REFLOURISHED
  /* RF v18: main.tar activation rewrites versioned CDN RTONs through
   * fopen/fwrite. Buffer those exact bytes in RAM and commit once through
   * fsp-srv, avoiding hundreds/thousands of newlib/fsdev write operations. */
  if (path && mode) {
    FILE *rf_buffered = rf_cdn_buffered_open(path, mode);
    if (rf_buffered) return rf_buffered;
  }
#endif

  FILE *f = fopen_L(path, mode);
  if (!f) {
    char variant[600];
    const char *mapped = package_case_variant(path, variant, sizeof(variant));
    if (mapped) f = fopen_L(mapped, mode);
  }
  // If a relative READ misses, retry via the asset roots -- some engine code
  // opens assets with fopen directly rather than through AAssetManager.
  if (!f && path && mode && strchr(mode, 'r') &&
      path[0] != '/' && !strchr(path, ':')) {
    char resolved[600];
    if (resolve_asset_path(path, resolved, sizeof(resolved)))
      f = fopen_L(resolved, mode);
  }
  static unsigned fopen_failures;
  if (!f) {
    const unsigned failure = ++fopen_failures;
    if (failure <= 8 || (failure % 1024) == 0 ||
        path_is_local_profiles(path) || path_is_java_properties(path))
      debugPrintf("fopen(%s, %s) -> FAIL failure=%u\n", path, mode, failure);
  } else if (PVZ2_ENABLE_VERBOSE_RUNTIME_LOG
             ) {
    (void)0;
  }
  if (f && strchr(mode, 'r')) {
    int buffered = 0;
    const char *ext = strrchr(path, '.');
    if (startup_io_path_should_buffer(path)) {
      if (setvbuf(f, NULL, _IOFBF, STARTUP_IO_BUFFER_SIZE) == 0) {
        buffered = 1;
#if PVZ2_ENABLE_STARTUP_PROFILER
        __atomic_fetch_add(&g_startup_io_buffered_streams, 1u, __ATOMIC_RELAXED);
#endif
      }
    } else if (ext && (strcasecmp(ext, ".ras") == 0 ||
                       strcasecmp(ext, ".msf") == 0)) {
      setvbuf(f, NULL, _IOFBF, 128 * 1024);
    }
    startup_io_register_fd(fileno(f), path, buffered);
  }
  return f;
}

/* Shop asset rewriting is intentionally disabled: downloaded and bundled shop data pass through untouched. */

int pvz2_local_shop_patch_tar(const char *label, void **memory_io,
                              size_t *size_io) {
  (void)label;
  (void)memory_io;
  (void)size_io;
  return 0;
}

/* Explicit mod overrides are the only loose assets that precede the OBB. This
 * keeps the stock install deterministic while allowing a future RTON/image
 * replacement under sdmc:/switch/pvz2_rf_nx/mods without another native build. */
static int mod_asset_path_safe(const char *path) {
  if (!path || !*path || path[0] == '/' || path[0] == '\\' ||
      strchr(path, ':') || strchr(path, '\\') || strstr(path, ".."))
    return 0;
  return 1;
}

/* AAsset_getBuffer() requires a contiguous copy anyway.  Using stdio for the
 * loose APK copy paid fopen/fseek/ftell/fread/fclose plus newlib's shared file
 * table for every asset.  Read installed sdmc files through fs-srv directly;
 * this is also safe from the open/close race that forced g_file_lock around
 * newlib.  The fallback below preserves support for non-sdmc paths. */
static void *read_whole_sd_file_fast(const char *path, size_t *size_out) {
  if (!path || strncmp(path, "sdmc:", 5) != 0) return NULL;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return NULL;

  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, path + 5, FsOpenMode_Read, &file)))
    return NULL;

  s64 signed_size = 0;
  if (R_FAILED(fsFileGetSize(&file, &signed_size)) || signed_size < 0 ||
      (uint64_t)signed_size > 256u * 1024u * 1024u) {
    fsFileClose(&file);
    return NULL;
  }

  const size_t size = (size_t)signed_size;
  uint8_t *memory = malloc(size ? size : 1);
  if (!memory) {
    fsFileClose(&file);
    return NULL;
  }

  const size_t max_chunk = 8u * 1024u * 1024u;
  size_t offset = 0;
  int ok = 1;
  while (offset < size) {
    const size_t chunk = size - offset < max_chunk ? size - offset : max_chunk;
    u64 got = 0;
    const Result rc = fsFileRead(&file, (s64)offset, memory + offset,
                                 (u64)chunk, FsReadOption_None, &got);
    if (R_FAILED(rc) || got != (u64)chunk) {
      ok = 0;
      break;
    }
    offset += chunk;
  }
  fsFileClose(&file);

  if (!ok) {
    free(memory);
    return NULL;
  }
  if (size_out) *size_out = size;
  return memory;
}

static void *read_whole_asset_file(const char *path, size_t *size_out) {
  if (size_out) *size_out = 0;
  if (!path || path_would_crash_newlib(path)) return NULL;
  void *fast = read_whole_sd_file_fast(path, size_out);
  if (fast) return fast;
  FILE *file = fopen_L(path, "rb");
  if (!file) return NULL;
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose_L(file);
    return NULL;
  }
  const long length = ftell(file);
  if (length < 0 || (unsigned long)length > 256u * 1024u * 1024u ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose_L(file);
    return NULL;
  }
  uint8_t *memory = malloc(length ? (size_t)length : 1);
  if (!memory) {
    fclose_L(file);
    return NULL;
  }
  const size_t got = fread(memory, 1, (size_t)length, file);
  fclose_L(file);
  if (got != (size_t)length) {
    free(memory);
    return NULL;
  }
  if (size_out) *size_out = got;
  return memory;
}

/* AAssetManager_open used to issue up to two failing SD-card fopen() calls for
 * EVERY packaged asset just to discover that no mod override existed.  Level
 * entry opens enough assets that those metadata misses become measurable.
 * Probe the optional mods root once through libnx (no newlib fd-table lock),
 * then bypass all per-asset mod filesystem work when the directory is absent.
 * Creating/removing mods takes effect on the next title launch. */
static int g_mod_root_state; /* 0 unknown, 1 absent, 2 present */

static int mod_root_available(void) {
  int state = __atomic_load_n(&g_mod_root_state, __ATOMIC_ACQUIRE);
  if (state) return state == 2;

  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return 0; /* mount may not be ready yet; retry later */
  static const char full_root[] = DATA_DIR "/mods";
  const char *fs_path = !strncmp(full_root, "sdmc:", 5) ? full_root + 5 : full_root;
  FsDirEntryType type;
  const Result rc = fsFsGetEntryType(fs, fs_path, &type);
  state = R_SUCCEEDED(rc) && type == FsDirEntryType_Dir ? 2 : 1;
  __atomic_store_n(&g_mod_root_state, state, __ATOMIC_RELEASE);
  return state == 2;
}

static void *read_mod_override(const char *asset_path, size_t *size_out,
                               char *resolved, size_t resolved_size) {
  if (size_out) *size_out = 0;
  if (resolved && resolved_size) resolved[0] = 0;
  if (!mod_asset_path_safe(asset_path)) return NULL;
  if (!mod_root_available()) {
    return NULL;
  }

  char candidate[1024];
  const int length = snprintf(candidate, sizeof(candidate), DATA_DIR "/mods/%s",
                              asset_path);
  if (length > 0 && (size_t)length < sizeof(candidate)) {
    void *memory = read_whole_asset_file(candidate, size_out);
    if (memory) {
      if (resolved && resolved_size)
        snprintf(resolved, resolved_size, "%s", candidate);
      return memory;
    }
  }

  const char *base = strrchr(asset_path, '/');
  if (!base) return NULL;
  base++;
  if (!*base) return NULL;
  const int flat_length = snprintf(candidate, sizeof(candidate),
                                   DATA_DIR "/mods/%s", base);
  if (flat_length <= 0 || (size_t)flat_length >= sizeof(candidate)) return NULL;
  void *memory = read_whole_asset_file(candidate, size_out);
  if (memory && resolved && resolved_size)
    snprintf(resolved, resolved_size, "%s", candidate);
  return memory;
}


static void asset_success_log(const char *path, const char *source,
                              size_t size) {
  if (PVZ2_ENABLE_VERBOSE_RUNTIME_LOG || !strcmp(source, "mod")
      )
    (void)0;
}

static void asset_missing_log(const char *path, const char *tried) {
  static unsigned missing_count;
  const unsigned call = ++missing_count;
  if (call <= 8 || (call % 1024) == 0
      )
    debugPrintf("joust: open(%s) MISSING (tried %s) call=%u\n",
                path ? path : "?", tried ? tried : "?", call);
}

void libc_startup_profile_snapshot(const char *tag) {
  (void)tag;
}

#if PVZ2_REFLOURISHED
extern void rf_startup_note_asset_path(const char *path);
#endif

void *AAssetManager_open_fake(void *mgr, const char *path, int mode) {
  (void)mgr;
  (void)mode;
  if (!path) return NULL;
#if PVZ2_REFLOURISHED
  rf_startup_note_asset_path(path);
#endif
  Asset *asset = calloc(1, sizeof(*asset));
  if (!asset) {
    return NULL;
  }
  asset->magic = ASSET_MAGIC;

  size_t size = 0;
  char mod_path[1024];
  void *memory = read_mod_override(path, &size, mod_path, sizeof(mod_path));
  if (memory) {
    asset->mem = memory;
    asset->size = size;
    asset->pos = 0;
    asset->f = NULL;
    debugPrintf("MOD OVERRIDE: %s <- %s\n", path, mod_path);
    asset_success_log(path, "mod", size);
    return asset;
  }

  /* Android AAssetManager addresses APK assets. Our installer already extracts
   * those files to DATA_DIR/assets, so probe the loose APK copy before asking
   * the optional 1BSR/OBB fallback. Fix15 showed both startup OBB probes were
   * misses; doing OBB first forced an otherwise-unused 2,644-container index
   * build before the first logo. Mods remain the only true override. */
  char resolved[600];
  const char *file_path = resolve_asset_path(path, resolved, sizeof(resolved))
      ? resolved : path;
  memory = read_whole_asset_file(file_path, &size);
  if (memory) {
    asset->mem = memory;
    asset->size = size;
    asset->pos = 0;
    asset->f = NULL;
    asset_success_log(path, "loose", size);
    return asset;
  }

  /* Reopened RF assets are frequently already decoded in the bounded OBB hot
   * cache. Android AAsset buffers are read-only and only need to remain valid
   * until AAsset_close, so borrow/pin that immutable cache allocation instead
   * of malloc+memcpy'ing the complete asset on every reopen. */
  const void *hot_memory = NULL;
  uintptr_t hot_token = 0;
  if (obb_hot_acquire(path, &hot_memory, &size, &hot_token)) {
    asset->mem = (uint8_t *)hot_memory;
    asset->size = size;
    asset->pos = 0;
    asset->f = NULL;
    asset->obb_hot_token = hot_token;
    asset_success_log(path, "obb-hot", size);
    return asset;
  }

  memory = obb_read(path, &size);
  if (memory) {
    asset->mem = memory;
    asset->size = size;
    asset->pos = 0;
    asset->f = NULL;
    asset_success_log(path, "obb", size);
    return asset;
  }

  free(asset);
  asset_missing_log(path, file_path);
  return NULL;
}

void AAsset_close_fake(void *asset) {
  Asset *a = asset_ok(asset);
  if (!a)
    return;

  /* USE-AFTER-FREE GUARD.
   * The engine calls AAsset_seek/AAsset_read on assets it has already closed.
   * On Android that is (accidentally) survivable; here, free()ing the struct
   * meant the next seek read a dangling a->f -- a non-NULL garbage FILE* --
   * and newlib faulted resolving its fd's device (devoptab_list[dev] == NULL,
   * Data Abort at ->seek_r +0x30). That is the crash we kept hitting.
   *
   * So release the *resources* but deliberately KEEP the Asset struct alive and
   * mark it closed. A later seek/read then sees mem == NULL and f == NULL and
   * returns -1 harmlessly instead of faulting. The struct is ~32 bytes; leaking
   * one per asset is a trivial cost for turning a hard crash into a no-op. */
  if (a->f) { fclose_L(a->f); a->f = NULL; }
  if (a->obb_hot_token) {
    obb_hot_release(a->obb_hot_token);
    a->obb_hot_token = 0;
  } else {
    free(a->mem);
  }
  a->mem  = NULL;
  a->size = 0;
  a->pos  = 0;
  /* intentionally NOT free(a) */
}

int AAsset_read_fake(void *asset, void *buf, size_t count) {
  Asset *a = asset_ok(asset);
  if (!a)
    return -1;
  if (a->mem) {
    if (a->pos >= a->size) return 0;          /* EOF; also stops the underflow below */
    size_t avail = a->size - a->pos;          /* safe: pos < size */
    if (count > avail)
      count = avail;
    memcpy(buf, a->mem + a->pos, count);
    a->pos += count;
    return (int)count;
  }
  if (!a->f) return -1;          /* no memory buffer and no open FILE */
  const int result = (int)fread(buf, 1, count, a->f);
  return result;
}

long AAsset_seek_fake(void *asset, long off, int whence) {
  Asset *a = asset_ok(asset);
  if (!a)
    return -1;
  if (a->mem) {
    long base = (whence == SEEK_CUR) ? (long)a->pos : (whence == SEEK_END) ? (long)a->size : 0;
    long np = base + off;
    if (np < 0 || (size_t)np > a->size)
      return -1;
    a->pos = (size_t)np;
    return (long)a->pos;
  }
  if (!a->f) return -1;          /* no memory buffer and no open FILE */
  if (fseek(a->f, off, whence) < 0)
    return -1;
  return ftell(a->f);
}

int64_t AAsset_seek64_fake(void *asset, int64_t off, int whence) {
  return AAsset_seek_fake(asset, (long)off, whence);
}

long AAsset_getLength_fake(void *asset) {
  Asset *a = asset_ok(asset);
  return a ? (long)a->size : 0;
}

int64_t AAsset_getLength64_fake(void *asset) {
  Asset *a = asset_ok(asset);
  return a ? (int64_t)a->size : 0;
}

// AAsset_getBuffer: Android maps the whole asset and returns a pointer to it.
// For a memory-backed asset we already have the buffer; for a loose file we
// slurp the whole thing once and cache it on the Asset (freed in AAsset_close).
// The game uses this to load textures and data in one shot.
const void *AAsset_getBuffer_fake(void *asset) {
  Asset *a = asset_ok(asset);
  if (!a) return NULL;
  if (a->mem) return a->mem;
  if (!a->f) return NULL;
  uint8_t *buf = malloc(a->size ? a->size : 1);
  if (!buf) return NULL;
  long cur = ftell(a->f);
  fseek(a->f, 0, SEEK_SET);
  size_t rd = fread(buf, 1, a->size, a->f);
  fseek(a->f, cur < 0 ? 0 : cur, SEEK_SET);
  if (rd != a->size) debugPrintf("AAsset_getBuffer: short read %zu/%zu\n", rd, a->size);
  a->mem = buf;          // cache; AAsset_close frees a->mem
  /* The asset is now memory-backed, so subsequent read/seek take the a->mem
   * branch, which is driven by a->pos. Sync a->pos to where the FILE actually
   * is, otherwise those calls would silently restart from offset 0 and hand the
   * engine the wrong bytes. */
  a->pos = (size_t)(cur < 0 ? 0 : cur);
  return a->mem;
}

long AAsset_getRemainingLength_fake(void *asset) {
  Asset *a = asset;
  if (!a)
    return 0;
  size_t pos = a->mem ? a->pos : (size_t)ftell(a->f);
  return (long)(a->size - pos);
}

int64_t AAsset_getRemainingLength64_fake(void *asset) {
  return AAsset_getRemainingLength_fake(asset);
}

// ---------------------------------------------------------------------------
// ANativeWindow -> NWindow mapping
// ---------------------------------------------------------------------------

void *ANativeWindow_fromSurface_fake(void *env, void *surface) {
  (void)env; (void)surface;
  NWindow *win = nwindowGetDefault();
  /* Match the working colorsheep/cr3 ports: set dimensions AND an explicit crop
   * plus identity transform. nwindowSetDimensions may allocate a width-aligned
   * swapchain buffer; without a matching crop the compositor can scan extra
   * uninitialized columns. Leaving the transform unset likewise lets a stale
   * value drive the compositor. Both are cheap property writes. */
  nwindowSetDimensions(win, screen_width, screen_height);
  nwindowSetCrop(win, 0, 0, screen_width, screen_height);
  nwindowSetTransform(win, 0u);   /* identity: landscape buffer -> landscape panel */
  debugPrintf("ANativeWindow_fromSurface -> %p (%dx%d, crop+identity)\n",
              win, screen_width, screen_height);
  return win;
}

int ANativeWindow_getWidth_fake(void *win) {
  (void)win;
  return screen_width;
}

int ANativeWindow_getHeight_fake(void *win) {
  (void)win;
  return screen_height;
}

void ANativeWindow_release_fake(void *win) {
  (void)win;
}

int ANativeWindow_setBuffersGeometry_fake(void *win, int w, int h, int format) {
  (void)format;
  NWindow *window = (NWindow *)win;
  const int target_w = (w > 0 && h > 0) ? w : screen_width;
  const int target_h = (w > 0 && h > 0) ? h : screen_height;
  debugPrintf("ANativeWindow_setBuffersGeometry(%d, %d) -> %dx%d crop+identity\n",
              w, h, target_w, target_h);
  /* Dimensions alone are not enough on Horizon: an aligned swapchain can
   * retain stale edge pixels if crop/transform metadata does not follow a
   * geometry change.  Keep all three properties authoritative together. */
  nwindowSetDimensions(window, target_w, target_h);
  nwindowSetCrop(window, 0, 0, target_w, target_h);
  nwindowSetTransform(window, 0u);
  return 0;
}

// ---------------------------------------------------------------------------
// pthread extras: rwlocks and semaphores via pointer indirection
// (bionic types are plain structs the game allocates; we stash a pointer
// to the real object in their first bytes, like the mutex fakes)
// ---------------------------------------------------------------------------

typedef struct {
  RwLock lock;
} FakeRwLock;

static FakeRwLock *get_rwlock(void **storage) {
  if (!storage) return NULL;
  FakeRwLock *lock = __atomic_load_n((FakeRwLock **)storage, __ATOMIC_ACQUIRE);
  if (lock) return lock;

  FakeRwLock *created = calloc(1, sizeof(*created));
  if (!created) return NULL;
  rwlockInit(&created->lock);

  FakeRwLock *expected = NULL;
  if (!__atomic_compare_exchange_n((FakeRwLock **)storage, &expected, created,
                                   0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
    free(created);
    lock = expected;
  } else {
    lock = created;
  }
  return lock;
}

int pthread_rwlock_rdlock_fake(void **rw) {
  FakeRwLock *lock = get_rwlock(rw);
  if (!lock) return ENOMEM;
  rwlockReadLock(&lock->lock);
  return 0;
}

int pthread_rwlock_wrlock_fake(void **rw) {
  FakeRwLock *lock = get_rwlock(rw);
  if (!lock) return ENOMEM;
  rwlockWriteLock(&lock->lock);
  return 0;
}

int pthread_rwlock_unlock_fake(void **rw) {
  if (!rw) return EINVAL;
  FakeRwLock *lock = __atomic_load_n((FakeRwLock **)rw, __ATOMIC_ACQUIRE);
  if (!lock) return EINVAL;
  // libnx needs to know which way it was locked
  if (rwlockIsWriteLockHeldByCurrentThread(&lock->lock))
    rwlockWriteUnlock(&lock->lock);
  else
    rwlockReadUnlock(&lock->lock);
  return 0;
}

typedef struct {
  Semaphore sem;
} FakeSem;

int sem_init_fake(void **s, int pshared, unsigned int value) {
  (void)pshared;
  FakeSem *fs = calloc(1, sizeof(*fs));
  semaphoreInit(&fs->sem, value);
  *s = fs;
  return 0;
}

int sem_destroy_fake(void **s) {
  if (s && *s) {
    free(*s);
    *s = NULL;
  }
  return 0;
}

int sem_post_fake(void **s) {
  if (s && *s)
    semaphoreSignal(&((FakeSem *)*s)->sem);
  return 0;
}

int sem_wait_fake(void **s) {
  if (s && *s)
    semaphoreWait(&((FakeSem *)*s)->sem);
  return 0;
}

int sem_trywait_fake(void **s) {
  if (s && *s && semaphoreTryWait(&((FakeSem *)*s)->sem))
    return 0;
  errno = EAGAIN;
  return -1;
}

int sem_getvalue_fake(void **s, int *val) {
  if (s && *s)
    *val = (int)((FakeSem *)*s)->sem.count;
  else
    *val = 0;
  return 0;
}

int pthread_attr_getstacksize_fake(const void *attr, size_t *size) {
  (void)attr;
  *size = 512 * 1024;
  return 0;
}

int pthread_attr_getschedparam_fake(const void *attr, void *param) {
  (void)attr;
  memset(param, 0, 8);
  return 0;
}

/* libnx's pthread TLS follows TPIDR_EL0, but this port deliberately points
 * TPIDR_EL0 at bionic's stack-guard block. Keep pthread keys in our own table. */
#define PTK_KEYS    256
#define PTK_THREADS 64
static void    *g_ptk_val[PTK_KEYS][PTK_THREADS];
static uint64_t g_ptk_tid[PTK_THREADS];
static uint8_t  g_ptk_used[PTK_KEYS];
static Mutex    g_ptk_lock;

static int ptk_slot(void) {
  const uint64_t self = (uint64_t)(uintptr_t)armGetTlsRw();
  for (int i = 0; i < PTK_THREADS; i++)
    if (g_ptk_tid[i] == self) return i;
  mutexLock(&g_ptk_lock);
  for (int i = 0; i < PTK_THREADS; i++)
    if (g_ptk_tid[i] == self) { mutexUnlock(&g_ptk_lock); return i; }
  for (int i = 0; i < PTK_THREADS; i++)
    if (g_ptk_tid[i] == 0) {
      g_ptk_tid[i] = self;
      mutexUnlock(&g_ptk_lock);
      return i;
    }
  mutexUnlock(&g_ptk_lock);
  return 0;
}

int pthread_key_create_fake(unsigned *key, void *dtor) {
  (void)dtor;
  int k = -1;
  mutexLock(&g_ptk_lock);
  for (int i = 0; i < PTK_KEYS; i++)
    if (!g_ptk_used[i]) { g_ptk_used[i] = 1; k = i; break; }
  mutexUnlock(&g_ptk_lock);
  if (k < 0) return 11;
  for (int t = 0; t < PTK_THREADS; t++) g_ptk_val[k][t] = NULL;
  if (key) *key = (unsigned)(k + 1);
  return 0;
}

int pthread_key_delete_fake(unsigned key) {
  if (key >= 1 && key <= PTK_KEYS) g_ptk_used[key - 1] = 0;
  return 0;
}

int pthread_setspecific_fake(unsigned key, const void *val) {
  if (key < 1 || key > PTK_KEYS) return 22;
  g_ptk_val[key - 1][ptk_slot()] = (void *)val;
  return 0;
}

void *pthread_getspecific_fake(unsigned key) {
  if (key < 1 || key > PTK_KEYS) return NULL;
  return g_ptk_val[key - 1][ptk_slot()];
}
