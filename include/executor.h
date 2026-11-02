#ifndef CDB_EXECUTOR_H
#define CDB_EXECUTOR_H

#include "defs.h"
#include "storage.h"
#include "btree.h"

typedef struct {
    pager *pg;
    buffer_pool *bp;
    storage *st;
    btree idx;
    bool has_index;
} db;

typedef struct {
    uint32_t scanned;
    uint32_t matched;
    bool used_index;
} query_result;

db *db_open(const char *path, uint32_t cache_pages);
void db_close(db *d);
doc_id db_insert(db *d, const char *json, char *err, size_t err_len);
int db_query(db *d, const char *field, const char *op, const char *value,
             bool force_scan, bool print, query_result *res);
int db_query_all(db *d, bool print, query_result *res);
double db_now_ms(void);

#endif
