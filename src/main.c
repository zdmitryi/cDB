#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "executor.h"

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return s;
}

static doc_id parse_doc_id(const char *str) {
    if (!str || !*str) return 0;
    char *end = NULL;
    unsigned long v = strtoul(str, &end, 10);
    if (end && *end != '\0') return 0;
    if (v < 65536) {
        if (v == 0) v = 1;
        return (doc_id)((1u << 16) | (v - 1));
    }
    return (doc_id)v;
}

static void print_usage(const char *prog) {
    printf("usage:\n");
    printf("  %s <db-file>   interactive shell\n", prog);
    printf("  %s bench       run benchmarks\n", prog);
}

static void cmd_help(void) {
    printf("commands:\n");
    printf("  insert {\"name\": \"Ivan\", \"age\": 20}\n");
    printf("  create index <field>\n");
    printf("  drop index <field>\n");
    printf("  indexes\n");
    printf("  find age > 18\n");
    printf("  find name = Ivan\n");
    printf("  find all\n");
    printf("  SELECT * FROM docs WHERE age > 18 [AND name = Ivan]\n");
    printf("  delete <id>\n");
    printf("  update <id> {\"name\": \"Ivan\", \"age\": 21}\n");
    printf("  vacuum\n");
    printf("  begin / commit / rollback\n");
    printf("  stats\n");
    printf("  flush\n");
    printf("  exit\n");
}

static void cmd_stats(db *d) {
    printf("documents: %u total, %u live\n", storage_doc_count(d->st), db_live_count(d));
    printf("indexes: %d\n", db_index_count(d));
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        char name[CDB_FIELD_LEN];
        if (db_index_field(d, i, name, sizeof(name)) == 0) {
            printf("  [%d] %s\n", i, name);
        }
    }
    printf("buffer pool: %u pages, hits %llu, misses %llu, evictions %llu\n",
           d->bp->capacity,
           (unsigned long long)d->bp->hits,
           (unsigned long long)d->bp->misses,
           (unsigned long long)d->bp->evictions);
    printf("pager: %u pages used, direct reads %llu, flushes %llu\n",
           pager_used_pages(d->pg),
           (unsigned long long)d->pg->direct_reads,
           (unsigned long long)d->pg->flushes);
}

static void cmd_indexes(db *d) {
    int n = db_index_count(d);
    if (n == 0) {
        printf("no indexes\n");
        return;
    }
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        char name[CDB_FIELD_LEN];
        if (db_index_field(d, i, name, sizeof(name)) == 0) {
            printf("[%d] %s\n", i, name);
        }
    }
}

static void cmd_find(db *d, char *args) {
    char *field = strtok(args, " \t");
    if (!field) {
        printf("usage: find <field> <op> <value> | find all\n");
        return;
    }
    if (!strcmp(field, "all")) {
        query_result r;
        db_query_all(d, true, &r);
        printf("%u documents\n", r.matched);
        return;
    }
    char *op = strtok(NULL, " \t");
    char *value = strtok(NULL, " \t");
    if (!op || !value) {
        printf("usage: find <field> <op> <value>\n");
        return;
    }
    double t0 = db_now_ms();
    query_result r;
    db_query(d, field, op, value, false, true, &r);
    double t1 = db_now_ms();
    printf("%u matched, %u scanned, %s, %.3f ms\n",
           r.matched, r.scanned, r.used_index ? "index" : "full scan", t1 - t0);
}

static int starts_word(const char *s, const char *w) {
    while (*w) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*w)) return 0;
        s++;
        w++;
    }
    return *s == '\0' || isspace((unsigned char)*s);
}

static void strip_quotes(char *s) {
    size_t n = strlen(s);
    if (n >= 2) {
        if ((s[0] == '"' && s[n - 1] == '"') ||
            (s[0] == '\'' && s[n - 1] == '\'')) {
            memmove(s, s + 1, n - 2);
            s[n - 2] = '\0';
        }
    }
}

static int parse_conditions(char *expr, db_condition *conds, int max) {
    int n = 0;
    char *tok = strtok(expr, " \t");
    while (tok) {
        if (starts_word(tok, "AND")) {
            tok = strtok(NULL, " \t");
            continue;
        }
        char *field = tok;
        char *op = strtok(NULL, " \t");
        char *value = strtok(NULL, " \t");
        if (!op || !value || n >= max) return -1;
        strip_quotes(value);
        conds[n].field = field;
        conds[n].op = op;
        conds[n].value = value;
        n++;
        tok = strtok(NULL, " \t");
    }
    return n;
}

static void cmd_select(db *d, char *cmd) {
    char *kw = strtok(cmd, " \t");
    char *star = strtok(NULL, " \t");
    char *from = strtok(NULL, " \t");
    char *table = strtok(NULL, " \t");
    if (!kw || !starts_word(kw, "SELECT") || !star || strcmp(star, "*") != 0 ||
        !from || !starts_word(from, "FROM") || !table) {
        printf("usage: SELECT * FROM docs [WHERE field op value [AND ...]]\n");
        return;
    }

    char *rest = strtok(NULL, "");
    db_condition conds[8];
    int n = 0;
    if (rest) {
        rest = trim(rest);
        if (*rest) {
            if (!starts_word(rest, "WHERE")) {
                printf("expected WHERE\n");
                return;
            }
            char *expr = trim(rest + 5);
            n = parse_conditions(expr, conds, 8);
            if (n < 0) {
                printf("bad condition list\n");
                return;
            }
        }
    }

    double t0 = db_now_ms();
    query_result r;
    db_query_conditions(d, conds, n, false, true, &r);
    double t1 = db_now_ms();
    printf("%u matched, %u scanned, %s, %.3f ms\n",
           r.matched, r.scanned, r.used_index ? "index" : "full scan", t1 - t0);
}

static void run_bench(void) {
    const int N = 10000;
    const int REPS = 200;
    char json[256];
    char err[128];
    query_result r;

    remove("bench.db");
    db *d = db_open("bench.db", 512);
    if (!d) {
        printf("cannot create bench.db\n");
        return;
    }
    db_create_index(d, "age");

    double t0 = db_now_ms();
    for (int i = 0; i < N; i++) {
        snprintf(json, sizeof(json),
                 "{\"name\":\"user_%d\",\"age\":%d,\"city\":\"city_%d\"}",
                 i, (i * 37) % 80 + 1, i % 50);
        db_insert(d, json, err, sizeof(err));
    }
    double t1 = db_now_ms();
    double insert_ms = t1 - t0;

    db_query(d, "age", "=", "42", false, false, &r);
    uint32_t matches = r.matched;

    t0 = db_now_ms();
    for (int i = 0; i < REPS; i++) db_query(d, "age", "=", "42", false, false, &r);
    t1 = db_now_ms();
    double index_ms = (t1 - t0) / REPS;

    t0 = db_now_ms();
    for (int i = 0; i < REPS; i++) db_query(d, "age", "=", "42", true, false, &r);
    t1 = db_now_ms();
    double scan_ms = (t1 - t0) / REPS;

    t0 = db_now_ms();
    for (int i = 0; i < REPS; i++) db_query(d, "name", "=", "user_7777", false, false, &r);
    t1 = db_now_ms();
    double name_ms = (t1 - t0) / REPS;

    t0 = db_now_ms();
    for (int i = 0; i < REPS; i++) db_query(d, "age", ">", "70", false, false, &r);
    t1 = db_now_ms();
    double range_ms = (t1 - t0) / REPS;

    t0 = db_now_ms();
    for (int i = 0; i < REPS; i++) db_query(d, "age", ">", "70", true, false, &r);
    t1 = db_now_ms();
    double range_scan_ms = (t1 - t0) / REPS;

    db_close(d);

    d = db_open("bench.db", 4);
    t0 = db_now_ms();
    for (int i = 0; i < 50; i++) db_query(d, "age", "=", "42", true, false, &r);
    t1 = db_now_ms();
    double cache_small = (t1 - t0) / 50;
    uint64_t hits_small = d->bp->hits;
    uint64_t miss_small = d->bp->misses;
    uint64_t ev_small = d->bp->evictions;
    db_close(d);

    d = db_open("bench.db", 1024);
    t0 = db_now_ms();
    for (int i = 0; i < 50; i++) db_query(d, "age", "=", "42", true, false, &r);
    t1 = db_now_ms();
    double cache_big = (t1 - t0) / 50;
    uint64_t hits_big = d->bp->hits;
    uint64_t miss_big = d->bp->misses;
    uint64_t ev_big = d->bp->evictions;
    db_close(d);

    remove("bench.db");

    printf("\n%d documents, age=42 matches %u\n\n", N, matches);
    printf("%-34s %14s\n", "operation", "value");
    printf("%-34s %14.4f\n", "insert per document (us)", insert_ms * 1000.0 / N);
    printf("%-34s %14.4f\n", "index search age = 42 (ms)", index_ms);
    printf("%-34s %14.4f\n", "full scan age = 42 (ms)", scan_ms);
    printf("%-34s %14.4f\n", "index range age > 70 (ms)", range_ms);
    printf("%-34s %14.4f\n", "full scan range age > 70 (ms)", range_scan_ms);
    printf("%-34s %14.4f\n", "full scan name = user_7777 (ms)", name_ms);
    printf("%-34s %14.4f\n", "full scan, cache 4 pages (ms)", cache_small);
    printf("%-34s %14.4f\n", "full scan, cache 1024 pages (ms)", cache_big);
    printf("\n");
    printf("cache 4:    hits %llu, misses %llu, evictions %llu\n",
           (unsigned long long)hits_small, (unsigned long long)miss_small,
           (unsigned long long)ev_small);
    printf("cache 1024: hits %llu, misses %llu, evictions %llu\n",
           (unsigned long long)hits_big, (unsigned long long)miss_big,
           (unsigned long long)ev_big);
    if (index_ms > 0) printf("index speedup vs full scan: %.1fx\n", scan_ms / index_ms);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }
    if (!strcmp(argv[1], "bench")) {
        run_bench();
        return 0;
    }

    db *d = db_open(argv[1], 64);
    if (!d) {
        printf("cannot open %s\n", argv[1]);
        return 1;
    }

    char line[8192];
    printf("cDB ready: %s (type help)\n", argv[1]);
    while (1) {
        printf("cdb> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        char *cmd = trim(line);
        if (!*cmd) continue;

        if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) break;
        if (!strcmp(cmd, "help")) {
            cmd_help();
        } else if (!strcmp(cmd, "stats")) {
            cmd_stats(d);
        } else if (!strcmp(cmd, "indexes")) {
            cmd_indexes(d);
        } else if (!strcmp(cmd, "flush")) {
            bp_flush(d->bp);
            printf("flushed\n");
        } else if (starts_word(cmd, "begin")) {
            if (db_begin(d) == 0) printf("transaction started\n");
            else printf("transaction already active\n");
        } else if (starts_word(cmd, "commit")) {
            if (db_commit(d) == 0) printf("committed\n");
            else printf("no active transaction\n");
        } else if (starts_word(cmd, "rollback")) {
            if (db_rollback(d) == 0) printf("rolled back\n");
            else printf("no active transaction\n");
        } else if (!strcmp(cmd, "vacuum") || !strcmp(cmd, "compact")) {
            if (bp_in_txn(d->bp)) {
                printf("commit or rollback first\n");
            } else {
                uint32_t before = pager_used_pages(d->pg);
                db *nd = db_vacuum(d, 64);
                if (!nd) {
                    printf("vacuum failed\n");
                } else {
                    d = nd;
                    printf("vacuum done: %u pages -> %u pages\n", before, pager_used_pages(d->pg));
                }
            }
        } else if (!strncmp(cmd, "create index", 12) &&
                   (cmd[12] == ' ' || cmd[12] == '\t')) {
            char *field = trim(cmd + 12);
            if (!*field) {
                printf("usage: create index <field>\n");
            } else {
                int slot = db_create_index(d, field);
                if (slot < 0) printf("cannot create index on %s\n", field);
                else printf("index [%d] created on %s\n", slot, field);
            }
        } else if (!strncmp(cmd, "drop index", 10) &&
                   (cmd[10] == ' ' || cmd[10] == '\t')) {
            char *field = trim(cmd + 10);
            if (!*field) {
                printf("usage: drop index <field>\n");
            } else if (db_drop_index(d, field) == 0) {
                printf("index dropped on %s\n", field);
            } else {
                printf("no index on %s\n", field);
            }
        } else if (!strncmp(cmd, "delete", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
            char *rest = trim(cmd + 6);
            char *idstr = strtok(rest, " \t");
            if (!idstr) {
                printf("usage: delete <id>\n");
            } else {
                doc_id id = parse_doc_id(idstr);
                if (db_delete(d, id) == 0) printf("deleted %u\n", id);
                else printf("document %u not found\n", id);
            }
        } else if (!strncmp(cmd, "update", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
            char *rest = trim(cmd + 6);
            char *idstr = strtok(rest, " \t");
            char *json = strtok(NULL, "");
            if (!idstr || !json) {
                printf("usage: update <id> <json>\n");
            } else {
                doc_id id = parse_doc_id(idstr);
                char err[128];
                doc_id nid = db_update(d, id, trim(json), err, sizeof(err));
                if (nid == 0) printf("error: %s\n", err);
                else printf("updated %u -> %u\n", id, nid);
            }
        } else if (!strncmp(cmd, "insert", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
            char *json = trim(cmd + 6);
            char err[128];
            doc_id id = db_insert(d, json, err, sizeof(err));
            if (id == 0) printf("error: %s\n", err);
            else printf("inserted doc %u\n", id);
        } else if (!strncmp(cmd, "find", 4) && (cmd[4] == ' ' || cmd[4] == '\t')) {
            cmd_find(d, trim(cmd + 4));
        } else if (starts_word(cmd, "select")) {
            cmd_select(d, cmd);
        } else {
            printf("unknown command (type help)\n");
        }
    }

    if (bp_in_txn(d->bp)) db_rollback(d);
    db_close(d);
    return 0;
}
