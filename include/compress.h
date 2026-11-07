#ifndef CDB_COMPRESS_H
#define CDB_COMPRESS_H

#include "defs.h"

size_t rle_bound(size_t in_len);
size_t rle_compress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap);
size_t rle_decompress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap);

#endif
