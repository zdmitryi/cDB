#include "buffer_pool.h"

#include <stdlib.h>
#include <string.h>

bp_frame *bp_find_frame(buffer_pool *bp, page_id num) {
    if (!bp) return NULL;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].id == num) {
            return &bp->frames[i];
        }
    }
    return NULL;
}

static void bp_write_out(buffer_pool *bp, page_id id, const uint8_t *data) {
    uint8_t *dst = pager_get_page(bp->pg, id);
    if (!dst) return;
    uint32_t used = 0;
    if (id == 0) used = ((page0_header *)dst)->used_pages;
    memcpy(dst, data, PAGE_SIZE);
    if (id == 0) ((page0_header *)dst)->used_pages = used;
}

static bp_txn_page *bp_txn_find(buffer_pool *bp, page_id id) {
    for (uint32_t i = 0; i < bp->txn_count; i++) {
        if (bp->txn[i].id == id) return &bp->txn[i];
    }
    return NULL;
}

static void bp_txn_capture(buffer_pool *bp, bp_frame *f) {
    if (!bp->in_txn) return;
    if (bp_txn_find(bp, f->id)) return;
    if (bp->txn_count == bp->txn_cap) {
        uint32_t cap = bp->txn_cap ? bp->txn_cap * 2 : 32;
        bp_txn_page *p = realloc(bp->txn, (size_t)cap * sizeof(bp_txn_page));
        if (!p) return;
        bp->txn = p;
        bp->txn_cap = cap;
    }
    bp_txn_page *e = &bp->txn[bp->txn_count++];
    e->id = f->id;
    e->was_dirty = f->dirty;
    memcpy(e->before, f->data, PAGE_SIZE);
}

static bp_frame *bp_evict(buffer_pool *bp) {
    bp_frame *victim = NULL;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (!bp->frames[i].valid) {
            victim = &bp->frames[i];
            break;
        }
    }
    if (!victim) {
        victim = &bp->frames[0];
        for (uint32_t i = 1; i < bp->capacity; i++) {
            if (bp->frames[i].last_used < victim->last_used) {
                victim = &bp->frames[i];
            }
        }
        if (victim->dirty) {
            if (bp->log && !bp->in_txn) {
                page_id id = victim->id;
                uint8_t *img = victim->data;
                wal_log(bp->log, &id, &img, 1);
            }
            bp_write_out(bp, victim->id, victim->data);
            victim->dirty = false;
        }
        bp->evictions++;
    }
    victim->valid = false;
    victim->dirty = false;
    victim->id = INVALID_PAGE;
    return victim;
}

buffer_pool *bp_create(pager *pg, uint32_t capacity) {
    if (!pg || capacity == 0) return NULL;
    buffer_pool *bp = calloc(1, sizeof(buffer_pool));
    if (!bp) return NULL;
    bp->frames = calloc(capacity, sizeof(bp_frame));
    if (!bp->frames) {
        free(bp);
        return NULL;
    }
    bp->pg = pg;
    bp->capacity = capacity;
    bp->clock = 0;
    bp->hits = 0;
    bp->misses = 0;
    bp->evictions = 0;
    bp->log = NULL;
    bp->in_txn = false;
    bp->txn = NULL;
    bp->txn_count = 0;
    bp->txn_cap = 0;
    for (uint32_t i = 0; i < capacity; i++) {
        bp->frames[i].valid = false;
        bp->frames[i].dirty = false;
        bp->frames[i].id = INVALID_PAGE;
        bp->frames[i].last_used = 0;
    }
    return bp;
}

void bp_destroy(buffer_pool *bp) {
    if (!bp) return;
    bp_flush(bp);
    free(bp->txn);
    free(bp->frames);
    free(bp);
}

void bp_attach_wal(buffer_pool *bp, wal *w) {
    if (bp) bp->log = w;
}

uint8_t *bp_fetch(buffer_pool *bp, page_id num) {
    if (!bp) return NULL;
    bp_frame *f = bp_find_frame(bp, num);
    if (f) {
        f->last_used = ++bp->clock;
        bp->hits++;
        bp_txn_capture(bp, f);
        return f->data;
    }
    uint8_t *src = pager_get_page(bp->pg, num);
    if (!src) return NULL;
    f = bp_evict(bp);
    if (!f) return NULL;
    memcpy(f->data, src, PAGE_SIZE);
    f->id = num;
    f->valid = true;
    f->dirty = false;
    f->last_used = ++bp->clock;
    bp->misses++;
    bp_txn_capture(bp, f);
    return f->data;
}

void bp_mark_dirty(buffer_pool *bp, page_id num) {
    if (!bp) return;
    bp_frame *f = bp_find_frame(bp, num);
    if (f) {
        f->dirty = true;
    }
}

void bp_flush(buffer_pool *bp) {
    if (!bp) return;

    uint32_t ndirty = 0;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].dirty) ndirty++;
    }

    if (bp->log && ndirty > 0) {
        page_id *ids = malloc((size_t)ndirty * sizeof(page_id));
        uint8_t **imgs = malloc((size_t)ndirty * sizeof(uint8_t *));
        if (ids && imgs) {
            uint32_t k = 0;
            for (uint32_t i = 0; i < bp->capacity; i++) {
                bp_frame *f = &bp->frames[i];
                if (f->valid && f->dirty) {
                    ids[k] = f->id;
                    imgs[k] = f->data;
                    k++;
                }
            }
            wal_log(bp->log, ids, imgs, (int)k);
        }
        free(ids);
        free(imgs);
    }

    for (uint32_t i = 0; i < bp->capacity; i++) {
        bp_frame *f = &bp->frames[i];
        if (f->valid && f->dirty) {
            bp_write_out(bp, f->id, f->data);
            f->dirty = false;
        }
    }
    pager_flush(bp->pg);
    if (bp->log) wal_clear(bp->log);
}

int bp_begin(buffer_pool *bp) {
    if (!bp || bp->in_txn) return -1;
    bp->in_txn = true;
    bp->txn_count = 0;
    return 0;
}

int bp_commit(buffer_pool *bp) {
    if (!bp || !bp->in_txn) return -1;

    if (bp->log) {
        uint32_t ndirty = 0;
        for (uint32_t i = 0; i < bp->capacity; i++) {
            if (bp->frames[i].valid && bp->frames[i].dirty) ndirty++;
        }
        uint32_t extra = 0;
        for (uint32_t i = 0; i < bp->txn_count; i++) {
            if (!bp_find_frame(bp, bp->txn[i].id)) extra++;
        }
        int total = (int)(ndirty + extra);
        if (total > 0) {
            page_id *ids = malloc((size_t)total * sizeof(page_id));
            uint8_t **imgs = malloc((size_t)total * sizeof(uint8_t *));
            if (ids && imgs) {
                int k = 0;
                for (uint32_t i = 0; i < bp->capacity; i++) {
                    bp_frame *f = &bp->frames[i];
                    if (f->valid && f->dirty) {
                        ids[k] = f->id;
                        imgs[k] = f->data;
                        k++;
                    }
                }
                for (uint32_t i = 0; i < bp->txn_count; i++) {
                    page_id id = bp->txn[i].id;
                    if (bp_find_frame(bp, id)) continue;
                    uint8_t *src = pager_get_page(bp->pg, id);
                    if (!src) continue;
                    ids[k] = id;
                    imgs[k] = src;
                    k++;
                }
                if (k > 0) wal_log(bp->log, ids, imgs, k);
            }
            free(ids);
            free(imgs);
        }
    }

    bp->in_txn = false;
    bp->txn_count = 0;
    return 0;
}

int bp_rollback(buffer_pool *bp) {
    if (!bp || !bp->in_txn) return -1;

    for (uint32_t i = 0; i < bp->txn_count; i++) {
        bp_txn_page *e = &bp->txn[i];
        bp_frame *f = bp_find_frame(bp, e->id);
        if (f) {
            memcpy(f->data, e->before, PAGE_SIZE);
            f->dirty = e->was_dirty;
            continue;
        }
        uint8_t *dst = pager_get_page(bp->pg, e->id);
        if (!dst) continue;
        if (e->id == 0) {
            uint32_t used = ((page0_header *)dst)->used_pages;
            memcpy(dst, e->before, PAGE_SIZE);
            ((page0_header *)dst)->used_pages = used;
        } else {
            memcpy(dst, e->before, PAGE_SIZE);
        }
    }

    bp->in_txn = false;
    bp->txn_count = 0;
    return 0;
}

bool bp_in_txn(buffer_pool *bp) {
    return bp && bp->in_txn;
}
