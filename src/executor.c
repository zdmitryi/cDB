#include "executor.h"
#include "cJSON.h"
#include "compress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

static cJSON *resolve_path(cJSON *root, const char *path);
static void fts_rebuild_cb(doc_id id, const char *json, void *ctx);

static FILE *g_db_out = NULL;

void db_set_output(FILE *out) {
    g_db_out = out;
}

static FILE *db_out(void) {
    return g_db_out ? g_db_out : stdout;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

double db_now_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static int ready = 0;
    if (!ready) {
        QueryPerformanceFrequency(&freq);
        ready = 1;
    }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#endif
}

db *db_open(const char *path, uint32_t cache_pages) {
    return db_open_limited(path, cache_pages, 0, 0);
}

db *db_open_limited(const char *path, uint32_t cache_pages,
                    uint32_t max_cache_pages, uint32_t max_db_pages) {
    if (!path) return NULL;
    if (max_cache_pages > 0 && cache_pages > max_cache_pages) {
        cache_pages = max_cache_pages;
    }
    if (cache_pages == 0) cache_pages = 1;
    db *d = calloc(1, sizeof(db));
    if (!d) return NULL;
    d->max_db_pages = max_db_pages;
    d->pg = pager_open(path);
    if (!d->pg) {
        free(d);
        return NULL;
    }
    d->log = wal_open(path);
    if (!d->log) {
        pager_close(d->pg);
        free(d);
        return NULL;
    }
    wal_recover(d->log, d->pg);
    d->bp = bp_create(d->pg, cache_pages);
    if (!d->bp) {
        wal_close(d->log);
        pager_close(d->pg);
        free(d);
        return NULL;
    }
    bp_attach_wal(d->bp, d->log);
    d->st = storage_open(d->pg, d->bp);
    if (!d->st) {
        bp_destroy(d->bp);
        wal_close(d->log);
        pager_close(d->pg);
        free(d);
        return NULL;
    }
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        btree_init(&d->indexes[i], d->pg, d->bp);
        if (storage_index_enabled(d->st, i)) {
            d->indexes[i].root = storage_index_root(d->st, i);
        }
    }
    d->ft = ft_create();
    if (d->ft) db_fts_rebuild(d);
    return d;
}

void db_close(db *d) {
    if (!d) return;
    bp_flush(d->bp);
    storage_close(d->st);
    ft_destroy(d->ft);
    bp_destroy(d->bp);
    pager_close(d->pg);
    wal_close(d->log);
    free(d);
}

static bool validate_indexed_types(db *d, cJSON *root, char *err, size_t err_len) {    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (!storage_index_enabled(d->st, i)) continue;
        char field[CDB_FIELD_LEN];
        storage_index_field(d->st, i, field, sizeof(field));
        cJSON *item = resolve_path(root, field);
        if (!item) continue;
        if (!cJSON_IsNumber(item)) {
            if (err && err_len) {
                snprintf(err, err_len, "Invalid type for indexed field '%s'", field);
            }
            return false;
        }
    }
    return true;
}

static doc_id db_insert_internal(db *d, const char *json, doc_id forced,
                                 char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    if (!d || !json) {
        if (err && err_len) snprintf(err, err_len, "no database");
        return 0;
    }
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        if (err && err_len) snprintf(err, err_len, "invalid json");
        return 0;
    }
    if (!validate_indexed_types(d, root, err, err_len)) {
        cJSON_Delete(root);
        return 0;
    }
    if (d->read_only) {
        cJSON_Delete(root);
        if (err && err_len) snprintf(err, err_len, "database is read-only");
        return 0;
    }
    if (d->max_db_pages > 0 && pager_used_pages(d->pg) >= d->max_db_pages) {
        cJSON_Delete(root);
        if (err && err_len) snprintf(err, err_len, "database size limit reached");
        return 0;
    }

    doc_ptr dp = forced ? storage_insert_with_id(d->st, json, forced)
                        : storage_insert(d->st, json);
    if (dp.page == INVALID_PAGE) {
        cJSON_Delete(root);
        if (err && err_len) snprintf(err, err_len, "document does not fit or write failed");
        return 0;
    }
    doc_id id = storage_id_from_ptr(dp);

    if (d->ft) ft_index_add(d->ft, id, json);

    if (storage_index_count(d->st) == 0) {
        cJSON *child = root->child;
        while (child) {
            if (cJSON_IsNumber(child) && child->string && child->string[0]) {
                db_create_index(d, child->string);
                cJSON_Delete(root);
                return id;
            }
            child = child->next;
        }
    }

    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (!storage_index_enabled(d->st, i)) continue;
        char field[CDB_FIELD_LEN];
        storage_index_field(d->st, i, field, sizeof(field));
        cJSON *value = resolve_path(root, field);
        if (cJSON_IsNumber(value)) {
            int64_t key = (int64_t)value->valuedouble;
            if (btree_insert(&d->indexes[i], key, id) == 0) {
                storage_set_index_root(d->st, i, d->indexes[i].root);
            }
        }
    }

    cJSON_Delete(root);
    return id;
}

doc_id db_insert(db *d, const char *json, char *err, size_t err_len) {
    return db_insert_internal(d, json, 0, err, err_len);
}

typedef struct {
    db *d;
    const db_condition *conds;
    int nconds;
    bool print;
    query_result *res;
} scan_ctx;

static cJSON *resolve_path(cJSON *root, const char *path) {
    if (!root || !path || !*path) return NULL;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", path);
    cJSON *cur = root;
    char *part = strtok(buf, ".");
    while (part && cur) {
        cur = cJSON_GetObjectItemCaseSensitive(cur, part);
        if (!cur) return NULL;
        part = strtok(NULL, ".");
    }
    return cur;
}

static bool contains_word(const char *haystack, const char *word) {
    if (!haystack || !word || !*word) return false;
    size_t wl = strlen(word);
    const char *p = haystack;
    while (*p) {
        while (*p && !isalnum((unsigned char)*p) && *p != '_') p++;
        const char *start = p;
        while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
        size_t len = (size_t)(p - start);
        if (len == wl) {
            size_t i = 0;
            while (i < wl &&
                   tolower((unsigned char)start[i]) == tolower((unsigned char)word[i])) {
                i++;
            }
            if (i == wl) return true;
        }
    }
    return false;
}

static bool eval_item(cJSON *item, const char *op, const char *value) {
    if (!item) return false;
    if (!strcmp(op, "CONTAINS")) {
        if (cJSON_IsString(item)) return contains_word(item->valuestring, value);
        if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
            for (cJSON *child = item->child; child; child = child->next) {
                if (cJSON_IsString(child) && contains_word(child->valuestring, value)) {
                    return true;
                }
            }
        }
        return false;
    }
    if (cJSON_IsBool(item)) {        bool v = cJSON_IsTrue(item);
        if (!strcmp(op, "=") || !strcmp(op, "==")) {
            if (!strcmp(value, "true")) return v;
            if (!strcmp(value, "false")) return !v;
            return false;
        }
        if (!strcmp(op, "!=") || !strcmp(op, "<>")) {
            if (!strcmp(value, "true")) return !v;
            if (!strcmp(value, "false")) return v;
            return false;
        }
        return false;
    }
    if (cJSON_IsNumber(item)) {
        char *end = NULL;
        double q = strtod(value, &end);
        if (!end || *end != '\0') return false;
        double v = item->valuedouble;
        if (!strcmp(op, "=") || !strcmp(op, "==")) return v == q;
        if (!strcmp(op, "!=")) return v != q;
        if (!strcmp(op, ">")) return v > q;
        if (!strcmp(op, ">=")) return v >= q;
        if (!strcmp(op, "<")) return v < q;
        if (!strcmp(op, "<=")) return v <= q;
        return false;
    }
    if (cJSON_IsString(item)) {
        const char *s = item->valuestring;
        if (!strcmp(op, "LIKE")) return strstr(s, value) != NULL;
        if (!strcmp(op, "=") || !strcmp(op, "==")) return strcmp(s, value) == 0;
        if (!strcmp(op, "!=")) return strcmp(s, value) != 0;
        if (!strcmp(op, ">")) return strcmp(s, value) > 0;
        if (!strcmp(op, ">=")) return strcmp(s, value) >= 0;
        if (!strcmp(op, "<")) return strcmp(s, value) < 0;
        if (!strcmp(op, "<=")) return strcmp(s, value) <= 0;
    }
    return false;
}

static bool doc_matches(cJSON *doc, const db_condition *conds, int nconds) {
    for (int i = 0; i < nconds; i++) {
        cJSON *item = resolve_path(doc, conds[i].field);
        if (!eval_item(item, conds[i].op, conds[i].value)) return false;
    }
    return true;
}

static void scan_cb(doc_id id, const char *json, void *ctx) {
    scan_ctx *c = (scan_ctx *)ctx;
    c->res->scanned++;
    cJSON *doc = cJSON_Parse(json);
    if (!doc) return;
    if (doc_matches(doc, c->conds, c->nconds)) {
        c->res->matched++;
        if (c->print) fprintf(db_out(), "[%u] %s\n", id, json);
    }
    cJSON_Delete(doc);
}

static void index_cb(doc_id id, void *ctx) {
    scan_ctx *c = (scan_ctx *)ctx;
    c->res->scanned++;
    char buf[PAGE_SIZE];
    if (storage_get(c->d->st, id, buf, sizeof(buf)) != 0) return;
    cJSON *doc = cJSON_Parse(buf);
    if (!doc) return;
    if (doc_matches(doc, c->conds, c->nconds)) {
        c->res->matched++;
        if (c->print) fprintf(db_out(), "[%u] %s\n", id, buf);
    }
    cJSON_Delete(doc);
}

static bool parse_int64(const char *s, int64_t *out) {
    if (!s || !*s) return false;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (!end || *end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

bool db_plan_query(db *d, const db_condition *conds, int nconds,
                   bool force_scan, db_plan *plan) {
    if (!plan) return false;
    memset(plan, 0, sizeof(*plan));
    plan->index_slot = -1;
    plan->index_condition = -1;
    if (!d || nconds < 0 || (nconds > 0 && !conds) || force_scan) return false;

    for (int i = 0; i < nconds; i++) {
        int64_t v = 0;
        if (!parse_int64(conds[i].value, &v)) continue;
        int s = storage_index_find(d->st, conds[i].field);
        if (s < 0) continue;
        const char *op = conds[i].op;
        int64_t a = 0;
        int64_t b = 0;
        bool ok = true;
        if (!strcmp(op, "=") || !strcmp(op, "==")) {
            a = v;
            b = v;
        } else if (!strcmp(op, ">")) {
            if (v == INT64_MAX) ok = false;
            else { a = v + 1; b = INT64_MAX; }
        } else if (!strcmp(op, ">=")) {
            a = v;
            b = INT64_MAX;
        } else if (!strcmp(op, "<")) {
            if (v == INT64_MIN) ok = false;
            else { a = INT64_MIN; b = v - 1; }
        } else if (!strcmp(op, "<=")) {
            a = INT64_MIN;
            b = v;
        } else {
            ok = false;
        }
        if (!ok) continue;

        plan->used_index = true;
        plan->index_slot = s;
        plan->index_condition = i;
        plan->lo = a;
        plan->hi = b;
        storage_index_field(d->st, s, plan->index_field, sizeof(plan->index_field));
        return true;
    }

    if (d->ft) {
        for (int i = 0; i < nconds; i++) {
            if (strcmp(conds[i].op, "CONTAINS")) continue;
            const char *value = conds[i].value;
            if (!value || !value[0]) continue;
            bool single_token = true;
            for (const char *p = value; *p; p++) {
                unsigned char c = (unsigned char)*p;
                if (!isalnum(c) && c != '_') {
                    single_token = false;
                    break;
                }
            }
            if (!single_token) continue;
            plan->used_fts = true;
            plan->index_condition = i;
            snprintf(plan->fts_word, sizeof(plan->fts_word), "%s", value);
            return false;
        }
    }

    return false;
}

static void format_bound(int64_t v, char *out, size_t out_size) {
    if (v == INT64_MAX) snprintf(out, out_size, "+INF");
    else if (v == INT64_MIN) snprintf(out, out_size, "-INF");
    else snprintf(out, out_size, "%lld", (long long)v);
}

int db_explain(db *d, const db_condition *conds, int nconds, FILE *out) {
    if (!d || !out || nconds < 0 || (nconds > 0 && !conds)) return -1;
    db_plan plan;
    db_plan_query(d, conds, nconds, false, &plan);

    fprintf(out, "Plan:\n");
    if (plan.used_index) {
        char lo[32];
        char hi[32];
        format_bound(plan.lo, lo, sizeof(lo));
        format_bound(plan.hi, hi, sizeof(hi));
        fprintf(out, " -> Index Scan on '%s' (range: %s..%s)\n",
                plan.index_field, lo, hi);
    } else if (plan.used_fts) {
        fprintf(out, " -> Full-Text Index Scan on '%s'\n", plan.fts_word);
    } else if (nconds == 0) {
        fprintf(out, " -> Full Scan (all documents)\n");
    } else {
        fprintf(out, " -> Full Scan\n");
    }

    for (int i = 0; i < nconds; i++) {
        if (plan.used_index && i == plan.index_condition) continue;
        if (plan.used_fts && i == plan.index_condition) continue;
        fprintf(out, " -> Filter: %s %s %s\n",
                conds[i].field, conds[i].op, conds[i].value);
    }
    return 0;
}

int db_query_conditions(db *d, const db_condition *conds, int nconds,
                        bool force_scan, bool print, query_result *res) {
    if (!d || !res || nconds < 0) return -1;
    if (nconds > 0 && !conds) return -1;
    memset(res, 0, sizeof(*res));

    scan_ctx ctx;
    ctx.d = d;
    ctx.conds = conds;
    ctx.nconds = nconds;
    ctx.print = print;
    ctx.res = res;

    db_plan plan;
    if (db_plan_query(d, conds, nconds, force_scan, &plan)) {
        res->used_index = true;
        return btree_range(&d->indexes[plan.index_slot], plan.lo, plan.hi,
                           index_cb, &ctx);
    }

    if (plan.used_fts && d->ft) {
        doc_id *ids = NULL;
        uint32_t count = 0;
        if (ft_search(d->ft, plan.fts_word, &ids, &count) == 0) {
            res->used_fts = true;
            for (uint32_t i = 0; i < count; i++) index_cb(ids[i], &ctx);
            free(ids);
            return 0;
        }
    }

    return storage_scan(d->st, scan_cb, &ctx);
}

int db_query(db *d, const char *field, const char *op, const char *value,
             bool force_scan, bool print, query_result *res) {
    if (!d || !field || !op || !value || !res) return -1;
    db_condition c;
    c.field = field;
    c.op = op;
    c.value = value;
    return db_query_conditions(d, &c, 1, force_scan, print, res);
}

static void all_cb(doc_id id, const char *json, void *ctx) {
    scan_ctx *c = (scan_ctx *)ctx;
    c->res->scanned++;
    c->res->matched++;
    if (c->print) fprintf(db_out(), "[%u] %s\n", id, json);
}

int db_query_all(db *d, bool print, query_result *res) {
    if (!d || !res) return -1;
    memset(res, 0, sizeof(*res));
    scan_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.d = d;
    ctx.print = print;
    ctx.res = res;
    return storage_scan(d->st, all_cb, &ctx);
}

void db_fts_rebuild(db *d) {
    if (!d || !d->ft) return;
    ft_clear(d->ft);
    storage_scan(d->st, fts_rebuild_cb, d);
}

static void fts_rebuild_cb(doc_id id, const char *json, void *ctx) {
    db *d = (db *)ctx;
    if (d->ft) ft_index_add(d->ft, id, json);
}

int db_search_text(db *d, const char *word, bool print, query_result *res) {
    if (!d || !word || !res) return -1;
    memset(res, 0, sizeof(*res));
    if (!d->ft) return -1;

    doc_id *ids = NULL;
    uint32_t count = 0;
    if (ft_search(d->ft, word, &ids, &count) != 0) return -1;

    for (uint32_t i = 0; i < count; i++) {
        char buf[PAGE_SIZE];
        if (storage_get(d->st, ids[i], buf, sizeof(buf)) != 0) continue;
        res->scanned++;
        res->matched++;
        if (print) fprintf(db_out(), "[%u] %s\n", ids[i], buf);
    }
    free(ids);
    res->used_fts = true;
    return 0;
}

uint32_t db_fts_terms(db *d) {
    return d && d->ft ? ft_term_count(d->ft) : 0;
}

uint32_t db_fts_docs(db *d) {
    return d && d->ft ? ft_doc_count(d->ft) : 0;
}

typedef struct {
    btree *tree;
    const char *field;
    uint32_t indexed;
} index_build_ctx;

static void index_build_cb(doc_id id, const char *json, void *ctx) {
    index_build_ctx *c = (index_build_ctx *)ctx;
    cJSON *doc = cJSON_Parse(json);
    if (!doc) return;
    cJSON *item = resolve_path(doc, c->field);
    if (cJSON_IsNumber(item)) {
        if (btree_insert(c->tree, (int64_t)item->valuedouble, id) == 0) {
            c->indexed++;
        }
    }
    cJSON_Delete(doc);
}

int db_create_index(db *d, const char *field) {
    if (!d || !field || !*field) return -1;
    int slot = storage_index_add(d->st, field);
    if (slot < 0) return -1;

    char name[CDB_FIELD_LEN];
    storage_index_field(d->st, slot, name, sizeof(name));

    btree_init(&d->indexes[slot], d->pg, d->bp);
    storage_set_index_root(d->st, slot, INVALID_PAGE);

    index_build_ctx ctx;
    ctx.tree = &d->indexes[slot];
    ctx.field = name;
    ctx.indexed = 0;
    storage_scan(d->st, index_build_cb, &ctx);

    storage_set_index_root(d->st, slot, d->indexes[slot].root);
    return slot;
}

int db_drop_index(db *d, const char *field) {
    if (!d || !field) return -1;
    int slot = storage_index_find(d->st, field);
    if (slot < 0) return -1;
    storage_index_drop(d->st, slot);
    btree_init(&d->indexes[slot], d->pg, d->bp);
    return 0;
}

int db_index_count(db *d) {
    if (!d) return 0;
    return storage_index_count(d->st);
}

int db_index_field(db *d, int slot, char *out, size_t out_size) {
    if (!d) return -1;
    if (!storage_index_enabled(d->st, slot)) return -1;
    storage_index_field(d->st, slot, out, out_size);
    return 0;
}

int db_delete(db *d, doc_id id) {
    if (!d) return -1;
    if (d->read_only) return -1;
    if (d->ft) {
        char buf[PAGE_SIZE];
        if (storage_get(d->st, id, buf, sizeof(buf)) == 0) {
            ft_index_remove(d->ft, id, buf);
        }
    }
    return storage_delete(d->st, id);
}

doc_id db_update(db *d, doc_id id, const char *json, char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    if (!d || !json) {
        if (err && err_len) snprintf(err, err_len, "no database");
        return 0;
    }
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        if (err && err_len) snprintf(err, err_len, "invalid json");
        return 0;
    }
    bool ok = validate_indexed_types(d, root, err, err_len);
    cJSON_Delete(root);
    if (!ok) return 0;
    if (!storage_exists(d->st, id)) {
        if (err && err_len) snprintf(err, err_len, "document not found");
        return 0;
    }
    if (d->read_only) {
        if (err && err_len) snprintf(err, err_len, "database is read-only");
        return 0;
    }
    if (d->ft) {
        char old[PAGE_SIZE];
        if (storage_get(d->st, id, old, sizeof(old)) == 0) {
            ft_index_remove(d->ft, id, old);
        }
    }
    if (storage_delete(d->st, id) != 0) {
        if (err && err_len) snprintf(err, err_len, "delete failed");
        return 0;
    }
    return db_insert_internal(d, json, id, err, err_len);
}

typedef struct {
    db *target;
    uint32_t copied;
} vacuum_ctx;

static void vacuum_cb(doc_id id, const char *json, void *ctx) {
    vacuum_ctx *c = (vacuum_ctx *)ctx;
    char err[128];
    if (db_insert_internal(c->target, json, id, err, sizeof(err)) != 0) {
        c->copied++;
    }
}

db *db_vacuum(db *d, uint32_t cache_pages) {
    if (!d) return NULL;
    char fields[CDB_MAX_INDEXES][CDB_FIELD_LEN];
    int nfields = 0;
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (!storage_index_enabled(d->st, i)) continue;
        char name[CDB_FIELD_LEN];
        storage_index_field(d->st, i, name, sizeof(name));
        if (name[0]) {
            snprintf(fields[nfields], CDB_FIELD_LEN, "%s", name);
            nfields++;
        }
    }

    char path[512];
    snprintf(path, sizeof(path), "%s", d->pg->path);
    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s.vacuum", path);
    remove(tmp);

    db *nd = db_open(tmp, cache_pages);
    if (!nd) return d;

    for (int i = 0; i < nfields; i++) {
        db_create_index(nd, fields[i]);
    }

    vacuum_ctx ctx;
    ctx.target = nd;
    ctx.copied = 0;
    storage_scan(d->st, vacuum_cb, &ctx);

    db_close(nd);
    db_close(d);

    remove(path);
    if (rename(tmp, path) != 0) {
        return db_open(tmp, cache_pages);
    }
    char tmp_wal[580];
    snprintf(tmp_wal, sizeof(tmp_wal), "%s.wal", tmp);
    remove(tmp_wal);
    return db_open(path, cache_pages);
}

uint32_t db_live_count(db *d) {
    if (!d) return 0;
    return storage_live_count(d->st);
}

void db_set_read_only(db *d, bool read_only) {
    if (d) d->read_only = read_only;
}

bool db_is_read_only(db *d) {
    return d && d->read_only;
}

void db_set_max_db_pages(db *d, uint32_t max_pages) {
    if (d) d->max_db_pages = max_pages;
}

uint32_t db_max_db_pages(db *d) {
    return d ? d->max_db_pages : 0;
}

int db_backup(db *d, const char *path, char *err, size_t err_len) {
    if (!d || !path || !*path) {
        if (err && err_len) snprintf(err, err_len, "invalid backup path");
        return -1;
    }
    if (bp_in_txn(d->bp)) {
        if (err && err_len) snprintf(err, err_len, "commit or rollback first");
        return -1;
    }
    bp_flush(d->bp);
    pager_flush(d->pg);

    FILE *dst = fopen(path, "wb");
    if (!dst) {
        if (err && err_len) snprintf(err, err_len, "cannot create backup");
        return -1;
    }
    uint32_t used = pager_used_pages(d->pg);
    size_t bytes = (size_t)used * PAGE_SIZE;
    bool ok = true;

    if (fwrite("CDBBK1\n", 1, 7, dst) != 7) ok = false;
    if (ok && fwrite(&used, sizeof(used), 1, dst) != 1) ok = false;

    uint8_t *packed = malloc(rle_bound(PAGE_SIZE));
    if (!packed) ok = false;
    for (uint32_t i = 0; ok && i < used; i++) {
        const uint8_t *page = d->pg->base + (size_t)i * PAGE_SIZE;
        size_t n = rle_compress(page, PAGE_SIZE, packed, rle_bound(PAGE_SIZE));
        uint32_t stored = PAGE_SIZE;
        if (n > 0 && n < PAGE_SIZE) stored = (uint32_t)n;
        if (fwrite(&stored, sizeof(stored), 1, dst) != 1) {
            ok = false;
            break;
        }
        if (stored < PAGE_SIZE) {
            if (fwrite(packed, 1, stored, dst) != stored) ok = false;
        } else {
            if (fwrite(page, 1, PAGE_SIZE, dst) != PAGE_SIZE) ok = false;
        }
    }
    free(packed);

    if (fclose(dst) != 0) ok = false;
    if (!ok || bytes == 0) {
        remove(path);
        if (err && err_len) snprintf(err, err_len, "backup write failed");
        return -1;
    }
    return 0;
}

int db_restore(db **dp, const char *path, uint32_t cache_pages,
               char *err, size_t err_len) {
    if (!dp || !*dp || !path || !*path) {
        if (err && err_len) snprintf(err, err_len, "invalid restore path");
        return -1;
    }
    db *d = *dp;
    if (bp_in_txn(d->bp)) {
        if (err && err_len) snprintf(err, err_len, "commit or rollback first");
        return -1;
    }

    FILE *src = fopen(path, "rb");
    if (!src) {
        if (err && err_len) snprintf(err, err_len, "cannot open backup");
        return -1;
    }

    char magic[8];
    if (fread(magic, 1, 7, src) != 7 || memcmp(magic, "CDBBK1\n", 7) != 0) {
        fclose(src);
        if (err && err_len) snprintf(err, err_len, "not a backup file");
        return -1;
    }
    uint32_t used = 0;
    if (fread(&used, sizeof(used), 1, src) != 1 || used == 0 || used > 10000000u) {
        fclose(src);
        if (err && err_len) snprintf(err, err_len, "corrupt backup header");
        return -1;
    }

    char target[512];
    snprintf(target, sizeof(target), "%s", d->pg->path);
    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s.restore", target);

    FILE *dst = fopen(tmp, "wb");
    if (!dst) {
        fclose(src);
        if (err && err_len) snprintf(err, err_len, "cannot write restore file");
        return -1;
    }

    size_t bytes = (size_t)used * PAGE_SIZE;
    uint8_t *raw = malloc(bytes);
    int rc = raw ? 0 : -1;
    uint8_t *packed = malloc(PAGE_SIZE);
    if (!packed) rc = -1;

    for (uint32_t i = 0; rc == 0 && i < used; i++) {
        uint32_t stored = 0;
        if (fread(&stored, sizeof(stored), 1, src) != 1 ||
            stored == 0 || stored > PAGE_SIZE) {
            rc = -1;
            break;
        }
        uint8_t *page = raw + (size_t)i * PAGE_SIZE;
        if (stored < PAGE_SIZE) {
            if (fread(packed, 1, stored, src) != stored ||
                rle_decompress(packed, stored, page, PAGE_SIZE) != PAGE_SIZE) {
                rc = -1;
                break;
            }
        } else {
            if (fread(page, 1, PAGE_SIZE, src) != PAGE_SIZE) {
                rc = -1;
                break;
            }
        }
    }
    free(packed);
    fclose(src);

    if (rc == 0) {
        page0_header *hdr = (page0_header *)raw;
        if (hdr->magic != CDB_MAGIC || hdr->page_size != PAGE_SIZE ||
            hdr->used_pages == 0 || hdr->used_pages > used) {
            rc = -1;
        }
    }
    if (rc == 0 && fwrite(raw, 1, bytes, dst) != bytes) rc = -1;
    free(raw);
    if (fclose(dst) != 0) rc = -1;

    if (rc != 0) {
        remove(tmp);
        if (err && err_len) snprintf(err, err_len, "restore write failed");
        return -1;
    }

    bool read_only = d->read_only;
    uint32_t max_pages = d->max_db_pages;
    uint32_t cache_cap = d->bp->capacity;

    db_close(d);
    remove(target);
    if (rename(tmp, target) != 0) {
        remove(tmp);
        *dp = db_open_limited(target, cache_cap, 0, max_pages);
        if (*dp) db_set_read_only(*dp, read_only);
        if (err && err_len) snprintf(err, err_len, "cannot replace database");
        return -1;
    }
    char wal_path[580];
    snprintf(wal_path, sizeof(wal_path), "%s.wal", target);
    remove(wal_path);

    *dp = db_open_limited(target, cache_cap, 0, max_pages);
    if (!*dp) {
        if (err && err_len) snprintf(err, err_len, "cannot reopen database");
        return -1;
    }
    db_set_read_only(*dp, read_only);
    (void)cache_pages;
    return 0;
}

int db_begin(db *d) {
    if (!d) return -1;
    return bp_begin(d->bp);
}

int db_commit(db *d) {
    if (!d) return -1;
    return bp_commit(d->bp);
}

int db_rollback(db *d) {
    if (!d) return -1;
    int rc = bp_rollback(d->bp);
    if (rc != 0) return rc;
    storage_invalidate(d->st);
    db_fts_rebuild(d);
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        if (storage_index_enabled(d->st, i)) {
            d->indexes[i].root = storage_index_root(d->st, i);
        } else {
            d->indexes[i].root = INVALID_PAGE;
        }
    }
    return 0;
}
