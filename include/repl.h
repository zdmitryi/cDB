#ifndef CDB_REPL_H
#define CDB_REPL_H

#include "defs.h"
#include "executor.h"

typedef struct repl repl;
typedef struct repl_slave repl_slave;

typedef void (*repl_lock_fn)(void *ctx);

repl *repl_master_start(db *d, int port, char *err, size_t err_len);
void repl_master_stop(repl *r);
uint32_t repl_master_clients(repl *r);
uint64_t repl_master_pages(repl *r);

repl_slave *repl_slave_start(db *d, const char *host, int port,
                             repl_lock_fn lock, repl_lock_fn unlock,
                             void *lock_ctx, char *err, size_t err_len);
void repl_slave_stop(repl_slave *rs);
uint64_t repl_slave_pages(repl_slave *rs);
bool repl_slave_connected(repl_slave *rs);
int repl_slave_sync(repl_slave *rs);

#endif
