/* obb.h -- PVZ2 1BSR/PGSR archive reader interface. */

#ifndef __OBB_H__
#define __OBB_H__

#include <stddef.h>
#include <stdint.h>

int   obb_open(const char *path);
int   obb_prepare_index(const char *path);
void  obb_allow_runtime_index_build(void);
void  obb_close(void);
int   obb_exists(const char *name);
void *obb_read(const char *name, size_t *out_size);
/* Borrow a read-only decoded hot-cache buffer for Android AAsset semantics.
 * token must be released with obb_hot_release(); eviction cannot reclaim a
 * borrowed slot. Returns 0 when the asset is not currently in the hot cache. */
int   obb_hot_acquire(const char *name, const void **out_bytes, size_t *out_size,
                      uintptr_t *token);
void  obb_hot_release(uintptr_t token);
int   obb_get_raw_file_info(const char *name, uint64_t *out_offset, size_t *out_size);
int   obb_materialize_seekable(const char *name, char *out_path, size_t out_path_size, size_t *out_size);
void  obb_startup_profile_snapshot(const char *tag);

#endif
