/* MIT license; see LICENSE. */

#ifndef PVZ2_JNI_RUNTIME_H
#define PVZ2_JNI_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include "jni.h"

extern JavaVM fake_vm;
extern JNIEnv fake_env;

extern volatile int g_kbd_requested;
extern char g_kbd_initial[64];

extern volatile int jni_quit_requested;

void jni_init(void);

void *jni_make_thiz(void);

jstring jni_make_string(const char *utf);
const char *jni_cstr(jobject s);
jobjectArray jni_make_string_array(const char *const *values, int count);
jobjectArray jni_make_object_array(const jobject *values, int count);
int jni_object_array_length(jobject array);
jobject jni_object_array_get(jobject array, int index);
jobject jni_make_object(void);
jobject jni_make_object_class(const char *class_name);

jobject jni_make_object_class_value(const char *class_name, jlong value);

jobject jni_make_object_class_string(const char *class_name, const char *value);

jobject jni_make_nimble_error(int code, const char *message);

jobject jni_make_string_map(const char *const *keys, const char *const *values, int count);
const char *jni_object_string(jobject object);
const char *jni_object_class_name(jobject object);
jobject jni_make_activity(void);
jobject jni_make_surface(void);

typedef struct {
  const char *sku;
  const char *sell_id;
  const char *title;
  const char *description;
  const char *formatted_price;
  const char *metadata_url;
  float price;
  int item_type;
  int is_free;
} JniCatalogItem;

jobject jni_make_catalog_list(const JniCatalogItem *items, int count);
int     jni_list_length(jobject list);

void *jni_registered(const char *name);
jclass  jni_find_class_c(const char *name);

jbyteArray jni_wrap_bytearray(void *data, int len_bytes);
jbyteArray jni_make_bytearray_copy(const void *data, int len_bytes);
void       jni_free_wrapper(jobject o);
int       *jni_intarray_data(jobject o, int *len);
jlong     *jni_longarray_data(jobject o, int *len);
void      *jni_buffer_data(jobject o, int *len);
jlong      jni_object_long(jobject o);
void       jni_object_set_long(jobject o, jlong value);
const char *jni_http_url(jobject o);
const char *jni_http_method(jobject o);
const char *jni_http_headers(jobject o);
const void *jni_http_body(jobject o, int *len);
void        jni_http_set_header(jobject o, const char *name, const char *value);
void        jni_http_set_body(jobject o, jobject body);
void        jni_http_set_timeout(jobject o, int timeout_ms);
int         jni_http_timeout(jobject o);
void        jni_http_set_status(jobject o, int status);
int         jni_http_status(jobject o);

int         jni_http_take_cleanup(jobject o);
void        jni_http_set_response_headers(jobject o, const void *data, size_t len);
const char *jni_http_get_response_header(jobject o, const char *name);

#endif
