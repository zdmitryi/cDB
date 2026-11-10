#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "executor.h"
#include "buffer_pool.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION stress_mutex;
typedef HANDLE stress_thread;
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_mutex_t stress_mutex;
typedef pthread_t stress_thread;
#endif

#define STRESS_THREADS 10
#define STRESS_OPS 10000
#define STRESS_DB "stress.db"
#define STRESS_DEADLINE_SECS 120

static stress_mutex g_lock;
static db *g_db;
static int g_failures;
static volatile int g_done;
static volatile long g_ops_done;
static volatile long g_inserts;
static volatile long g_selects;
static doc_id *g_ids;
static long g_id_count;
static long g_id_cap;

static void mutex_init(stress_mutex *m) {
#ifdef _WIN32
    InitializeCriticalSection(m);
#else
    pthread_mutex_init(m, NULL);
#endif
}

static void mutex_destroy(stress_mutex *m) {
#ifdef _WIN32
    DeleteCriticalSection(m);
#else
    pthread_mutex_destroy(m);
#endif
}

static void lock(void) {
#ifdef _WIN32
    EnterCriticalSection(&g_lock);
#else
    pthread_mutex_lock(&g_lock);
#endif
}

static void unlock(void) {
#ifdef _WIN32
    LeaveCriticalSection(&g_lock);
#else
    pthread_mutex_unlock(&g_lock);
#endif
}

static void record_id(doc_id id) {
    if (g_id_count == g_id_cap) {
        long cap = g_id_cap ? g_id_cap * 2 : 1024;
        doc_id *ids = realloc(g_ids, (size_t)cap * sizeof(doc_id));
        if (!ids) return;
        g_ids = ids;
        g_id_cap = cap;
    }
    g_ids[g_id_count++] = id;
}

static unsigned int rng_state(unsigned int seed) {
    return seed ? seed : 1u;
}

static unsigned int rng_next(unsigned int *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

#ifdef _WIN32
static DWORD WINAPI worker(LPVOID arg)
#else
static void *worker(void *arg)
#endif
{
    int idx = (int)(intptr_t)arg;
    unsigned int seed = rng_state((unsigned int)(idx + 1) * 7919u);
    char err[128];

    for (int op = 0; op < STRESS_OPS / STRESS_THREADS; op++) {
        unsigned int r = rng_next(&seed);
        bool do_insert = (r % 100) < 60;

        if (do_insert) {
            char json[160];
            snprintf(json, sizeof(json),
                     "{\"name\": \"t%d_op%d\", \"age\": %d, \"body\": \"text %u\"}",
                     idx, op, (int)(r % 5000), r % 997);
            lock();
            doc_id id = db_insert(g_db, json, err, sizeof(err));
            if (id != 0) {
                record_id(id);
                bp_flush(g_db->bp);
                g_inserts++;
            } else {
                g_failures++;
                printf("FAIL insert: %s\n", err);
            }
            unlock();
        } else {
            lock();
            long n = g_id_count;
            if (n > 0) {
                doc_id target = g_ids[rng_next(&seed) % (unsigned int)n];
                char buf[PAGE_SIZE];
                if (storage_get(g_db->st, target, buf, sizeof(buf)) != 0) {
                    g_failures++;
                    printf("FAIL read id %u\n", target);
                } else {
                    query_result probe;
                    db_condition c;
                    c.field = "age";
                    c.op = ">=";
                    c.value = "0";
                    if (db_query_conditions(g_db, &c, 1, true, false, &probe) != 0) {
                        g_failures++;
                        printf("FAIL range query\n");
                    }
                }
            } else {
                query_result res;
                db_query_all(g_db, false, &res);
            }
            g_selects++;
            unlock();
        }

        g_ops_done++;
    }
    g_done++;
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("cdb stress: %d threads, %d ops\n", STRESS_THREADS, STRESS_OPS);

    remove(STRESS_DB);
    remove(STRESS_DB ".wal");

    g_db = db_open(STRESS_DB, 32);
    if (!g_db) {
        printf("FAIL cannot open %s\n", STRESS_DB);
        return 1;
    }
    db_create_index(g_db, "age");
    mutex_init(&g_lock);

    stress_thread threads[STRESS_THREADS];
    int started = 0;
    for (int i = 0; i < STRESS_THREADS; i++) {
#ifdef _WIN32
        threads[i] = CreateThread(NULL, 0, worker, (LPVOID)(intptr_t)i, 0, NULL);
        if (threads[i]) started++;
#else
        if (pthread_create(&threads[i], NULL, worker, (void *)(intptr_t)i) == 0) {
            started++;
        }
#endif
    }

    int timed_out = 0;
    int deadline = STRESS_DEADLINE_SECS;
    const char *dl = getenv("CDB_STRESS_DEADLINE");
    if (dl && atoi(dl) > 0) deadline = atoi(dl);
    time_t begin = time(NULL);
    while (g_done < started) {
        if (time(NULL) - begin > deadline) {
            timed_out = 1;
            break;
        }
#ifdef _WIN32
        Sleep(20);
#else
        usleep(20000);
#endif
    }

    if (timed_out) {
        printf("FAIL deadlock: %d/%d threads finished, %ld ops done\n",
               g_done, started, g_ops_done);
        printf("stress FAILED\n");
        return 1;
    }

    for (int i = 0; i < started; i++) {
#ifdef _WIN32
        WaitForSingleObject(threads[i], INFINITE);
        CloseHandle(threads[i]);
#else
        pthread_join(threads[i], NULL);
#endif
    }

    printf("ops: %ld, inserts: %ld, selects: %ld\n",
           g_ops_done, g_inserts, g_selects);

    if (g_ops_done != STRESS_OPS) {
        printf("FAIL expected %d ops, saw %ld\n", STRESS_OPS, g_ops_done);
        g_failures++;
    }
    if (g_failures != 0) {
        printf("stress FAILED with %d failures\n", g_failures);
        return 1;
    }

    query_result total;
    db_query_all(g_db, false, &total);
    if ((long)total.matched != g_inserts) {
        printf("FAIL data loss: inserted %ld, live %u\n",
               g_inserts, total.matched);
        return 1;
    }
    printf("live documents: %u (matches inserts)\n", total.matched);

    long missing = 0;
    for (long i = 0; i < g_id_count; i++) {
        char buf[PAGE_SIZE];
        if (storage_get(g_db->st, g_ids[i], buf, sizeof(buf)) != 0) missing++;
    }
    if (missing != 0) {
        printf("FAIL %ld recorded documents are gone\n", missing);
        return 1;
    }
    printf("verified %ld document ids\n", g_id_count);

    mutex_destroy(&g_lock);
    free(g_ids);
    db_close(g_db);

    remove(STRESS_DB);
    remove(STRESS_DB ".wal");

    printf("stress passed\n");
    return 0;
}
