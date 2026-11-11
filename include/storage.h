#ifndef CDB_STORAGE_H
#define CDB_STORAGE_H

#include "defs.h"
#include "pager.h"
#include "buffer_pool.h"

typedef struct {
    uint32_t next_page;
    uint16_t num_slots;
    uint16_t free_start;
} doc_page_header;

typedef struct {
    doc_id id;
    uint16_t offset;
    uint16_t length;
    uint8_t is_deleted;
    uint8_t reserved[3];
} doc_slot;

typedef struct {
    page_id page;
    uint16_t slot;
    doc_id id;
} doc_ptr;

typedef struct {
    doc_id id;
    page_id page;
    uint16_t slot;
    uint8_t state;
    uint8_t pad;
} doc_map_entry;

typedef struct {
    pager *pg;
    buffer_pool *bp;
    doc_map_entry *map;
    uint32_t map_cap;
    uint32_t map_count;
    bool stale;
} storage;

typedef void (*doc_visit)(doc_id id, const char *json, void *ctx);

storage *storage_open(pager *pg, buffer_pool *bp);
void storage_close(storage *st);
void storage_invalidate(storage *st);
doc_ptr storage_insert(storage *st, const char *json);
doc_ptr storage_insert_with_id(storage *st, const char *json, doc_id id);
int storage_get(storage *st, doc_id id, char *out, size_t out_size);
int storage_delete(storage *st, doc_id id);
int storage_is_deleted(storage *st, doc_id id);
bool storage_exists(storage *st, doc_id id);
doc_id storage_next_id(storage *st);
uint32_t storage_doc_count(storage *st);
uint32_t storage_live_count(storage *st);
int storage_index_count(storage *st);
int storage_index_find(storage *st, const char *field);
int storage_index_add(storage *st, const char *field);
void storage_index_drop(storage *st, int slot);
page_id storage_index_root(storage *st, int slot);
void storage_set_index_root(storage *st, int slot, page_id root);
bool storage_index_enabled(storage *st, int slot);
void storage_set_index_enabled(storage *st, int slot, bool on);
void storage_index_field(storage *st, int slot, char *out, size_t out_size);
doc_id storage_id_from_ptr(doc_ptr p);
doc_ptr storage_ptr_from_id(storage *st, doc_id id);
int storage_scan(storage *st, doc_visit cb, void *ctx);

#endif
