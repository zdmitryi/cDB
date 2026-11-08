#include "vacuum.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct vacuum_daemon {
    db **dp;
    FILE *log;
    uint32_t interval_ms;
    uint32_t min_dead_pct;
    uint32_t cache_pages;
    volatile int stop;
    volatile int pending;
    volatile uint32_t runs;
    vacuum_lock_fn lock;
    vacuum_lock_fn unlock;
    void *lock_ctx;
    char lock_path[512];
    HANDLE lock_file;
    CRITICAL_SECTION state;
    HANDLE thread;
};
#else
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
struct vacuum_daemon {
    db **dp;
    FILE *log;
    uint32_t interval_ms;
    uint32_t min_dead_pct;
    uint32_t cache_pages;
    volatile int stop;
    volatile int pending;
    volatile uint32_t runs;
    vacuum_lock_fn lock;
    vacuum_lock_fn unlock;
    void *lock_ctx;
    char lock_path[512];
    int lock_fd;
    pthread_mutex_t state;
    pthread_t thread;
};
#endif

static void daemon_sleep(vacuum_daemon *vd, uint32_t ms) {
#ifdef _WIN32
    uint32_t waited = 0;
    while (!vd->stop && waited < ms) {
        Sleep(50);
        waited += 50;
    }
#else
    uint32_t waited = 0;
    while (!vd->stop && waited < ms) {
        usleep(50 * 1000);
        waited += 50;
    }
#endif
}

static void daemon_lock(vacuum_daemon *vd) {
#ifdef _WIN32
    EnterCriticalSection(&vd->state);
#else
    pthread_mutex_lock(&vd->state);
#endif
}

static void daemon_unlock(vacuum_daemon *vd) {
#ifdef _WIN32
    LeaveCriticalSection(&vd->state);
#else
    pthread_mutex_unlock(&vd->state);
#endif
}

static void daemon_cycle(vacuum_daemon *vd) {
    if (vd->lock) vd->lock(vd->lock_ctx);
    daemon_lock(vd);
    db *d = vd->dp ? *vd->dp : NULL;
    if (d) {
        uint32_t total = storage_doc_count(d->st);
        uint32_t live = storage_live_count(d->st);
        uint32_t dead = total > live ? total - live : 0;
        bool due = vd->pending != 0;
        if (!due && dead > 0 && total > 0) {
            uint32_t pct = (uint32_t)((uint64_t)dead * 100 / total);
            due = pct >= vd->min_dead_pct;
        }
        if (due && dead > 0) {
            if (vd->log) {
                fprintf(vd->log, "[vacuum] %u dead of %u documents, compacting\n",
                        dead, total);
                fflush(vd->log);
            }
            db *nd = db_vacuum(d, vd->cache_pages);
            if (nd) {
                *vd->dp = nd;
                vd->runs++;
                if (vd->log) {
                    fprintf(vd->log, "[vacuum] done, now %u live documents\n",
                            db_live_count(nd));
                    fflush(vd->log);
                }
            }
        }
    }
    vd->pending = 0;
    daemon_unlock(vd);
    if (vd->unlock) vd->unlock(vd->lock_ctx);
}

#ifdef _WIN32
static DWORD WINAPI daemon_main(LPVOID arg)
#else
static void *daemon_main(void *arg)
#endif
{
    vacuum_daemon *vd = (vacuum_daemon *)arg;
    while (!vd->stop) {
        daemon_sleep(vd, vd->interval_ms);
        if (vd->stop) break;
        daemon_cycle(vd);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

vacuum_daemon *vacuum_start(db **dp, const char *lock_path, FILE *log,
                            uint32_t interval_ms, uint32_t min_dead_pct,
                            uint32_t cache_pages,
                            vacuum_lock_fn lock, vacuum_lock_fn unlock,
                            void *lock_ctx) {
    if (!dp || !*dp) return NULL;
    if (!lock_path || !*lock_path) lock_path = "vacuum.lock";
    if (interval_ms == 0) interval_ms = 300000;
    if (min_dead_pct == 0) min_dead_pct = 20;

#ifdef _WIN32
    HANDLE fh = CreateFileA(lock_path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return NULL;
#else
    int lfd = open(lock_path, O_CREAT | O_RDWR, 0644);
    if (lfd < 0) return NULL;
    if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
        close(lfd);
        return NULL;
    }
#endif

    vacuum_daemon *vd = calloc(1, sizeof(vacuum_daemon));
    if (!vd) {
#ifdef _WIN32
        CloseHandle(fh);
#else
        flock(lfd, LOCK_UN);
        close(lfd);
#endif
        return NULL;
    }
    vd->dp = dp;
    vd->log = log;
    vd->interval_ms = interval_ms;
    vd->min_dead_pct = min_dead_pct;
    vd->cache_pages = cache_pages;
    vd->stop = 0;
    vd->pending = 0;
    vd->runs = 0;
    vd->lock = lock;
    vd->unlock = unlock;
    vd->lock_ctx = lock_ctx;
    snprintf(vd->lock_path, sizeof(vd->lock_path), "%s", lock_path);
#ifdef _WIN32
    vd->lock_file = fh;
#else
    vd->lock_fd = lfd;
#endif

#ifdef _WIN32
    InitializeCriticalSection(&vd->state);
    vd->thread = CreateThread(NULL, 0, daemon_main, vd, 0, NULL);
    if (!vd->thread) {
        DeleteCriticalSection(&vd->state);
        CloseHandle(vd->lock_file);
        free(vd);
        return NULL;
    }
#else
    pthread_mutex_init(&vd->state, NULL);
    if (pthread_create(&vd->thread, NULL, daemon_main, vd) != 0) {
        pthread_mutex_destroy(&vd->state);
        flock(vd->lock_fd, LOCK_UN);
        close(vd->lock_fd);
        free(vd);
        return NULL;
    }
#endif
    return vd;
}

void vacuum_stop(vacuum_daemon *vd) {
    if (!vd) return;
    vd->stop = 1;
#ifdef _WIN32
    WaitForSingleObject(vd->thread, INFINITE);
    CloseHandle(vd->thread);
    DeleteCriticalSection(&vd->state);
    CloseHandle(vd->lock_file);
#else
    pthread_join(vd->thread, NULL);
    pthread_mutex_destroy(&vd->state);
    flock(vd->lock_fd, LOCK_UN);
    close(vd->lock_fd);
#endif
    remove(vd->lock_path);
    free(vd);
}

void vacuum_trigger(vacuum_daemon *vd) {
    if (vd) vd->pending = 1;
}

uint32_t vacuum_runs(vacuum_daemon *vd) {
    return vd ? vd->runs : 0;
}
