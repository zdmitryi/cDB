#ifndef CDB_EXECUTOR_H
#define CDB_EXECUTOR_H

#include "defs.h"
#include "storage.h"
#include "btree.h"
#include "fulltext.h"

#include <stdio.h>

typedef struct {
    pager *pg;
    buffer_pool *bp;
    storage *st;
    wal *log;
    btree indexes[CDB_MAX_INDEXES];
    ft_index *ft;
    bool read_only;
    uint32_t max_db_pages;
} db;

typedef struct {
    uint32_t scanned;
    uint32_t matched;
    bool used_index;
    bool used_fts;
} query_result;

typedef struct {
    const char *field;
    const char *op;
    const char *value;
} db_condition;

typedef struct {
    bool used_index;
    bool used_fts;
    int index_slot;
    int index_condition;
    char index_field[CDB_FIELD_LEN];
    char fts_word[64];
    int64_t lo;
    int64_t hi;
} db_plan;

db *db_open(const char *path, uint32_t cache_pages);
db *db_open_limited(const char *path, uint32_t cache_pages,
                     uint32_t max_cache_pages, uint32_t max_db_pages);
void db_set_read_only(db *d, bool read_only);
bool db_is_read_only(db *d);
void db_set_max_db_pages(db *d, uint32_t max_pages);
uint32_t db_max_db_pages(db *d);
void db_close(db *d);
void db_set_output(FILE *out);
doc_id db_insert(db *d, const char *json, char *err, size_t err_len);
int db_query(db *d, const char *field, const char *op, const char *value,
             bool force_scan, bool print, query_result *res);
int db_query_conditions(db *d, const db_condition *conds, int nconds,
                        bool force_scan, bool print, query_result *res);
int db_query_all(db *d, bool print, query_result *res);
void db_fts_rebuild(db *d);
int db_search_text(db *d, const char *word, bool print, query_result *res);
uint32_t db_fts_terms(db *d);
uint32_t db_fts_docs(db *d);
bool db_plan_query(db *d, const db_condition *conds, int nconds,
                   bool force_scan, db_plan *plan);
int db_explain(db *d, const db_condition *conds, int nconds, FILE *out);
int db_create_index(db *d, const char *field);
int db_drop_index(db *d, const char *field);
int db_index_count(db *d);
int db_index_field(db *d, int slot, char *out, size_t out_size);
int db_delete(db *d, doc_id id);
doc_id db_update(db *d, doc_id id, const char *json, char *err, size_t err_len);
db *db_vacuum(db *d, uint32_t cache_pages);
uint32_t db_live_count(db *d);
int db_backup(db *d, const char *path, char *err, size_t err_len);
int db_restore(db **dp, const char *path, uint32_t cache_pages,
               char *err, size_t err_len);
int db_begin(db *d);
int db_commit(db *d);
int db_rollback(db *d);
double db_now_ms(void);

#endif
