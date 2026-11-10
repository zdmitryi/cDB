FROM gcc:13-bookworm AS build

WORKDIR /src
COPY . .

RUN gcc -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE -Iinclude -Ilib \
        -o /src/cdb \
        src/pager.c src/buffer_pool.c src/wal.c src/storage.c src/btree.c \
        src/executor.c src/compress.c src/fulltext.c src/vacuum.c \
        src/commands.c src/server.c src/repl.c src/shard.c src/main.c \
        lib/cJSON.c -pthread

RUN gcc -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE -Iinclude -Ilib \
        -o /src/cdb_tests \
        src/pager.c src/buffer_pool.c src/wal.c src/storage.c src/btree.c \
        src/executor.c src/compress.c src/fulltext.c src/vacuum.c \
        src/repl.c src/shard.c tests/test_main.c \
        lib/cJSON.c -pthread

RUN /src/cdb_tests

FROM debian:bookworm-slim

RUN useradd --create-home --uid 10001 cdb && \
    mkdir -p /data && chown cdb:cdb /data
WORKDIR /data

COPY --from=build /src/cdb /usr/local/bin/cdb
COPY --from=build /src/cdb_tests /usr/local/bin/cdb_tests

USER cdb
EXPOSE 7070 7071

ENTRYPOINT ["/usr/local/bin/cdb"]
CMD ["server", "7070", "/data/cdb.db"]
