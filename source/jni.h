/* MIT license; see LICENSE. */

#ifndef PVZ2_JNI_H
#define PVZ2_JNI_H

#include <stdint.h>
#include "jni_slots.h"

typedef int32_t   jint;
typedef int64_t   jlong;
typedef int8_t    jbyte;
typedef uint8_t   jboolean;
typedef uint16_t  jchar;
typedef int16_t   jshort;
typedef float     jfloat;
typedef double    jdouble;
typedef jint      jsize;

typedef void *jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef jobject jarray;
typedef jobject jthrowable;
typedef jarray  jbyteArray;
typedef jarray  jintArray;
typedef jarray  jshortArray;
typedef jarray  jfloatArray;
typedef jarray  jobjectArray;
typedef jarray  jbooleanArray;
typedef jarray  jcharArray;
typedef jarray  jlongArray;
typedef jarray  jdoubleArray;

typedef void *jmethodID;
typedef void *jfieldID;
typedef void *jweak;

typedef union jvalue {
  jboolean z; jbyte b; jchar c; jshort s; jint i; jlong j; jfloat f; jdouble d; jobject l;
} jvalue;

typedef struct {
  const char *name;
  const char *signature;
  void *fnPtr;
} JNINativeMethod;

typedef struct JNINativeInterface {
  void *fn[JNI_SLOT_COUNT];
} JNINativeInterface;
typedef const struct JNINativeInterface  *JNITable;
typedef const JNITable                   *JNIEnv;

typedef struct JNIInvokeInterface {
  void *reserved0, *reserved1, *reserved2;
  jint (*DestroyJavaVM)(void *vm);
  jint (*AttachCurrentThread)(void *vm, void **penv, void *args);
  jint (*DetachCurrentThread)(void *vm);
  jint (*GetEnv)(void *vm, void **penv, jint version);
  jint (*AttachCurrentThreadAsDaemon)(void *vm, void **penv, void *args);
} JNIInvokeInterface;
typedef const struct JNIInvokeInterface  *JNIInvokeTable;
typedef const JNIInvokeTable             *JavaVM;

#define JNI_OK           0
#define JNI_ERR         (-1)
#define JNI_EDETACHED   (-2)
#define JNI_EVERSION    (-3)
#define JNI_FALSE        0
#define JNI_TRUE         1
#define JNI_VERSION_1_2  0x00010002
#define JNI_VERSION_1_4  0x00010004
#define JNI_VERSION_1_6  0x00010006
#define JNI_COMMIT       1
#define JNI_ABORT        2

#endif
