#include "storage.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAP_MIN_CAP 64u
#define MAP_TOMBSTONE 2u
#define MAP_EMPTY 0u
#define MAP_LIVE 1u

static page0_header *catalog(storage *st) {
    return (page0_header *)bp_fetch(st->bp, 0);
}

static doc_slot *page_slots(doc_page_header *h) {
    return (doc_slot *)((uint8_t *)h + sizeof(doc_page_header));
}

doc_id storage_id_from_ptr(doc_ptr p) {
    return p.id;
}

static uint32_t map_hash(doc_id id) {
    return id * 2654435761u;
}

static int rebuild_map(storage *st);

static bool map_rehash(storage *st, uint32_t cap) {
    doc_map_entry *old = st->map;
    uint32_t old_cap = st->map_cap;
    doc_map_entry *fresh = calloc(cap, sizeof(doc_map_entry));
    if (!fresh) return false;
    st->map = fresh;
    st->map_cap = cap;
    st->map_count = 0;
    uint32_t mask = cap - 1;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (old[i].state != MAP_LIVE) continue;
        uint32_t j = map_hash(old[i].id) & mask;
        while (st->map[j].state == MAP_LIVE) j = (j + 1) & mask;
        st->map[j] = old[i];
        st->map_count++;
    }
    free(old);
    return true;
}

static doc_map_entry *map_find(storage *st, doc_id id) {
    if (st->stale) {
        free(st->map);
        st->map = NULL;
        st->map_cap = 0;
        st->map_count = 0;
        st->stale = false;
        if (rebuild_map(st) != 0) return NULL;
    }
    if (!st->map || st->map_cap == 0 || id == 0) return NULL;
    uint32_t mask = st->map_cap - 1;
    uint32_t i = map_hash(id) & mask;
    for (uint32_t n = 0; n < st->map_cap; n++) {
        if (st->map[i].state == MAP_EMPTY) return NULL;
        if (st->map[i].state == MAP_LIVE && st->map[i].id == id) {
            doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, st->map[i].page);
            if (!h || st->map[i].slot >= h->num_slots) return NULL;
            doc_slot *slots = page_slots(h);
            if (slots[st->map[i].slot].id != id) return NULL;
            if (slots[st->map[i].slot].is_deleted) return NULL;
            return &st->map[i];
        }
        i = (i + 1) & mask;
    }
    return NULL;
}

static bool map_put(storage *st, doc_id id, page_id page, uint16_t slot) {
    if (st->map_cap == 0 || (st->map_count + 1) * 10 >= st->map_cap * 7) {
        uint32_t cap = st->map_cap ? st->map_cap * 2 : MAP_MIN_CAP;
        if (!map_rehash(st, cap)) return false;
    }
    uint32_t mask = st->map_cap - 1;
    uint32_t i = map_hash(id) & mask;
    uint32_t tomb = UINT32_MAX;
    for (uint32_t n = 0; n < st->map_cap; n++) {
        if (st->map[i].state == MAP_EMPTY) {
            if (tomb != UINT32_MAX) i = tomb;
            break;
        }
        if (st->map[i].state == MAP_TOMBSTONE) {
            if (tomb == UINT32_MAX) tomb = i;
        } else if (st->map[i].id == id) {
            break;
        }
        i = (i + 1) & mask;
    }
    if (st->map[i].state != MAP_LIVE) st->map_count++;
    st->map[i].id = id;
    st->map[i].page = page;
    st->map[i].slot = slot;
    st->map[i].state = MAP_LIVE;
    st->map[i].pad = 0;
    return true;
}

static void map_drop(storage *st, doc_id id) {
    doc_map_entry *e = map_find(st, id);
    if (!e) return;
    e->state = MAP_TOMBSTONE;
    if (st->map_count > 0) st->map_count--;
}

static int rebuild_map(storage *st) {
    page0_header *cat = catalog(st);
    if (!cat) return -1;
    page_id page = cat->first_doc_page;
    doc_id max_id = 0;
    while (page != INVALID_PAGE) {
        doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, page);
        if (!h) return -1;
        page_id next = h->next_page;
        uint16_t count = h->num_slots;
        if (count > (PAGE_SIZE - sizeof(doc_page_header)) / sizeof(doc_slot)) return -1;
        doc_slot *slots = page_slots(h);
        for (uint16_t i = 0; i < count; i++) {
            if (slots[i].is_deleted) continue;
            if (slots[i].id == 0) continue;
            if (!map_put(st, slots[i].id, page, i)) return -1;
            if (slots[i].id > max_id) max_id = slots[i].id;
        }
        page = next;
    }
    cat = catalog(st);
    if (!cat) return -1;
    if (cat->next_doc_id <= max_id) cat->next_doc_id = max_id + 1;
    if (cat->next_doc_id == 0) cat->next_doc_id = 1;
    bp_mark_dirty(st->bp, 0);
    return 0;
}

storage *storage_open(pager *pg, buffer_pool *bp) {
    if (!pg || !bp) return NULL;
    storage *st = calloc(1, sizeof(storage));
    if (!st) return NULL;
    st->pg = pg;
    st->bp = bp;

    page0_header *cat = catalog(st);
    if (!cat) {
        free(st);
        return NULL;
    }
    if (cat->first_doc_page == INVALID_PAGE) {
        page_id p = pager_alloc_page(pg);
        if (p == INVALID_PAGE) {
            free(st);
            return NULL;
        }
        doc_page_header *h = (doc_page_header *)bp_fetch(bp, p);
        if (!h) {
            free(st);
            return NULL;
        }
        h->next_page = INVALID_PAGE;
        h->num_slots = 0;
        h->free_start = PAGE_SIZE;
        bp_mark_dirty(bp, p);

        cat = catalog(st);
        cat->first_doc_page = p;
        cat->last_doc_page = p;
        cat->doc_count = 0;
        bp_mark_dirty(bp, 0);
    }
    if (rebuild_map(st) != 0) {
        free(st->map);
        free(st);
        return NULL;
    }
    return st;
}

void storage_close(storage *st) {
    if (!st) return;
    free(st->map);
    free(st);
}

void storage_invalidate(storage *st) {
    if (st) st->stale = true;
}
static doc_ptr storage_insert_internal(storage *st, const char *json, doc_id wanted) {
    doc_ptr bad = {0, 0, 0};
    if (!st || !json) return bad;

    cJSON *parsed = cJSON_Parse(json);
    if (!parsed) return bad;
    cJSON_Delete(parsed);

    size_t len = strlen(json) + 1;
    if (len + sizeof(doc_page_header) + sizeof(doc_slot) > PAGE_SIZE) return bad;

    page0_header *cat = catalog(st);
    if (!cat) return bad;
    doc_id id = wanted ? wanted : cat->next_doc_id;
    if (id == 0) id = 1;
    if (map_find(st, id)) return bad;
    page_id last = cat->last_doc_page;

    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, last);
    if (!h) return bad;

    size_t slots_end = sizeof(doc_page_header) +
                       ((size_t)h->num_slots + 1) * sizeof(doc_slot);
    if (h->free_start < slots_end + len) {
        page_id np = pager_alloc_page(st->pg);
        if (np == INVALID_PAGE) return bad;

        h = (doc_page_header *)bp_fetch(st->bp, last);
        h->next_page = np;
        bp_mark_dirty(st->bp, last);

        last = np;
        h = (doc_page_header *)bp_fetch(st->bp, np);
        h->next_page = INVALID_PAGE;
        h->num_slots = 0;
        h->free_start = PAGE_SIZE;
        bp_mark_dirty(st->bp, np);

        cat = catalog(st);
        cat->last_doc_page = np;
        bp_mark_dirty(st->bp, 0);
    }

    h = (doc_page_header *)bp_fetch(st->bp, last);
    if (!h) return bad;

    uint16_t slot = h->num_slots;
    uint16_t off = (uint16_t)(h->free_start - len);
    uint8_t *base = (uint8_t *)h;
    memcpy(base + off, json, len);

    doc_slot *slots = page_slots(h);
    slots[slot].id = id;
    slots[slot].offset = off;
    slots[slot].length = (uint16_t)len;
    slots[slot].is_deleted = 0;
    memset(slots[slot].reserved, 0, sizeof(slots[slot].reserved));

    h->free_start = off;
    h->num_slots++;
    bp_mark_dirty(st->bp, last);

    cat = catalog(st);
    cat->doc_count++;
    if (id >= cat->next_doc_id) cat->next_doc_id = (uint64_t)id + 1;
    bp_mark_dirty(st->bp, 0);

    if (!map_put(st, id, last, slot)) return bad;

    doc_ptr r;
    r.page = last;
    r.slot = slot;
    r.id = id;
    return r;
}

doc_ptr storage_insert(storage *st, const char *json) {
    return storage_insert_internal(st, json, 0);
}

doc_ptr storage_insert_with_id(storage *st, const char *json, doc_id id) {
    return storage_insert_internal(st, json, id);
}

int storage_get(storage *st, doc_id id, char *out, size_t out_size) {
    if (!st || !out || out_size == 0) return -1;
    doc_map_entry *e = map_find(st, id);
    if (!e) return -1;
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, e->page);
    if (!h || e->slot >= h->num_slots) return -1;

    doc_slot s = page_slots(h)[e->slot];
    if (s.length == 0 || s.offset >= PAGE_SIZE) return -1;
    if (s.is_deleted) return -1;
    if ((size_t)s.offset + s.length > PAGE_SIZE) return -1;

    size_t copy_len = s.length;
    if (copy_len > out_size - 1) copy_len = out_size - 1;
    memcpy(out, (uint8_t *)h + s.offset, copy_len);
    out[copy_len] = '\0';
    return 0;
}

uint32_t storage_doc_count(storage *st) {
    if (!st) return 0;
    page0_header *cat = catalog(st);
    if (!cat) return 0;
    return (uint32_t)cat->doc_count;
}

int storage_delete(storage *st, doc_id id) {
    if (!st) return -1;
    doc_map_entry *e = map_find(st, id);
    if (!e) return -1;
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, e->page);
    if (!h || e->slot >= h->num_slots) return -1;
    doc_slot *slots = page_slots(h);
    if (slots[e->slot].is_deleted) return -1;
    if (slots[e->slot].length == 0 || slots[e->slot].offset >= PAGE_SIZE) return -1;
    slots[e->slot].is_deleted = 1;
    bp_mark_dirty(st->bp, e->page);
    map_drop(st, id);
    return 0;
}

int storage_is_deleted(storage *st, doc_id id) {
    if (!st) return -1;
    doc_map_entry *e = map_find(st, id);
    if (!e) return 1;
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, e->page);
    if (!h || e->slot >= h->num_slots) return 1;
    doc_slot *slots = page_slots(h);
    return slots[e->slot].is_deleted ? 1 : 0;
}

bool storage_exists(storage *st, doc_id id) {
    if (!st || id == 0) return false;
    return map_find(st, id) != NULL;
}

doc_id storage_next_id(storage *st) {
    if (!st) return 1;
    page0_header *cat = catalog(st);
    if (!cat) return 1;
    return (doc_id)cat->next_doc_id;
}

uint32_t storage_live_count(storage *st) {
    if (!st) return 0;
    page0_header *cat = catalog(st);
    if (!cat) return 0;
    page_id page = cat->first_doc_page;
    uint32_t live = 0;
    while (page != INVALID_PAGE) {
        doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, page);
        if (!h) break;
        page_id next = h->next_page;
        uint16_t count = h->num_slots;
        doc_slot *slots = page_slots(h);
        for (uint16_t i = 0; i < count; i++) {
            if (!slots[i].is_deleted) live++;
        }
        page = next;
    }
    return live;
}

int storage_index_count(storage *st) {
    if (!st) return 0;
    page0_header *cat = catalog(st);
    if (!cat) return 0;
    int n = 0;
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (cat->indexes[i].enabled) n++;
    }
    return n;
}

int storage_index_find(storage *st, const char *field) {
    if (!st || !field) return -1;
    page0_header *cat = catalog(st);
    if (!cat) return -1;
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (cat->indexes[i].enabled &&
            strncmp(cat->indexes[i].field, field, CDB_FIELD_LEN) == 0) {
            return i;
        }
    }
    return -1;
}

int storage_index_add(storage *st, const char *field) {
    if (!st || !field || !*field) return -1;
    page0_header *cat = catalog(st);
    if (!cat) return -1;
    int slot = storage_index_find(st, field);
    if (slot >= 0) return slot;
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (!cat->indexes[i].enabled) {
            cat = catalog(st);
            memset(cat->indexes[i].field, 0, CDB_FIELD_LEN);
            size_t n = strlen(field);
            if (n >= CDB_FIELD_LEN) n = CDB_FIELD_LEN - 1;
            memcpy(cat->indexes[i].field, field, n);
            cat->indexes[i].root = INVALID_PAGE;
            cat->indexes[i].enabled = 1;
            bp_mark_dirty(st->bp, 0);
            return i;
        }
    }
    return -1;
}

void storage_index_drop(storage *st, int slot) {
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return;
    page0_header *cat = catalog(st);
    if (!cat) return;
    memset(cat->indexes[slot].field, 0, CDB_FIELD_LEN);
    cat->indexes[slot].root = INVALID_PAGE;
    cat->indexes[slot].enabled = 0;
    bp_mark_dirty(st->bp, 0);
}

page_id storage_index_root(storage *st, int slot) {
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return INVALID_PAGE;
    page0_header *cat = catalog(st);
    if (!cat) return INVALID_PAGE;
    return cat->indexes[slot].root;
}

void storage_set_index_root(storage *st, int slot, page_id root) {
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return;
    page0_header *cat = catalog(st);
    if (!cat) return;
    cat->indexes[slot].root = root;
    bp_mark_dirty(st->bp, 0);
}

bool storage_index_enabled(storage *st, int slot) {
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return false;
    page0_header *cat = catalog(st);
    if (!cat) return false;
    return cat->indexes[slot].enabled != 0;
}

void storage_set_index_enabled(storage *st, int slot, bool on) {
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return;
    page0_header *cat = catalog(st);
    if (!cat) return;
    cat->indexes[slot].enabled = on ? 1 : 0;
    bp_mark_dirty(st->bp, 0);
}

void storage_index_field(storage *st, int slot, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!st || slot < 0 || slot >= CDB_MAX_INDEXES) return;
    page0_header *cat = catalog(st);
    if (!cat) return;
    size_t n = strnlen(cat->indexes[slot].field, CDB_FIELD_LEN);
    if (n >= out_size) n = out_size - 1;
    memcpy(out, cat->indexes[slot].field, n);
    out[n] = '\0';
}

doc_ptr storage_ptr_from_id(storage *st, doc_id id) {
    doc_ptr p = {0, 0, 0};
    if (!st) return p;
    doc_map_entry *e = map_find(st, id);
    if (!e) return p;
    p.page = e->page;
    p.slot = e->slot;
    p.id = e->id;
    return p;
}

int storage_scan(storage *st, doc_visit cb, void *ctx) {
    if (!st || !cb) return -1;
    page0_header *cat = catalog(st);
    if (!cat) return -1;
    page_id page = cat->first_doc_page;
    uint8_t copy[PAGE_SIZE];

    while (page != INVALID_PAGE) {
        doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, page);
        if (!h) return -1;
        memcpy(copy, h, PAGE_SIZE);
        page_id next = ((doc_page_header *)copy)->next_page;
        uint16_t count = ((doc_page_header *)copy)->num_slots;
        if (count > (PAGE_SIZE - sizeof(doc_page_header)) / sizeof(doc_slot)) return -1;
        doc_slot *slots = (doc_slot *)(copy + sizeof(doc_page_header));
        for (uint16_t i = 0; i < count; i++) {
            doc_slot s = slots[i];
            if (s.is_deleted) continue;
            if (s.id == 0) continue;
            if (s.length == 0 || s.offset >= PAGE_SIZE) continue;
            if ((size_t)s.offset + s.length > PAGE_SIZE) continue;
            char buf[PAGE_SIZE];
            memcpy(buf, copy + s.offset, s.length);
            buf[s.length - 1] = '\0';
            cb(s.id, buf, ctx);
        }
        page = next;
    }
    return 0;
}
