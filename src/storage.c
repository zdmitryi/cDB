#include "storage.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DOC_ID_SHIFT 16

static page0_header *catalog(storage *st) {
    return (page0_header *)bp_fetch(st->bp, 0);
}

doc_id storage_id_from_ptr(doc_ptr p) {
    return ((doc_id)p.page << DOC_ID_SHIFT) | p.slot;
}

doc_ptr storage_ptr_from_id(doc_id id) {
    doc_ptr p;
    p.page = id >> DOC_ID_SHIFT;
    p.slot = (uint16_t)(id & 0xFFFF);
    return p;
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
    return st;
}

void storage_close(storage *st) {
    free(st);
}

doc_ptr storage_insert(storage *st, const char *json) {
    doc_ptr bad = {0, 0};
    if (!st || !json) return bad;

    cJSON *parsed = cJSON_Parse(json);
    if (!parsed) return bad;
    cJSON_Delete(parsed);

    size_t len = strlen(json) + 1;
    if (len + sizeof(doc_page_header) + sizeof(doc_slot) > PAGE_SIZE) return bad;

    page0_header *cat = catalog(st);
    if (!cat) return bad;
    page_id last = cat->last_doc_page;

    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, last);
    if (!h) return bad;

    size_t slots_end = sizeof(doc_page_header) + (size_t)h->num_slots * sizeof(doc_slot);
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

    doc_slot *slots = (doc_slot *)(base + sizeof(doc_page_header));
    slots[slot].offset = off;
    slots[slot].length = (uint16_t)len;
    slots[slot].is_deleted = 0;
    slots[slot].pad = 0;

    h->free_start = off;
    h->num_slots++;
    bp_mark_dirty(st->bp, last);

    cat = catalog(st);
    cat->doc_count++;
    bp_mark_dirty(st->bp, 0);

    doc_ptr r;
    r.page = last;
    r.slot = slot;
    return r;
}

int storage_get(storage *st, doc_id id, char *out, size_t out_size) {
    if (!st || !out || out_size == 0) return -1;
    doc_ptr p = storage_ptr_from_id(id);
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, p.page);
    if (!h || p.slot >= h->num_slots) return -1;

    doc_slot *slots = (doc_slot *)((uint8_t *)h + sizeof(doc_page_header));
    doc_slot s = slots[p.slot];
    if (s.length == 0 || s.offset >= PAGE_SIZE) return -1;
    if (s.is_deleted) return -1;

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
    doc_ptr p = storage_ptr_from_id(id);
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, p.page);
    if (!h || p.slot >= h->num_slots) return -1;
    doc_slot *slots = (doc_slot *)((uint8_t *)h + sizeof(doc_page_header));
    if (slots[p.slot].is_deleted) return -1;
    if (slots[p.slot].length == 0 || slots[p.slot].offset >= PAGE_SIZE) return -1;
    slots[p.slot].is_deleted = 1;
    bp_mark_dirty(st->bp, p.page);
    return 0;
}

int storage_is_deleted(storage *st, doc_id id) {
    if (!st) return -1;
    doc_ptr p = storage_ptr_from_id(id);
    doc_page_header *h = (doc_page_header *)bp_fetch(st->bp, p.page);
    if (!h || p.slot >= h->num_slots) return -1;
    doc_slot *slots = (doc_slot *)((uint8_t *)h + sizeof(doc_page_header));
    return slots[p.slot].is_deleted ? 1 : 0;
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
        doc_slot *slots = (doc_slot *)((uint8_t *)h + sizeof(doc_page_header));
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
        doc_slot *slots = (doc_slot *)(copy + sizeof(doc_page_header));
        for (uint16_t i = 0; i < count; i++) {
            doc_slot s = slots[i];
            if (s.is_deleted) continue;
            if (s.length == 0 || s.offset >= PAGE_SIZE) continue;
            if ((size_t)s.offset + s.length > PAGE_SIZE) continue;
            char buf[PAGE_SIZE];
            memcpy(buf, copy + s.offset, s.length);
            buf[s.length - 1] = '\0';
            doc_id id = storage_id_from_ptr((doc_ptr){page, i});
            cb(id, buf, ctx);
        }
        page = next;
    }
    return 0;
}
