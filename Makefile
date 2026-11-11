CC     = gcc
CFLAGS = -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE
INC    = -Iinclude -Ilib

ifeq ($(OS),Windows_NT)
EXE     = .exe
LDLIBS  = -lws2_32
else
EXE     =
LDLIBS  = -pthread
endif

CORE = src/pager.c src/buffer_pool.c src/wal.c src/storage.c src/btree.c src/executor.c src/compress.c src/fulltext.c src/vacuum.c
APP  = $(CORE) src/commands.c src/server.c src/repl.c src/shard.c
LIB  = lib/cJSON.c

.PHONY: all clean test stress sanitize smoke demo

all: bin/cdb$(EXE) bin/cdb_tests$(EXE) bin/cdb_stress$(EXE)

bin/cdb$(EXE): $(APP) src/main.c $(LIB)
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(APP) src/main.c $(LIB) $(LDLIBS)

bin/cdb_tests$(EXE): $(CORE) src/repl.c src/shard.c tests/test_main.c $(LIB)
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE) src/repl.c src/shard.c tests/test_main.c $(LIB) $(LDLIBS)

bin/cdb_stress$(EXE): $(CORE) src/repl.c src/shard.c tests/stress_main.c $(LIB)
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE) src/repl.c src/shard.c tests/stress_main.c $(LIB) $(LDLIBS)

test: bin/cdb_tests$(EXE)
	./bin/cdb_tests$(EXE)

stress: bin/cdb_stress$(EXE)
	./bin/cdb_stress$(EXE)

smoke: bin/cdb$(EXE)
	rm -f smoke.db smoke.db.wal smoke.bak
	./bin/cdb$(EXE) smoke.db < tests/smoke.txt
	rm -f smoke.db smoke.db.wal smoke.bak

demo: bin/cdb$(EXE)
	rm -f demo.db demo.db.wal demo.bak
	./bin/cdb$(EXE) demo.db < tests/demo.txt
	rm -f demo.db demo.db.wal demo.bak

sanitize: CFLAGS += -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
sanitize: LDLIBS += -fsanitize=address,undefined
sanitize: clean all test stress

clean:
	rm -rf bin *.db *.db.wal *.bak *.vacuum *.lock
