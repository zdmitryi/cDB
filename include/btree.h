#ifndef CDB_BTREE_H
#define CDB_BTREE_H

#include "defs.h"
#include "pager.h"
#include "buffer_pool.h"

#define BTREE_MAX_KEYS 127

typedef struct {
    uint8_t is_leaf;
    uint8_t num_keys;
    uint16_t reserved;
    page_id next;
    page_id parent;
    int64_t keys[BTREE_MAX_KEYS + 1];
    page_id children[BTREE_MAX_KEYS + 2];
    page_id buckets[BTREE_MAX_KEYS + 1];
} btree_node;

typedef struct {
    uint16_t count;
    uint16_t reserved;
    uint32_t next;
    doc_id ids[];
} btree_bucket;

typedef struct {
    pager *pg;
    buffer_pool *bp;
    page_id root;
    uint32_t height;
} btree;

typedef void (*btree_visit)(doc_id id, void *ctx);

void btree_init(btree *bt, pager *pg, buffer_pool *bp);
int btree_insert(btree *bt, int64_t key, doc_id value);
int btree_search(btree *bt, int64_t key, doc_id *out, uint32_t max_out, uint32_t *found);
int btree_range(btree *bt, int64_t lo, int64_t hi, btree_visit cb, void *ctx);
page_id btree_seek_leaf(btree *bt, int64_t key);

#endif
