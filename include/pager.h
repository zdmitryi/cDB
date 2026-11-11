#ifndef CDB_PAGER_H
#define CDB_PAGER_H

#include "defs.h"

#define CDB_MAGIC 0x43444231u
#define CDB_VERSION 3u
#define CDB_MAX_INDEXES 4
#define CDB_FIELD_LEN 32

typedef struct {
    char field[CDB_FIELD_LEN];
    uint32_t root;
    uint32_t enabled;
} index_meta;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t page_size;
    uint32_t used_pages;
    uint32_t first_doc_page;
    uint32_t last_doc_page;
    uint64_t doc_count;
    uint64_t next_doc_id;
    index_meta indexes[CDB_MAX_INDEXES];
} page0_header;

typedef struct sys_handle sys_handle;

typedef struct {
    char path[512];
    sys_handle *sys;
    uint8_t *base;
    size_t file_size;
    size_t mapped_size;
    uint32_t page_count;
    uint64_t direct_reads;
    uint64_t flushes;
} pager;

pager *pager_open(const char *path);
void pager_close(pager *p);
uint8_t *pager_get_page(pager *p, page_id num);
void pager_flush(pager *p);
page_id pager_alloc_page(pager *p);
uint32_t pager_used_pages(pager *p);

#endif
