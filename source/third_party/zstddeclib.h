#ifndef PVZ2_RF_ZSTDDECLIB_H
#define PVZ2_RF_ZSTDDECLIB_H

#include <stddef.h>

/* The implementation is the BSD-licensed single-file Zstandard decoder in
 * zstddeclib.c. Only these two frame APIs are needed by the OBB reader. */
size_t ZSTD_findFrameCompressedSize(const void *src, size_t srcSize);
size_t ZSTD_decompress(void *dst, size_t dstCapacity,
                       const void *src, size_t compressedSize);
unsigned ZSTD_isError(size_t code);

#endif
