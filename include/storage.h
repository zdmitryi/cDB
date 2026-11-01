#ifndef CDB_STORAGE_H
#define CDB_STORAGE_H

#include "defs.h"
#include "pager.h"
#include "buffer_pool.h"

#define SLOT_SIZE 8

typedef struct {
    uint16_t num_slots;
    uint16_t free_start;
} doc_page_header;

typedef struct {
    uint16_t offset;
    uint16_t length;
} doc_slot;

typedef struct {
    pager *pg;
    buffer_pool *bp;
    page_id first_page;
    page_id last_page;
    uint32_t doc_count;
    uint64_t total_inserts;
} storage;

typedef struct {
    page_id page;
    uint16_t slot;
} doc_ptr;

storage *storage_open(pager *pg, buffer_pool *bp);
void storage_close(storage *st);
doc_ptr storage_insert(storage *st, const char *json);
int storage_get(storage *st, doc_id id, char *out, size_t out_size);
uint32_t storage_doc_count(storage *st);
doc_id storage_id_from_ptr(doc_ptr p);

#endif
