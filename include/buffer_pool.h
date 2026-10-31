#ifndef CDB_BUFFER_POOL_H
#define CDB_BUFFER_POOL_H

#include "defs.h"
#include "pager.h"

typedef struct {
    page_id id;
    bool valid;
    bool dirty;
    uint64_t last_used;
    uint8_t data[PAGE_SIZE];
} bp_frame;

typedef struct {
    pager *pg;
    bp_frame *frames;
    uint32_t capacity;
    uint64_t clock;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
} buffer_pool;

buffer_pool *bp_create(pager *pg, uint32_t capacity);
void bp_destroy(buffer_pool *bp);
uint8_t *bp_fetch(buffer_pool *bp, page_id num);
void bp_mark_dirty(buffer_pool *bp, page_id num);
void bp_flush(buffer_pool *bp);
bp_frame *bp_find_frame(buffer_pool *bp, page_id num);

#endif
