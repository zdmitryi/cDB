#include "server.h"
#include "commands.h"
#include "vacuum.h"
#include "repl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <pthread.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#endif

typedef struct {
    sock_t sock;
    char buf[4096];
    size_t pos;
    size_t len;
} conn;

static db *g_db = NULL;

#ifdef _WIN32
static CRITICAL_SECTION g_cmd_lock;
static void cmd_lock_init(void) { InitializeCriticalSection(&g_cmd_lock); }
static void cmd_lock_enter(void) { EnterCriticalSection(&g_cmd_lock); }
static void cmd_lock_leave(void) { LeaveCriticalSection(&g_cmd_lock); }
#else
static pthread_mutex_t g_cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static void cmd_lock_init(void) {}
static void cmd_lock_enter(void) { pthread_mutex_lock(&g_cmd_lock); }
static void cmd_lock_leave(void) { pthread_mutex_unlock(&g_cmd_lock); }
#endif

static void vacuum_lock(void *ctx) {
    (void)ctx;
    cmd_lock_enter();
}

static void vacuum_unlock(void *ctx) {
    (void)ctx;
    cmd_lock_leave();
}

static int sock_startup(void) {
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
#else
    return 0;
#endif
}

static void sock_cleanup(void) {
#ifdef _WIN32
    WSACleanup();
#endif
}

static void sock_close(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static int send_all(sock_t s, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int conn_fill(conn *c) {
    if (c->pos < c->len) return 0;
    int n = recv(c->sock, c->buf, (int)sizeof(c->buf), 0);
    if (n <= 0) return -1;
    c->pos = 0;
    c->len = (size_t)n;
    return 0;
}

static int conn_getline(conn *c, char *out, size_t out_size) {
    size_t n = 0;
    for (;;) {
        if (conn_fill(c) != 0) return -1;
        char ch = c->buf[c->pos++];
        if (ch == '\n') break;
        if (ch == '\r') continue;
        if (n + 1 < out_size) out[n++] = ch;
    }
    out[n] = '\0';
    return 0;
}

static int conn_read_exact(conn *c, char *out, size_t len) {
    size_t got = 0;
    while (got < len) {
        if (conn_fill(c) != 0) return -1;
        size_t avail = c->len - c->pos;
        size_t take = avail < (len - got) ? avail : (len - got);
        memcpy(out + got, c->buf + c->pos, take);
        c->pos += take;
        got += take;
    }
    return 0;
}

static int send_response(sock_t s, FILE *tmp) {
    if (fflush(tmp) != 0) return -1;
    long size = ftell(tmp);
    if (size < 0) return -1;
    rewind(tmp);

    char header[32];
    int hl = snprintf(header, sizeof(header), "%ld\n", size);
    if (hl <= 0 || send_all(s, header, (size_t)hl) != 0) return -1;
    if (size == 0) return 0;

    char *data = malloc((size_t)size);
    if (!data) return -1;
    size_t got = fread(data, 1, (size_t)size, tmp);
    int rc = got == (size_t)size ? send_all(s, data, got) : -1;
    free(data);
    return rc;
}

static int handle_client(sock_t sock) {
    conn c;
    memset(&c, 0, sizeof(c));
    c.sock = sock;

    char line[8192];
    for (;;) {
        if (conn_getline(&c, line, sizeof(line)) != 0) break;

        FILE *tmp = tmpfile();
        if (!tmp) break;

        cmd_lock_enter();
        db_set_output(tmp);
        int rc = execute_command(&g_db, line, tmp);
        cmd_lock_leave();

        if (rc == 0) fputs("bye\n", tmp);
        int bad = send_response(sock, tmp) != 0;
        fclose(tmp);
        if (bad || rc == 0) break;
    }
    return 0;
}

#ifdef _WIN32
static DWORD WINAPI client_thread(LPVOID arg)
#else
static void *client_thread(void *arg)
#endif
{
    sock_t sock = (sock_t)(intptr_t)arg;
    handle_client(sock);
    sock_close(sock);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

int run_server(const char *db_path, int port, uint32_t cache_pages) {
    return run_server_ex(db_path, port, cache_pages, CDB_DEFAULT_MAX_CACHE,
                         CDB_DEFAULT_MAX_DB_PAGES, false);
}

static volatile int g_server_stop = 0;

static int serve_loop(sock_t listener) {
    for (;;) {
        if (g_server_stop) break;
        sock_t client = accept(listener, NULL, NULL);
        if (client == SOCK_INVALID) {
            if (g_server_stop) break;
            continue;
        }
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, client_thread, (LPVOID)(intptr_t)client, 0, NULL);
        if (th) CloseHandle(th);
        else sock_close(client);
#else
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(intptr_t)client) == 0) {
            pthread_detach(th);
        } else {
            sock_close(client);
        }
#endif
    }
    return 0;
}

static sock_t open_listener(int port) {
    sock_t listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == SOCK_INVALID) return SOCK_INVALID;
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)port);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listener, 16) != 0) {
        sock_close(listener);
        return SOCK_INVALID;
    }
    return listener;
}

int run_server_ex(const char *db_path, int port, uint32_t cache_pages,
                  uint32_t max_cache_pages, uint32_t max_db_pages,
                  bool read_only) {
    if (!db_path || port <= 0 || port > 65535) {
        printf("invalid server arguments\n");
        return 1;
    }
    if (sock_startup() != 0) {
        printf("socket startup failed\n");
        return 1;
    }

    g_db = db_open_limited(db_path, cache_pages, max_cache_pages, max_db_pages);
    if (!g_db) {
        printf("cannot open %s\n", db_path);
        sock_cleanup();
        return 1;
    }
    if (read_only) db_set_read_only(g_db, true);
    cmd_lock_init();

    char lock_path[560];
    snprintf(lock_path, sizeof(lock_path), "%s.vacuum.lock", db_path);
    vacuum_daemon *vd = NULL;
    if (!read_only) {
        vd = vacuum_start(&g_db, lock_path, stdout, 300000, 20, cache_pages,
                          vacuum_lock, vacuum_unlock, NULL);
        if (vd) {
            printf("background vacuum active (every 5 min, 20%% dead)\n");
        } else {
            printf("background vacuum already running for this database\n");
        }
    }

    sock_t listener = open_listener(port);
    if (listener == SOCK_INVALID) {
        printf("cannot bind port %d\n", port);
        vacuum_stop(vd);
        if (!read_only) remove(lock_path);
        db_close(g_db);
        sock_cleanup();
        return 1;
    }

    printf("cDB server listening on port %d (%s)\n", port, db_path);
    fflush(stdout);
    serve_loop(listener);

    sock_close(listener);
    vacuum_stop(vd);
    if (!read_only) remove(lock_path);
    db_close(g_db);
    sock_cleanup();
    return 0;
}

int run_master(const char *db_path, int port, int repl_port,
               uint32_t cache_pages, uint32_t max_cache_pages,
               uint32_t max_db_pages) {
    if (!db_path || port <= 0 || port > 65535 || repl_port <= 0 || repl_port > 65535) {
        printf("invalid master arguments\n");
        return 1;
    }
    if (sock_startup() != 0) {
        printf("socket startup failed\n");
        return 1;
    }
    g_db = db_open_limited(db_path, cache_pages, max_cache_pages, max_db_pages);
    if (!g_db) {
        printf("cannot open %s\n", db_path);
        sock_cleanup();
        return 1;
    }
    cmd_lock_init();

    char lock_path[560];
    snprintf(lock_path, sizeof(lock_path), "%s.vacuum.lock", db_path);
    vacuum_daemon *vd = vacuum_start(&g_db, lock_path, stdout, 300000, 20,
                                     cache_pages, vacuum_lock, vacuum_unlock, NULL);
    if (vd) {
        printf("background vacuum active (every 5 min, 20%% dead)\n");
    } else {
        printf("background vacuum already running for this database\n");
    }

    char err[160];
    repl *rep = repl_master_start(g_db, repl_port, err, sizeof(err));
    if (!rep) {
        printf("replication failed: %s\n", err);
        vacuum_stop(vd);
        remove(lock_path);
        db_close(g_db);
        sock_cleanup();
        return 1;
    }

    sock_t listener = open_listener(port);
    if (listener == SOCK_INVALID) {
        printf("cannot bind port %d\n", port);
        repl_master_stop(rep);
        vacuum_stop(vd);
        remove(lock_path);
        db_close(g_db);
        sock_cleanup();
        return 1;
    }

    printf("cDB master listening on port %d (%s), replication on %d\n",
           port, db_path, repl_port);
    fflush(stdout);
    serve_loop(listener);

    sock_close(listener);
    repl_master_stop(rep);
    vacuum_stop(vd);
    remove(lock_path);
    db_close(g_db);
    sock_cleanup();
    return 0;
}

int run_slave(const char *db_path, int port, const char *master_host,
              int master_port, uint32_t cache_pages,
              uint32_t max_cache_pages) {
    if (!db_path || !master_host || port <= 0 || port > 65535 ||
        master_port <= 0 || master_port > 65535) {
        printf("invalid slave arguments\n");
        return 1;
    }
    if (sock_startup() != 0) {
        printf("socket startup failed\n");
        return 1;
    }
    g_db = db_open_limited(db_path, cache_pages, max_cache_pages, 0);
    if (!g_db) {
        printf("cannot open %s\n", db_path);
        sock_cleanup();
        return 1;
    }
    db_set_read_only(g_db, true);
    cmd_lock_init();

    char err[160];
    repl_slave *rs = repl_slave_start(g_db, master_host, master_port,
                                      vacuum_lock, vacuum_unlock, NULL,
                                      err, sizeof(err));
    if (!rs) {
        printf("replication failed: %s\n", err);
        db_close(g_db);
        sock_cleanup();
        return 1;
    }

    sock_t listener = open_listener(port);
    if (listener == SOCK_INVALID) {
        printf("cannot bind port %d\n", port);
        repl_slave_stop(rs);
        db_close(g_db);
        sock_cleanup();
        return 1;
    }

    printf("cDB slave listening on port %d (%s), following %s:%d\n",
           port, db_path, master_host, master_port);
    fflush(stdout);
    serve_loop(listener);

    sock_close(listener);
    repl_slave_stop(rs);
    db_close(g_db);
    sock_cleanup();
    return 0;
}

int run_client(const char *host, int port) {
    if (!host || port <= 0 || port > 65535) {
        printf("invalid client arguments\n");
        return 1;
    }
    if (sock_startup() != 0) {
        printf("socket startup failed\n");
        return 1;
    }

    sock_t sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == SOCK_INVALID) {
        printf("cannot create socket\n");
        sock_cleanup();
        return 1;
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
            printf("invalid address %s\n", host);
            sock_close(sock);
            sock_cleanup();
            return 1;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("cannot connect to %s:%d\n", host, port);
        sock_close(sock);
        sock_cleanup();
        return 1;
    }

    conn c;
    memset(&c, 0, sizeof(c));
    c.sock = sock;

    char line[8192];
    int running = 1;
    while (running) {
        printf("cdb> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;

        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
        line[n] = '\0';
        if (send_all(sock, line, n) != 0 || send_all(sock, "\n", 1) != 0) {
            printf("connection lost\n");
            break;
        }

        char header[32];
        if (conn_getline(&c, header, sizeof(header)) != 0) {
            printf("connection closed\n");
            break;
        }
        long len = strtol(header, NULL, 10);
        if (len < 0) break;
        if (len > 0) {
            char *data = malloc((size_t)len + 1);
            if (!data) break;
            if (conn_read_exact(&c, data, (size_t)len) != 0) {
                free(data);
                break;
            }
            data[len] = '\0';
            fputs(data, stdout);
            if (strcmp(data, "bye\n") == 0) running = 0;
            free(data);
        }
    }

    sock_close(sock);
    sock_cleanup();
    return 0;
}
