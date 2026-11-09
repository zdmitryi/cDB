#ifndef CDB_WAL_H
#define CDB_WAL_H

#include "defs.h"
#include "pager.h"

typedef enum {
    WAL_MODE_SYNC = 0,
    WAL_MODE_GROUP = 1,
    WAL_MODE_ASYNC = 2
} wal_mode;

typedef struct wal wal;

wal *wal_open(const char *db_path);
void wal_close(wal *w);
int wal_recover(wal *w, pager *pg);
int wal_log(wal *w, const page_id *pages, uint8_t *const *images, int count);
int wal_sync(wal *w);
int wal_clear(wal *w);
bool wal_has_records(wal *w);
void wal_set_mode(wal *w, wal_mode mode);
wal_mode wal_get_mode(wal *w);
uint64_t wal_group_commits(wal *w);
uint64_t wal_pending_writes(wal *w);

#endif
