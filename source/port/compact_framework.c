#include "apk64/result.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

enum { framework_table_size = 2194472, framework_archive_size = 240835 };
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *framework_table;

Apk64Result apk64_framework_resource_table(const uint8_t **data, size_t *size) {
    if (!data || !size) return APK64_ERR_ARGUMENT;
    *data = NULL;
    *size = 0;
    pthread_mutex_lock(&table_lock);
    Apk64Result result = APK64_OK;
    if (!framework_table) {
        FILE *file = fopen("romfs:/system/framework-compact.zlib", "rb");
        uint8_t *packed = malloc(framework_archive_size);
        uint8_t *table = malloc(framework_table_size);
        uLongf length = framework_table_size;
        if (!packed || !table) result = APK64_ERR_NO_MEMORY;
        else if (!file || fread(packed, 1, framework_archive_size, file) != framework_archive_size ||
                 fgetc(file) != EOF || ferror(file) ||
                 uncompress(table, &length, packed, framework_archive_size) != Z_OK ||
                 length != framework_table_size)
            result = APK64_ERR_APK_INVALID;
        if (file) fclose(file);
        free(packed);
        if (result == APK64_OK) framework_table = table;
        else free(table);
    }
    if (result == APK64_OK) {
        *data = framework_table;
        *size = framework_table_size;
    }
    pthread_mutex_unlock(&table_lock);
    return result;
}
