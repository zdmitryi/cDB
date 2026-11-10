@echo off
if not exist bin mkdir bin
gcc -Wall -Wextra -O2 -std=c11 -Iinclude -Ilib -o bin\cdb.exe src\main.c src\pager.c src\buffer_pool.c src\wal.c src\storage.c src\btree.c src\executor.c src\compress.c src\fulltext.c src\vacuum.c src\commands.c src\server.c src\repl.c src\shard.c lib\cJSON.c -lws2_32
if errorlevel 1 exit /b 1
gcc -Wall -Wextra -O2 -std=c11 -Iinclude -Ilib -o bin\cdb_tests.exe tests\test_main.c src\pager.c src\buffer_pool.c src\wal.c src\storage.c src\btree.c src\executor.c src\compress.c src\fulltext.c src\vacuum.c src\repl.c src\shard.c lib\cJSON.c -lws2_32
if errorlevel 1 exit /b 1
gcc -Wall -Wextra -O2 -std=c11 -Iinclude -Ilib -o bin\cdb_stress.exe tests\stress_main.c src\pager.c src\buffer_pool.c src\wal.c src\storage.c src\btree.c src\executor.c src\compress.c src\fulltext.c src\vacuum.c src\repl.c src\shard.c lib\cJSON.c -lws2_32
if errorlevel 1 exit /b 1
bin\cdb_tests.exe
if errorlevel 1 exit /b 1
bin\cdb_stress.exe
