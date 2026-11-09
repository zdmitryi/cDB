#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "executor.h"
#include "vacuum.h"
#include "commands.h"
#include "server.h"

static void print_usage(const char *prog) {
    printf("usage:\n");
    printf("  %s <db-file> [--max-cache N] [--max-db N] [--slave]\n", prog);
    printf("  %s bench                  run benchmarks\n", prog);
    printf("  %s server <port> [db] [--max-cache N] [--max-db N] [--slave]\n", prog);
    printf("  %s server_master <port> <db> <repl-port> [options]\n", prog);
    printf("  %s server_slave <port> <db> <master-host> <master-port> [options]\n", prog);
    printf("  %s router <port> <host:port,...> [nshards]\n", prog);
    printf("  %s client <ip> <port>     connect to server\n", prog);
}

typedef struct {
    uint32_t cache_pages;
    uint32_t max_cache_pages;
    uint32_t max_db_pages;
    bool read_only;
} launch_options;

static bool parse_u32_arg(const char *s, uint32_t *out) {
    if (!s || !*s) return false;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (!end || *end != '\0' || v == 0 || v > 0xFFFFFFFFul) return false;
    *out = (uint32_t)v;
    return true;
}

static bool parse_launch_options(int argc, char **argv, int start,
                                 launch_options *opts) {
    opts->cache_pages = 64;
    opts->max_cache_pages = CDB_DEFAULT_MAX_CACHE;
    opts->max_db_pages = CDB_DEFAULT_MAX_DB_PAGES;
    opts->read_only = false;

    for (int i = start; i < argc; i++) {
        if (!strcmp(argv[i], "--slave") || !strcmp(argv[i], "--read-only")) {
            opts->read_only = true;
        } else if (!strcmp(argv[i], "--max-cache")) {
            if (i + 1 >= argc || !parse_u32_arg(argv[++i], &opts->max_cache_pages)) {
                printf("--max-cache needs a positive page count\n");
                return false;
            }
        } else if (!strcmp(argv[i], "--max-db")) {
            if (i + 1 >= argc || !parse_u32_arg(argv[++i], &opts->max_db_pages)) {
                printf("--max-db needs a positive page count\n");
                return false;
            }
        } else {
            printf("unknown option: %s\n", argv[i]);
            return false;
        }
    }

    if (opts->max_cache_pages > 0 && opts->cache_pages > opts->max_cache_pages) {
        opts->cache_pages = opts->max_cache_pages;
    }
    return true;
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
    if (!strcmp(argv[1], "server")) {
        if (argc < 3) {
            print_usage(argv[0]);
            return 1;
        }
        int port = atoi(argv[2]);
        const char *path = argc >= 4 ? argv[3] : "cdb.db";
        launch_options opts;
        if (!parse_launch_options(argc, argv, 4, &opts)) {
            print_usage(argv[0]);
            return 1;
        }
        return run_server_ex(path, port, opts.cache_pages, opts.max_cache_pages,
                             opts.max_db_pages, opts.read_only);
    }
    if (!strcmp(argv[1], "client")) {
        if (argc < 4) {
            print_usage(argv[0]);
            return 1;
        }
        return run_client(argv[2], atoi(argv[3]));
    }
    if (!strcmp(argv[1], "server_master")) {
        if (argc < 5) {
            printf("usage: %s server_master <port> <db> <repl-port> [options]\n", argv[0]);
            return 1;
        }
        launch_options opts;
        if (!parse_launch_options(argc, argv, 5, &opts)) {
            print_usage(argv[0]);
            return 1;
        }
        return run_master(argv[3], atoi(argv[2]), atoi(argv[4]),
                          opts.cache_pages, opts.max_cache_pages, opts.max_db_pages);
    }
    if (!strcmp(argv[1], "server_slave")) {
        if (argc < 6) {
            printf("usage: %s server_slave <port> <db> <master-host> <master-port> [options]\n",
                   argv[0]);
            return 1;
        }
        launch_options opts;
        if (!parse_launch_options(argc, argv, 6, &opts)) {
            print_usage(argv[0]);
            return 1;
        }
        return run_slave(argv[3], atoi(argv[2]), argv[4], atoi(argv[5]),
                         opts.cache_pages, opts.max_cache_pages);
    }
    if (!strcmp(argv[1], "router")) {
        if (argc < 4) {
            printf("usage: %s router <port> <host:port,host:port> [nshards]\n", argv[0]);
            return 1;
        }
        int nshards = argc >= 5 ? atoi(argv[4]) : 2;
        return run_shard_router(atoi(argv[2]), argv[3], nshards);
    }

    launch_options opts;
    if (!parse_launch_options(argc, argv, 2, &opts)) {
        print_usage(argv[0]);
        return 1;
    }

    db *d = db_open_limited(argv[1], opts.cache_pages, opts.max_cache_pages,
                            opts.max_db_pages);
    if (!d) {
        printf("cannot open %s\n", argv[1]);
        return 1;
    }
    if (opts.read_only) db_set_read_only(d, true);

    char lock_path[560];
    snprintf(lock_path, sizeof(lock_path), "%s.vacuum.lock", argv[1]);
    vacuum_daemon *vd = NULL;
    if (!opts.read_only) {
        vd = vacuum_start(&d, lock_path, stdout, 300000, 20, opts.cache_pages,
                          NULL, NULL, NULL);
        if (vd) {
            printf("background vacuum active (every 5 min, 20%% dead)\n");
        } else {
            printf("background vacuum already running for this database\n");
        }
    }

    char line[8192];
    printf("cDB ready: %s (type help)\n", argv[1]);
    while (1) {
        printf("cdb> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        if (!execute_command(&d, line, stdout)) break;
    }

    vacuum_stop(vd);
    if (bp_in_txn(d->bp)) db_rollback(d);
    if (!opts.read_only) remove(lock_path);
    db_close(d);
    return 0;
}
