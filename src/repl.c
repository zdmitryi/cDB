#include "repl.h"
#include "buffer_pool.h"
#include "pager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET repl_sock;
#define REPL_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
typedef int repl_sock;
#define REPL_INVALID (-1)
#endif

#define REPL_MAGIC "CDBREP1\n"
#define REPL_MAGIC_LEN 8
#define REPL_MSG_SNAPSHOT 0x534E4150u
#define REPL_MSG_PAGE 0x50414745u
#define REPL_MSG_END 0x454E4421u

typedef struct repl_client {
    repl_sock sock;
    struct repl_client *next;
} repl_client;

#ifdef _WIN32
typedef CRITICAL_SECTION repl_mutex;
#else
typedef pthread_mutex_t repl_mutex;
#endif

struct repl {
    db *d;
    int port;
    repl_client *clients;
    repl_mutex lock;
    uint32_t active;
    uint64_t pages_sent;
    volatile int stop;
#ifdef _WIN32
    HANDLE thread;
    SOCKET listener;
#else
    pthread_t thread;
    int listener;
#endif
    bool thread_started;
};

static int repl_sock_send(repl_sock s, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, p + sent, (int)(len - sent), 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int repl_sock_recv(repl_sock s, void *buf, size_t len) {
    char *p = (char *)buf;
    size_t got = 0;
    while (got < len) {
        int n = recv(s, p + got, (int)(len - got), 0);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static void repl_lock_enter(repl *r) {
#ifdef _WIN32
    EnterCriticalSection(&r->lock);
#else
    pthread_mutex_lock(&r->lock);
#endif
}

static void repl_lock_leave(repl *r) {
#ifdef _WIN32
    LeaveCriticalSection(&r->lock);
#else
    pthread_mutex_unlock(&r->lock);
#endif
}

static void repl_sock_close(repl_sock s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static void repl_sock_wake(repl_sock s) {
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
}

static int repl_sock_startup(void) {
#ifdef _WIN32
    static bool started = false;
    if (started) return 0;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
    started = true;
#endif
    return 0;
}

static void repl_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

static void repl_sock_timeouts(repl_sock s, int seconds) {
#ifdef _WIN32
    DWORD tv = (DWORD)seconds * 1000u;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

static void client_free(repl_client *c) {
    if (!c) return;
    repl_sock_close(c->sock);
    free(c);
}

static void repl_clear_clients(repl *r) {
    repl_lock_enter(r);
    repl_client *c = r->clients;
    while (c) {
        repl_client *next = c->next;
        client_free(c);
        c = next;
    }
    r->clients = NULL;
    r->active = 0;
    repl_lock_leave(r);
}

static void repl_send_snapshot_locked(repl *r, repl_client *c) {
    uint32_t msg = REPL_MSG_SNAPSHOT;
    if (repl_sock_send(c->sock, &msg, sizeof(msg)) != 0) return;

    uint32_t used = pager_used_pages(r->d->pg);
    if (repl_sock_send(c->sock, &used, sizeof(used)) != 0) return;
    for (uint32_t i = 0; i < used; i++) {
        page_id id = i;
        const uint8_t *page = r->d->pg->base + (size_t)i * PAGE_SIZE;
        if (repl_sock_send(c->sock, &id, sizeof(id)) != 0) return;
        if (repl_sock_send(c->sock, page, PAGE_SIZE) != 0) return;
        r->pages_sent++;
    }
    msg = REPL_MSG_END;
    repl_sock_send(c->sock, &msg, sizeof(msg));
}

static void master_page_hook(void *ctx, const page_id *pages,
                             uint8_t *const *images, int count) {
    repl *r = (repl *)ctx;
    if (!r || count <= 0) return;

    repl_lock_enter(r);
    if (!r->clients) {
        repl_lock_leave(r);
        return;
    }
    for (int i = 0; i < count; i++) {
        uint32_t msg = REPL_MSG_PAGE;
        repl_client *prev = NULL;
        repl_client *c = r->clients;
        while (c) {
            repl_client *next = c->next;
            int failed = repl_sock_send(c->sock, &msg, sizeof(msg)) != 0 ||
                         repl_sock_send(c->sock, &pages[i], sizeof(page_id)) != 0 ||
                         repl_sock_send(c->sock, images[i], PAGE_SIZE) != 0;
            if (failed) {
                if (prev) prev->next = next;
                else r->clients = next;
                client_free(c);
                r->active--;
            } else {
                prev = c;
                r->pages_sent++;
            }
            c = next;
        }
    }
    repl_lock_leave(r);
}

#ifdef _WIN32
static DWORD WINAPI repl_accept_thread(LPVOID arg)
#else
static void *repl_accept_thread(void *arg)
#endif
{
    repl *r = (repl *)arg;
    while (!r->stop) {
        struct sockaddr_in addr;
#ifdef _WIN32
        int alen = (int)sizeof(addr);
#else
        socklen_t alen = (socklen_t)sizeof(addr);
#endif
        repl_sock s = accept(r->listener, (struct sockaddr *)&addr, &alen);
        if (s == REPL_INVALID) break;

        repl_client *c = calloc(1, sizeof(repl_client));
        if (!c) {
            repl_sock_close(s);
            continue;
        }
        c->sock = s;
        repl_sock_timeouts(s, 10);

        if (repl_sock_send(s, REPL_MAGIC, REPL_MAGIC_LEN) != 0) {
            client_free(c);
            continue;
        }

        repl_lock_enter(r);
        repl_send_snapshot_locked(r, c);
        c->next = r->clients;
        r->clients = c;
        r->active++;
        repl_lock_leave(r);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

repl *repl_master_start(db *d, int port, char *err, size_t err_len) {
    if (!d || port <= 0 || port > 65535) {
        if (err && err_len) snprintf(err, err_len, "invalid replication arguments");
        return NULL;
    }
    if (repl_sock_startup() != 0) {
        if (err && err_len) snprintf(err, err_len, "socket startup failed");
        return NULL;
    }
    repl *r = calloc(1, sizeof(repl));
    if (!r) {
        if (err && err_len) snprintf(err, err_len, "out of memory");
        return NULL;
    }
    r->d = d;
    r->port = port;
    r->listener = REPL_INVALID;
#ifdef _WIN32
    InitializeCriticalSection(&r->lock);
#else
    pthread_mutex_init(&r->lock, NULL);
#endif

    r->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (r->listener == REPL_INVALID) {
        if (err && err_len) snprintf(err, err_len, "cannot create replication socket");
        repl_master_stop(r);
        return NULL;
    }
    int yes = 1;
    setsockopt(r->listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)port);
    if (bind(r->listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(r->listener, 8) != 0) {
        if (err && err_len) snprintf(err, err_len, "cannot bind replication port %d", port);
        repl_master_stop(r);
        return NULL;
    }

    bp_set_replica(d->bp, master_page_hook, r);

#ifdef _WIN32
    r->thread = CreateThread(NULL, 0, repl_accept_thread, r, 0, NULL);
    r->thread_started = r->thread != NULL;
#else
    r->thread_started = pthread_create(&r->thread, NULL, repl_accept_thread, r) == 0;
#endif
    if (!r->thread_started) {
        if (err && err_len) snprintf(err, err_len, "cannot start replication thread");
        repl_master_stop(r);
        return NULL;
    }
    return r;
}

void repl_master_stop(repl *r) {
    if (!r) return;
    r->stop = 1;
    if (r->d && r->d->bp) bp_set_replica(r->d->bp, NULL, NULL);
    if (r->listener != REPL_INVALID) {
        repl_sock_wake(r->listener);
        repl_sock_close(r->listener);
    }
    if (r->thread_started) {
#ifdef _WIN32
        WaitForSingleObject(r->thread, INFINITE);
        CloseHandle(r->thread);
#else
        pthread_join(r->thread, NULL);
#endif
    }
    repl_clear_clients(r);
#ifdef _WIN32
    DeleteCriticalSection(&r->lock);
#else
    pthread_mutex_destroy(&r->lock);
#endif
    free(r);
}

uint32_t repl_master_clients(repl *r) {
    if (!r) return 0;
    repl_lock_enter(r);
    uint32_t n = r->active;
    repl_lock_leave(r);
    return n;
}

uint64_t repl_master_pages(repl *r) {
    if (!r) return 0;
    repl_lock_enter(r);
    uint64_t n = r->pages_sent;
    repl_lock_leave(r);
    return n;
}

struct repl_slave {
    db *d;
    repl_sock sock;
    volatile int stop;
    volatile int connected;
    volatile uint64_t pages_applied;
    repl_lock_fn ext_lock;
    repl_lock_fn ext_unlock;
    void *ext_ctx;
#ifdef _WIN32
    HANDLE thread;
#else
    pthread_t thread;
#endif
    bool thread_started;
};

static void slave_apply(repl_slave *rs, page_id id, const uint8_t *data) {
    if (rs->ext_lock) rs->ext_lock(rs->ext_ctx);
    bp_apply_page(rs->d->bp, id, data);
    storage_invalidate(rs->d->st);
    rs->pages_applied++;
    if (rs->ext_unlock) rs->ext_unlock(rs->ext_ctx);
}

static void slave_loop(repl_slave *rs) {
    repl_sock s = rs->sock;
    char magic[REPL_MAGIC_LEN];
    if (repl_sock_recv(s, magic, REPL_MAGIC_LEN) != 0) return;
    if (memcmp(magic, REPL_MAGIC, REPL_MAGIC_LEN) != 0) return;
    rs->connected = 1;

    while (!rs->stop) {
        uint32_t msg = 0;
        if (repl_sock_recv(s, &msg, sizeof(msg)) != 0) break;

        if (msg == REPL_MSG_SNAPSHOT) {
            uint32_t used = 0;
            if (repl_sock_recv(s, &used, sizeof(used)) != 0) break;
            if (used == 0 || used > 10000000u) break;
            for (uint32_t i = 0; i < used; i++) {
                page_id id = 0;
                uint8_t data[PAGE_SIZE];
                if (repl_sock_recv(s, &id, sizeof(id)) != 0) break;
                if (repl_sock_recv(s, data, PAGE_SIZE) != 0) break;
                slave_apply(rs, id, data);
            }
        } else if (msg == REPL_MSG_PAGE) {
            page_id id = 0;
            uint8_t data[PAGE_SIZE];
            if (repl_sock_recv(s, &id, sizeof(id)) != 0) break;
            if (repl_sock_recv(s, data, PAGE_SIZE) != 0) break;
            slave_apply(rs, id, data);
        } else if (msg == REPL_MSG_END) {
            continue;
        } else {
            break;
        }
    }
    rs->connected = 0;
}

#ifdef _WIN32
static DWORD WINAPI slave_thread_win(LPVOID arg)
#else
static void *slave_thread_posix(void *arg)
#endif
{
    slave_loop((repl_slave *)arg);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

repl_slave *repl_slave_start(db *d, const char *host, int port,
                             repl_lock_fn lock, repl_lock_fn unlock,
                             void *lock_ctx, char *err, size_t err_len) {
    if (!d || !host || port <= 0 || port > 65535) {
        if (err && err_len) snprintf(err, err_len, "invalid slave arguments");
        return NULL;
    }
    if (repl_sock_startup() != 0) {
        if (err && err_len) snprintf(err, err_len, "socket startup failed");
        return NULL;
    }
    repl_slave *rs = calloc(1, sizeof(repl_slave));
    if (!rs) {
        if (err && err_len) snprintf(err, err_len, "out of memory");
        return NULL;
    }
    rs->d = d;
    rs->ext_lock = lock;
    rs->ext_unlock = unlock;
    rs->ext_ctx = lock_ctx;

    rs->sock = socket(AF_INET, SOCK_STREAM, 0);
    if (rs->sock == REPL_INVALID) {
        if (err && err_len) snprintf(err, err_len, "cannot create slave socket");
        free(rs);
        return NULL;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        struct addrinfo hints;
        struct addrinfo *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
            if (err && err_len) snprintf(err, err_len, "invalid master address %s", host);
            repl_sock_close(rs->sock);
            free(rs);
            return NULL;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    int connected = 0;
    for (int attempt = 0; attempt < 30 && !connected; attempt++) {
        if (connect(rs->sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            connected = 1;
            break;
        }
        repl_sock_close(rs->sock);
        repl_sleep_ms(1000);
        rs->sock = socket(AF_INET, SOCK_STREAM, 0);
        if (rs->sock == REPL_INVALID) break;
    }
    if (!connected) {
        if (err && err_len) snprintf(err, err_len, "cannot connect to master %s:%d", host, port);
        if (rs->sock != REPL_INVALID) repl_sock_close(rs->sock);
        free(rs);
        return NULL;
    }

#ifdef _WIN32
    rs->thread = CreateThread(NULL, 0, slave_thread_win, rs, 0, NULL);
    rs->thread_started = rs->thread != NULL;
#else
    rs->thread_started = pthread_create(&rs->thread, NULL, slave_thread_posix, rs) == 0;
#endif
    return rs;
}

void repl_slave_stop(repl_slave *rs) {
    if (!rs) return;
    rs->stop = 1;
    if (rs->sock != REPL_INVALID) {
        repl_sock_wake(rs->sock);
        repl_sock_close(rs->sock);
    }
    if (rs->thread_started) {
#ifdef _WIN32
        WaitForSingleObject(rs->thread, INFINITE);
        CloseHandle(rs->thread);
#else
        pthread_join(rs->thread, NULL);
#endif
    }
    free(rs);
}

uint64_t repl_slave_pages(repl_slave *rs) {
    return rs ? rs->pages_applied : 0;
}

bool repl_slave_connected(repl_slave *rs) {
    return rs && rs->connected;
}

int repl_slave_sync(repl_slave *rs) {
    if (!rs) return -1;
    return 0;
}
