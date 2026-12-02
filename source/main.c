#include "apk64/heap_cache.h"
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <ctype.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <switch.h>

#include "apk64/android.h"
#include "apk64/apk.h"
#include "apk64/assets.h"
#include "apk64/compat.h"
#include "apk64/diagnostics.h"
#include "apk64/dialog.h"
#include "apk64/perf_account.h"
#include "apk64/profile.h"
#include "apk64/storage_trace.h"
#include "apk64/fs_writeback.h"
#include "apk64/dex_vm.h"
#include "apk64/dynamic.h"
#include "apk64/loader.h"
#include "apk64/linker.h"
#include "apk64/jni.h"
#include "apk64/java_egl.h"
#include "apk64/graphics.h"
#include "apk64/vulkan_stub.h"
#include "apk64/native_activity.h"
#include "apk64/input.h"
#include "apk64/opensles.h"
#include "apk64/aaudio.h"
#include "apk64/optional_sdk.h"
#include "apk64/audio.h"
#include "apk64/media.h"
#include "apk64/audio_test.h"
#include "apk64/module.h"
#include "apk64/result.h"
#include "apk64/launcher.h"
#include "apk64/package.h"
#include "apk64/symbols.h"
#include "pvz2_port.h"

#define PORT_ROOT "sdmc:/switch/pvz2_rf_nx"

#define STAGE1_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage1.so"
#define STAGE2_RELA_SO "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage2_rela.so"
#define STAGE2_RELR_SO "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage2_relr.so"
#define STAGE3_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage3.so"
#define STAGE4_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage4.so"
#define STAGE5_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage5.so"
#define STAGE6_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage6.so"
#define STAGE7_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage7.so"
#define STAGE8_SO      "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage8.so"
#define STAGE8_ASSET_DIR "sdmc:/switch/pvz2_rf_nx/tests/stage8-assets"
#define STAGE8_APK       "sdmc:/switch/pvz2_rf_nx/tests/stage8-test.apk"
#define STAGE9_SO        "sdmc:/switch/pvz2_rf_nx/tests/libapk64stage9.so"
#define STAGE4_IO_FILE "sdmc:/switch/pvz2_rf_nx/tests/stage4-posix.tmp"
#define LOG_DIR        "sdmc:/switch/pvz2_rf_nx/logs"
#define APK64_RUNTIME_APPS "sdmc:/switch/pvz2_rf_nx/runtime/apps"

typedef int (*Stage1AddFn)(int, int);
typedef uint64_t (*Stage1U64Fn)(void);
typedef double (*Stage1FpFn)(double);
typedef uint32_t (*Stage1ChainFn)(void);
typedef uint32_t (*Stage1StackFn)(void);

typedef uint64_t (*Stage2U64Fn)(void);
typedef uint32_t (*Stage2U32Fn)(void);
typedef int (*Stage2IntFn)(int);
typedef uint64_t (*Stage3U64Fn)(void);
typedef uint32_t (*Stage3U32Fn)(void);
typedef int (*Stage3AddFn)(int, int);
typedef uint32_t (*Stage4U32Fn)(void);
typedef int (*Stage4ErrnoFn)(int);
typedef uint32_t (*Stage4PathFn)(const char *);
typedef uint32_t (*Stage5U32Fn)(void);
typedef uint32_t (*Stage6VmTestFn)(void *);
typedef uint32_t (*Stage6NoArgFn)(void);
typedef int32_t (*Stage6OnLoadFn)(void *, void *);
typedef uint32_t (*Stage7TestFn)(void *, void *);
typedef uint32_t (*Stage8TestFn)(void *, void *);
typedef uint32_t (*Stage9TestFn)(void *, void *);

static Apk64Result package_jni_class_resolver_ex(const char *class_name,
                                                   char *out_super_name,
                                                   size_t out_super_name_cap,
                                                   char *out_interfaces,
                                                   size_t out_interfaces_cap,
                                                   bool *out_found,
                                                   void *user_data) {
    const char *source_path = (const char *)user_data;
    if (!source_path) return APK64_ERR_ARGUMENT;
    return apk64_package_find_dex_class_ex(source_path, class_name, out_super_name,
                                           out_super_name_cap, out_interfaces,
                                           out_interfaces_cap, out_found);
}

static Apk64Result package_jni_class_initializer(void *env, const char *class_name,
                                                   void *user_data) {
    const char *source_path = (const char *)user_data;
    if (!env || !class_name || !source_path) return APK64_ERR_ARGUMENT;

    /* The JNI model also contains framework classes. Only package DEX classes
     * have bytecode <clinit> bodies for this callback to execute. */
    char super_name[512] = {0};
    char interfaces[2048] = {0};
    bool found = false;
    Apk64Result rc = apk64_package_find_dex_class_ex(source_path, class_name, super_name,
                                                      sizeof(super_name), interfaces,
                                                      sizeof(interfaces), &found);
    if (rc != APK64_OK || !found) return rc;

    Apk64DexExecReport report = {0};
    return apk64_dex_initialize_class(source_path, class_name, env, &report);
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)ts.tv_nsec / UINT64_C(1000000);
}

static uint64_t fast_tick_us(void) {
    static uint64_t freq = 0;
    if (!freq) freq = armGetSystemTickFreq();
    const uint64_t tick = armGetSystemTick();
    if (!freq) return 0;
    return (tick / freq) * UINT64_C(1000000) +
           ((tick % freq) * UINT64_C(1000000)) / freq;
}

static void log_memory_snapshot(const char *label) {
    u64 total = 0;
    u64 used = 0;
    Result rt = svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    Result ru = svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (R_SUCCEEDED(rt) && R_SUCCEEDED(ru)) {
        APK64_LOGCI("MEMORY", "%s total=%" PRIu64 " used=%" PRIu64 " free=%" PRIu64,
                    label ? label : "snapshot", total, used, total > used ? total - used : 0);
    } else {
        APK64_LOGCW("MEMORY", "%s svcGetInfo failed total_rc=0x%08x used_rc=0x%08x",
                    label ? label : "snapshot", rt, ru);
    }
}

static bool resolve(const Apk64Module *module, const char *name, void **out) {
    const Apk64Result rc = apk64_loader_find_export(module, name, out);
    if (rc == APK64_OK) return true;
    APK64_LOGT("%s: FAIL (%s)", name, apk64_result_string(rc));
    return false;
}

static Pvz2Controls g_pvz2_controls = {.x=640, .y=360};

static bool pvz2_poll_input(Apk64InputSnapshot *input, bool renderer_route) {
    static uint64_t last_us;
    static unsigned contact_reports;
    static bool mode_reported;
    apk64_input_update(input);
    const bool exit_chord = pvz2_exit_requested(input);
    const uint64_t now = fast_tick_us();
    const float seconds = last_us && now >= last_us ? (now - last_us) / 1000000.0f : 0;
    last_us = now;
    const bool previous_mode = g_pvz2_controls.controller_mode;
    const bool previous_stick = g_pvz2_controls.right_pointer;
    const bool previous_press = g_pvz2_controls.pressed;
    const bool sheet = apk64_android_port_sheet_active();
    pvz2_controls_apply(&g_pvz2_controls, input, !sheet && (renderer_route || apk64_android_has_attached_surface()), seconds);
    if (!mode_reported || previous_mode != g_pvz2_controls.controller_mode) {
        const bool cancel_pointer = previous_mode && previous_press && !g_pvz2_controls.controller_mode;
        APK64_LOGCI("DIAG", "pvz2 input mode=%s reason=%s touches=%d cancelPointer=%d",
                    g_pvz2_controls.controller_mode ? "controller" : "touch",
                    previous_mode != g_pvz2_controls.controller_mode ? "minus" : "startup",
                    input->touch_count, cancel_pointer);
        if (cancel_pointer) apk64_android_cancel_touches(apk64_android_activity());
        mode_reported = true;
    }
    if (g_pvz2_controls.controller_mode && previous_stick != g_pvz2_controls.right_pointer)
        APK64_LOGCI("DIAG", "pvz2 pointer stick=%s", g_pvz2_controls.right_pointer ? "right" : "left");
    if (previous_press != g_pvz2_controls.pressed && contact_reports++ < 24u)
        APK64_LOGCI("DIAG", "pvz2 pointer contact=%s x=%.1f y=%.1f renderer=%d sheet=%d",
                    g_pvz2_controls.pressed ? "down" : "up", g_pvz2_controls.x, g_pvz2_controls.y, renderer_route, sheet);
    return exit_chord;
}

#include "port/controller_back.inc"
#include "main/runtime_loading.inc"
static bool drain_glsurfaceview_events(const char *source_path, void *view_ref);
#include "main/java_dispatch.inc"
#include "main/java_gl_thread.inc"
#include "port/restart.inc"
#include "port/reflourished_lawn.inc"
#include "main/game_launch.inc"
#include "port/entrypoint.inc"
