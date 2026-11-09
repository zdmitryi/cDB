#ifndef CDB_SERVER_H
#define CDB_SERVER_H

#include "defs.h"

#define CDB_DEFAULT_MAX_CACHE 64u
#define CDB_DEFAULT_MAX_DB_PAGES 0u

int run_server(const char *db_path, int port, uint32_t cache_pages);
int run_server_ex(const char *db_path, int port, uint32_t cache_pages,
                  uint32_t max_cache_pages, uint32_t max_db_pages,
                  bool read_only);
int run_master(const char *db_path, int port, int repl_port,
               uint32_t cache_pages, uint32_t max_cache_pages,
               uint32_t max_db_pages);
int run_slave(const char *db_path, int port, const char *master_host,
              int master_port, uint32_t cache_pages,
              uint32_t max_cache_pages);
int run_client(const char *host, int port);
int run_shard_router(int port, const char *shard_spec, int nshards);

uint32_t shard_index_for_id(uint32_t global_id, int nshards);
uint32_t shard_local_id(uint32_t global_id, int nshards);
uint32_t shard_global_id(uint32_t local_id, int shard, int nshards);

#endif
