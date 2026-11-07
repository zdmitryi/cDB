#include "wal.h"
#include "compress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#define WAL_MAGIC "CDBWAL2\n"
#define WAL_MAGIC_LEN 8
#define WAL_COMMIT_PAGE 0xFFFFFFFFu
#define WAL_PAGE_RAW 0u
#define WAL_PAGE_RLE 1u

struct wal {
    char path[560];
    FILE *fp;
    bool records;
};

typedef struct {
    page_id page;
    uint8_t data[PAGE_SIZE];
} wal_pending;

static uint32_t wal_checksum(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static int wal_write_header(FILE *fp) {
    if (fwrite(WAL_MAGIC, 1, WAL_MAGIC_LEN, fp) != WAL_MAGIC_LEN) return -1;
    return 0;
}

wal *wal_open(const char *db_path) {
    if (!db_path) return NULL;
    wal *w = calloc(1, sizeof(wal));
    if (!w) return NULL;
    snprintf(w->path, sizeof(w->path), "%s.wal", db_path);

    FILE *fp = fopen(w->path, "r+b");
    if (!fp) {
        fp = fopen(w->path, "w+b");
        if (!fp) {
            free(w);
            return NULL;
        }
        if (wal_write_header(fp) < 0) {
            fclose(fp);
            free(w);
            return NULL;
        }
        fflush(fp);
    } else {
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            free(w);
            return NULL;
        }
        long size = ftell(fp);
        if (size < WAL_MAGIC_LEN) {
            if (fseek(fp, 0, SEEK_SET) != 0 ||
                wal_write_header(fp) < 0) {
                fclose(fp);
                free(w);
                return NULL;
            }
            fflush(fp);
        } else {
            w->records = size > WAL_MAGIC_LEN;
        }
    }
    w->fp = fp;
    return w;
}

void wal_close(wal *w) {
    if (!w) return;
    if (w->fp) fclose(w->fp);
    free(w);
}

int wal_log(wal *w, const page_id *pages, uint8_t *const *images, int count) {
    if (!w || !w->fp || count <= 0) return 0;
    if (fseek(w->fp, 0, SEEK_END) != 0) return -1;

    uint8_t *packed = malloc(rle_bound(PAGE_SIZE));
    if (!packed) return -1;

    bool ok = true;
    for (int i = 0; i < count; i++) {
        uint32_t page = pages[i];
        uint32_t crc = wal_checksum(images[i], PAGE_SIZE);
        if (fwrite(&page, sizeof(page), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(&crc, sizeof(crc), 1, w->fp) != 1) { ok = false; break; }

        size_t packed_len = rle_compress(images[i], PAGE_SIZE, packed,
                                         rle_bound(PAGE_SIZE));
        uint32_t kind = WAL_PAGE_RAW;
        const uint8_t *payload = images[i];
        uint32_t payload_len = PAGE_SIZE;

        if (packed_len > 0 && packed_len < PAGE_SIZE) {
            kind = WAL_PAGE_RLE;
            payload = packed;
            payload_len = (uint32_t)packed_len;
        }

        if (fwrite(&kind, sizeof(kind), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(&payload_len, sizeof(payload_len), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(payload, 1, payload_len, w->fp) != payload_len) { ok = false; break; }
    }
    free(packed);
    if (!ok) return -1;

    uint32_t commit = WAL_COMMIT_PAGE;
    uint32_t zero = 0;
    if (fwrite(&commit, sizeof(commit), 1, w->fp) != 1) return -1;
    if (fwrite(&zero, sizeof(zero), 1, w->fp) != 1) return -1;
    if (fflush(w->fp) != 0) return -1;
#ifdef _WIN32
    _commit(_fileno(w->fp));
#else
    fsync(fileno(w->fp));
#endif
    w->records = true;
    return 0;
}

int wal_clear(wal *w) {
    if (!w) return -1;
    if (w->fp) {
        fclose(w->fp);
        w->fp = NULL;
    }
    FILE *fp = fopen(w->path, "w+b");
    if (!fp) return -1;
    if (wal_write_header(fp) < 0) {
        fclose(fp);
        return -1;
    }
    fflush(fp);
    w->fp = fp;
    w->records = false;
    return 0;
}

bool wal_has_records(wal *w) {
    return w && w->records;
}

static int wal_apply(pager *pg, wal_pending *list, int n) {
    for (int i = 0; i < n; i++) {
        uint8_t *dst = pager_get_page(pg, list[i].page);
        if (!dst) continue;
        if (list[i].page == 0) {
            uint32_t used = ((page0_header *)dst)->used_pages;
            memcpy(dst, list[i].data, PAGE_SIZE);
            ((page0_header *)dst)->used_pages = used;
        } else {
            memcpy(dst, list[i].data, PAGE_SIZE);
        }
    }
    pager_flush(pg);
    return 0;
}

int wal_recover(wal *w, pager *pg) {
    if (!w || !pg || !w->fp) return -1;
    fflush(w->fp);
    if (fseek(w->fp, 0, SEEK_SET) != 0) return -1;

    char magic[WAL_MAGIC_LEN];
    if (fread(magic, 1, WAL_MAGIC_LEN, w->fp) != WAL_MAGIC_LEN) {
        wal_clear(w);
        return 0;
    }
    if (memcmp(magic, WAL_MAGIC, WAL_MAGIC_LEN) != 0) {
        wal_clear(w);
        return 0;
    }

    wal_pending *pending = NULL;
    int n = 0;
    int cap = 0;
    int applied = 0;
    page_id max_page = 0;

    for (;;) {
        uint32_t page = 0;
        uint32_t crc = 0;
        if (fread(&page, sizeof(page), 1, w->fp) != 1) break;
        if (fread(&crc, sizeof(crc), 1, w->fp) != 1) break;
        if (page == WAL_COMMIT_PAGE) {
            if (n > 0) {
                wal_apply(pg, pending, n);
                applied += n;
                n = 0;
            }
            continue;
        }
        uint32_t kind = 0;
        uint32_t payload_len = 0;
        if (fread(&kind, sizeof(kind), 1, w->fp) != 1) break;
        if (fread(&payload_len, sizeof(payload_len), 1, w->fp) != 1) break;
        if (payload_len == 0 || payload_len > PAGE_SIZE) break;

        uint8_t payload[PAGE_SIZE];
        if (fread(payload, 1, payload_len, w->fp) != payload_len) break;

        uint8_t data[PAGE_SIZE];
        if (kind == WAL_PAGE_RLE) {
            if (rle_decompress(payload, payload_len, data, PAGE_SIZE) != PAGE_SIZE) break;
        } else if (kind == WAL_PAGE_RAW && payload_len == PAGE_SIZE) {
            memcpy(data, payload, PAGE_SIZE);
        } else {
            break;
        }
        if (wal_checksum(data, PAGE_SIZE) != crc) break;
        if (page > max_page) max_page = page;
        if (n == cap) {
            int nc = cap ? cap * 2 : 16;
            wal_pending *np = realloc(pending, (size_t)nc * sizeof(wal_pending));
            if (!np) break;
            pending = np;
            cap = nc;
        }
        pending[n].page = page;
        memcpy(pending[n].data, data, PAGE_SIZE);
        n++;
    }

    free(pending);

    if (max_page > 0) {
        page0_header *hdr = (page0_header *)pager_get_page(pg, 0);
        if (hdr && hdr->used_pages <= max_page) {
            hdr->used_pages = max_page + 1;
            pager_flush(pg);
        }
    }

    wal_clear(w);
    return applied;
}
