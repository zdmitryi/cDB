#ifndef CDB_BUFFER_POOL_H
#define CDB_BUFFER_POOL_H

#include "defs.h"
#include "pager.h"
#include "wal.h"

typedef struct {
    uint8_t data[PAGE_SIZE];
    page_id id;
    bool valid;
    bool dirty;
    uint64_t last_used;
    uint64_t prev_used;
    uint32_t ref_count;
} bp_frame;

typedef struct {
    page_id id;
    bool was_dirty;
    uint8_t before[PAGE_SIZE];
} bp_txn_page;

typedef struct bp_lock bp_lock;

typedef void (*bp_repl_fn)(void *ctx, const page_id *pages,
                           uint8_t *const *images, int count);

typedef struct {
    pager *pg;
    bp_frame *frames;
    uint32_t capacity;
    uint64_t clock;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t k2_promotions;
    wal *log;
    bool in_txn;
    bp_txn_page *txn;
    uint32_t txn_count;
    uint32_t txn_cap;
    bp_lock *lock;
    bp_repl_fn repl;
    void *repl_ctx;
} buffer_pool;

buffer_pool *bp_create(pager *pg, uint32_t capacity);
void bp_destroy(buffer_pool *bp);
void bp_abandon(buffer_pool *bp);
uint8_t *bp_fetch(buffer_pool *bp, page_id num);
void bp_mark_dirty(buffer_pool *bp, page_id num);
void bp_flush(buffer_pool *bp);
bp_frame *bp_find_frame(buffer_pool *bp, page_id num);
void bp_attach_wal(buffer_pool *bp, wal *w);
void bp_set_replica(buffer_pool *bp, bp_repl_fn fn, void *ctx);
void bp_apply_page(buffer_pool *bp, page_id id, const uint8_t *data);
int bp_begin(buffer_pool *bp);int bp_commit(buffer_pool *bp);
int bp_rollback(buffer_pool *bp);
bool bp_in_txn(buffer_pool *bp);

#endif
