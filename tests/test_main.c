#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pager.h"
#include "buffer_pool.h"
#include "storage.h"

static int failures = 0;

static void check(int cond, const char *name) {
    if (cond) {
        printf("ok   %s\n", name);
    } else {
        printf("FAIL %s\n", name);
        failures++;
    }
}

static void test_pager(void) {
    remove("test_pager.db");

    pager *p = pager_open("test_pager.db");
    check(p != NULL, "pager opens new file");
    check(p->page_count >= 1, "header page exists");

    page0_header *hdr = (page0_header *)pager_get_page(p, 0);
    check(hdr->magic == CDB_MAGIC, "magic number stored");
    check(hdr->page_size == PAGE_SIZE, "page size stored");

    uint8_t *page5 = pager_get_page(p, 5);
    check(page5 != NULL, "page 5 accessible");
    const char *msg = "hello from page 5";
    memcpy(page5, msg, strlen(msg) + 1);
    pager_flush(p);
    pager_close(p);

    p = pager_open("test_pager.db");
    check(p != NULL, "pager reopens file");
    const char *back = (const char *)pager_get_page(p, 5);
    check(strcmp(back, "hello from page 5") == 0, "page 5 survives restart");
    check(p->page_count >= 6, "file grew to 6 pages");

    uint32_t before = p->page_count;
    page_id id = pager_alloc_page(p);
    check(id >= before, "alloc returns sequential page id");
    check(id != INVALID_PAGE, "alloc succeeds");
    uint8_t *fresh = pager_get_page(p, id);
    int zeroed = 1;
    for (int i = 0; i < PAGE_SIZE; i++) {
        if (fresh[i]) { zeroed = 0; break; }
    }
    check(zeroed, "alloc zero-initializes page");
    pager_close(p);

    remove("test_pager.db");
}

static void test_buffer_pool(void) {
    remove("test_bp.db");
    pager *p = pager_open("test_bp.db");
    check(p != NULL, "bp: pager opens");

    buffer_pool *bp = bp_create(p, 4);
    check(bp != NULL, "bp: pool created");

    for (page_id i = 1; i <= 6; i++) {
        uint8_t *pg = bp_fetch(bp, i);
        check(pg != NULL, "bp: fetched page");
        pg[0] = (uint8_t)i;
        bp_mark_dirty(bp, i);
    }
    bp_flush(bp);
    check(bp->misses >= 6, "bp: misses counted");
    check(bp->evictions >= 2, "bp: lru evicted old pages");

    uint8_t *hot = bp_fetch(bp, 6);
    check(hot != NULL && hot[0] == 6, "bp: recent page cached");
    uint64_t hits_before = bp->hits;
    bp_fetch(bp, 6);
    check(bp->hits == hits_before + 1, "bp: cache hit counted");

    bp_destroy(bp);
    pager_close(p);

    p = pager_open("test_bp.db");
    buffer_pool *bp2 = bp_create(p, 4);
    for (page_id i = 1; i <= 6; i++) {
        uint8_t *pg = bp_fetch(bp2, i);
        check(pg != NULL && pg[0] == (uint8_t)i, "bp: flushed data survives restart");
    }
    bp_destroy(bp2);
    pager_close(p);

    remove("test_bp.db");
}

static void test_storage(void) {
    remove("test_st.db");
    pager *p = pager_open("test_st.db");
    check(p != NULL, "st: pager opens");
    buffer_pool *bp = bp_create(p, 8);
    check(bp != NULL, "st: pool created");
    storage *st = storage_open(p, bp);
    check(st != NULL, "st: storage opened");
    check(storage_doc_count(st) == 0, "st: empty at start");

    doc_ptr p1 = storage_insert(st, "{\"name\": \"Ivan\", \"age\": 20}");
    check(p1.page != 0 || storage_doc_count(st) == 1, "st: first insert ok");
    check(storage_doc_count(st) == 1, "st: count is 1");

    storage_insert(st, "{invalid json");
    check(storage_doc_count(st) == 1, "st: invalid json rejected");

    doc_ptr p3 = storage_insert(st, "{\"name\": \"Oleg\", \"age\": 15}");
    check(storage_doc_count(st) == 2, "st: second insert ok");

    char buf[4096];
    int r = storage_get(st, storage_id_from_ptr(p1), buf, sizeof(buf));
    check(r == 0, "st: get returns 0");
    check(strcmp(buf, "{\"name\": \"Ivan\", \"age\": 20}") == 0, "st: roundtrip first doc");
    r = storage_get(st, storage_id_from_ptr(p3), buf, sizeof(buf));
    check(r == 0 && strcmp(buf, "{\"name\": \"Oleg\", \"age\": 15}") == 0, "st: roundtrip second doc");
    r = storage_get(st, 9999, buf, sizeof(buf));
    check(r == -1, "st: missing doc fails");

    bp_destroy(bp);
    pager_close(p);

    p = pager_open("test_st.db");
    bp = bp_create(p, 8);
    st = storage_open(p, bp);
    check(st != NULL, "st: reopen storage");
    check(storage_doc_count(st) == 2, "st: count survives restart");
    r = storage_get(st, storage_id_from_ptr(p1), buf, sizeof(buf));
    check(r == 0 && strcmp(buf, "{\"name\": \"Ivan\", \"age\": 20}") == 0, "st: doc survives restart");

    bp_destroy(bp);
    pager_close(p);
    remove("test_st.db");
}

int main(void) {
    printf("cdb tests\n");
    test_pager();
    test_buffer_pool();
    test_storage();
    if (failures == 0) {
        printf("all tests passed\n");
        return 0;
    }
    printf("%d tests failed\n", failures);
    return 1;
}
