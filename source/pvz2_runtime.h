#ifndef PVZ2_RUNTIME_H
#define PVZ2_RUNTIME_H

#include <stdarg.h>
#include "jni.h"

jvalue pvz2_upcall(const char *cls, const char *name, const char *sig,
                   jobject self, va_list ap);

jvalue pvz2_upcall_args(const char *cls, const char *name, const char *sig,
                        jobject self, const jvalue *argv);
const char *pvz2_device_uuid(void);

int pvz2_current_network_status(void);

void pvz2_http_pump(void);
#if PVZ2_REFLOURISHED
void pvz2_rf_keyboard_pump_after_present(void);
#endif

void pvz2_nimble_broadcast_pump(void);

void pvz2_nimble_network_status_changed(int status);

int pvz2_nimble_setup_ready(void);

void pvz2_nimble_set_main_application_active(int active);

void nimble_setup_cpp_component(jobject component);
void nimble_restore_cpp_component(jobject component);

void pvz2_set_basenativecallback_native(void *fn);

void pvz2_catalog_refresh_requested(void);
int pvz2_take_catalog_refresh_request(void);
int pvz2_catalog_refresh_ready(void);
int pvz2_catalog_refresh_failed(void);
int pvz2_catalog_item_count(void);

void pvz2_release_startup_wait_timer(void);

void pvz2_java_store_ensure_loaded(void);

void pvz2_java_store_flush_deferred(void);

int pvz2_nimble_persistence_preflight_ok(void);
void pvz2_nimble_persistence_log_summary(void);

void pvz2_startup_profile_begin(void);
int pvz2_startup_profile_active(void);
unsigned long long pvz2_startup_profile_elapsed_ms(void);
void pvz2_startup_profile_mark(const char *name);
void pvz2_startup_profile_snapshot(int loading_state);
void pvz2_startup_profile_finish(void);
uintptr_t pvz2_startup_profile_native_offset(uintptr_t pc);
int pvz2_startup_profile_loading_state(void);
unsigned long long pvz2_startup_profile_frame(void);

#endif
