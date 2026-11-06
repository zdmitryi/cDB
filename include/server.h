#ifndef CDB_SERVER_H
#define CDB_SERVER_H

#include "defs.h"

int run_server(const char *db_path, int port, uint32_t cache_pages);
int run_client(const char *host, int port);

#endif
