/* obb.c -- reader for PVZ2's 1BSR/PGSR asset archive. */

#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <zlib.h>

#include "zstddeclib.h"

#include "obb.h"
#include "util.h"
#include "game_version.h"
#include "config.h"

#include "pvz2.h"

#define OBB_TABLE_ENTRY_SIZE 0xcc
#define OBB_MAX_NAME 512

enum {
  OBB_STORAGE_AUTO = 0,
  OBB_STORAGE_RAW = 1,
  OBB_STORAGE_ZSTD = 2,
};

typedef struct {
  char *name;
  uint64_t offset;
  uint32_t packed_size;
  uint32_t size;
  uint8_t storage_kind;
} ObbEntry;

static FILE *g_file;
static uint64_t g_file_size;
static ObbEntry *g_entries;
static size_t g_entry_count;
static size_t g_entry_capacity;
static Mutex g_lock;
static int g_lock_ready;

/* The derived PGSR filename index is not required merely to open the OBB.
 * Keep the 1BSR archive available immediately and only build the expensive
 * 2,644-container index if a real OBB-only asset lookup actually needs it.
 * Fresh installs prebuild this index in installer_prepare_game_files(), so the
 * first game start after installation does not pay this cost either. */
static uint8_t g_archive_header[0x30];
static uint32_t g_archive_files;
static uint32_t g_archive_table_offset;
static volatile int g_index_ready;
static volatile int g_runtime_index_build_allowed;
static Mutex g_index_lock;
static int g_index_lock_ready;

/* Runtime asset reads used to share one FILE* and hold g_lock across
 * fseek+fread. Fix7 moved the I/O out of g_lock and eagerly opened four extra
 * FsFile handles. On Horizon, opening the ~1 GiB OBB is itself surprisingly
 * expensive; the Fix14 cold-boot trace shows the archive-open stage consuming
 * ~2.55 seconds even though there are ZERO runtime OBB reads before the seed
 * chooser. Do not pay four large-file opens during boot for an I/O path that
 * is not used there. The stdio fallback is still protected by its own mutex
 * and, importantly, no longer holds the asset-cache mutex while reading.
 *
 * Keep the direct-handle implementation available for future profiling, but
 * disable the eager pool in the production cold-boot path. */
#define OBB_READ_HANDLE_COUNT 4u
#define OBB_ENABLE_DIRECT_READ_POOL 0
static FsFileSystem *g_obb_fs;
static FsFile g_read_files[OBB_READ_HANDLE_COUNT];
static Mutex g_read_file_locks[OBB_READ_HANDLE_COUNT];
static unsigned g_read_file_count;
static volatile unsigned g_read_file_rr;
static Mutex g_stdio_read_lock;
static int g_stdio_read_lock_ready;
#if PVZ2_REFLOURISHED
static char g_archive_path[768];
static int g_lazy_direct_attempted;
#endif

typedef struct {
  char name[OBB_MAX_NAME];
  uint8_t *bytes;
  size_t size;
  uint64_t stamp;
  unsigned readers;
  int used;
} ObbHotAsset;

static ObbHotAsset g_hot_assets[OBB_HOT_CACHE_SLOTS];
static size_t g_hot_asset_bytes;
static uint64_t g_hot_asset_stamp;

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t fnv1a32(const void *data, size_t size) {
  const uint8_t *bytes = data;
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < size; i++) {
    hash ^= bytes[i];
    hash *= 16777619u;
  }
  return hash;
}

/* Type-3 PGSR entries may be either zlib streams or stored bytes.  Equal
 * packed/decoded sizes alone do not prove that an entry is raw.  This is the
 * RFC1950 header test used by zlib itself: DEFLATE method, legal window size,
 * and a CMF/FLG pair divisible by 31. */
static int looks_like_zlib_stream(const uint8_t *bytes, size_t size) {
  if (!bytes || size < 2) return 0;
  const unsigned cmf = bytes[0];
  const unsigned flg = bytes[1];
  if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u) return 0;
  return (((cmf << 8) | flg) % 31u) == 0u;
}

#if PVZ2_REFLOURISHED
static void ensure_rf_lazy_direct_reader(void) {
  if (g_read_file_count || g_lazy_direct_attempted || !g_archive_path[0]) return;
  g_lazy_direct_attempted = 1;
  if (strncmp(g_archive_path, "sdmc:", 5) != 0) return;
  g_obb_fs = fsdevGetDeviceFileSystem("sdmc");
  if (!g_obb_fs) return;
  const char *fs_path = g_archive_path + 5;
  const u64 begin = armGetSystemTick();
  const Result open_rc = fsFsOpenFile(g_obb_fs, fs_path, FsOpenMode_Read,
                                      &g_read_files[0]);
  const u64 end = armGetSystemTick();
  const u64 hz = armGetSystemTickFreq();
  const unsigned long long open_ms = hz ?
      (unsigned long long)(((end - begin) * 1000ull) / hz) : 0ull;
  if (R_SUCCEEDED(open_rc)) {
    mutexInit(&g_read_file_locks[0]);
    g_read_file_count = 1;
    __atomic_store_n(&g_read_file_rr, 0u, __ATOMIC_RELAXED);
    debugPrintf("obb: RF lazy direct reader enabled open=%llums\n", open_ms);
  } else {
    g_obb_fs = NULL;
    if (open_ms >= 25ull)
      debugPrintf("obb: RF lazy direct reader open failed rc=0x%x time=%llums\n",
                  (unsigned)open_rc, open_ms);
  }
}
#endif

static int read_at(uint64_t offset, void *dst, size_t size) {
  if (!g_file || !dst || offset > g_file_size || size > g_file_size - offset)
    return -1;
  if (!size) return 0;
#if PVZ2_REFLOURISHED
  ensure_rf_lazy_direct_reader();
#endif

  if (g_read_file_count) {
    const unsigned ticket = __atomic_fetch_add(&g_read_file_rr, 1u, __ATOMIC_RELAXED);
    const unsigned slot = ticket % g_read_file_count;
    FsFile *file = &g_read_files[slot];
    u64 got = 0;
    mutexLock(&g_read_file_locks[slot]);
    const Result rc = fsFileRead(file, (s64)offset, dst, (u64)size,
                                 FsReadOption_None, &got);
    mutexUnlock(&g_read_file_locks[slot]);
    if (R_SUCCEEDED(rc) && got == (u64)size) return 0;
    /* Some libnx/FS combinations reject particular user buffers and fsdev's
     * stdio layer falls back through an internal transfer buffer. Preserve the
     * same compatibility instead of turning a direct-read optimization into
     * an asset-open failure. */
  }

  /* Fallback for unusual mounts where the libnx file handles could not be
   * opened. Protect only the stdio seek/read pair, never the asset cache. */
  if (!g_stdio_read_lock_ready) {
    mutexInit(&g_stdio_read_lock);
    g_stdio_read_lock_ready = 1;
  }
  mutexLock(&g_stdio_read_lock);
  const int ok = fseek(g_file, (long)offset, SEEK_SET) == 0 &&
                 fread(dst, 1, size, g_file) == size;
  mutexUnlock(&g_stdio_read_lock);
  return ok ? 0 : -1;
}

static int read_at_existing_archive(uint64_t offset, void *dst, size_t size) {
  if (!g_file || !dst || offset > g_file_size || size > g_file_size - offset)
    return -1;
  if (!size) return 0;
  if (!g_stdio_read_lock_ready) {
    mutexInit(&g_stdio_read_lock);
    g_stdio_read_lock_ready = 1;
  }
  mutexLock(&g_stdio_read_lock);
  const int ok = fseek(g_file, (long)offset, SEEK_SET) == 0 &&
                 fread(dst, 1, size, g_file) == size;
  mutexUnlock(&g_stdio_read_lock);
  return ok ? 0 : -1;
}

static void close_read_files(void) {
  for (unsigned i = 0; i < g_read_file_count; ++i)
    fsFileClose(&g_read_files[i]);
  g_read_file_count = 0;
  g_obb_fs = NULL;
  __atomic_store_n(&g_read_file_rr, 0u, __ATOMIC_RELAXED);
}

#if OBB_ENABLE_DIRECT_READ_POOL
static void open_read_files(const char *path) {
  close_read_files();
  if (!path || strncmp(path, "sdmc:", 5) != 0) return;
  g_obb_fs = fsdevGetDeviceFileSystem("sdmc");
  if (!g_obb_fs) return;

  const char *fs_path = path + 5;
  for (unsigned i = 0; i < OBB_READ_HANDLE_COUNT; ++i) {
    if (R_FAILED(fsFsOpenFile(g_obb_fs, fs_path, FsOpenMode_Read,
                              &g_read_files[g_read_file_count])))
      break;
    mutexInit(&g_read_file_locks[g_read_file_count]);
    g_read_file_count++;
  }
}
#endif


static size_t canonicalize(const char *src, char *dst, size_t cap) {
  size_t n = 0;
  int slash = 0;
  if (!src || !cap) return 0;
  while (*src == '/' || *src == '\\') src++;
  while (*src && n + 1 < cap) {
    char c = *src++;
    if (c == '\\' || c == '/') {
      if (slash) continue;
      slash = 1;
      dst[n++] = '/';
    } else {
      slash = 0;
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      dst[n++] = c;
    }
  }
  while (n && dst[n - 1] == '/') n--;
  dst[n] = 0;
  return n;
}

static void hot_cache_clear_locked(void) {
  for (size_t i = 0; i < OBB_HOT_CACHE_SLOTS; ++i) {
    free(g_hot_assets[i].bytes);
    g_hot_assets[i] = (ObbHotAsset){0};
  }
  g_hot_asset_bytes = 0;
  g_hot_asset_stamp = 0;
}

typedef struct {
  const uint8_t *bytes;
  size_t size;
  size_t slot;
} ObbHotPin;

/* A cache hit used to malloc+memcpy as much as 16 MiB while g_lock was held.
 * RF has parallel resource workers, so that turned an otherwise cheap cache hit
 * into a stop-the-world section for every other OBB lookup.  Pin the immutable
 * cached allocation under the lock, copy it after releasing the lock, then
 * unpin. Eviction skips pinned slots. */
static int hot_cache_pin_locked(const char *key, ObbHotPin *pin) {
  if (pin) *pin = (ObbHotPin){0};
  if (!key || !*key || !pin) return 0;
  for (size_t i = 0; i < OBB_HOT_CACHE_SLOTS; ++i) {
    ObbHotAsset *asset = &g_hot_assets[i];
    if (!asset->used || strcmp(asset->name, key)) continue;
    asset->readers++;
    asset->stamp = ++g_hot_asset_stamp;
    pin->bytes = asset->bytes;
    pin->size = asset->size;
    pin->slot = i;
    return 1;
  }
  return 0;
}

static void hot_cache_unpin_locked(const ObbHotPin *pin) {
  if (!pin || pin->slot >= OBB_HOT_CACHE_SLOTS) return;
  ObbHotAsset *asset = &g_hot_assets[pin->slot];
  if (asset->used && asset->bytes == pin->bytes && asset->readers)
    asset->readers--;
}

int obb_hot_acquire(const char *name, const void **out_bytes, size_t *out_size,
                    uintptr_t *token) {
  if (out_bytes) *out_bytes = NULL;
  if (out_size) *out_size = 0;
  if (token) *token = 0;
  if (!name || !out_bytes || !token || !g_lock_ready) return 0;
  char key[OBB_MAX_NAME];
  canonicalize(name, key, sizeof(key));
  ObbHotPin pin;
  mutexLock(&g_lock);
  const int hit = hot_cache_pin_locked(key, &pin);
  mutexUnlock(&g_lock);
  if (!hit) return 0;
  *out_bytes = pin.bytes;
  if (out_size) *out_size = pin.size;
  *token = (uintptr_t)(pin.slot + 1u);
  return 1;
}

void obb_hot_release(uintptr_t token) {
  if (!token || !g_lock_ready) return;
  const size_t slot = (size_t)(token - 1u);
  if (slot >= OBB_HOT_CACHE_SLOTS) return;
  mutexLock(&g_lock);
  ObbHotAsset *asset = &g_hot_assets[slot];
  if (asset->used && asset->readers) asset->readers--;
  mutexUnlock(&g_lock);
}

static size_t hot_cache_oldest_slot_locked(size_t excluded) {
  size_t selected = SIZE_MAX;
  uint64_t oldest = UINT64_MAX;
  for (size_t i = 0; i < OBB_HOT_CACHE_SLOTS; ++i) {
    if (i == excluded || !g_hot_assets[i].used || g_hot_assets[i].readers)
      continue;
    if (g_hot_assets[i].stamp < oldest) {
      oldest = g_hot_assets[i].stamp;
      selected = i;
    }
  }
  return selected;
}

static void hot_cache_evict_locked(size_t slot) {
  if (slot >= OBB_HOT_CACHE_SLOTS || !g_hot_assets[slot].used ||
      g_hot_assets[slot].readers)
    return;
  if (g_hot_assets[slot].size <= g_hot_asset_bytes)
    g_hot_asset_bytes -= g_hot_assets[slot].size;
  else
    g_hot_asset_bytes = 0;
  free(g_hot_assets[slot].bytes);
  g_hot_assets[slot] = (ObbHotAsset){0};
}

/* Takes ownership of copy whether insertion succeeds or not. */
static void hot_cache_store_owned_locked(const char *key, uint8_t *copy,
                                         size_t size) {
  if (!copy) return;
  size_t slot = SIZE_MAX;
  for (size_t i = 0; i < OBB_HOT_CACHE_SLOTS; ++i) {
    if (g_hot_assets[i].used && !strcmp(g_hot_assets[i].name, key)) {
      /* Another worker installed the same asset while our decode/copy ran. */
      free(copy);
      g_hot_assets[i].stamp = ++g_hot_asset_stamp;
      return;
    }
    if (slot == SIZE_MAX && !g_hot_assets[i].used) slot = i;
  }
  if (slot == SIZE_MAX) {
    slot = hot_cache_oldest_slot_locked(SIZE_MAX);
    if (slot == SIZE_MAX) { free(copy); return; }
    hot_cache_evict_locked(slot);
  }
  while (g_hot_asset_bytes > OBB_HOT_CACHE_MAX_BYTES - size) {
    const size_t victim = hot_cache_oldest_slot_locked(slot);
    if (victim == SIZE_MAX) { free(copy); return; }
    hot_cache_evict_locked(victim);
  }

  ObbHotAsset *asset = &g_hot_assets[slot];
  snprintf(asset->name, sizeof(asset->name), "%s", key);
  asset->bytes = copy;
  asset->size = size;
  asset->stamp = ++g_hot_asset_stamp;
  asset->readers = 0;
  asset->used = 1;
  g_hot_asset_bytes += size;
}

/* Cache insertion also used to allocate+copy under g_lock. Build the retained
 * copy first, then hold the lock only for LRU metadata and pointer ownership. */
static void hot_cache_store(const char *key, const void *bytes, size_t size) {
  if (!key || !*key || !bytes || !size ||
      size > OBB_HOT_CACHE_MAX_ASSET || size > OBB_HOT_CACHE_MAX_BYTES)
    return;
  uint8_t *copy = malloc(size);
  if (!copy) return;
  memcpy(copy, bytes, size);
  mutexLock(&g_lock);
  hot_cache_store_owned_locked(key, copy, size);
  mutexUnlock(&g_lock);
}

static int add_name(const char *name, uint64_t offset, uint32_t packed_size,
                    uint32_t size, int storage_kind) {
  char key[OBB_MAX_NAME];
  if (!canonicalize(name, key, sizeof(key))) return 0;
  if (g_entry_count == g_entry_capacity) {
    const size_t capacity = g_entry_capacity ? g_entry_capacity * 2 : 1024;
    ObbEntry *entries = realloc(g_entries, capacity * sizeof(*entries));
    if (!entries) return -1;
    g_entries = entries;
    g_entry_capacity = capacity;
  }
  g_entries[g_entry_count].name = strdup(key);
  if (!g_entries[g_entry_count].name) return -1;
  g_entries[g_entry_count].offset = offset;
  g_entries[g_entry_count].packed_size = packed_size;
  g_entries[g_entry_count].size = size;
  if (storage_kind < OBB_STORAGE_AUTO || storage_kind > OBB_STORAGE_ZSTD)
    storage_kind = OBB_STORAGE_AUTO;
  g_entries[g_entry_count].storage_kind = (uint8_t)storage_kind;
  g_entry_count++;
  return 0;
}

static size_t decode_name(const uint8_t *data, size_t size, size_t pos,
                          char *out, size_t cap) {
  size_t n = 0;
  while (pos + 4 <= size && n + 1 < cap) {
    uint8_t c = data[pos];
    pos += 4;
    if (!c) {
      out[n] = 0;
      return pos;
    }
    out[n++] = (char)c;
  }
  out[0] = 0;
  return 0;
}

static int add_asset_names(const char *group, const char *name,
                           uint64_t offset, uint32_t packed_size,
                           uint32_t size, int storage_kind) {
  if (add_name(name, offset, packed_size, size, storage_kind) < 0)
    return -1;
  if (group && *group) {
    char full[OBB_MAX_NAME];
    const size_t group_len = strlen(group), name_len = strlen(name);
    if (group_len + 1 + name_len >= sizeof(full)) return 0;
    memcpy(full, group, group_len);
    full[group_len] = '/';
    memcpy(full + group_len + 1, name, name_len + 1);
    if (add_name(full, offset, packed_size, size, storage_kind) < 0)
      return -1;
  }
  return 0;
}

static int parse_pgsr(uint64_t archive_offset, uint32_t archive_size,
                      const char *group) {
  uint8_t header[80];
  if (archive_size < sizeof(header) || read_at(archive_offset, header, sizeof(header)) < 0)
    return -1;
  if (memcmp(header, "pgsr", 4) != 0)
    return -1;

  const uint32_t type = rd32(header + 16);
  const uint32_t base = rd32(header + 20);
  uint32_t stream_offset = 0, packed_size = 0, size = 0;
  for (int i = 0; i < 2; i++) {
    const uint8_t *stream = header + 24 + i * 16;
    if (rd32(stream + 8)) {
      stream_offset = rd32(stream + 0);
      packed_size = rd32(stream + 4);
      size = rd32(stream + 8);
    }
  }
  const uint32_t info_size = rd32(header + 72);
  const uint32_t info_offset = rd32(header + 76);
  /* PVZ2 stores marker containers such as DevFolderPresent as empty type-3
   * records: they have no filename and no decoded stream. They are metadata,
   * not assets, so do not reject the otherwise valid archive. */
  if (type == 3 && (!size || !info_offset)) {
    debugPrintf("obb: skip empty PGSR marker %s\n", group ? group : "(unnamed)");
    return 0;
  }
  if (!info_size || (uint64_t)info_offset + info_size > archive_size)
    return -1;

  uint8_t *info = malloc(info_size);
  if (!info || read_at(archive_offset + info_offset, info, info_size) < 0) {
    free(info);
    return -1;
  }

  int rc = 0;
  size_t pos = 0;
  if (type == 3) {
    char name[OBB_MAX_NAME];
    if (!decode_name(info, info_size, 0, name, sizeof(name)) || !size) {
      rc = -1;
    } else {
      /* Type 3 stream offsets are relative to the PGSR record itself. */
      const uint64_t data_offset = archive_offset + stream_offset;
      if (data_offset + packed_size > archive_offset + archive_size)
        rc = -1;
      else
        /* Type-3 records carry packed/decoded stream sizes and may be zlib. */
        rc = add_asset_names(group, name, data_offset, packed_size, size,
                             OBB_STORAGE_AUTO);
    }
  } else if (type <= 1) {
    /* Type 0/1 records contain several files inside one PGSR stream. */
    while (pos + 16 <= info_size) {
      char name[OBB_MAX_NAME];
      size_t next = decode_name(info, info_size, pos, name, sizeof(name));
      if (!next) break;
      pos = next;
      if (pos + 12 > info_size) break;
      const uint32_t marker = rd32(info + pos);
      uint32_t inner_offset = rd32(info + pos + 4);
      uint32_t inner_size = rd32(info + pos + 8);
      pos += 12;
      if (marker) {
        if (pos + 20 > info_size) break;
        pos += 20;
        inner_offset = 0;
        inner_size = 0;
      }
      if (!inner_size) {
        inner_offset = stream_offset;
        inner_size = size;
      }
      const uint64_t data_offset = archive_offset + base + inner_offset;
      if (data_offset + inner_size > archive_offset + archive_size)
        continue;
      /* Type-0/1 entries are byte ranges inside the PGSR stream, not zlib
       * members. Mark them raw so runtime reads can skip a guaranteed-failing
       * uncompress() call before memcpy. */
      if (add_asset_names(group, name, data_offset, inner_size, inner_size,
                          OBB_STORAGE_RAW) < 0) {
        rc = -1;
        break;
      }
    }
  } else if (type == 2) {
    /* Reflourished uses type-2 PGSR records for a single UTF-32-style path
     * backed by a padded Zstandard frame. Keep the current fast indexer and
     * tag only these entries for Zstd decoding at read time. */
    char name[OBB_MAX_NAME];
    if (!decode_name(info, info_size, 0, name, sizeof(name)) || !size ||
        !packed_size || stream_offset > archive_size ||
        packed_size > archive_size - stream_offset) {
      rc = -1;
    } else {
      const uint64_t data_offset = archive_offset + stream_offset;
      rc = add_asset_names(group, name, data_offset, packed_size, size,
                           OBB_STORAGE_ZSTD);
    }
  } else {
    debugPrintf("obb: unsupported PGSR type %u in %s\n", type,
                group ? group : "(unnamed)");
  }
  free(info);
  return rc;
}

static void clear_entries(void) {
  for (size_t i = 0; i < g_entry_count; i++)
    free(g_entries[i].name);
  free(g_entries);
  g_entries = NULL;
  g_entry_count = 0;
  g_entry_capacity = 0;
}

static int compare_entries(const void *left, const void *right) {
  return strcmp(((const ObbEntry *)left)->name, ((const ObbEntry *)right)->name);
}

static int compare_entry_key(const void *key, const void *entry) {
  return strcmp(key, ((const ObbEntry *)entry)->name);
}

static int contains_bytes(const uint8_t *data, size_t size,
                          const char *needle) {
  const size_t length = strlen(needle);
  if (!length || length > size) return 0;
  for (size_t i = 0; i + length <= size; i++)
    if (!memcmp(data + i, needle, length)) return 1;
  return 0;
}

/* The Product/Version lines are emitted later by libPVZ2 itself, after it
 * opens the raw 1BSR file.  They are not JNI values.  Log the archive facts
 * and every plausible metadata stream here so a blank native Version can be
 * diagnosed from the next Switch log without substituting a made-up value. */
static int has_metadata_token(const char *name, const char *token) {
  const size_t length = strlen(token);
  const char *match = name;
  while ((match = strstr(match, token)) != NULL) {
    const char before = match == name ? '/' : match[-1];
    const char after = match[length];
    if ((before == '/' || before == '_' || before == '-' || before == '.') &&
        (after == 0 || after == '/' || after == '_' || after == '-' || after == '.'))
      return 1;
    match++;
  }
  return 0;
}

static void log_metadata_probe(const uint8_t *header) {
  size_t candidates = 0;
  const size_t max_candidates = 12;

  debugPrintf("obb: metadata: 1BSR bytes=%llu header[04,08,0c]=%08x,%08x,%08x; XAPK version=%s\n",
              (unsigned long long)g_file_size, rd32(header + 4), rd32(header + 8),
              rd32(header + 12), GAME_VERSION);
  for (size_t i = 0; i < g_entry_count; i++) {
    const char *name = g_entries[i].name;
    if (!has_metadata_token(name, "version") && !has_metadata_token(name, "build") &&
        !has_metadata_token(name, "product"))
      continue;
    if (candidates < max_candidates)
      debugPrintf("obb: metadata candidate: %s (%u bytes)\n", name,
                  g_entries[i].size);
    candidates++;
  }
  if (!candidates)
    debugPrintf("obb: metadata: no standalone version/build/product stream; the later blank native Version line is not a VFS or JNI lookup.\n");
  else if (candidates > max_candidates)
    debugPrintf("obb: metadata: %zu candidate streams total (%zu shown)\n",
                candidates, max_candidates);
}

static void *read_embedded_lawnstrings(size_t *out_size);

#define OBB_CACHE_PATH DATA_DIR "/No_Backup/obb_index_v1.bin"
#define OBB_CACHE_TMP  DATA_DIR "/No_Backup/obb_index_v1.bin.tmp"
#define OBB_CACHE_HEADER_SIZE 40u
#define OBB_CACHE_ENTRY_HEADER_SIZE 24u
#define OBB_CACHE_VERSION 3u
static const uint8_t k_obb_cache_magic[8] = { 'P','V','Z','2','I','D','X','1' };

/* Parsing 2,644 PGSR containers from the 1 GiB OBB costs about 1.5 seconds on
 * every launch.  Cache only the derived filename/offset table.  The cache is
 * accepted only when the archive size, container table metadata and header
 * fingerprint still match; any malformed record falls back to a full parse. */
static int obb_cache_load(const uint8_t *archive_header, uint32_t files,
                          uint32_t table_offset) {
  FILE *file = fopen(OBB_CACHE_PATH, "rb");
  if (!file) return -1;

  /* The cache contains thousands of short records.  The old loader issued a
   * separate fread for every 24-byte record and every filename, which turns a
   * compact cache hit into >10k tiny SD/stdio operations.  Read it once and
   * parse linearly in memory instead. */
  if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return -1; }
  const long file_len = ftell(file);
  if (file_len < (long)OBB_CACHE_HEADER_SIZE || file_len > 16 * 1024 * 1024L ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return -1;
  }
  const size_t blob_size = (size_t)file_len;
  uint8_t *blob = (uint8_t *)malloc(blob_size);
  if (!blob) { fclose(file); return -1; }
  const size_t got = fread(blob, 1, blob_size, file);
  const int close_ok = fclose(file) == 0;
  if (got != blob_size || !close_ok) { free(blob); return -1; }

  const uint8_t *cursor = blob;
  const uint8_t *end = blob + blob_size;
  const uint8_t *header = cursor;
  cursor += OBB_CACHE_HEADER_SIZE;
  const uint32_t cache_version = rd32(header + 8);
  /* v1 had no storage byte; v2 used byte 12 as a raw boolean; v3 extends
   * that byte to AUTO/RAW/ZSTD so Reflourished type-2 entries survive cache
   * reloads without changing the compact record shape. */
  int ok = !memcmp(header, k_obb_cache_magic, sizeof(k_obb_cache_magic)) &&
           (cache_version == 1u || cache_version == 2u ||
            cache_version == OBB_CACHE_VERSION) &&
           rd32(header + 12) == files &&
           rd32(header + 16) == table_offset &&
           rd64(header + 24) == g_file_size &&
           rd32(header + 32) == fnv1a32(archive_header, 0x30);
  const uint32_t entries = ok ? rd32(header + 20) : 0;
  if (!ok || entries == 0 || entries > 20000) {
    free(blob);
    return -1;
  }

  clear_entries();
  char name[OBB_MAX_NAME];
  for (uint32_t i = 0; i < entries; i++) {
    if ((size_t)(end - cursor) < OBB_CACHE_ENTRY_HEADER_SIZE) { ok = 0; break; }
    const uint8_t *record = cursor;
    cursor += OBB_CACHE_ENTRY_HEADER_SIZE;
    const uint32_t name_len = rd32(record + 0);
    const uint32_t packed_size = rd32(record + 4);
    const uint32_t size = rd32(record + 8);
    int storage_kind = OBB_STORAGE_AUTO;
    if (cache_version == 2u)
      storage_kind = record[12] ? OBB_STORAGE_RAW : OBB_STORAGE_AUTO;
    else if (cache_version >= 3u) {
      if (record[12] > OBB_STORAGE_ZSTD) { ok = 0; break; }
      storage_kind = record[12];
    }
    const uint64_t offset = rd64(record + 16);
    if (!name_len || name_len >= sizeof(name) || !size ||
        offset > g_file_size || packed_size > g_file_size - offset ||
        (size_t)(end - cursor) < name_len) {
      ok = 0;
      break;
    }
    memcpy(name, cursor, name_len);
    cursor += name_len;
    name[name_len] = 0;
    if (add_name(name, offset, packed_size, size, storage_kind) < 0) { ok = 0; break; }
  }
  if (ok && cursor != end) ok = 0;
  free(blob);
  if (!ok || g_entry_count != entries) {
    clear_entries();
    return -1;
  }
  qsort(g_entries, g_entry_count, sizeof(*g_entries), compare_entries);
  debugPrintf("obb: index cache hit (%zu assets)\n", g_entry_count);
  return 0;
}

static void obb_cache_save(const uint8_t *archive_header, uint32_t files,
                           uint32_t table_offset) {
  if (!g_entry_count || g_entry_count > UINT32_MAX) return;
  remove(OBB_CACHE_TMP);
  FILE *file = fopen(OBB_CACHE_TMP, "wb");
  if (!file) return;

  uint8_t header[OBB_CACHE_HEADER_SIZE] = {0};
  memcpy(header, k_obb_cache_magic, sizeof(k_obb_cache_magic));
  wr32(header + 8, OBB_CACHE_VERSION);
  wr32(header + 12, files);
  wr32(header + 16, table_offset);
  wr32(header + 20, (uint32_t)g_entry_count);
  wr64(header + 24, g_file_size);
  wr32(header + 32, fnv1a32(archive_header, 0x30));
  int ok = fwrite(header, 1, sizeof(header), file) == sizeof(header);
  for (size_t i = 0; ok && i < g_entry_count; i++) {
    const ObbEntry *entry = &g_entries[i];
    const size_t name_len = strlen(entry->name);
    if (!name_len || name_len >= OBB_MAX_NAME || name_len > UINT32_MAX) { ok = 0; break; }
    uint8_t record[OBB_CACHE_ENTRY_HEADER_SIZE] = {0};
    wr32(record + 0, (uint32_t)name_len);
    wr32(record + 4, entry->packed_size);
    wr32(record + 8, entry->size);
    record[12] = entry->storage_kind;
    wr64(record + 16, entry->offset);
    ok = fwrite(record, 1, sizeof(record), file) == sizeof(record) &&
         fwrite(entry->name, 1, name_len, file) == name_len;
  }
  if (ok && fflush(file) != 0) ok = 0;
  if (fclose(file) != 0) ok = 0;
  if (!ok || rename(OBB_CACHE_TMP, OBB_CACHE_PATH) != 0) {
    remove(OBB_CACHE_TMP);
    return;
  }
  debugPrintf("obb: index cache saved (%zu assets)\n", g_entry_count);
}

int obb_open(const char *path) {
  obb_close();
#if PVZ2_REFLOURISHED
  g_archive_path[0] = 0;
  g_lazy_direct_attempted = 0;
#endif
  g_file = fopen(path, "rb");
  if (!g_file) {
    debugPrintf("obb: fopen(%s) failed\n", path ? path : "(null)");
    return -1;
  }
  if (fseek(g_file, 0, SEEK_END) != 0 || ftell(g_file) < 0) {
    obb_close();
    return -1;
  }
  g_file_size = (uint64_t)ftell(g_file);
  rewind(g_file);
#if OBB_ENABLE_DIRECT_READ_POOL
  open_read_files(path);
#endif


  uint8_t header[0x30];
  if (g_file_size < sizeof(header) || read_at(0, header, sizeof(header)) < 0 ||
      memcmp(header, "1bsr", 4) != 0) {
    debugPrintf("obb: %s is not a 1BSR archive\n", path);
    obb_close();
    return -1;
  }
  const uint32_t files = rd32(header + 0x28);
  const uint32_t table_offset = rd32(header + 0x2c);
  if ((uint64_t)table_offset + (uint64_t)files * OBB_TABLE_ENTRY_SIZE > g_file_size) {
    obb_close();
    return -1;
  }
  if (!g_lock_ready) {
    mutexInit(&g_lock);
    g_lock_ready = 1;
  }
  if (!g_index_lock_ready) {
    mutexInit(&g_index_lock);
    g_index_lock_ready = 1;
  }

  memcpy(g_archive_header, header, sizeof(g_archive_header));
#if PVZ2_REFLOURISHED
  if (path) snprintf(g_archive_path, sizeof(g_archive_path), "%s", path);
#endif
  g_archive_files = files;
  g_archive_table_offset = table_offset;
  __atomic_store_n(&g_index_ready, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_runtime_index_build_allowed, 0, __ATOMIC_RELEASE);

  if (obb_cache_load(header, files, table_offset) == 0) {
    __atomic_store_n(&g_index_ready, 1, __ATOMIC_RELEASE);
    debugPrintf("obb: opened %s (%u containers, %zu assets; cached index)\n",
                path, files, g_entry_count);
    log_metadata_probe(header);
    return 0;
  }

  /* Critical cold-boot change: do not synchronously parse every PGSR here.
   * Fix15 proved the archive itself opens in ~1 ms while this derived scan
   * costs ~2.57 s and no successful OBB read occurs during title startup. */
  clear_entries();
  debugPrintf("obb: opened %s (%u containers; index deferred)\n", path, files);
  return 0;
}

static int obb_build_index_locked(void) {
  if (__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) return 0;
  if (!g_file || !g_archive_files) return -1;

  clear_entries();
  uint8_t entry[OBB_TABLE_ENTRY_SIZE];
  char group[OBB_MAX_NAME];
  for (uint32_t i = 0; i < g_archive_files; i++) {
    const uint64_t table_entry = g_archive_table_offset +
        (uint64_t)i * OBB_TABLE_ENTRY_SIZE;
    if (read_at(table_entry, entry, sizeof(entry)) < 0) {
      clear_entries();
      return -1;
    }
    memcpy(group, entry, 0x80);
    group[0x7f] = 0;
    group[sizeof(group) - 1] = 0;
    uint32_t end = 0;
    while (end < 0x80 && group[end]) end++;
    group[end] = 0;
    const uint32_t offset = rd32(entry + 0x80);
    const uint32_t size = rd32(entry + 0x84);
    if (!size || (uint64_t)offset + size > g_file_size) continue;
    if (parse_pgsr(offset, size, group) < 0) {
      debugPrintf("obb: failed PGSR entry %u (%s)\n", i, group);
      clear_entries();
      return -1;
    }
  }
  qsort(g_entries, g_entry_count, sizeof(*g_entries), compare_entries);
  obb_cache_save(g_archive_header, g_archive_files, g_archive_table_offset);
  __atomic_store_n(&g_index_ready, 1, __ATOMIC_RELEASE);
  return 0;
}

static int obb_ensure_index(void) {
  if (__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) return 0;
  if (!g_index_lock_ready) return -1;
  mutexLock(&g_index_lock);
  const int rc = __atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)
      ? 0 : obb_build_index_locked();
  mutexUnlock(&g_index_lock);
  return rc;
}

int obb_prepare_index(const char *path) {
  if (obb_open(path) < 0) return -1;
  const int rc = obb_ensure_index();
  obb_close();
  return rc;
}

void obb_allow_runtime_index_build(void) {
  __atomic_store_n(&g_runtime_index_build_allowed, 1, __ATOMIC_RELEASE);
}

void obb_close(void) {
  if (g_lock_ready) mutexLock(&g_lock);
  hot_cache_clear_locked();
  clear_entries();
  close_read_files();
  if (g_file) fclose(g_file);
  g_file = NULL;
  g_file_size = 0;
  g_archive_files = 0;
  g_archive_table_offset = 0;
  __atomic_store_n(&g_index_ready, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_runtime_index_build_allowed, 0, __ATOMIC_RELEASE);
  memset(g_archive_header, 0, sizeof(g_archive_header));
#if PVZ2_REFLOURISHED
  g_archive_path[0] = 0;
  g_lazy_direct_attempted = 0;
#endif
  if (g_lock_ready) mutexUnlock(&g_lock);
}

static ObbEntry *find_entry(const char *name) {
  char key[OBB_MAX_NAME];
  canonicalize(name, key, sizeof(key));
  ObbEntry *entry = bsearch(key, g_entries, g_entry_count, sizeof(*g_entries),
                             compare_entry_key);
  if (entry) return entry;
  if (!strncmp(key, "assets/", 7)) {
    entry = bsearch(key + 7, g_entries, g_entry_count, sizeof(*g_entries),
                    compare_entry_key);
    if (entry) return entry;
  }
  /* Android exposes the combined package archive as packages/..., while the
   * OBB index stores it under Packages/PACKAGES/.... */
  if (!strncmp(key, "packages/", 9)) {
    char alias[OBB_MAX_NAME];
    const int length = snprintf(alias, sizeof(alias), "packages/packages/%s",
                                key + 9);
    if (length > 0 && (size_t)length < sizeof(alias))
      return bsearch(alias, g_entries, g_entry_count, sizeof(*g_entries),
                     compare_entry_key);
  }
  return NULL;
}

int obb_exists(const char *name) {
  if (!g_file || !name) return 0;
  if (!__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) {
    if (!__atomic_load_n(&g_runtime_index_build_allowed, __ATOMIC_ACQUIRE)) return 0;
    if (obb_ensure_index() < 0) return 0;
  }
  return find_entry(name) != NULL;
}


int obb_get_raw_file_info(const char *name, uint64_t *out_offset, size_t *out_size) {
  if (out_offset) *out_offset = 0;
  if (out_size) *out_size = 0;
  if (!g_file || !g_lock_ready || !name) return 0;

  if (!__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) {
    if (!__atomic_load_n(&g_runtime_index_build_allowed, __ATOMIC_ACQUIRE))
      return 0;
    if (obb_ensure_index() < 0) return 0;
  }

  mutexLock(&g_lock);
  ObbEntry *entry = find_entry(name);
  if (!entry || !entry->size) {
    mutexUnlock(&g_lock);
    return 0;
  }

  const int storage_kind = entry->storage_kind;
  const uint32_t packed_size = entry->packed_size;
  const uint64_t offset = entry->offset;
  const size_t size = entry->size;
  mutexUnlock(&g_lock);

  /* Android AssetManager.openFd only succeeds for bytes that are physically
   * seekable as-is. Explicit RAW entries qualify only when the slot length
   * matches. Type-3 AUTO equal-size entries require a two-byte RFC1950 sniff:
   * equal sizes alone are not proof that the stream is uncompressed. */
  int direct = storage_kind == OBB_STORAGE_RAW && packed_size == size;
  if (!direct && storage_kind == OBB_STORAGE_AUTO && packed_size == size) {
    uint8_t header[2] = {0};
    if (size < sizeof(header) ||
        (read_at_existing_archive(offset, header, sizeof(header)) == 0 &&
         !looks_like_zlib_stream(header, sizeof(header))))
      direct = 1;
  }
  if (!direct) return 0;

  if (out_offset) *out_offset = offset;
  if (out_size) *out_size = size;
  return 1;
}

#if PVZ2_REFLOURISHED
static int rf_sd_file_size_fast(const char *path, uint64_t *out_size) {
  if (out_size) *out_size = 0;
  if (!path || strncmp(path, "sdmc:", 5) != 0) return 0;
  FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
  if (!fs) return 0;
  FsFile file;
  if (R_FAILED(fsFsOpenFile(fs, path + 5, FsOpenMode_Read, &file))) return 0;
  s64 size = 0;
  const Result rc = fsFileGetSize(&file, &size);
  fsFileClose(&file);
  if (R_FAILED(rc) || size < 0) return 0;
  if (out_size) *out_size = (uint64_t)size;
  return 1;
}

/* Android openFd() cannot expose compressed APK/OBB entries. On Switch we own
 * the compatibility filesystem, so materialize the already-decoded logical
 * asset into a stable, seekable cache file. The filename includes immutable
 * OBB entry metadata; a changed archive naturally gets a different cache key.
 * This keeps RF's fd/offset fast path available on repeat launches without
 * changing the asset bytes or requiring a CPU/clock boost. */
int obb_materialize_seekable(const char *name, char *out_path,
                             size_t out_path_size, size_t *out_size) {
  if (out_path && out_path_size) out_path[0] = 0;
  if (out_size) *out_size = 0;
  if (!g_file || !g_lock_ready || !name || !out_path || out_path_size < 32)
    return 0;
  if (!__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) return 0;

  char key[OBB_MAX_NAME];
  canonicalize(name, key, sizeof(key));
  mutexLock(&g_lock);
  ObbEntry *entry = find_entry(name);
  if (!entry || !entry->size) {
    mutexUnlock(&g_lock);
    return 0;
  }
  const uint64_t offset = entry->offset;
  const uint32_t packed_size = entry->packed_size;
  const uint32_t size = entry->size;
  const int storage_kind = entry->storage_kind;
  mutexUnlock(&g_lock);

  /* Raw assets already have a true OBB fd representation. For AUTO/equal-size
   * type-3 entries, classify the bytes instead of assuming equal sizes imply
   * raw storage. Keep a hard cap so a malformed/giant package can never turn
   * this into an unbounded SD/memory cache. */
  if (size > (128u * 1024u * 1024u)) return 0;
  if (storage_kind == OBB_STORAGE_RAW) return 0;
  if (storage_kind == OBB_STORAGE_AUTO && packed_size == size) {
    uint8_t header[2] = {0};
    if (size < sizeof(header) ||
        (read_at_existing_archive(offset, header, sizeof(header)) == 0 &&
         !looks_like_zlib_stream(header, sizeof(header))))
      return 0;
  }

  const uint32_t key_hash = fnv1a32(key, strlen(key));
  const uint32_t archive_hash = fnv1a32(g_archive_header, sizeof(g_archive_header));
  char cache_dir[512];
  snprintf(cache_dir, sizeof(cache_dir), DATA_DIR "/cache/rf_seekable_v1");
  (void)mkdir(cache_dir, 0777);
  char cache_path[768];
  const int path_len = snprintf(cache_path, sizeof(cache_path),
      DATA_DIR "/cache/rf_seekable_v1/%08x_%08x_%08x_%08x_%016llx.bin",
      archive_hash, key_hash, size, packed_size, (unsigned long long)offset);
  if (path_len <= 0 || (size_t)path_len >= sizeof(cache_path)) return 0;

  uint64_t cached_size = 0;
  if (rf_sd_file_size_fast(cache_path, &cached_size)) {
    if (cached_size == (uint64_t)size) {
      snprintf(out_path, out_path_size, "%s", cache_path);
      if (out_size) *out_size = size;
      return 1;
    }
    remove(cache_path);
  }

  const u64 begin = armGetSystemTick();
  size_t decoded_size = 0;
  void *decoded = obb_read(name, &decoded_size);
  if (!decoded || decoded_size != size) {
    free(decoded);
    return 0;
  }
  char tmp_path[800];
  if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", cache_path) <= 0) {
    free(decoded);
    return 0;
  }
  FILE *tmp = fopen(tmp_path, "wb");
  int ok = tmp && fwrite(decoded, 1, decoded_size, tmp) == decoded_size;
  if (tmp && fclose(tmp) != 0) ok = 0;
  free(decoded);
  if (!ok || rename(tmp_path, cache_path) != 0) {
    remove(tmp_path);
    return 0;
  }
  snprintf(out_path, out_path_size, "%s", cache_path);
  if (out_size) *out_size = size;
  const u64 end = armGetSystemTick();
  const u64 hz = armGetSystemTickFreq();
  const unsigned long long ms = hz ?
      (unsigned long long)(((end - begin) * 1000ull) / hz) : 0ull;
  if (ms >= PVZ2_REFLOURISHED_ASSET_INFO_SLOW_MS)
    debugPrintf("obb: RF seekable cache STORE %s size=%u in %llums\n",
                key, size, ms);
  return 1;
}
#endif

void *obb_read(const char *name, size_t *out_size) {
  if (out_size) *out_size = 0;
  if (!g_file || !g_lock_ready || !name) return NULL;

  if (!__atomic_load_n(&g_index_ready, __ATOMIC_ACQUIRE)) {
    /* A missing/stale cache must never put the expensive PGSR scan back on
     * the pre-logo critical path. Runtime index construction is enabled only
     * after title loading has finished. */
    if (!__atomic_load_n(&g_runtime_index_build_allowed, __ATOMIC_ACQUIRE))
      return NULL;
    if (obb_ensure_index() < 0) return NULL;
  }

  char key[OBB_MAX_NAME];
  canonicalize(name, key, sizeof(key));

  /* Protect only mutable cache metadata. The sorted entry table is immutable;
   * copy the requested entry fields and release the lock before SD I/O/zlib. */
  mutexLock(&g_lock);
  ObbHotPin cached_pin;
  if (hot_cache_pin_locked(key, &cached_pin)) {
    mutexUnlock(&g_lock);
    uint8_t *cached = malloc(cached_pin.size ? cached_pin.size : 1);
    if (cached && cached_pin.size)
      memcpy(cached, cached_pin.bytes, cached_pin.size);
    mutexLock(&g_lock);
    hot_cache_unpin_locked(&cached_pin);
    mutexUnlock(&g_lock);
    if (!cached) return NULL;
    if (out_size) *out_size = cached_pin.size;
    return cached;
  }

  ObbEntry *entry = find_entry(name);
  if (!entry || !entry->size) {
    mutexUnlock(&g_lock);
    if (!strcmp(key, "packages/lawnstrings-en-us.rton"))
      return read_embedded_lawnstrings(out_size);
    return NULL;
  }

  const uint64_t offset = entry->offset;
  const uint32_t packed_size = entry->packed_size;
  const uint32_t size = entry->size;
  const int storage_kind = entry->storage_kind;
  mutexUnlock(&g_lock);
#if PVZ2_REFLOURISHED
  const u64 rf_read_begin = armGetSystemTick();
#endif

  uint8_t *packed = NULL;
  uint8_t *result = NULL;
  int rc = Z_DATA_ERROR;

  /* Stored bytes are the common RF path. Read them directly into the caller's
   * result buffer: the old code allocated a second packed buffer and copied the
   * complete asset once more for no semantic reason. */
  if (storage_kind == OBB_STORAGE_RAW && packed_size == size) {
    result = malloc(size ? size : 1);
    if (!result || read_at(offset, result, size) < 0) {
      free(result);
      return NULL;
    }
    rc = Z_OK;
  } else if (storage_kind == OBB_STORAGE_AUTO && packed_size == size) {
    /* Read once into result. Most equal-size type-3 entries are raw and can be
     * returned immediately. If the bytes really have a valid zlib header,
     * decode into a second buffer; on zlib failure retain the historical exact-
     * size raw fallback so archive compatibility is unchanged. */
    result = malloc(size ? size : 1);
    if (!result || read_at(offset, result, size) < 0) {
      free(result);
      return NULL;
    }
    if (!looks_like_zlib_stream(result, size)) {
      rc = Z_OK;
    } else {
      uint8_t *decoded = malloc(size ? size : 1);
      if (!decoded) { free(result); return NULL; }
      uLongf decoded_size = size;
      const int zrc = uncompress(decoded, &decoded_size, result, packed_size);
      if (zrc == Z_OK && decoded_size == size) {
        free(result);
        result = decoded;
      } else {
        free(decoded); /* preserve prior equal-size raw fallback */
      }
      rc = Z_OK;
    }
  } else {
    packed = malloc(packed_size ? packed_size : 1);
    result = malloc(size ? size : 1);
    if (!packed || !result) {
      free(packed);
      free(result);
      return NULL;
    }
    if (read_at(offset, packed, packed_size) < 0) {
      free(packed);
      free(result);
      return NULL;
    }

    if (storage_kind == OBB_STORAGE_ZSTD) {
      /* PGSR type-2 slots are padded. ZSTD_decompress() must see only the real
       * frame, not the full aligned slot, or valid assets fail with a source
       * size error. */
      const size_t frame_size = ZSTD_findFrameCompressedSize(packed, packed_size);
      if (!ZSTD_isError(frame_size) && frame_size <= packed_size) {
        const size_t decoded_size =
            ZSTD_decompress(result, size, packed, frame_size);
        if (!ZSTD_isError(decoded_size) && decoded_size == size)
          rc = Z_OK;
      }
    } else {
      uLongf decoded_size = size;
      rc = uncompress(result, &decoded_size, packed, packed_size);
      if (rc == Z_OK && decoded_size != size) rc = Z_DATA_ERROR;
    }
    free(packed);
  }

  if (rc != Z_OK) {
    free(result);
    return NULL;
  }

  hot_cache_store(key, result, size);

#if PVZ2_REFLOURISHED
  {
    const u64 rf_read_end = armGetSystemTick();
    const u64 hz = armGetSystemTickFreq();
    const unsigned long long ms = hz ?
        (unsigned long long)(((rf_read_end - rf_read_begin) * 1000ull) / hz) : 0ull;
    if (ms >= 50ull)
      debugPrintf("obb: RF slow read %s packed=%u decoded=%u storage=%d time=%llums\n",
                  key, packed_size, size, storage_kind, ms);
  }
#endif
  if (out_size) *out_size = size;
  return result;
}

void obb_startup_profile_snapshot(const char *tag) {
  (void)tag;
}

static void *read_embedded_lawnstrings(size_t *out_size) {
  size_t package_size = 0;
  uint8_t *package = obb_read("packages/packages/arcade_config.rton",
                              &package_size);
  if (!package) return NULL;

  /* The combined RTON stream is 4 KiB aligned. Select the chunk containing
   * LawnStringsData and the English sentinel, then return only that RTON. */
  size_t start = SIZE_MAX, end = package_size;
  for (size_t pos = 0; pos + 4 <= package_size; pos += 4096) {
    if (memcmp(package + pos, "RTON", 4)) continue;
    if (start != SIZE_MAX) {
      const size_t length = pos - start;
      if (contains_bytes(package + start, length, "LawnStringsData") &&
          contains_bytes(package + start, length, "Account Deleted")) {
        end = pos;
        break;
      }
    }
    start = pos;
  }

  if (start == SIZE_MAX || end <= start) {
    free(package);
    return NULL;
  }
  const size_t size = end - start;
  void *result = malloc(size);
  if (result) memcpy(result, package + start, size);
  free(package);
  if (out_size) *out_size = result ? size : 0;
  debugPrintf("obb: embedded LawnStrings-en-us.rton -> %zu bytes\n", size);
  return result;
}
