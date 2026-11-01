#include "storage.h"
#include "cJSON.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define FIRST_DOC_PAGE 1

static doc_page_header *get_header(storage *st, page_id pg) {
    uint8_t *raw = bp_fetch(st->bp, pg);
    if (!raw) return NULL;
    return (doc_page_header *)raw;
}

static void write_header(storage *st, page_id pg) {
    bp_mark_dirty(st->bp, pg);
}

static doc_ptr id_to_ptr(doc_id id) {
    doc_ptr p;
    p.page = (page_id)(id / 512);
    p.slot = (uint16_t)(id % 512);
    return p;
}

doc_id storage_id_from_ptr(doc_ptr p) {
    return (doc_id)p.page * 512 + p.slot;
}

storage *storage_open(pager *pg, buffer_pool *bp) {
    if (!pg || !bp) return NULL;
    storage *st = calloc(1, sizeof(storage));
    if (!st) return NULL;
    st->pg = pg;
    st->bp = bp;

    if (pg->page_count < 2) {
        st->first_page = pager_alloc_page(pg);
        st->last_page = st->first_page;
        doc_page_header *h = get_header(st, st->first_page);
        if (!h) {
            free(st);
            return NULL;
        }
        h->num_slots = 0;
        h->free_start = PAGE_SIZE;
        write_header(st, st->first_page);
    } else {
        st->first_page = FIRST_DOC_PAGE;
        st->last_page = pg->page_count - 1;
    }

    st->doc_count = 0;
    for (page_id i = st->first_page; i <= st->last_page; i++) {
        doc_page_header *h = get_header(st, i);
        if (h) {
            st->doc_count += h->num_slots;
        }
    }
    return st;
}

void storage_close(storage *st) {
    if (!st) return;
    bp_flush(st->bp);
    free(st);
}

doc_ptr storage_insert(storage *st, const char *json) {
    doc_ptr bad = {0, 0};
    if (!st || !json) return bad;

    cJSON *parsed = cJSON_Parse(json);
    if (!parsed) {
        return bad;
    }
    cJSON_Delete(parsed);

    size_t len = strlen(json);
    if (len == 0) return bad;

    page_id target = st->last_page;
    doc_page_header *h = get_header(st, target);
    if (!h) return bad;

    size_t used = (size_t)h->num_slots * SLOT_SIZE + (PAGE_SIZE - h->free_start);
    if (used + len + 1 + SLOT_SIZE > PAGE_SIZE) {
        page_id new_page = pager_alloc_page(st->pg);
        if (new_page == INVALID_PAGE) return bad;
        h = get_header(st, new_page);
        if (!h) return bad;
        h->num_slots = 0;
        h->free_start = PAGE_SIZE;
        write_header(st, new_page);
        st->last_page = new_page;
        target = new_page;
    }

    h = get_header(st, target);
    doc_slot *slots = (doc_slot *)(h + 1);
    uint16_t slot_index = h->num_slots;

    uint16_t doc_offset = (uint16_t)(h->free_start - len - 1);
    h->free_start = doc_offset;

    uint8_t *raw = (uint8_t *)h;
    memcpy(raw + doc_offset, json, len + 1);

    slots[slot_index].offset = doc_offset;
    slots[slot_index].length = (uint16_t)(len + 1);

    h->num_slots++;
    write_header(st, target);
    st->doc_count++;
    st->total_inserts++;

    doc_ptr result;
    result.page = target;
    result.slot = slot_index;
    return result;
}

int storage_get(storage *st, doc_id id, char *out, size_t out_size) {
    if (!st || !out || out_size == 0) return -1;
    doc_ptr p = id_to_ptr(id);
    doc_page_header *h = get_header(st, p.page);
    if (!h || p.slot >= h->num_slots) return -1;

    doc_slot *slots = (doc_slot *)(h + 1);
    doc_slot *s = &slots[p.slot];
    if (s->length == 0 || s->offset >= PAGE_SIZE) return -1;

    uint8_t *raw = (uint8_t *)h;
    size_t copy_len = s->length;
    if (copy_len > out_size - 1) copy_len = out_size - 1;
    memcpy(out, raw + s->offset, copy_len);
    out[copy_len] = '\0';
    return 0;
}

uint32_t storage_doc_count(storage *st) {
    if (!st) return 0;
    return st->doc_count;
}
