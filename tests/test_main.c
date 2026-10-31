#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pager.h"
#include "buffer_pool.h"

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

int main(void) {
    printf("cdb tests\n");
    test_pager();
    test_buffer_pool();
    if (failures == 0) {
        printf("all tests passed\n");
        return 0;
    }
    printf("%d tests failed\n", failures);
    return 1;
}
