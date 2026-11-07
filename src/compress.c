#include "compress.h"

#include <string.h>

#define RLE_MAX_RUN 65535u

size_t rle_bound(size_t in_len) {
    if (in_len > (SIZE_MAX - 16) / 2) return 0;
    return in_len + in_len / 128 + 16;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

size_t rle_compress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap) {
    if (!in || !out) return 0;
    size_t i = 0;
    size_t o = 0;

    while (i < in_len) {
        size_t run = 1;
        while (i + run < in_len && in[i + run] == in[i] && run < RLE_MAX_RUN) run++;

        if (run >= 3) {
            if (o + 4 > out_cap) return 0;
            out[o++] = 1;
            put16(out + o, (uint16_t)run);
            o += 2;
            out[o++] = in[i];
            i += run;
            continue;
        }

        size_t start = i;
        size_t lit = 0;
        while (i < in_len && lit < RLE_MAX_RUN) {
            size_t next = 1;
            while (i + next < in_len && in[i + next] == in[i] && next < 3) next++;
            if (next >= 3) break;
            i++;
            lit++;
        }
        if (lit == 0) continue;
        if (o + 3 + lit > out_cap) return 0;
        out[o++] = 0;
        put16(out + o, (uint16_t)lit);
        o += 2;
        memcpy(out + o, in + start, lit);
        o += lit;
    }

    return o;
}

size_t rle_decompress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap) {
    if (!in || !out) return 0;
    size_t i = 0;
    size_t o = 0;

    while (i < in_len) {
        uint8_t tag = in[i++];
        if (i + 2 > in_len) return 0;
        uint16_t len = get16(in + i);
        i += 2;
        if (len == 0) return 0;

        if (tag == 0) {
            if (i + len > in_len || o + len > out_cap) return 0;
            memcpy(out + o, in + i, len);
            i += len;
            o += len;
        } else if (tag == 1) {
            if (i + 1 > in_len || o + len > out_cap) return 0;
            uint8_t v = in[i++];
            memset(out + o, v, len);
            o += len;
        } else {
            return 0;
        }
    }

    return o;
}
