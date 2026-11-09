CC     = gcc
CFLAGS = -Wall -Wextra -O2 -std=c11
INC    = -Iinclude -Ilib

ifeq ($(OS),Windows_NT)
LDLIBS = -lws2_32
else
LDLIBS = -pthread
endif

CORE = src/pager.c src/buffer_pool.c src/wal.c src/storage.c src/btree.c src/executor.c src/compress.c src/fulltext.c src/vacuum.c
APP  = $(CORE) src/commands.c src/server.c src/repl.c src/shard.c
LIB  = lib/cJSON.c

.PHONY: all clean test

all: bin/cdb.exe bin/cdb_tests.exe

bin/cdb.exe: $(APP) src/main.c $(LIB)
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(APP) src/main.c $(LIB) $(LDLIBS)

bin/cdb_tests.exe: $(CORE) tests/test_main.c $(LIB)
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE) tests/test_main.c $(LIB)

test: bin/cdb_tests.exe
	./bin/cdb_tests.exe

clean:
	rm -rf bin *.db
