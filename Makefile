CC     = gcc
CFLAGS = -Wall -Wextra -O2 -std=c11
INC    = -Iinclude -Ilib

CORE = src/pager.c src/buffer_pool.c src/storage.c

.PHONY: all clean test

all: bin/cdb.exe bin/cdb_tests.exe

bin/cdb.exe: $(CORE) src/main.c
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE) src/main.c

bin/cdb_tests.exe: $(CORE) tests/test_main.c
	@mkdir -p bin
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE) tests/test_main.c

test: bin/cdb_tests.exe
	./bin/cdb_tests.exe

clean:
	rm -rf bin *.db
