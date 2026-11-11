#include "commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "compress.h"

char *cdb_trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return s;
}

doc_id parse_doc_id(const char *str) {
    if (!str || !*str) return 0;
    char *end = NULL;
    unsigned long long v = strtoull(str, &end, 10);
    if (!end || *end != '\0' || v == 0 || v > 0xFFFFFFFFull) return 0;
    return (doc_id)v;
}

static void cmd_help(FILE *out) {
    fprintf(out, "commands:\n");
    fprintf(out, "  insert {\"name\": \"Ivan\", \"age\": 20}\n");
    fprintf(out, "  create index <field>\n");
    fprintf(out, "  drop index <field>\n");
    fprintf(out, "  indexes\n");
    fprintf(out, "  search <word>\n");
    fprintf(out, "  compress\n");
    fprintf(out, "  wal sync | wal group | wal async\n");
    fprintf(out, "  walsync\n");
    fprintf(out, "  find age > 18\n");
    fprintf(out, "  find name = Ivan\n");
    fprintf(out, "  find all\n");
    fprintf(out, "  SELECT * FROM docs WHERE age > 18 [AND name = Ivan]\n");
    fprintf(out, "  EXPLAIN SELECT * FROM docs WHERE age > 18\n");
    fprintf(out, "  delete <id>\n");
    fprintf(out, "  update <id> {\"name\": \"Ivan\", \"age\": 21}\n");
    fprintf(out, "  vacuum\n");
    fprintf(out, "  begin / commit / rollback\n");
    fprintf(out, "  backup <path> / restore <path>\n");
    fprintf(out, "  maxdb <pages> | maxdb off\n");
    fprintf(out, "  stats\n");
    fprintf(out, "  flush\n");
    fprintf(out, "  exit\n");
}

static void cmd_stats(db *d, FILE *out) {
    fprintf(out, "documents: %u total, %u live\n", storage_doc_count(d->st), db_live_count(d));
    fprintf(out, "indexes: %d\n", db_index_count(d));
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        char name[CDB_FIELD_LEN];
        if (db_index_field(d, i, name, sizeof(name)) == 0) {
            fprintf(out, "  [%d] %s\n", i, name);
        }
    }
    wal_mode wm = wal_get_mode(d->log);
    const char *wm_name = wm == WAL_MODE_ASYNC ? "async"
                        : (wm == WAL_MODE_GROUP ? "group-commit" : "sync");
    fprintf(out, "wal: %s, group commits %llu, queued %llu\n", wm_name,
            (unsigned long long)wal_group_commits(d->log),
            (unsigned long long)wal_pending_writes(d->log));
    fprintf(out, "mode: %s\n", db_is_read_only(d) ? "read-only" : "read-write");
    if (db_max_db_pages(d) > 0) {
        fprintf(out, "db size limit: %u pages\n", db_max_db_pages(d));
    } else {
        fprintf(out, "db size limit: none\n");
    }
    fprintf(out, "buffer pool: %u pages, hits %llu, misses %llu, evictions %llu, k2 promotions %llu\n",
            d->bp->capacity,
            (unsigned long long)d->bp->hits,
            (unsigned long long)d->bp->misses,
            (unsigned long long)d->bp->evictions,
            (unsigned long long)d->bp->k2_promotions);
    fprintf(out, "pager: %u pages used, direct reads %llu, flushes %llu\n",
            pager_used_pages(d->pg),
            (unsigned long long)d->pg->direct_reads,
            (unsigned long long)d->pg->flushes);
}

static void autocommit_flush(db *d) {
    if (!bp_in_txn(d->bp)) bp_flush(d->bp);
}

static void cmd_compress(db *d, FILE *out) {
    uint32_t used = pager_used_pages(d->pg);
    size_t total = 0;
    size_t packed = 0;
    size_t best = 0;
    size_t worst = 0;
    uint32_t compressed = 0;
    uint8_t *buf = malloc(rle_bound(PAGE_SIZE));
    if (!buf) {
        fprintf(out, "out of memory\n");
        return;
    }
    for (uint32_t i = 0; i < used; i++) {
        size_t n = rle_compress(d->pg->base + (size_t)i * PAGE_SIZE, PAGE_SIZE,
                                buf, rle_bound(PAGE_SIZE));
        total += PAGE_SIZE;
        if (n > 0 && n < PAGE_SIZE) {
            packed += n;
            compressed++;
            if (best == 0 || n < best) best = n;
            if (n > worst) worst = n;
        } else {
            packed += PAGE_SIZE;
            if (worst == 0) worst = PAGE_SIZE;
        }
    }
    free(buf);
    if (total == 0) {
        fprintf(out, "empty database\n");
        return;
    }
    double ratio = 100.0 * (1.0 - (double)packed / (double)total);
    fprintf(out, "pages: %u\n", used);
    fprintf(out, "compressed pages: %u\n", compressed);
    fprintf(out, "page image: %zu bytes -> %zu bytes (%.1f%% saved)\n",
            total, packed, ratio);
    fprintf(out, "best page: %zu bytes, worst page: %zu bytes\n", best, worst);
}

static void cmd_indexes(db *d, FILE *out) {
    int n = db_index_count(d);
    fprintf(out, "full-text: %u terms, %u documents\n",
            db_fts_terms(d), db_fts_docs(d));
    if (n == 0) {
        fprintf(out, "no btree indexes\n");
        return;
    }
    for (int i = 0; i < CDB_MAX_INDEXES; i++) {
        char name[CDB_FIELD_LEN];
        if (db_index_field(d, i, name, sizeof(name)) == 0) {
            fprintf(out, "[%d] %s\n", i, name);
        }
    }
}

static void cmd_search(db *d, char *args, FILE *out) {
    char *word = cdb_trim(args ? args : "");
    if (!*word) {
        fprintf(out, "usage: search <word>\n");
        return;
    }
    double t0 = db_now_ms();
    query_result r;
    db_set_output(out);
    db_search_text(d, word, true, &r);
    double t1 = db_now_ms();
    fprintf(out, "%u matched, %u scanned, full-text index, %.3f ms\n",
            r.matched, r.scanned, t1 - t0);
}

static void cmd_find(db *d, char *args, FILE *out) {
    char *field = strtok(args, " \t");
    if (!field) {
        fprintf(out, "usage: find <field> <op> <value> | find all\n");
        return;
    }
    if (!strcmp(field, "all")) {
        query_result r;
        db_set_output(out);
        db_query_all(d, true, &r);
        fprintf(out, "%u documents\n", r.matched);
        return;
    }
    char *op = strtok(NULL, " \t");
    char *value = strtok(NULL, " \t");
    if (!op || !value) {
        fprintf(out, "usage: find <field> <op> <value>\n");
        return;
    }
    double t0 = db_now_ms();
    query_result r;
    db_set_output(out);
    db_query(d, field, op, value, false, true, &r);
    double t1 = db_now_ms();
    fprintf(out, "%u matched, %u scanned, %s, %.3f ms\n",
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

static void cmd_select(db *d, char *cmd, bool explain, FILE *out) {
    char *kw = strtok(cmd, " \t");
    char *star = strtok(NULL, " \t");
    char *from = strtok(NULL, " \t");
    char *table = strtok(NULL, " \t");
    if (!kw || !starts_word(kw, "SELECT") || !star || strcmp(star, "*") != 0 ||
        !from || !starts_word(from, "FROM") || !table) {
        fprintf(out, "usage: SELECT * FROM docs [WHERE field op value [AND ...]]\n");
        return;
    }

    char *rest = strtok(NULL, "");
    db_condition conds[8];
    int n = 0;
    if (rest) {
        rest = cdb_trim(rest);
        if (*rest) {
            if (!starts_word(rest, "WHERE")) {
                fprintf(out, "expected WHERE\n");
                return;
            }
            char *expr = cdb_trim(rest + 5);
            n = parse_conditions(expr, conds, 8);
            if (n < 0) {
                fprintf(out, "bad condition list\n");
                return;
            }
        }
    }

    if (explain) {
        db_explain(d, conds, n, out);
        return;
    }

    double t0 = db_now_ms();
    query_result r;
    db_set_output(out);
    db_query_conditions(d, conds, n, false, true, &r);
    double t1 = db_now_ms();
    const char *mode = r.used_index ? "index"
                     : (r.used_fts ? "full-text index" : "full scan");
    fprintf(out, "%u matched, %u scanned, %s, %.3f ms\n",
            r.matched, r.scanned, mode, t1 - t0);
}

int execute_command(db **dp, char *cmd, FILE *out) {
    if (!dp || !*dp || !cmd || !out) return 0;
    db *d = *dp;
    cmd = cdb_trim(cmd);
    if (!*cmd) return 1;

    if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) return 0;
    if (!strcmp(cmd, "help")) {
        cmd_help(out);
    } else if (!strcmp(cmd, "stats")) {
        cmd_stats(d, out);
    } else if (!strcmp(cmd, "indexes")) {
        cmd_indexes(d, out);
    } else if (starts_word(cmd, "search")) {
        char *rest = cdb_trim(cmd + 6);
        cmd_search(d, rest, out);
    } else if (!strcmp(cmd, "compress")) {
        cmd_compress(d, out);
    } else if (!strncmp(cmd, "wal", 3) && (cmd[3] == ' ' || cmd[3] == '\t')) {
        char *arg = cdb_trim(cmd + 3);
        if (!strcmp(arg, "sync")) {
            wal_set_mode(d->log, WAL_MODE_SYNC);
            fprintf(out, "wal mode: sync\n");
        } else if (!strcmp(arg, "group")) {
            wal_set_mode(d->log, WAL_MODE_GROUP);
            fprintf(out, "wal mode: group-commit\n");
        } else if (!strcmp(arg, "async")) {
            wal_set_mode(d->log, WAL_MODE_ASYNC);
            fprintf(out, "wal mode: async\n");
        } else {
            fprintf(out, "usage: wal sync | wal group | wal async\n");
        }
    } else if (!strcmp(cmd, "walsync")) {
        wal_sync(d->log);
        fprintf(out, "wal flushed\n");
    } else if (!strncmp(cmd, "maxdb", 5) && (cmd[5] == ' ' || cmd[5] == '\t')) {
        char *arg = cdb_trim(cmd + 5);
        if (!strcmp(arg, "off") || !strcmp(arg, "0")) {
            db_set_max_db_pages(d, 0);
            fprintf(out, "db size limit removed\n");
        } else {
            char *end = NULL;
            unsigned long v = strtoul(arg, &end, 10);
            if (!end || *end != '\0' || v == 0) {
                fprintf(out, "usage: maxdb <pages> | maxdb off\n");
            } else {
                db_set_max_db_pages(d, (uint32_t)v);
                fprintf(out, "db size limit set to %lu pages\n", v);
            }
        }
    } else if (!strcmp(cmd, "flush")) {
        if (bp_in_txn(d->bp)) {
            fprintf(out, "commit or rollback first\n");
        } else {
            bp_flush(d->bp);
            fprintf(out, "flushed\n");
        }
    } else if (starts_word(cmd, "begin")) {
        if (db_is_read_only(d)) {
            fprintf(out, "database is read-only\n");
        } else if (db_begin(d) == 0) {
            fprintf(out, "transaction started\n");
        } else {
            fprintf(out, "transaction already active\n");
        }
    } else if (starts_word(cmd, "commit")) {
        if (db_commit(d) == 0) {
            fprintf(out, "committed\n");
            autocommit_flush(d);
        } else {
            fprintf(out, "no active transaction\n");
        }
    } else if (starts_word(cmd, "rollback")) {
        if (db_rollback(d) == 0) fprintf(out, "rolled back\n");
        else fprintf(out, "no active transaction\n");
    } else if (!strcmp(cmd, "vacuum") || !strcmp(cmd, "compact")) {
        if (bp_in_txn(d->bp)) {
            fprintf(out, "commit or rollback first\n");
        } else if (db_is_read_only(d)) {
            fprintf(out, "database is read-only\n");
        } else {
            uint32_t before = pager_used_pages(d->pg);
            db *nd = db_vacuum(d, 64);
            if (!nd) {
                fprintf(out, "vacuum failed\n");
            } else {
                d = nd;
                autocommit_flush(d);
                fprintf(out, "vacuum done: %u pages -> %u pages\n",
                        before, pager_used_pages(d->pg));
            }
        }
    } else if (!strncmp(cmd, "backup", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
        char *path = cdb_trim(cmd + 6);
        if (!*path) {
            fprintf(out, "usage: backup <path>\n");
        } else {
            char err[128];
            if (db_backup(d, path, err, sizeof(err)) == 0) {
                fprintf(out, "backup written to %s\n", path);
            } else {
                fprintf(out, "backup failed: %s\n", err);
            }
        }
    } else if (!strncmp(cmd, "restore", 7) && (cmd[7] == ' ' || cmd[7] == '\t')) {
        char *path = cdb_trim(cmd + 7);
        if (!*path) {
            fprintf(out, "usage: restore <path>\n");
        } else if (db_is_read_only(d)) {
            fprintf(out, "database is read-only\n");
        } else {
            char err[128];
            if (db_restore(&d, path, 64, err, sizeof(err)) == 0) {
                fprintf(out, "restored from %s\n", path);
            } else {
                fprintf(out, "restore failed: %s\n", err);
            }
        }
    } else if (!strncmp(cmd, "create index", 12) &&
               (cmd[12] == ' ' || cmd[12] == '\t')) {
        if (db_is_read_only(d)) {
            fprintf(out, "database is read-only\n");
        } else {
            char *field = cdb_trim(cmd + 12);
            if (!*field) {
                fprintf(out, "usage: create index <field>\n");
            } else {
                int slot = db_create_index(d, field);
                if (slot < 0) {
                    fprintf(out, "cannot create index on %s\n", field);
                } else {
                    autocommit_flush(d);
                    fprintf(out, "index [%d] created on %s\n", slot, field);
                }
            }
        }
    } else if (!strncmp(cmd, "drop index", 10) &&
               (cmd[10] == ' ' || cmd[10] == '\t')) {
        if (db_is_read_only(d)) {
            fprintf(out, "database is read-only\n");
        } else {
            char *field = cdb_trim(cmd + 10);
            if (!*field) {
                fprintf(out, "usage: drop index <field>\n");
            } else if (db_drop_index(d, field) == 0) {
                autocommit_flush(d);
                fprintf(out, "index dropped on %s\n", field);
            } else {
                fprintf(out, "no index on %s\n", field);
            }
        }
    } else if (!strncmp(cmd, "delete", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
        char *rest = cdb_trim(cmd + 6);
        char *idstr = strtok(rest, " \t");
        if (!idstr) {
            fprintf(out, "usage: delete <id>\n");
        } else {
            doc_id id = parse_doc_id(idstr);
            if (db_is_read_only(d)) {
                fprintf(out, "database is read-only\n");
            } else if (db_delete(d, id) == 0) {
                autocommit_flush(d);
                fprintf(out, "deleted %u\n", id);
            } else {
                fprintf(out, "document %u not found\n", id);
            }
        }
    } else if (!strncmp(cmd, "update", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
        char *rest = cdb_trim(cmd + 6);
        char *idstr = strtok(rest, " \t");
        char *json = strtok(NULL, "");
        if (!idstr || !json) {
            fprintf(out, "usage: update <id> <json>\n");
        } else {
            doc_id id = parse_doc_id(idstr);
            char err[128];
            doc_id nid = db_update(d, id, cdb_trim(json), err, sizeof(err));
            if (nid == 0) fprintf(out, "error: %s\n", err);
            else {
                autocommit_flush(d);
                if (nid == id) fprintf(out, "updated %u\n", id);
                else fprintf(out, "updated %u -> %u\n", id, nid);
            }
        }
    } else if (!strncmp(cmd, "insert", 6) && (cmd[6] == ' ' || cmd[6] == '\t')) {
        char *json = cdb_trim(cmd + 6);
        char err[128];
        doc_id id = db_insert(d, json, err, sizeof(err));
        if (id == 0) fprintf(out, "error: %s\n", err);
        else {
            autocommit_flush(d);
            fprintf(out, "inserted doc %u\n", id);
        }
    } else if (!strncmp(cmd, "find", 4) && (cmd[4] == ' ' || cmd[4] == '\t')) {
        cmd_find(d, cdb_trim(cmd + 4), out);
    } else if (starts_word(cmd, "select")) {
        cmd_select(d, cmd, false, out);
    } else if (starts_word(cmd, "explain")) {
        char *rest = cdb_trim(cmd + 7);
        if (starts_word(rest, "select")) cmd_select(d, rest, true, out);
        else fprintf(out, "usage: explain SELECT * FROM docs [WHERE ...]\n");
    } else {
        fprintf(out, "unknown command (type help)\n");
    }

    *dp = d;
    return 1;
}
