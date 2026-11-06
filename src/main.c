#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "executor.h"
#include "commands.h"
#include "server.h"

static void print_usage(const char *prog) {
    printf("usage:\n");
    printf("  %s <db-file>              interactive shell\n", prog);
    printf("  %s bench                  run benchmarks\n", prog);
    printf("  %s server <port> [db]     start tcp server\n", prog);
    printf("  %s client <ip> <port>     connect to server\n", prog);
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
        return run_server(path, port, 64);
    }
    if (!strcmp(argv[1], "client")) {
        if (argc < 4) {
            print_usage(argv[0]);
            return 1;
        }
        return run_client(argv[2], atoi(argv[3]));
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
        if (!execute_command(&d, line, stdout)) break;
    }

    if (bp_in_txn(d->bp)) db_rollback(d);
    db_close(d);
    return 0;
}
