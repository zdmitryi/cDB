#include "buffer_pool.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct bp_lock {
    CRITICAL_SECTION cs;
};
#else
#include <pthread.h>
struct bp_lock {
    pthread_mutex_t m;
};
#endif

static bp_lock *bp_lock_create(void) {
    bp_lock *l = malloc(sizeof(bp_lock));
    if (!l) return NULL;
#ifdef _WIN32
    InitializeCriticalSection(&l->cs);
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&l->m, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
    return l;
}

static void bp_lock_destroy(bp_lock *l) {
    if (!l) return;
#ifdef _WIN32
    DeleteCriticalSection(&l->cs);
#else
    pthread_mutex_destroy(&l->m);
#endif
    free(l);
}

static void bp_lock_acquire(buffer_pool *bp) {
    if (!bp || !bp->lock) return;
#ifdef _WIN32
    EnterCriticalSection(&bp->lock->cs);
#else
    pthread_mutex_lock(&bp->lock->m);
#endif
}

static void bp_lock_release(buffer_pool *bp) {
    if (!bp || !bp->lock) return;
#ifdef _WIN32
    LeaveCriticalSection(&bp->lock->cs);
#else
    pthread_mutex_unlock(&bp->lock->m);
#endif
}

bp_frame *bp_find_frame(buffer_pool *bp, page_id num) {
    if (!bp) return NULL;
    bp_lock_acquire(bp);
    bp_frame *found = NULL;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].id == num) {
            found = &bp->frames[i];
            break;
        }
    }
    bp_lock_release(bp);
    return found;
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

static bp_frame *bp_pick_cold(buffer_pool *bp) {
    bp_frame *victim = NULL;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        bp_frame *f = &bp->frames[i];
        if (f->ref_count >= 2) continue;
        if (!victim || f->last_used < victim->last_used) victim = f;
    }
    return victim;
}

static bp_frame *bp_pick_oldest(buffer_pool *bp) {
    bp_frame *victim = &bp->frames[0];
    for (uint32_t i = 1; i < bp->capacity; i++) {
        if (bp->frames[i].last_used < victim->last_used) {
            victim = &bp->frames[i];
        }
    }
    return victim;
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
        victim = bp_pick_cold(bp);
        if (!victim) {
            for (uint32_t i = 0; i < bp->capacity; i++) {
                bp->frames[i].ref_count /= 2;
            }
            victim = bp_pick_cold(bp);
        }
        if (!victim) victim = bp_pick_oldest(bp);
        if (victim->dirty) {
            if (bp->log && !bp->in_txn) {
                page_id id = victim->id;
                uint8_t *img = victim->data;
                wal_log(bp->log, &id, &img, 1);
            }
            if (bp->repl && !bp->in_txn) {
                page_id id = victim->id;
                uint8_t *img = victim->data;
                bp->repl(bp->repl_ctx, &id, &img, 1);
            }
            bp_write_out(bp, victim->id, victim->data);
            victim->dirty = false;
        }
        bp->evictions++;
    }
    victim->valid = false;
    victim->dirty = false;
    victim->id = INVALID_PAGE;
    victim->ref_count = 0;
    victim->prev_used = 0;
    return victim;
}

static void bp_touch(buffer_pool *bp, bp_frame *f) {
    f->prev_used = f->last_used;
    f->last_used = ++bp->clock;
    if (f->ref_count >= 2) bp->k2_promotions++;
    if (f->ref_count < 3) f->ref_count++;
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
    bp->lock = bp_lock_create();
    if (!bp->lock) {
        free(bp->frames);
        free(bp);
        return NULL;
    }
    bp->pg = pg;
    bp->capacity = capacity;
    bp->clock = 0;
    bp->hits = 0;
    bp->misses = 0;
    bp->evictions = 0;
    bp->k2_promotions = 0;
    bp->log = NULL;
    bp->in_txn = false;
    bp->repl = NULL;
    bp->repl_ctx = NULL;
    bp->txn = NULL;
    bp->txn_count = 0;
    bp->txn_cap = 0;
    for (uint32_t i = 0; i < capacity; i++) {
        bp->frames[i].valid = false;
        bp->frames[i].dirty = false;
        bp->frames[i].id = INVALID_PAGE;
        bp->frames[i].last_used = 0;
        bp->frames[i].prev_used = 0;
        bp->frames[i].ref_count = 0;
    }
    return bp;
}

void bp_destroy(buffer_pool *bp) {
    if (!bp) return;
    bp_flush(bp);
    bp_lock_destroy(bp->lock);
    free(bp->txn);
    free(bp->frames);
    free(bp);
}

void bp_abandon(buffer_pool *bp) {
    if (!bp) return;
    bp_lock_destroy(bp->lock);
    free(bp->txn);
    free(bp->frames);
    free(bp);
}

void bp_attach_wal(buffer_pool *bp, wal *w) {
    if (!bp) return;
    bp_lock_acquire(bp);
    bp->log = w;
    bp_lock_release(bp);
}

void bp_set_replica(buffer_pool *bp, bp_repl_fn fn, void *ctx) {
    if (!bp) return;
    bp_lock_acquire(bp);
    bp->repl = fn;
    bp->repl_ctx = ctx;
    bp_lock_release(bp);
}

void bp_apply_page(buffer_pool *bp, page_id id, const uint8_t *data) {
    if (!bp || !data) return;
    bp_lock_acquire(bp);
    uint8_t *dst = pager_get_page(bp->pg, id);
    if (dst) {
        uint32_t used = 0;
        if (id == 0) used = ((page0_header *)dst)->used_pages;
        memcpy(dst, data, PAGE_SIZE);
        if (id == 0) ((page0_header *)dst)->used_pages = used;
        for (uint32_t i = 0; i < bp->capacity; i++) {
            if (bp->frames[i].valid && bp->frames[i].id == id) {
                memcpy(bp->frames[i].data, data, PAGE_SIZE);
                bp->frames[i].dirty = false;
            }
        }
        pager_flush(bp->pg);
    }
    bp_lock_release(bp);
}

uint8_t *bp_fetch(buffer_pool *bp, page_id num) {
    if (!bp) return NULL;
    bp_lock_acquire(bp);
    uint8_t *result = NULL;

    bp_frame *f = NULL;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].id == num) {
            f = &bp->frames[i];
            break;
        }
    }
    if (f) {
        bp_touch(bp, f);
        bp->hits++;
        bp_txn_capture(bp, f);
        result = f->data;
        goto done;
    }

    uint8_t *src = pager_get_page(bp->pg, num);
    if (!src) goto done;
    f = bp_evict(bp);
    if (!f) goto done;
    memcpy(f->data, src, PAGE_SIZE);
    f->id = num;
    f->valid = true;
    f->dirty = false;
    f->prev_used = 0;
    f->ref_count = 1;
    f->last_used = ++bp->clock;
    bp->misses++;
    bp_txn_capture(bp, f);
    result = f->data;

done:
    bp_lock_release(bp);
    return result;
}

void bp_mark_dirty(buffer_pool *bp, page_id num) {
    if (!bp) return;
    bp_lock_acquire(bp);
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].id == num) {
            bp->frames[i].dirty = true;
            break;
        }
    }
    bp_lock_release(bp);
}

static void bp_publish_dirty(buffer_pool *bp) {
    if (!bp || (!bp->log && !bp->repl)) return;
    uint32_t ndirty = 0;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].dirty) ndirty++;
    }
    if (ndirty == 0) return;

    page_id *ids = malloc((size_t)ndirty * sizeof(page_id));
    uint8_t **imgs = malloc((size_t)ndirty * sizeof(uint8_t *));
    if (!ids || !imgs) {
        free(ids);
        free(imgs);
        return;
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        bp_frame *f = &bp->frames[i];
        if (f->valid && f->dirty) {
            ids[k] = f->id;
            imgs[k] = f->data;
            k++;
        }
    }
    if (bp->log) wal_log(bp->log, ids, imgs, (int)k);
    if (bp->repl) bp->repl(bp->repl_ctx, ids, imgs, (int)k);
    free(ids);
    free(imgs);
}

void bp_flush(buffer_pool *bp) {
    if (!bp) return;
    bp_lock_acquire(bp);
    bp_publish_dirty(bp);

    for (uint32_t i = 0; i < bp->capacity; i++) {
        bp_frame *f = &bp->frames[i];
        if (f->valid && f->dirty) {
            bp_write_out(bp, f->id, f->data);
            f->dirty = false;
        }
    }
    pager_flush(bp->pg);
    if (bp->log) wal_clear(bp->log);

    bp_lock_release(bp);
}

int bp_begin(buffer_pool *bp) {
    if (!bp) return -1;
    bp_lock_acquire(bp);
    if (bp->in_txn) {
        bp_lock_release(bp);
        return -1;
    }
    bp->in_txn = true;
    bp->txn_count = 0;
    bp_lock_release(bp);
    return 0;
}

int bp_commit(buffer_pool *bp) {
    if (!bp) return -1;
    bp_lock_acquire(bp);
    if (!bp->in_txn) {
        bp_lock_release(bp);
        return -1;
    }

    if (bp->log) {
        uint32_t ndirty = 0;
        for (uint32_t i = 0; i < bp->capacity; i++) {
            if (bp->frames[i].valid && bp->frames[i].dirty) ndirty++;
        }
        uint32_t extra = 0;
        for (uint32_t i = 0; i < bp->txn_count; i++) {
            int cached = 0;
            for (uint32_t j = 0; j < bp->capacity; j++) {
                if (bp->frames[j].valid && bp->frames[j].id == bp->txn[i].id) {
                    cached = 1;
                    break;
                }
            }
            if (!cached) extra++;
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
                    int cached = 0;
                    for (uint32_t j = 0; j < bp->capacity; j++) {
                        if (bp->frames[j].valid && bp->frames[j].id == id) {
                            cached = 1;
                            break;
                        }
                    }
                    if (cached) continue;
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
    bp_lock_release(bp);
    return 0;
}

int bp_rollback(buffer_pool *bp) {
    if (!bp) return -1;
    bp_lock_acquire(bp);
    if (!bp->in_txn) {
        bp_lock_release(bp);
        return -1;
    }

    for (uint32_t i = 0; i < bp->txn_count; i++) {
        bp_txn_page *e = &bp->txn[i];
        bp_frame *f = NULL;
        for (uint32_t j = 0; j < bp->capacity; j++) {
            if (bp->frames[j].valid && bp->frames[j].id == e->id) {
                f = &bp->frames[j];
                break;
            }
        }
        if (f) {
            memcpy(f->data, e->before, PAGE_SIZE);
            f->dirty = true;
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

    pager_flush(bp->pg);

    bp->in_txn = false;
    bp->txn_count = 0;
    bp_lock_release(bp);
    return 0;
}

bool bp_in_txn(buffer_pool *bp) {
    if (!bp) return false;
    bp_lock_acquire(bp);
    bool r = bp->in_txn;
    bp_lock_release(bp);
    return r;
}
