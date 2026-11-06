#ifndef CDB_WAL_H
#define CDB_WAL_H

#include "defs.h"
#include "pager.h"

typedef struct wal wal;

wal *wal_open(const char *db_path);
void wal_close(wal *w);
int wal_recover(wal *w, pager *pg);
int wal_log(wal *w, const page_id *pages, uint8_t *const *images, int count);
int wal_clear(wal *w);
bool wal_has_records(wal *w);

#endif
