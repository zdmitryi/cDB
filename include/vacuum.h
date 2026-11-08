#ifndef CDB_VACUUM_H
#define CDB_VACUUM_H

#include <stdio.h>
#include "executor.h"

typedef struct vacuum_daemon vacuum_daemon;
typedef void (*vacuum_lock_fn)(void *ctx);

vacuum_daemon *vacuum_start(db **dp, const char *lock_path, FILE *log,
                            uint32_t interval_ms, uint32_t min_dead_pct,
                            uint32_t cache_pages,
                            vacuum_lock_fn lock, vacuum_lock_fn unlock,
                            void *lock_ctx);
void vacuum_stop(vacuum_daemon *vd);
void vacuum_trigger(vacuum_daemon *vd);
uint32_t vacuum_runs(vacuum_daemon *vd);

#endif
