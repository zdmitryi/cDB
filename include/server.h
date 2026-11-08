#ifndef CDB_SERVER_H
#define CDB_SERVER_H

#include "defs.h"

#define CDB_DEFAULT_MAX_CACHE 64u
#define CDB_DEFAULT_MAX_DB_PAGES 0u

int run_server(const char *db_path, int port, uint32_t cache_pages);
int run_server_ex(const char *db_path, int port, uint32_t cache_pages,
                  uint32_t max_cache_pages, uint32_t max_db_pages,
                  bool read_only);
int run_client(const char *host, int port);

#endif
