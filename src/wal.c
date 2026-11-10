#include "wal.h"
#include "compress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#include <pthread.h>
#endif

#define WAL_MAGIC "CDBWAL2\n"
#define WAL_MAGIC_LEN 8
#define WAL_COMMIT_PAGE 0xFFFFFFFFu
#define WAL_PAGE_RAW 0u
#define WAL_PAGE_RLE 1u

#define WAL_QUEUE_MAX 4096

typedef struct {
    page_id page;
    uint8_t *data;
} wal_item;

#ifdef _WIN32
typedef CRITICAL_SECTION wal_mutex;
typedef CONDITION_VARIABLE wal_cond;
typedef HANDLE wal_thread;
#else
typedef pthread_mutex_t wal_mutex;
typedef pthread_cond_t wal_cond;
typedef pthread_t wal_thread;
#endif

struct wal {
    char path[560];
    FILE *fp;
    bool records;

    wal_mode mode;
    wal_item queue[WAL_QUEUE_MAX];
    int qhead;
    int qtail;
    int qcount;
    bool stop;
    bool flush_requested;
    uint64_t group_commits;
    uint64_t written_batches;
    wal_mutex lock;
    wal_cond work;
    wal_cond drained;
    bool sync_done;
    wal_thread thread;
    bool thread_started;
};

static uint32_t wal_checksum(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static int wal_write_header(FILE *fp) {
    if (fwrite(WAL_MAGIC, 1, WAL_MAGIC_LEN, fp) != WAL_MAGIC_LEN) return -1;
    return 0;
}

static void wal_lock_init(wal *w) {
#ifdef _WIN32
    InitializeCriticalSection(&w->lock);
    InitializeConditionVariable(&w->work);
    InitializeConditionVariable(&w->drained);
#else
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->work, NULL);
    pthread_cond_init(&w->drained, NULL);
#endif
}

static void wal_lock_destroy(wal *w) {
#ifdef _WIN32
    DeleteCriticalSection(&w->lock);
#else
    pthread_mutex_destroy(&w->lock);
    pthread_cond_destroy(&w->work);
    pthread_cond_destroy(&w->drained);
#endif
}

static void wal_lock(wal *w) {
#ifdef _WIN32
    EnterCriticalSection(&w->lock);
#else
    pthread_mutex_lock(&w->lock);
#endif
}

static void wal_unlock(wal *w) {
#ifdef _WIN32
    LeaveCriticalSection(&w->lock);
#else
    pthread_mutex_unlock(&w->lock);
#endif
}

static void wal_signal(wal *w, wal_cond *c) {
    (void)w;
#ifdef _WIN32
    WakeConditionVariable(c);
#else
    pthread_cond_signal(c);
#endif
}

static void wal_wait(wal *w, wal_cond *c) {
#ifdef _WIN32
    SleepConditionVariableCS(c, &w->lock, INFINITE);
#else
    pthread_cond_wait(c, &w->lock);
#endif
}

static void wal_broadcast(wal *w, wal_cond *c) {
    (void)w;
#ifdef _WIN32
    WakeAllConditionVariable(c);
#else
    pthread_cond_broadcast(c);
#endif
}

static int wal_write_items(wal *w, wal_item *items, int count) {
    if (!w || !w->fp || count <= 0) return 0;
    if (fseek(w->fp, 0, SEEK_END) != 0) return -1;

    uint8_t *packed = malloc(rle_bound(PAGE_SIZE));
    if (!packed) return -1;

    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        uint32_t page = items[i].page;
        uint32_t crc = wal_checksum(items[i].data, PAGE_SIZE);
        if (fwrite(&page, sizeof(page), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(&crc, sizeof(crc), 1, w->fp) != 1) { ok = false; break; }

        size_t packed_len = rle_compress(items[i].data, PAGE_SIZE, packed,
                                         rle_bound(PAGE_SIZE));
        uint32_t kind = WAL_PAGE_RAW;
        const uint8_t *payload = items[i].data;
        uint32_t payload_len = PAGE_SIZE;

        if (packed_len > 0 && packed_len < PAGE_SIZE) {
            kind = WAL_PAGE_RLE;
            payload = packed;
            payload_len = (uint32_t)packed_len;
        }

        if (fwrite(&kind, sizeof(kind), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(&payload_len, sizeof(payload_len), 1, w->fp) != 1) { ok = false; break; }
        if (fwrite(payload, 1, payload_len, w->fp) != payload_len) { ok = false; break; }
    }
    free(packed);
    if (!ok) return -1;

    uint32_t commit = WAL_COMMIT_PAGE;
    uint32_t zero = 0;
    if (fwrite(&commit, sizeof(commit), 1, w->fp) != 1) return -1;
    if (fwrite(&zero, sizeof(zero), 1, w->fp) != 1) return -1;
    if (fflush(w->fp) != 0) return -1;
#ifdef _WIN32
    _commit(_fileno(w->fp));
#else
    fsync(fileno(w->fp));
#endif
    w->records = true;
    return 0;
}

static int wal_drain_locked(wal *w) {
    if (!w || !w->fp || w->qcount == 0) return 0;
    wal_item batch[256];
    int total = 0;
    while (w->qcount > 0) {
        int take = w->qcount > 256 ? 256 : w->qcount;
        int k = 0;
        for (int i = 0; i < take; i++) {
            batch[k++] = w->queue[w->qhead];
            w->qhead = (w->qhead + 1) % WAL_QUEUE_MAX;
            w->qcount--;
        }
        wal_write_items(w, batch, k);
        for (int i = 0; i < k; i++) free(batch[i].data);
        total += k;
        w->written_batches++;
        w->group_commits++;
    }
    return total;
}

static void wal_worker_body(wal *w) {
    wal_lock(w);
    for (;;) {
        while (!w->stop && w->qcount == 0) {
            wal_wait(w, &w->work);
        }
        if (w->qcount > 0) {
            wal_drain_locked(w);
            w->sync_done = true;
            wal_broadcast(w, &w->drained);
        }
        if (w->stop) break;
    }
    wal_unlock(w);
}

#ifdef _WIN32
static DWORD WINAPI wal_worker_win(LPVOID arg) {
    wal_worker_body((wal *)arg);
    return 0;
}
#else
static void *wal_worker_posix(void *arg) {
    wal_worker_body((wal *)arg);
    return NULL;
}
#endif

static void wal_start_worker(wal *w) {
#ifdef _WIN32
    w->thread = CreateThread(NULL, 0, wal_worker_win, w, 0, NULL);
    w->thread_started = w->thread != NULL;
#else
    w->thread_started = pthread_create(&w->thread, NULL, wal_worker_posix, w) == 0;
#endif
}

wal *wal_open(const char *db_path) {
    if (!db_path) return NULL;
    wal *w = calloc(1, sizeof(wal));
    if (!w) return NULL;
    snprintf(w->path, sizeof(w->path), "%s.wal", db_path);

    FILE *fp = fopen(w->path, "r+b");
    if (!fp) {
        fp = fopen(w->path, "w+b");
        if (!fp) {
            free(w);
            return NULL;
        }
        if (wal_write_header(fp) < 0) {
            fclose(fp);
            free(w);
            return NULL;
        }
        fflush(fp);
    } else {
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            free(w);
            return NULL;
        }
        long size = ftell(fp);
        if (size < WAL_MAGIC_LEN) {
            if (fseek(fp, 0, SEEK_SET) != 0 ||
                wal_write_header(fp) < 0) {
                fclose(fp);
                free(w);
                return NULL;
            }
            fflush(fp);
        } else {
            w->records = size > WAL_MAGIC_LEN;
        }
    }
    w->fp = fp;
    w->mode = WAL_MODE_SYNC;
    wal_lock_init(w);
    return w;
}

void wal_close(wal *w) {
    if (!w) return;
    if (w->thread_started) {
        wal_lock(w);
        w->stop = true;
        wal_broadcast(w, &w->work);
        wal_unlock(w);
#ifdef _WIN32
        WaitForSingleObject(w->thread, INFINITE);
        CloseHandle(w->thread);
#else
        pthread_join(w->thread, NULL);
#endif
    }
    wal_lock_destroy(w);
    if (w->fp) fclose(w->fp);
    for (int i = 0; i < w->qcount; i++) {
        free(w->queue[(w->qhead + i) % WAL_QUEUE_MAX].data);
    }
    free(w);
}

void wal_set_mode(wal *w, wal_mode mode) {
    if (!w) return;
    wal_lock(w);
    w->mode = mode;
    if (mode != WAL_MODE_SYNC && !w->thread_started) {
        w->stop = false;
        w->qhead = 0;
        w->qtail = 0;
        w->qcount = 0;
        wal_start_worker(w);
    }
    wal_unlock(w);
}

wal_mode wal_get_mode(wal *w) {
    if (!w) return WAL_MODE_SYNC;
    wal_lock(w);
    wal_mode m = w->mode;
    wal_unlock(w);
    return m;
}

static int wal_enqueue(wal *w, const page_id *pages, uint8_t *const *images,
                       int count, bool wait_sync) {
    uint8_t *copies[256];
    int copied = 0;
    int rc = 0;

    wal_lock(w);
    for (int i = 0; i < count; i++) {
        if (w->qcount >= WAL_QUEUE_MAX) {
            wal_drain_locked(w);
        }
        if (w->qcount >= WAL_QUEUE_MAX) {
            rc = -1;
            break;
        }
        uint8_t *data = malloc(PAGE_SIZE);
        if (!data) {
            rc = -1;
            break;
        }
        memcpy(data, images[i], PAGE_SIZE);
        copies[copied++] = data;
        int t = w->qtail;
        w->queue[t].page = pages[i];
        w->queue[t].data = data;
        w->qtail = (t + 1) % WAL_QUEUE_MAX;
        w->qcount++;
    }
    if (rc == 0) {
        w->sync_done = false;
        wal_signal(w, &w->work);
        if (wait_sync && w->mode == WAL_MODE_GROUP) {
            while (!w->sync_done && w->qcount > 0) {
                wal_wait(w, &w->drained);
            }
        }
    } else {
        for (int i = 0; i < copied; i++) free(copies[i]);
    }
    wal_unlock(w);
    return rc;
}

int wal_log(wal *w, const page_id *pages, uint8_t *const *images, int count) {
    if (!w || !w->fp || count <= 0) return 0;

    wal_mode mode;
    wal_lock(w);
    mode = w->mode;
    bool started = w->thread_started;
    wal_unlock(w);

    if (mode != WAL_MODE_SYNC && started) {
        return wal_enqueue(w, pages, images, count, mode == WAL_MODE_GROUP);
    }

    wal_item items[256];
    int written = 0;
    int rc = 0;
    for (int i = 0; i < count; i++) {
        items[written].page = pages[i];
        items[written].data = images[i];
        written++;
        if (written == 256 || i == count - 1) {
            if (wal_write_items(w, items, written) != 0) {
                rc = -1;
                break;
            }
            written = 0;
        }
    }
    return rc;
}

int wal_sync(wal *w) {
    if (!w) return -1;
    wal_lock(w);
    int rc = wal_drain_locked(w);
    wal_unlock(w);
    return rc;
}

int wal_clear(wal *w) {
    if (!w) return -1;
    wal_lock(w);
    int pending = wal_drain_locked(w);
    (void)pending;
    if (w->fp) {
        fclose(w->fp);
        w->fp = NULL;
    }
    FILE *fp = fopen(w->path, "w+b");
    if (!fp) {
        wal_unlock(w);
        return -1;
    }
    if (wal_write_header(fp) < 0) {
        fclose(fp);
        wal_unlock(w);
        return -1;
    }
    fflush(fp);
    w->fp = fp;
    w->records = false;
    wal_unlock(w);
    return 0;
}

bool wal_has_records(wal *w) {
    if (!w) return false;
    bool r = w->records;
    return r;
}

uint64_t wal_group_commits(wal *w) {
    if (!w) return 0;
    wal_lock(w);
    uint64_t n = w->group_commits;
    wal_unlock(w);
    return n;
}

uint64_t wal_pending_writes(wal *w) {
    if (!w) return 0;
    wal_lock(w);
    uint64_t n = (uint64_t)w->qcount;
    wal_unlock(w);
    return n;
}

static int wal_apply(pager *pg, wal_item *list, int n) {
    for (int i = 0; i < n; i++) {
        uint8_t *dst = pager_get_page(pg, list[i].page);
        if (!dst) continue;
        if (list[i].page == 0) {
            uint32_t used = ((page0_header *)dst)->used_pages;
            memcpy(dst, list[i].data, PAGE_SIZE);
            ((page0_header *)dst)->used_pages = used;
        } else {
            memcpy(dst, list[i].data, PAGE_SIZE);
        }
    }
    pager_flush(pg);
    return 0;
}

int wal_recover(wal *w, pager *pg) {
    if (!w || !pg || !w->fp) return -1;
    fflush(w->fp);
    if (fseek(w->fp, 0, SEEK_SET) != 0) return -1;

    char magic[WAL_MAGIC_LEN];
    if (fread(magic, 1, WAL_MAGIC_LEN, w->fp) != WAL_MAGIC_LEN) {
        wal_clear(w);
        return 0;
    }
    if (memcmp(magic, WAL_MAGIC, WAL_MAGIC_LEN) != 0) {
        wal_clear(w);
        return 0;
    }

    wal_item *pending = NULL;
    int n = 0;
    int cap = 0;
    int applied = 0;
    page_id max_page = 0;

    for (;;) {
        uint32_t page = 0;
        uint32_t crc = 0;
        if (fread(&page, sizeof(page), 1, w->fp) != 1) break;
        if (fread(&crc, sizeof(crc), 1, w->fp) != 1) break;
        if (page == WAL_COMMIT_PAGE) {
            if (n > 0) {
                wal_apply(pg, pending, n);
                applied += n;
                for (int i = 0; i < n; i++) free(pending[i].data);
                n = 0;
            }
            continue;
        }
        uint32_t kind = 0;
        uint32_t payload_len = 0;
        if (fread(&kind, sizeof(kind), 1, w->fp) != 1) break;
        if (fread(&payload_len, sizeof(payload_len), 1, w->fp) != 1) break;
        if (payload_len == 0 || payload_len > PAGE_SIZE) break;

        uint8_t payload[PAGE_SIZE];
        if (fread(payload, 1, payload_len, w->fp) != payload_len) break;

        uint8_t data[PAGE_SIZE];
        if (kind == WAL_PAGE_RLE) {
            if (rle_decompress(payload, payload_len, data, PAGE_SIZE) != PAGE_SIZE) break;
        } else if (kind == WAL_PAGE_RAW && payload_len == PAGE_SIZE) {
            memcpy(data, payload, PAGE_SIZE);
        } else {
            break;
        }
        if (wal_checksum(data, PAGE_SIZE) != crc) break;
        if (page > max_page) max_page = page;
        if (n == cap) {
            int nc = cap ? cap * 2 : 16;
            wal_item *np = realloc(pending, (size_t)nc * sizeof(wal_item));
            if (!np) break;
            pending = np;
            cap = nc;
        }
        pending[n].page = page;
        pending[n].data = malloc(PAGE_SIZE);
        if (!pending[n].data) break;
        memcpy(pending[n].data, data, PAGE_SIZE);
        n++;
    }

    for (int i = 0; i < n; i++) free(pending[i].data);
    free(pending);

    if (max_page > 0) {
        page0_header *hdr = (page0_header *)pager_get_page(pg, 0);
        if (hdr && hdr->used_pages <= max_page) {
            hdr->used_pages = max_page + 1;
            pager_flush(pg);
        }
    }

    wal_clear(w);
    return applied;
}
