#include "server.h"
#include "commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET shard_sock;
#define SHARD_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
typedef int shard_sock;
#define SHARD_INVALID (-1)
#endif

typedef struct {
    char host[128];
    int port;
} shard_target;

typedef struct {
    shard_sock sock;
    char buf[8192];
    size_t pos;
    size_t len;
} shard_conn;

static void shard_close(shard_sock s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static int shard_send_all(shard_sock s, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int shard_recv_line(shard_conn *c, char *out, size_t out_size) {
    size_t n = 0;
    for (;;) {
        if (c->pos >= c->len) {
            int got = recv(c->sock, c->buf, (int)sizeof(c->buf), 0);
            if (got <= 0) return -1;
            c->pos = 0;
            c->len = (size_t)got;
        }
        char ch = c->buf[c->pos++];
        if (ch == '\n') break;
        if (ch == '\r') continue;
        if (n + 1 < out_size) out[n++] = ch;
    }
    out[n] = '\0';
    return 0;
}

static int shard_recv_exact(shard_conn *c, char *out, size_t len) {
    size_t got = 0;
    while (got < len) {
        if (c->pos >= c->len) {
            int n = recv(c->sock, c->buf, (int)sizeof(c->buf), 0);
            if (n <= 0) return -1;
            c->pos = 0;
            c->len = (size_t)n;
        }
        size_t avail = c->len - c->pos;
        size_t take = avail < (len - got) ? avail : (len - got);
        memcpy(out + got, c->buf + c->pos, take);
        c->pos += take;
        got += take;
    }
    return 0;
}

static int shard_call(shard_target *t, const char *cmd, char **payload,
                      size_t *payload_len) {
    *payload = NULL;
    *payload_len = 0;

    shard_sock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == SHARD_INVALID) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)t->port);
    if (inet_pton(AF_INET, t->host, &addr.sin_addr) != 1) {
        struct addrinfo hints;
        struct addrinfo *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(t->host, NULL, &hints, &res) != 0 || !res) {
            shard_close(s);
            return -1;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        shard_close(s);
        return -1;
    }

    char line[8192];
    size_t cmd_len = strlen(cmd);
    if (cmd_len + 2 > sizeof(line)) {
        shard_close(s);
        return -1;
    }
    memcpy(line, cmd, cmd_len);
    line[cmd_len] = '\n';
    line[cmd_len + 1] = '\0';
    if (shard_send_all(s, line, cmd_len + 1) != 0) {
        shard_close(s);
        return -1;
    }

    shard_conn c;
    memset(&c, 0, sizeof(c));
    c.sock = s;

    char header[32];
    if (shard_recv_line(&c, header, sizeof(header)) != 0) {
        shard_close(s);
        return -1;
    }
    long size = strtol(header, NULL, 10);
    if (size < 0 || size > 64 * 1024 * 1024) {
        shard_close(s);
        return -1;
    }
    if (size > 0) {
        char *data = malloc((size_t)size + 1);
        if (!data) {
            shard_close(s);
            return -1;
        }
        if (shard_recv_exact(&c, data, (size_t)size) != 0) {
            free(data);
            shard_close(s);
            return -1;
        }
        data[size] = '\0';
        *payload = data;
        *payload_len = (size_t)size;
    }
    shard_close(s);
    return 0;
}

static int shard_for_id(unsigned long long id, int nshards) {
    if (nshards <= 0 || id == 0) return 0;
    return (int)((id - 1) % (unsigned long long)nshards);
}

static int split_spec(char *spec, shard_target *targets, int max) {
    int n = 0;
    char *p = spec;
    while (p && *p && n < max) {
        char *comma = strchr(p, ',');
        if (comma) *comma = '\0';
        char *colon = strrchr(p, ':');
        if (colon) {
            *colon = '\0';
            snprintf(targets[n].host, sizeof(targets[n].host), "%.*s",
                     (int)sizeof(targets[n].host) - 1, p);
            targets[n].port = atoi(colon + 1);
        } else {
            snprintf(targets[n].host, sizeof(targets[n].host), "127.0.0.1");
            targets[n].port = atoi(p);
        }
        n++;
        p = comma ? comma + 1 : NULL;
    }
    return n;
}

static unsigned long long global_id(unsigned long long local, int shard, int n) {
    if (local == 0) return 0;
    return (local - 1) * (unsigned long long)n + (unsigned long long)shard + 1;
}

static unsigned long long local_id(unsigned long long global, int n) {
    if (global == 0) return 0;
    return (global - 1) / (unsigned long long)n + 1;
}

uint32_t shard_index_for_id(uint32_t gid, int nshards) {
    if (nshards <= 0 || gid == 0) return 0;
    return (gid - 1) % (uint32_t)nshards;
}

uint32_t shard_local_id(uint32_t gid, int nshards) {
    if (nshards <= 0 || gid == 0) return gid;
    return (gid - 1) / (uint32_t)nshards + 1;
}

uint32_t shard_global_id(uint32_t local, int shard, int nshards) {
    if (nshards <= 0 || local == 0) return local;
    return (local - 1) * (uint32_t)nshards + (uint32_t)shard + 1;
}

static uint32_t hash_text(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)(unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static void write_global_id(FILE *out, unsigned long long local, int shard, int n) {
    fprintf(out, "%llu", global_id(local, shard, n));
}

static void rewrite_line(int shard, int n, const char *line, FILE *out) {
    if (strncmp(line, "updated ", 8) == 0) {
        const char *p = line + 8;
        if (isdigit((unsigned char)*p)) {
            unsigned long long a = strtoull(p, (char **)&p, 10);
            if (strncmp(p, " -> ", 4) == 0) {
                const char *q = p + 4;
                if (isdigit((unsigned char)*q)) {
                    unsigned long long b = strtoull(q, (char **)&q, 10);
                    fputs("updated ", out);
                    write_global_id(out, a, shard, n);
                    fputs(" -> ", out);
                    write_global_id(out, b, shard, n);
                    fputs(q, out);
                    return;
                }
            } else {
                fputs("updated ", out);
                write_global_id(out, a, shard, n);
                fputs(p, out);
                return;
            }
        }
    }

    if (line[0] == '[') {
        const char *p = line + 1;
        if (isdigit((unsigned char)*p)) {
            unsigned long long local = strtoull(p, (char **)&p, 10);
            fputc('[', out);
            write_global_id(out, local, shard, n);
            fputs(p, out);
            return;
        }
    }

    static const char *prefixes[] = {
        "inserted doc ", "deleted ", "document ", NULL
    };
    for (int i = 0; prefixes[i]; i++) {
        size_t plen = strlen(prefixes[i]);
        if (strncmp(line, prefixes[i], plen) != 0) continue;
        const char *p = line + plen;
        if (!isdigit((unsigned char)*p)) break;
        unsigned long long local = strtoull(p, (char **)&p, 10);
        fputs(prefixes[i], out);
        write_global_id(out, local, shard, n);
        fputs(p, out);
        return;
    }

    fputs(line, out);
}

static void emit_shard_output(int shard, int n, const char *data, size_t len,
                              FILE *out) {
    if (!data || len == 0) return;
    size_t start = 0;
    while (start < len) {
        size_t end = start;
        while (end < len && data[end] != '\n') end++;
        size_t line_len = end - start;
        char *line = malloc(line_len + 1);
        if (!line) return;
        memcpy(line, data + start, line_len);
        line[line_len] = '\0';
        rewrite_line(shard, n, line, out);
        fputc('\n', out);
        free(line);
        start = end + 1;
    }
}

static bool command_id(const char *line, unsigned long long *out) {
    const char *p = line;
    while (*p && isspace((unsigned char)*p)) p++;

    const char *kw = NULL;
    if (strncmp(p, "delete", 6) == 0) kw = p + 6;
    else if (strncmp(p, "update", 6) == 0) kw = p + 6;
    else if (strncmp(p, "get", 3) == 0) kw = p + 3;
    else if (strncmp(p, "select", 6) == 0) {
        const char *eq = strchr(p, '=');
        if (!eq) return false;
        kw = eq + 1;
    } else {
        return false;
    }

    while (*kw && isspace((unsigned char)*kw)) kw++;
    if (*kw == '\'' || *kw == '"') kw++;
    if (!isdigit((unsigned char)*kw)) return false;
    *out = strtoull(kw, NULL, 10);
    return true;
}

static bool rewrite_id_command(const char *line, unsigned long long local,
                               char *out, size_t out_size) {
    const char *first = line;
    while (*first && isspace((unsigned char)*first)) first++;

    const char *digits = NULL;
    if (strncmp(first, "delete", 6) == 0) digits = first + 6;
    else if (strncmp(first, "update", 6) == 0) digits = first + 6;
    else if (strncmp(first, "get", 3) == 0) digits = first + 3;
    else if (strncmp(first, "select", 6) == 0) {
        const char *eq = strchr(first, '=');
        if (!eq) return false;
        digits = eq + 1;
    } else {
        return false;
    }

    const char *tok = digits;
    while (*tok && isspace((unsigned char)*tok)) tok++;
    if (*tok == '\'' || *tok == '"') tok++;
    if (!isdigit((unsigned char)*tok)) return false;

    int digits_len = 0;
    while (isdigit((unsigned char)tok[digits_len])) digits_len++;

    size_t before = (size_t)(tok - line);
    if (before >= out_size) return false;
    memcpy(out, line, before);

    int written = snprintf(out + before, out_size - before, "%llu", local);
    if (written <= 0 || (size_t)written >= out_size - before) return false;
    size_t at = before + (size_t)written;

    const char *rest = tok + digits_len;
    size_t rest_len = strlen(rest);
    if (at + rest_len >= out_size) return false;
    memcpy(out + at, rest, rest_len + 1);
    return true;
}

static void handle_shard_line(shard_sock client, shard_target *targets, int n,
                              const char *line) {
    const char *p = line;
    while (*p && isspace((unsigned char)*p)) p++;

    if (!strncmp(p, "exit", 4) || !strncmp(p, "quit", 4)) {
        shard_send_all(client, "bye\n", 4);
        return;
    }

    unsigned long long gid = 0;
    bool by_id = command_id(line, &gid);
    bool is_insert = strncmp(p, "insert", 6) == 0;

    int first = 0;
    int last = n - 1;
    char rewritten[8192];
    const char *send_cmd = line;

    if (by_id) {
        int shard = shard_for_id(gid, n);
        first = shard;
        last = shard;
        if (rewrite_id_command(line, local_id(gid, n), rewritten, sizeof(rewritten))) {
            send_cmd = rewritten;
        }
    } else if (is_insert) {
        const char *body = strchr(p, '{');
        uint32_t h = hash_text(body ? body : p);
        first = (int)(h % (uint32_t)n);
        last = first;
    }

    FILE *mem = tmpfile();
    if (!mem) {
        shard_send_all(client, "out of memory\n", 14);
        return;
    }

    for (int i = first; i <= last; i++) {
        if (!by_id && !is_insert && n > 1) fprintf(mem, "--- shard %d ---\n", i);
        char *payload = NULL;
        size_t payload_len = 0;
        if (shard_call(&targets[i], send_cmd, &payload, &payload_len) != 0) {
            fprintf(mem, "shard %d (%s:%d) unavailable\n", i,
                    targets[i].host, targets[i].port);
        } else {
            emit_shard_output(i, n, payload, payload_len, mem);
            free(payload);
        }
    }

    fflush(mem);
    long sz = ftell(mem);
    char header[32];
    int hl = snprintf(header, sizeof(header), "%ld\n", sz > 0 ? sz : 0);
    if (hl > 0) shard_send_all(client, header, (size_t)hl);
    if (sz > 0) {
        rewind(mem);
        char chunk[16384];
        size_t got = 0;
        while ((got = fread(chunk, 1, sizeof(chunk), mem)) > 0) {
            if (shard_send_all(client, chunk, got) != 0) break;
        }
    }
    fclose(mem);
}

int run_shard_router(int port, const char *shard_spec, int nshards) {
    if (!shard_spec || port <= 0 || port > 65535 || nshards <= 0) {
        printf("invalid shard arguments\n");
        return 1;
    }
    shard_target *targets = calloc((size_t)nshards, sizeof(shard_target));
    if (!targets) return 1;

    char spec[512];
    snprintf(spec, sizeof(spec), "%s", shard_spec);
    int n = split_spec(spec, targets, nshards);
    if (n <= 0) {
        printf("usage: shard <port> <host:port[,host:port...]>\n");
        free(targets);
        return 1;
    }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        free(targets);
        return 1;
    }
#endif

    shard_sock listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == SHARD_INVALID) {
        free(targets);
        return 1;
    }
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)port);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listener, 16) != 0) {
        printf("cannot bind shard router on %d\n", port);
        shard_close(listener);
        free(targets);
        return 1;
    }

    printf("cDB shard router on port %d, %d shards\n", port, n);
    fflush(stdout);

    for (;;) {
        shard_sock client = accept(listener, NULL, NULL);
        if (client == SHARD_INVALID) continue;

        char buf[8192];
        size_t len = 0;
        for (;;) {
            int got = recv(client, buf + len, (int)(sizeof(buf) - len - 1), 0);
            if (got <= 0) break;
            len += (size_t)got;
            buf[len] = '\0';

            char *start = buf;
            char *nl = NULL;
            while ((nl = strchr(start, '\n')) != NULL) {
                *nl = '\0';
                size_t llen = strlen(start);
                if (llen > 0 && start[llen - 1] == '\r') start[llen - 1] = '\0';
                handle_shard_line(client, targets, n, start);
                start = nl + 1;
            }
            size_t used = strlen(start);
            if (start != buf) memmove(buf, start, used);
            len = used;
            if (len >= sizeof(buf) - 1) len = 0;
        }
        shard_close(client);
    }

    shard_close(listener);
    free(targets);
    return 0;
}
