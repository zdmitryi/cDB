#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pager.h"
#include "buffer_pool.h"
#include "storage.h"
#include "btree.h"
#include "executor.h"
#include "wal.h"
#include "compress.h"
#include "vacuum.h"
#include "repl.h"
#include "server.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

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
    check(id == 1, "alloc returns first free page");
    check(id < before, "alloc id fits capacity");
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

static void test_lru2(void) {
    remove("test_lru2.db");
    pager *p = pager_open("test_lru2.db");
    check(p != NULL, "lru2: pager opens");
    buffer_pool *bp = bp_create(p, 4);
    check(bp != NULL, "lru2: pool created");

    bp_fetch(bp, 1);
    bp_fetch(bp, 2);
    bp_fetch(bp, 3);
    bp_fetch(bp, 4);

    bp_fetch(bp, 1);
    bp_fetch(bp, 1);

    bp_fetch(bp, 5);
    uint8_t *two = bp_fetch(bp, 2);
    check(two != NULL, "lru2: page 2 still resident");

    bool one_present = false;
    for (uint32_t i = 0; i < bp->capacity; i++) {
        if (bp->frames[i].valid && bp->frames[i].id == 1) one_present = true;
    }
    check(one_present, "lru2: twice-used page 1 protected");
    check(bp->k2_promotions > 0, "lru2: promotions counted");

    bp_destroy(bp);
    pager_close(p);
    remove("test_lru2.db");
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
    check(storage_id_from_ptr(p1) == 1 && storage_id_from_ptr(p3) == 2,
          "st: ids are sequential");
    r = storage_get(st, 9999, buf, sizeof(buf));
    check(r == -1, "st: missing doc fails");

    bp_destroy(bp);
    storage_close(st);
    pager_close(p);

    p = pager_open("test_st.db");
    bp = bp_create(p, 8);
    st = storage_open(p, bp);
    check(st != NULL, "st: reopen storage");
    check(storage_doc_count(st) == 2, "st: count survives restart");
    r = storage_get(st, storage_id_from_ptr(p1), buf, sizeof(buf));
    check(r == 0 && strcmp(buf, "{\"name\": \"Ivan\", \"age\": 20}") == 0, "st: doc survives restart");

    bp_destroy(bp);
    storage_close(st);
    pager_close(p);
    remove("test_st.db");
}

static void test_btree(void) {
    remove("test_bt.db");
    pager *p = pager_open("test_bt.db");
    check(p != NULL, "bt: pager opens");
    buffer_pool *bp = bp_create(p, 64);
    check(bp != NULL, "bt: pool created");
    btree bt;
    btree_init(&bt, p, bp);
    check(bt.root == INVALID_PAGE, "bt: empty root");

    int r = btree_insert(&bt, 10, 100);
    check(r == 0, "bt: insert first");
    check(bt.root != INVALID_PAGE, "bt: root created");

    doc_id out[64];
    uint32_t found = 0;
    r = btree_search(&bt, 10, out, 64, &found);
    check(r == 0 && found == 1 && out[0] == 100, "bt: search finds doc");

    for (int k = 0; k < 5; k++) {
        btree_insert(&bt, 10, (doc_id)(1000 + k));
    }
    btree_search(&bt, 10, out, 64, &found);
    check(found == 6, "bt: duplicates accumulate");

    int inserted = 0;
    for (int k = 0; k < 500; k++) {
        int64_t key = (int64_t)(k * 7 + 100);
        if (btree_insert(&bt, key, (doc_id)(k + 1)) == 0) inserted++;
    }
    check(inserted == 500, "bt: 500 inserts succeed");
    check(bt.height > 1, "bt: tree grew height");

    r = btree_search(&bt, 100, out, 64, &found);
    check(r == 0 && found == 1 && out[0] == 1, "bt: search min key");
    r = btree_search(&bt, 100 + 7 * 499, out, 64, &found);
    check(r == 0 && found == 1 && out[0] == 500, "bt: search max key");
    r = btree_search(&bt, 123456, out, 64, &found);
    check(r == 0 && found == 0, "bt: absent key finds nothing");

    int ok = 1;
    for (int k = 0; k < 500; k++) {
        int64_t key = (int64_t)(k * 7 + 100);
        r = btree_search(&bt, key, out, 64, &found);
        if (r != 0 || found != 1 || out[0] != (doc_id)(k + 1)) {
            ok = 0;
            break;
        }
    }
    check(ok, "bt: all 500 keys searchable");

    page_id saved_root = bt.root;
    bp_destroy(bp);
    pager_close(p);

    p = pager_open("test_bt.db");
    bp = bp_create(p, 64);
    btree bt2;
    btree_init(&bt2, p, bp);
    bt2.root = saved_root;
    int ok2 = 1;
    for (int k = 0; k < 500; k++) {
        int64_t key = (int64_t)(k * 7 + 100);
        r = btree_search(&bt2, key, out, 64, &found);
        if (r != 0 || found != 1 || out[0] != (doc_id)(k + 1)) {
            ok2 = 0;
            break;
        }
    }
    check(ok2, "bt: all keys searchable after restart");
    r = btree_search(&bt2, 10, out, 64, &found);
    check(r == 0 && found == 6, "bt: duplicates survive restart");

    bp_destroy(bp);
    pager_close(p);
    remove("test_bt.db");
}

static void test_db(void) {
    remove("test_db.db");
    char err[128];
    db *d = db_open("test_db.db", 8);
    check(d != NULL, "db: opens");

    doc_id a = db_insert(d, "{\"name\": \"Ivan\", \"age\": 20}", err, sizeof(err));
    check(a != 0, "db: insert ivan");
    doc_id b = db_insert(d, "{\"name\": \"Oleg\", \"age\": 15}", err, sizeof(err));
    check(b != 0, "db: insert oleg");
    doc_id c = db_insert(d, "{\"name\": \"Anna\", \"age\": 25}", err, sizeof(err));
    check(c != 0, "db: insert anna");
    check(db_insert(d, "not json", err, sizeof(err)) == 0, "db: invalid json rejected");

    query_result r;
    db_query(d, "age", ">", "18", false, false, &r);
    check(r.matched == 2 && r.used_index, "db: index range finds 2");
    db_query(d, "age", ">", "18", true, false, &r);
    check(r.matched == 2 && !r.used_index, "db: full scan range finds 2");
    db_query(d, "name", "=", "Ivan", false, false, &r);
    check(r.matched == 1 && !r.used_index, "db: string scan finds 1");
    db_query(d, "age", "=", "15", false, false, &r);
    check(r.matched == 1 && r.used_index, "db: index equality finds 1");
    db_query(d, "age", "<=", "20", false, false, &r);
    check(r.matched == 2 && r.used_index, "db: index <= finds 2");
    db_query(d, "age", "!=", "20", false, false, &r);
    check(r.matched == 2 && !r.used_index, "db: != falls back to scan");

    db_close(d);

    d = db_open("test_db.db", 8);
    check(d != NULL, "db: reopen");
    check(storage_doc_count(d->st) == 3, "db: count persists");
    db_query(d, "age", ">=", "20", false, false, &r);
    check(r.matched == 2 && r.used_index, "db: index persists after restart");
    db_query(d, "name", "=", "Oleg", false, false, &r);
    check(r.matched == 1, "db: scan persists after restart");
    db_close(d);
    remove("test_db.db");
}

static void test_dynamic_index(void) {
    remove("test_dyn.db");
    db *d = db_open("test_dyn.db", 8);
    check(d != NULL, "dyn: opens");
    check(db_create_index(d, "weight") == 0, "dyn: create index weight");

    char err[128];
    check(db_insert(d, "{\"name\": \"a\", \"weight\": 80}", err, sizeof(err)) != 0, "dyn: insert a");
    check(db_insert(d, "{\"name\": \"b\", \"weight\": 60}", err, sizeof(err)) != 0, "dyn: insert b");

    query_result r;
    db_query(d, "weight", ">", "70", false, false, &r);
    check(r.matched == 1 && r.used_index, "dyn: weight uses index");
    db_query(d, "weight", "<", "70", false, false, &r);
    check(r.matched == 1 && r.used_index, "dyn: weight lower uses index");
    db_query(d, "age", ">", "0", false, false, &r);
    check(r.matched == 0 && !r.used_index, "dyn: unknown field uses scan");

    db_close(d);
    d = db_open("test_dyn.db", 8);
    check(d != NULL, "dyn: reopen");
    char fname[CDB_FIELD_LEN];
    check(db_index_count(d) == 1 && db_index_field(d, 0, fname, sizeof(fname)) == 0 &&
          strcmp(fname, "weight") == 0, "dyn: field persists");
    db_query(d, "weight", ">", "70", false, false, &r);
    check(r.matched == 1 && r.used_index, "dyn: index persists");
    db_close(d);
    remove("test_dyn.db");
}

static void test_delete_update(void) {
    remove("test_du.db");
    db *d = db_open("test_du.db", 8);
    check(d != NULL, "du: opens");
    db_create_index(d, "age");

    char err[128];
    doc_id a = db_insert(d, "{\"name\": \"Ivan\", \"age\": 20}", err, sizeof(err));
    doc_id b = db_insert(d, "{\"name\": \"Oleg\", \"age\": 15}", err, sizeof(err));
    doc_id c = db_insert(d, "{\"name\": \"Anna\", \"age\": 25}", err, sizeof(err));
    check(a != 0 && b != 0 && c != 0, "du: three inserts");

    check(db_delete(d, b) == 0, "du: delete oleg");
    check(db_delete(d, b) == -1, "du: double delete fails");

    query_result r;
    db_query_all(d, false, &r);
    check(r.matched == 2, "du: deleted hidden from scan");
    db_query(d, "age", ">", "10", false, false, &r);
    check(r.matched == 2 && r.used_index, "du: deleted hidden from index");

    doc_id nb = db_update(d, a, "{\"name\": \"Ivan\", \"age\": 30}", err, sizeof(err));
    check(nb == a, "du: update keeps the same id");
    db_query(d, "age", ">", "28", false, false, &r);
    check(r.matched == 1 && r.used_index, "du: update visible through index");
    db_query(d, "age", "=", "20", false, false, &r);
    check(r.matched == 0, "du: old version hidden");
    check(db_update(d, 999999, "{\"age\": 1}", err, sizeof(err)) == 0, "du: update missing fails");
    check(db_live_count(d) == 2, "du: live count is 2");

    db_close(d);
    d = db_open("test_du.db", 8);
    db_query(d, "age", ">", "28", false, false, &r);
    check(r.matched == 1, "du: update survives restart");
    db_close(d);
    remove("test_du.db");
}

static void test_vacuum(void) {
    remove("test_vac.db");
    db *d = db_open("test_vac.db", 8);
    check(d != NULL, "vac: opens");
    db_create_index(d, "age");

    char err[128];
    doc_id a = db_insert(d, "{\"name\": \"Ivan\", \"age\": 20}", err, sizeof(err));
    doc_id b = db_insert(d, "{\"name\": \"Oleg\", \"age\": 15}", err, sizeof(err));
    check(db_insert(d, "{\"name\": \"Anna\", \"age\": 25}", err, sizeof(err)) != 0, "vac: inserts");
    db_delete(d, b);
    db_update(d, a, "{\"name\": \"Ivan\", \"age\": 30}", err, sizeof(err));

    uint32_t before = pager_used_pages(d->pg);
    d = db_vacuum(d, 8);
    check(d != NULL, "vac: vacuum succeeds");
    if (!d) return;
    check(db_live_count(d) == 2, "vac: only live docs remain");
    check(pager_used_pages(d->pg) <= before, "vac: file does not grow");

    query_result r;
    db_query(d, "age", ">", "10", false, false, &r);
    check(r.matched == 2 && r.used_index, "vac: index rebuilt");
    db_query_all(d, false, &r);
    check(r.matched == 2, "vac: scan sees live docs");

    db_close(d);
    d = db_open("test_vac.db", 8);
    check(d != NULL && db_live_count(d) == 2, "vac: survives restart");
    db_query(d, "age", ">", "28", false, false, &r);
    check(r.matched == 1 && r.used_index, "vac: index works after restart");
    db_close(d);
    remove("test_vac.db");
}

static void test_multi_index(void) {
    remove("test_multi.db");
    db *d = db_open("test_multi.db", 8);
    check(d != NULL, "multi: opens");

    check(db_create_index(d, "age") == 0, "multi: index age");
    check(db_create_index(d, "weight") == 1, "multi: index weight");
    check(db_create_index(d, "age") == 0, "multi: duplicate index reuses slot");
    check(db_index_count(d) == 2, "multi: two indexes");

    char err[128];
    check(db_insert(d, "{\"name\": \"a\", \"age\": 20, \"weight\": 80}", err, sizeof(err)) != 0, "multi: insert a");
    check(db_insert(d, "{\"name\": \"b\", \"age\": 30, \"weight\": 60}", err, sizeof(err)) != 0, "multi: insert b");
    check(db_insert(d, "{\"name\": \"c\", \"age\": 40, \"weight\": 90}", err, sizeof(err)) != 0, "multi: insert c");

    query_result r;
    db_query(d, "age", ">", "25", false, false, &r);
    check(r.matched == 2 && r.used_index, "multi: age uses its index");
    db_query(d, "weight", ">", "70", false, false, &r);
    check(r.matched == 2 && r.used_index, "multi: weight uses its index");
    db_query(d, "weight", "=", "60", false, false, &r);
    check(r.matched == 1 && r.used_index, "multi: weight equality");
    db_query(d, "name", "=", "b", false, false, &r);
    check(r.matched == 1 && !r.used_index, "multi: name uses scan");

    db_condition conds[2];
    conds[0].field = "age";
    conds[0].op = ">";
    conds[0].value = "25";
    conds[1].field = "weight";
    conds[1].op = ">";
    conds[1].value = "70";
    db_query_conditions(d, conds, 2, false, false, &r);
    check(r.matched == 1 && r.used_index, "multi: AND uses index");
    db_query_conditions(d, conds, 2, true, false, &r);
    check(r.matched == 1 && !r.used_index, "multi: AND full scan");

    check(db_drop_index(d, "weight") == 0, "multi: drop weight");
    check(db_index_count(d) == 1, "multi: one index left");
    db_query(d, "weight", ">", "70", false, false, &r);
    check(r.matched == 2 && !r.used_index, "multi: dropped index falls back to scan");

    db_close(d);
    d = db_open("test_multi.db", 8);
    check(d != NULL && db_index_count(d) == 1, "multi: index count persists");
    db_query(d, "age", ">", "25", false, false, &r);
    check(r.matched == 2 && r.used_index, "multi: remaining index works after restart");

    db_close(d);
    remove("test_multi.db");
}

static void test_reopen_growth(void) {
    remove("test_grow.db");
    db *d = db_open("test_grow.db", 8);
    check(d != NULL, "grow: opens");
    char err[128];
    char json[128];
    for (int i = 0; i < 300; i++) {
        snprintf(json, sizeof(json), "{\"name\": \"a%d\", \"age\": %d}", i, i % 50);
        db_insert(d, json, err, sizeof(err));
    }
    db_close(d);

    d = db_open("test_grow.db", 8);
    check(d != NULL && storage_doc_count(d->st) == 300, "grow: 300 after reopen");
    for (int i = 0; i < 300; i++) {
        snprintf(json, sizeof(json), "{\"name\": \"b%d\", \"age\": %d}", i, i % 50);
        db_insert(d, json, err, sizeof(err));
    }
    db_close(d);

    d = db_open("test_grow.db", 8);
    check(d != NULL && storage_doc_count(d->st) == 600, "grow: 600 after second reopen");
    check(db_live_count(d) == 600, "grow: all live");
    query_result r;
    db_query(d, "age", "=", "7", false, false, &r);
    check(r.matched == 12 && r.used_index, "grow: index intact");
    db_close(d);
    remove("test_grow.db");
}

static void test_wal_recovery(void) {
    remove("test_wal.db");
    remove("test_wal.db.wal");

    pager *p = pager_open("test_wal.db");
    check(p != NULL, "wal: pager opens");
    wal *w = wal_open("test_wal.db");
    check(w != NULL, "wal: file opens");
    check(!wal_has_records(w), "wal: starts empty");

    uint8_t image[PAGE_SIZE];
    memset(image, 0, sizeof(image));
    memset(image, 0xAB, 64);
    page_id pid = 4;
    uint8_t *img = image;
    check(wal_log(w, &pid, &img, 1) == 0, "wal: writes record");
    check(wal_has_records(w), "wal: has records");

    wal_close(w);
    pager_close(p);

    p = pager_open("test_wal.db");
    w = wal_open("test_wal.db");
    int applied = wal_recover(w, p);
    check(applied == 1, "wal: recovery applies record");
    check(!wal_has_records(w), "wal: cleared after recovery");
    uint8_t *page = pager_get_page(p, 4);
    check(page != NULL && page[0] == 0xAB && page[63] == 0xAB, "wal: page image restored");

    wal_close(w);
    pager_close(p);
    remove("test_wal.db");
    remove("test_wal.db.wal");
}

static void test_transactions(void) {
    remove("test_txn.db");
    remove("test_txn.db.wal");
    db *d = db_open("test_txn.db", 8);
    check(d != NULL, "txn: opens");
    char err[128];
    check(db_insert(d, "{\"name\": \"a\", \"age\": 10}", err, sizeof(err)) != 0, "txn: base insert");

    check(db_begin(d) == 0, "txn: begin");
    check(db_begin(d) == -1, "txn: nested begin fails");
    doc_id b = db_insert(d, "{\"name\": \"b\", \"age\": 20}", err, sizeof(err));
    check(b != 0, "txn: insert in txn");
    query_result r;
    db_query_all(d, false, &r);
    check(r.matched == 2, "txn: sees uncommitted rows");
    check(db_rollback(d) == 0, "txn: rollback");
    check(db_rollback(d) == -1, "txn: rollback without txn fails");
    db_query_all(d, false, &r);
    check(r.matched == 1, "txn: rollback removes insert");
    db_query(d, "age", ">=", "0", false, false, &r);
    check(r.matched == 1, "txn: index rolled back");

    check(db_begin(d) == 0, "txn: begin again");
    doc_id c = db_insert(d, "{\"name\": \"c\", \"age\": 30}", err, sizeof(err));
    check(c != 0, "txn: insert committed");
    check(db_commit(d) == 0, "txn: commit");
    check(db_commit(d) == -1, "txn: commit without txn fails");
    db_query_all(d, false, &r);
    check(r.matched == 2, "txn: commit keeps insert");
    db_close(d);

    d = db_open("test_txn.db", 8);
    check(d != NULL, "txn: reopen");
    db_query_all(d, false, &r);
    check(r.matched == 2, "txn: committed insert persists");
    db_close(d);
    remove("test_txn.db");
    remove("test_txn.db.wal");
}

static void test_crash_recovery(void) {
    remove("test_crash.db");
    remove("test_crash.db.wal");
    db *d = db_open("test_crash.db", 8);
    check(d != NULL, "crash: opens");
    char err[128];
    check(db_insert(d, "{\"name\": \"base\", \"age\": 1}", err, sizeof(err)) != 0, "crash: base insert");
    check(db_begin(d) == 0, "crash: begin");
    check(db_insert(d, "{\"name\": \"kept\", \"age\": 2}", err, sizeof(err)) != 0, "crash: txn insert");
    check(db_commit(d) == 0, "crash: commit");
    check(wal_has_records(d->log), "crash: wal holds committed pages");

    bp_abandon(d->bp);
    storage_close(d->st);
    ft_destroy(d->ft);
    pager_close(d->pg);
    wal_close(d->log);
    free(d);

    d = db_open("test_crash.db", 8);
    check(d != NULL, "crash: reopen after simulated crash");
    query_result r;
    db_query_all(d, false, &r);
    check(r.matched == 2, "crash: committed rows recovered");
    check(!wal_has_records(d->log), "crash: wal cleared");
    db_query(d, "age", ">=", "1", false, false, &r);
    check(r.matched == 2 && r.used_index, "crash: index recovered");
    db_close(d);
    remove("test_crash.db");
    remove("test_crash.db.wal");
}

static void test_level1(void) {
    remove("test_l1.db");
    remove("test_l1.db.wal");
    remove("test_l1.bak");
    db *d = db_open("test_l1.db", 8);
    check(d != NULL, "l1: opens");
    check(db_create_index(d, "age") == 0, "l1: index age");

    char err[128];
    doc_id ivan = db_insert(d, "{\"name\": \"Ivan\", \"age\": 20}", err, sizeof(err));
    check(ivan != 0, "l1: insert ivan");
    check(db_insert(d, "{\"name\": \"Anna\", \"age\": 25}", err, sizeof(err)) != 0, "l1: insert anna");
    check(db_insert(d, "{\"name\": \"Oleg\", \"age\": \"twenty\"}", err, sizeof(err)) == 0,
          "l1: string in indexed field rejected");
    check(strstr(err, "Invalid type") != NULL, "l1: type error message");

    check(db_update(d, ivan, "{\"name\": \"Ivan\", \"age\": \"x\"}", err, sizeof(err)) == 0,
          "l1: update with bad type rejected");
    check(db_live_count(d) == 2, "l1: failed update keeps doc");

    db_condition conds[2];
    conds[0].field = "age";
    conds[0].op = ">";
    conds[0].value = "18";
    db_plan plan;
    check(db_plan_query(d, conds, 1, false, &plan), "l1: plan uses index");
    check(plan.index_slot == 0 && plan.lo == 19 && plan.hi == INT64_MAX,
          "l1: plan range 19..+INF");

    FILE *tmp = tmpfile();
    check(tmp != NULL, "l1: explain buffer");
    if (tmp) {
        db_explain(d, conds, 1, tmp);
        fflush(tmp);
        rewind(tmp);
        char text[512];
        size_t n = fread(text, 1, sizeof(text) - 1, tmp);
        text[n] = '\0';
        check(strstr(text, "Index Scan on 'age'") != NULL, "l1: explain index scan");
        check(strstr(text, "19..+INF") != NULL, "l1: explain range text");
        fclose(tmp);
    }

    db_condition filter;
    filter.field = "name";
    filter.op = "LIKE";
    filter.value = "Ann";
    tmp = tmpfile();
    if (tmp) {
        db_explain(d, &filter, 1, tmp);
        fflush(tmp);
        rewind(tmp);
        char text[512];
        size_t n = fread(text, 1, sizeof(text) - 1, tmp);
        text[n] = '\0';
        check(strstr(text, "Full Scan") != NULL, "l1: explain full scan");
        check(strstr(text, "Filter: name LIKE Ann") != NULL, "l1: explain filter");
        fclose(tmp);
    }

    check(db_backup(d, "test_l1.bak", err, sizeof(err)) == 0, "l1: backup");
    check(db_insert(d, "{\"name\": \"Zoe\", \"age\": 30}", err, sizeof(err)) != 0, "l1: insert after backup");
    check(db_live_count(d) == 3, "l1: three docs before restore");
    check(db_restore(&d, "test_l1.bak", 8, err, sizeof(err)) == 0, "l1: restore");
    check(d != NULL && db_live_count(d) == 2, "l1: restore removes later doc");

    query_result r;
    db_query(d, "age", ">", "10", false, false, &r);
    check(r.matched == 2 && r.used_index, "l1: index works after restore");

    db_close(d);
    d = db_open("test_l1.db", 8);
    check(d != NULL && db_live_count(d) == 2, "l1: restored db persists");
    db_close(d);

    remove("test_l1.db");
    remove("test_l1.db.wal");
    remove("test_l1.bak");
}

static void test_compression(void) {
    uint8_t src[PAGE_SIZE];
    uint8_t back[PAGE_SIZE];
    size_t cap = rle_bound(PAGE_SIZE);
    uint8_t *packed = malloc(cap);
    check(packed != NULL, "cmp: buffer allocated");
    if (!packed) return;

    memset(src, 0x5A, sizeof(src));
    size_t n = rle_compress(src, sizeof(src), packed, cap);
    check(n > 0 && n < 64, "cmp: constant page compresses");
    check(rle_decompress(packed, n, back, sizeof(back)) == PAGE_SIZE, "cmp: decompress length");
    check(memcmp(src, back, sizeof(src)) == 0, "cmp: constant roundtrip");

    for (size_t i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(i * 37 + i / 11);
    n = rle_compress(src, sizeof(src), packed, cap);
    check(n > 0 && n <= cap, "cmp: mixed page compresses");
    check(rle_decompress(packed, n, back, sizeof(back)) == PAGE_SIZE, "cmp: mixed length");
    check(memcmp(src, back, sizeof(src)) == 0, "cmp: mixed roundtrip");

    check(rle_decompress(packed, n, back, 16) == 0, "cmp: small output rejected");
    check(rle_compress(src, sizeof(src), packed, 8) == 0, "cmp: small output buffer rejected");
    free(packed);
}

static void test_vacuum_daemon(void) {
    remove("test_vd.db");
    remove("test_vd.db.wal");
    db *d = db_open("test_vd.db", 8);
    check(d != NULL, "vdaemon: opens");
    db_create_index(d, "age");

    char err[128];
    doc_id ids[20];
    for (int i = 0; i < 20; i++) {
        char json[96];
        snprintf(json, sizeof(json), "{\"name\": \"u%d\", \"age\": %d}", i, i);
        ids[i] = db_insert(d, json, err, sizeof(err));
    }
    for (int i = 0; i < 10; i++) {
        db_delete(d, ids[i]);
    }
    uint32_t total_before = storage_doc_count(d->st);
    uint32_t live_before = db_live_count(d);
    check(total_before == 20 && live_before == 10, "vdaemon: half deleted");

    FILE *log = tmpfile();
    vacuum_daemon *vd = vacuum_start(&d, "test_vd.lock", log, 100, 20, 8,
                                     NULL, NULL, NULL);
    check(vd != NULL, "vdaemon: starts");
    if (vd) {
        vacuum_trigger(vd);
#ifdef _WIN32
        for (int i = 0; i < 100 && vacuum_runs(vd) == 0; i++) Sleep(50);
#else
        for (int i = 0; i < 100 && vacuum_runs(vd) == 0; i++) usleep(50 * 1000);
#endif
        check(vacuum_runs(vd) == 1, "vdaemon: ran once");
        check(db_live_count(d) == 10, "vdaemon: live docs preserved");
        check(storage_doc_count(d->st) == 10, "vdaemon: tombstones gone");

        query_result r;
        db_query(d, "age", ">=", "10", false, false, &r);
        check(r.matched == 10 && r.used_index, "vdaemon: index rebuilt");

        vacuum_stop(vd);
    }
    if (log) fclose(log);
    db_close(d);
    remove("test_vd.db");
    remove("test_vd.db.wal");
    remove("test_vd.lock");
}

static void test_limits(void) {
    remove("test_lim.db");
    remove("test_lim.db.wal");
    db *d = db_open_limited("test_lim.db", 64, 4, 5);
    check(d != NULL, "lim: opens");
    check(d->bp->capacity <= 4, "lim: cache clamped");

    char err[128];
    int accepted = 0;
    for (int i = 0; i < 200; i++) {
        char json[96];
        snprintf(json, sizeof(json), "{\"name\": \"doc_%d\", \"age\": %d}", i, i);
        if (db_insert(d, json, err, sizeof(err)) != 0) accepted++;
        else if (strstr(err, "size limit") == NULL) break;
    }
    check(accepted > 0, "lim: some inserts accepted");
    check(pager_used_pages(d->pg) <= 5, "lim: page count capped");
    snprintf(err, sizeof(err), "%s", "");
    check(db_insert(d, "{\"name\": \"overflow\", \"age\": 1}", err, sizeof(err)) == 0,
          "lim: insert rejected at limit");
    check(strstr(err, "size limit") != NULL, "lim: limit error message");

    db_set_max_db_pages(d, 0);
    check(db_insert(d, "{\"name\": \"after\", \"age\": 2}", err, sizeof(err)) != 0,
          "lim: insert allowed after limit removed");

    db_set_read_only(d, true);
    check(db_is_read_only(d), "lim: read-only flag set");
    check(db_insert(d, "{\"name\": \"ro\", \"age\": 3}", err, sizeof(err)) == 0,
          "lim: read-only rejects insert");
    check(strstr(err, "read-only") != NULL, "lim: read-only error message");
    check(db_delete(d, 1) != 0, "lim: read-only rejects delete");

    query_result r;
    db_query_all(d, false, &r);
    check(r.matched > 0, "lim: read-only still serves selects");

    db_close(d);
    remove("test_lim.db");
    remove("test_lim.db.wal");
}

static void test_limits_restore(void) {
    remove("test_lr.db");
    remove("test_lr.db.wal");
    remove("test_lr.bak");
    db *d = db_open_limited("test_lr.db", 8, 8, 0);
    check(d != NULL, "limr: opens");
    char err[128];
    check(db_insert(d, "{\"name\": \"a\", \"age\": 1}", err, sizeof(err)) != 0, "limr: insert");
    db_set_max_db_pages(d, 7);
    check(db_backup(d, "test_lr.bak", err, sizeof(err)) == 0, "limr: backup");
    db_set_read_only(d, true);
    check(db_restore(&d, "test_lr.bak", 8, err, sizeof(err)) == 0, "limr: restore");
    check(d != NULL && db_is_read_only(d), "limr: read-only survives restore");
    check(db_max_db_pages(d) == 7, "limr: size limit survives restore");
    check(db_insert(d, "{\"name\": \"b\", \"age\": 2}", err, sizeof(err)) == 0,
          "limr: still read-only after restore");
    db_close(d);
    remove("test_lr.db");
    remove("test_lr.db.wal");
    remove("test_lr.bak");
}

static void test_vacuum_lock(void) {
    remove("test_vl.db");
    remove("test_vl.db.wal");
    remove("test_vl.lock");
    db *d = db_open("test_vl.db", 8);
    check(d != NULL, "vlock: opens");
    FILE *log = tmpfile();
    vacuum_daemon *first = vacuum_start(&d, "test_vl.lock", log, 100000, 20, 8,
                                        NULL, NULL, NULL);
    check(first != NULL, "vlock: first daemon starts");
    vacuum_daemon *second = vacuum_start(&d, "test_vl.lock", log, 100000, 20, 8,
                                         NULL, NULL, NULL);
    check(second == NULL, "vlock: second daemon refused");
    if (first) vacuum_stop(first);
#ifdef _WIN32
    check(GetFileAttributesA("test_vl.lock") == INVALID_FILE_ATTRIBUTES,
          "vlock: lock file removed on stop");
#else
    check(access("test_vl.lock", F_OK) != 0, "vlock: lock file removed on stop");
#endif
    vacuum_daemon *third = vacuum_start(&d, "test_vl.lock", log, 100000, 20, 8,
                                        NULL, NULL, NULL);
    check(third != NULL, "vlock: restart after stop works");
    if (third) vacuum_stop(third);
    if (log) fclose(log);
    db_close(d);
    remove("test_vl.db");
    remove("test_vl.db.wal");
    remove("test_vl.lock");
}

static void test_fulltext(void) {
    remove("test_ft.db");
    remove("test_ft.db.wal");
    db *d = db_open("test_ft.db", 8);
    check(d != NULL, "fts: opens");

    char err[128];
    check(db_insert(d, "{\"title\": \"Quick brown fox\", \"body\": \"the fox jumps\"}", err, sizeof(err)) != 0,
          "fts: insert fox doc");
    check(db_insert(d, "{\"title\": \"Lazy dog\", \"body\": \"the dog sleeps in the sun\"}", err, sizeof(err)) != 0,
          "fts: insert dog doc");
    check(db_insert(d, "{\"title\": \"fox and hound\", \"body\": \"a classic novel\"}", err, sizeof(err)) != 0,
          "fts: insert second fox doc");

    query_result r;
    check(db_search_text(d, "fox", false, &r) == 0, "fts: search fox");
    check(r.matched == 2, "fts: fox in two docs");
    check(r.used_fts, "fts: marks full-text usage");

    check(db_search_text(d, "dog", false, &r) == 0, "fts: search dog");
    check(r.matched == 1, "fts: dog in one doc");

    check(db_search_text(d, "missingword", false, &r) == 0, "fts: search missing");
    check(r.matched == 0, "fts: missing word matches nothing");

    check(db_fts_terms(d) > 0, "fts: vocabulary populated");

    doc_id first = 1;
    check(db_delete(d, first) == 0, "fts: delete fox doc");
    check(db_search_text(d, "jumps", false, &r) == 0, "fts: search deleted word");
    check(r.matched == 0, "fts: deleted doc leaves index");

    check(db_search_text(d, "fox", false, &r) == 0, "fts: search fox after delete");
    check(r.matched == 1, "fts: remaining fox doc found");

    db_close(d);

    d = db_open("test_ft.db", 8);
    check(d != NULL, "fts: reopen");
    check(db_search_text(d, "hound", false, &r) == 0, "fts: search after reopen");
    check(r.matched == 1, "fts: rebuilt index on open");
    db_close(d);

    remove("test_ft.db");
    remove("test_ft.db.wal");
}

static void test_fulltext_contains(void) {
    remove("test_ftc.db");
    remove("test_ftc.db.wal");
    db *d = db_open("test_ftc.db", 8);
    check(d != NULL, "ftc: opens");
    char err[128];
    db_insert(d, "{\"body\": \"the quick brown fox jumps over the lazy dog\"}", err, sizeof(err));
    db_insert(d, "{\"body\": \"a fox in the woods\"}", err, sizeof(err));
    db_insert(d, "{\"body\": \"nothing relevant here\"}", err, sizeof(err));

    db_condition c;
    c.field = "body";
    c.op = "CONTAINS";
    c.value = "fox";
    db_plan plan;
    db_plan_query(d, &c, 1, false, &plan);
    check(plan.used_fts, "ftc: plan marks full-text");

    query_result r;
    db_query_conditions(d, &c, 1, false, false, &r);
    check(r.matched == 2, "ftc: contains finds both fox docs");
    check(r.used_fts, "ftc: used inverted index");
    check(r.scanned == 2, "ftc: only candidates examined");

    c.value = "lazy";
    db_query_conditions(d, &c, 1, false, false, &r);
    check(r.matched == 1, "ftc: lazy matches one");

    c.value = "FOX";
    db_query_conditions(d, &c, 1, false, false, &r);
    check(r.matched == 2, "ftc: case insensitive");

    FILE *tmp = tmpfile();
    c.value = "fox";
    db_explain(d, &c, 1, tmp);
    fflush(tmp);
    rewind(tmp);
    char text[512];
    size_t n = fread(text, 1, sizeof(text) - 1, tmp);
    text[n] = '\0';
    check(strstr(text, "Full-Text Index Scan") != NULL, "ftc: explain shows full-text");
    fclose(tmp);

    db_close(d);
    remove("test_ftc.db");
    remove("test_ftc.db.wal");
}

static void test_async_wal(void) {
    remove("test_awal.db");
    remove("test_awal.db.wal");
    db *d = db_open("test_awal.db", 16);
    check(d != NULL, "awal: opens");
    wal_set_mode(d->log, WAL_MODE_ASYNC);
    check(wal_get_mode(d->log) == WAL_MODE_ASYNC, "awal: async mode set");

    char err[128];
    for (int i = 0; i < 40; i++) {
        char json[96];
        snprintf(json, sizeof(json), "{\"name\": \"a%d\", \"age\": %d}", i, i);
        check(db_insert(d, json, err, sizeof(err)) != 0, "awal: async insert");
        bp_flush(d->bp);
    }
    check(wal_pending_writes(d->log) == 0, "awal: queue drained");
    check(wal_group_commits(d->log) > 0, "awal: group commits recorded");

    check(wal_sync(d->log) >= 0, "awal: explicit sync");
    db_close(d);

    d = db_open("test_awal.db", 16);
    check(d != NULL, "awal: reopen after async writes");
    query_result r;
    db_query_all(d, false, &r);
    check(r.matched == 40, "awal: no writes lost");
    db_close(d);

    remove("test_awal.db");
    remove("test_awal.db.wal");
}

static void test_group_commit(void) {
    remove("test_gc.db");
    remove("test_gc.db.wal");
    db *d = db_open("test_gc.db", 16);
    check(d != NULL, "gc: opens");
    wal_set_mode(d->log, WAL_MODE_GROUP);
    char err[128];
    for (int i = 0; i < 20; i++) {
        char json[96];
        snprintf(json, sizeof(json), "{\"name\": \"g%d\", \"age\": %d}", i, i);
        db_insert(d, json, err, sizeof(err));
        bp_flush(d->bp);
    }
    check(wal_group_commits(d->log) > 0, "gc: group commits counted");
    check(wal_pending_writes(d->log) == 0, "gc: group commits are durable on return");

    db_close(d);
    d = db_open("test_gc.db", 16);
    check(d != NULL, "gc: reopen");
    query_result r;
    db_query_all(d, false, &r);
    check(r.matched == 20, "gc: all docs survived");
    db_close(d);
    remove("test_gc.db");
    remove("test_gc.db.wal");
}

static void test_replication(void) {
    remove("test_rep_m.db");
    remove("test_rep_m.db.wal");
    remove("test_rep_s.db");
    remove("test_rep_s.db.wal");

    db *master = db_open("test_rep_m.db", 16);
    check(master != NULL, "rep: master opens");
    char err[160];
    repl *rep = repl_master_start(master, 5902, err, sizeof(err));
    check(rep != NULL, "rep: master starts replication");

    db *slave = db_open("test_rep_s.db", 16);
    check(slave != NULL, "rep: slave opens");
    db_set_read_only(slave, true);
    repl_slave *rs = repl_slave_start(slave, "127.0.0.1", 5902,
                                      NULL, NULL, NULL, err, sizeof(err));
    check(rs != NULL, "rep: slave connects");

    char ins_err[128];
    for (int i = 0; i < 5; i++) {
        char json[96];
        snprintf(json, sizeof(json), "{\"name\": \"r%d\", \"age\": %d}", i, i);
        db_insert(master, json, ins_err, sizeof(ins_err));
        bp_flush(master->bp);
    }

    int tries = 0;
    query_result r;
    while (tries++ < 100) {
        db_query_all(slave, false, &r);
        if (r.matched == 5) break;
#ifdef _WIN32
        Sleep(50);
#else
        usleep(50000);
#endif
    }
    check(r.matched == 5, "rep: slave received all pages");
    check(repl_master_clients(rep) == 1, "rep: master reports one slave");

    check(db_insert(slave, "{\"name\": \"nope\", \"age\": 9}", ins_err,
                    sizeof(ins_err)) == 0,
          "rep: slave rejects writes");

    repl_slave_stop(rs);
    repl_master_stop(rep);
    db_close(slave);
    db_close(master);

    remove("test_rep_m.db");
    remove("test_rep_m.db.wal");
    remove("test_rep_s.db");
    remove("test_rep_s.db.wal");
}

static void test_shard_ids(void) {
    check(shard_global_id(0, 0, 2) == 0, "shard: zero stays zero");
    check(shard_global_id(1, 0, 2) == 1, "shard: local 1 on 0");
    check(shard_global_id(1, 1, 2) == 2, "shard: local 1 on 1");
    check(shard_global_id(2, 0, 2) == 3, "shard: local 2 on 0");
    check(shard_global_id(2, 1, 2) == 4, "shard: local 2 on 1");
    for (uint32_t i = 1; i <= 10; i++) {
        for (uint32_t s = 0; s < 2; s++) {
            uint32_t g = shard_global_id(i, (int)s, 2);
            check(shard_index_for_id(g, 2) == s, "shard: global id maps back");
            check(shard_local_id(g, 2) == i, "shard: global id local part");
        }
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("cdb tests\n");
    test_pager();
    test_buffer_pool();
    test_lru2();
    test_storage();
    test_btree();
    test_db();
    test_dynamic_index();
    test_delete_update();
    test_vacuum();
    test_multi_index();
    test_reopen_growth();
    test_wal_recovery();
    test_transactions();
    test_crash_recovery();
    test_level1();
    test_compression();
    test_vacuum_daemon();
    test_limits();
    test_limits_restore();
    test_vacuum_lock();
    test_fulltext();
    test_fulltext_contains();
    test_async_wal();
    test_group_commit();
    test_shard_ids();
    test_replication();
    if (failures == 0) {
        printf("all tests passed\n");
        return 0;
    }
    printf("%d tests failed\n", failures);
    return 1;
}
