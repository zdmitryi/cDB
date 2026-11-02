#include "executor.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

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
    if (!path) return NULL;
    db *d = calloc(1, sizeof(db));
    if (!d) return NULL;
    d->pg = pager_open(path);
    if (!d->pg) {
        free(d);
        return NULL;
    }
    d->bp = bp_create(d->pg, cache_pages);
    if (!d->bp) {
        pager_close(d->pg);
        free(d);
        return NULL;
    }
    d->st = storage_open(d->pg, d->bp);
    if (!d->st) {
        bp_destroy(d->bp);
        pager_close(d->pg);
        free(d);
        return NULL;
    }
    btree_init(&d->idx, d->pg, d->bp);
    d->idx.root = storage_index_root(d->st);
    d->has_index = storage_index_enabled(d->st);
    return d;
}

void db_close(db *d) {
    if (!d) return;
    bp_flush(d->bp);
    bp_destroy(d->bp);
    pager_close(d->pg);
    free(d);
}

doc_id db_insert(db *d, const char *json, char *err, size_t err_len) {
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

    doc_ptr dp = storage_insert(d->st, json);
    if (dp.page == INVALID_PAGE) {
        cJSON_Delete(root);
        if (err && err_len) snprintf(err, err_len, "document does not fit or write failed");
        return 0;
    }
    doc_id id = storage_id_from_ptr(dp);

    cJSON *age = cJSON_GetObjectItemCaseSensitive(root, "age");
    if (cJSON_IsNumber(age)) {
        int64_t key = (int64_t)age->valuedouble;
        if (btree_insert(&d->idx, key, id) == 0) {
            d->has_index = true;
            storage_set_index_root(d->st, d->idx.root);
            storage_set_index_enabled(d->st, true);
        }
    }

    cJSON_Delete(root);
    return id;
}

typedef struct {
    db *d;
    const char *field;
    const char *op;
    const char *value;
    bool print;
    query_result *res;
} scan_ctx;

static bool eval_item(cJSON *item, const char *op, const char *value) {
    if (!item) return false;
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
        if (!strcmp(op, "=") || !strcmp(op, "==")) return strcmp(s, value) == 0;
        if (!strcmp(op, "!=")) return strcmp(s, value) != 0;
        if (!strcmp(op, ">")) return strcmp(s, value) > 0;
        if (!strcmp(op, ">=")) return strcmp(s, value) >= 0;
        if (!strcmp(op, "<")) return strcmp(s, value) < 0;
        if (!strcmp(op, "<=")) return strcmp(s, value) <= 0;
    }
    return false;
}

static void scan_cb(doc_id id, const char *json, void *ctx) {
    scan_ctx *c = (scan_ctx *)ctx;
    c->res->scanned++;
    cJSON *doc = cJSON_Parse(json);
    if (!doc) return;
    cJSON *item = cJSON_GetObjectItemCaseSensitive(doc, c->field);
    if (eval_item(item, c->op, c->value)) {
        c->res->matched++;
        if (c->print) printf("[%u] %s\n", id, json);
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
    cJSON *item = cJSON_GetObjectItemCaseSensitive(doc, c->field);
    bool ok = eval_item(item, c->op, c->value);
    if (ok) {
        c->res->matched++;
        if (c->print) printf("[%u] %s\n", id, buf);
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

int db_query(db *d, const char *field, const char *op, const char *value,
             bool force_scan, bool print, query_result *res) {
    if (!d || !field || !op || !value || !res) return -1;
    memset(res, 0, sizeof(*res));

    scan_ctx ctx;
    ctx.d = d;
    ctx.field = field;
    ctx.op = op;
    ctx.value = value;
    ctx.print = print;
    ctx.res = res;

    int64_t v = 0;
    bool numeric = parse_int64(value, &v);
    bool indexed = d->has_index && strcmp(field, "age") == 0 && numeric &&
                   strcmp(op, "!=") != 0 && strcmp(op, "<>") != 0;

    if (indexed && !force_scan) {
        int64_t lo = 0;
        int64_t hi = 0;
        bool valid = true;
        if (!strcmp(op, "=") || !strcmp(op, "==")) {
            lo = v;
            hi = v;
        } else if (!strcmp(op, ">")) {
            if (v == INT64_MAX) valid = false;
            lo = v + 1;
            hi = INT64_MAX;
        } else if (!strcmp(op, ">=")) {
            lo = v;
            hi = INT64_MAX;
        } else if (!strcmp(op, "<")) {
            if (v == INT64_MIN) valid = false;
            lo = INT64_MIN;
            hi = v - 1;
        } else if (!strcmp(op, "<=")) {
            lo = INT64_MIN;
            hi = v;
        } else {
            valid = false;
        }
        if (valid) {
            res->used_index = true;
            return btree_range(&d->idx, lo, hi, index_cb, &ctx);
        }
    }

    return storage_scan(d->st, scan_cb, &ctx);
}

static void all_cb(doc_id id, const char *json, void *ctx) {
    scan_ctx *c = (scan_ctx *)ctx;
    c->res->scanned++;
    c->res->matched++;
    if (c->print) printf("[%u] %s\n", id, json);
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
