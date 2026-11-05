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
    free(bp->frames);
    free(bp);
}

uint8_t *bp_fetch(buffer_pool *bp, page_id num) {
    if (!bp) return NULL;
    bp_frame *f = bp_find_frame(bp, num);
    if (f) {
        f->last_used = ++bp->clock;
        bp->hits++;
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
    for (uint32_t i = 0; i < bp->capacity; i++) {
        bp_frame *f = &bp->frames[i];
        if (f->valid && f->dirty) {
            bp_write_out(bp, f->id, f->data);
            f->dirty = false;
        }
    }
    pager_flush(bp->pg);
}
