#ifndef PVZ2_CONFIG_H
#define PVZ2_CONFIG_H

#include "game_version.h"

#define PVZ2_REFLOURISHED 1

#define CXX_SO_NAME    "libc++_shared.so"
#define NIMBLE_SO_NAME "libNimble.so"
#define SO_NAME        "libPVZ2.so"
#define RFLIB_SO_NAME  "libRFLib.so"

#define RFLIB_A64_RELOCATE_OFFSET      0x1a2358u
#define RFLIB_PVZ2_HOOK_HELPER         0x1a7afcu
#define RFLIB_HOOK_SLOT_COUNT          0x00000100u
#define RFLIB_TRAMPOLINE_ARENA_SIZE    0x00100000u
#define RFLIB_PVZ2_BASE_SLOT           0x4ee828u

#define DATA_DIR "sdmc:/switch/pvz2_rf_nx"
#define OBB_NAME "main.675.com.ea.game.pvz2_rfl.obb"
#define OBB_URL "https://github.com/lantern-fans/obbybackup/releases/download/1.4.2-R1/main.675.com.ea.game.pvz2_rfl.obb"
#define PVZ2_PACKAGE_NAME "com.ea.game.pvz2_rfl"
#define PVZ2_USER_AGENT "PvZ2 Reflourished/1.4.2-R1 (Nintendo Switch)"
#define PVZ2_CDN_NAME "CDN.9.6"
#define PVZ2_CDN_DIR "No_Backup/" PVZ2_CDN_NAME
#define PVZ2_RF_CDN_NAME "CDN.1.4.2"
#define PVZ2_RF_CDN_DIR "No_Backup/" PVZ2_RF_CDN_NAME

#define SO_ZONE_MB 64

#define PVZ2_ENABLE_USER_EXCEPTION_HANDLER 1

#define PVZ2_REFLOURISHED_HOOK_TRACE 0


#define PVZ2_ENABLE_TOUCH_TRACE 0
#define PVZ2_ENABLE_GL_TRACE 0
#define PVZ2_ENABLE_AUDIO_DIAGNOSTICS 0
#define PVZ2_ENABLE_READINESS_TRACE 0
#define PVZ2_ENABLE_BLOCKER_TRACE 0
#define PVZ2_ENABLE_VERBOSE_RUNTIME_LOG 0
#define PVZ2_ENABLE_ARCHIVE_DIAGNOSTICS 0
#define PVZ2_ENABLE_IO_TIMING 0
#define PVZ2_ENABLE_STARTUP_PROFILER 0
#define PVZ2_ENABLE_STARTUP_TO_LAWN_TRACE 0

#define PVZ2_ENABLE_STARTUP_NATIVE_SCOPE_TRACE 0
#define PVZ2_ENABLE_STARTUP_SYNC_TRACE 0
#define PVZ2_ENABLE_ALLOC_TRACE 0

#define PVZ2_ENABLE_LEVEL_LOAD_PROFILER 0
#define PVZ2_ENABLE_IDENTITY_PROVENANCE_TRACE 0
#define PVZ2_ENABLE_FILESYSTEM_TRACE 0
#define PVZ2_ENABLE_ASSET_TRACE 0
#define PVZ2_ENABLE_HTTP_DETAIL_TRACE 0
#define PVZ2_ENABLE_HTTP_PAYLOAD_DUMPS 0
#define PVZ2_ENABLE_COMPONENT_LIFECYCLE_TRACE 0
#define PVZ2_ENABLE_NIMBLE_BROADCAST_TRACE 0

#define PVZ2_NIMBLE_LOG_MIN_LEVEL 2147483647

#define PVZ2_NETWORK_STATUS_CACHE_MS 500u

#define PVZ2_CDN_HTTP_INSTALL_FALLBACK 0

#if PVZ2_REFLOURISHED

#define OBB_HOT_CACHE_SLOTS 256u
#define OBB_HOT_CACHE_MAX_BYTES (64u * 1024u * 1024u)
#define OBB_HOT_CACHE_MAX_ASSET (16u * 1024u * 1024u)
#else
#define OBB_HOT_CACHE_SLOTS 192u
#define OBB_HOT_CACHE_MAX_BYTES (32u * 1024u * 1024u)
#define OBB_HOT_CACHE_MAX_ASSET (2u * 1024u * 1024u)
#endif

#define COND_WAIT_CAP_MS 0

#define SINGLE_CORE 0
#define SINGLE_CORE_ID 0

#define ASSET_ROOTS { "assets", PVZ2_RF_CDN_DIR, PVZ2_CDN_DIR, ".", "romfs:" }

#define JET_ARCHIVE ""

extern int screen_width;
extern int screen_height;

#define CONFIG_NAME DATA_DIR "/config.txt"

typedef struct {
  int screen_width;
  int screen_height;
  int docked_width;
  int docked_height;
  char language[8];
} Config;

extern Config config;

int read_config(const char *file);
int write_config(const char *file);

#define PVZ2_ENABLE_AAUDIO_BACKEND 1

#endif
