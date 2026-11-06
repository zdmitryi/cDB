#ifndef CDB_COMMANDS_H
#define CDB_COMMANDS_H

#include <stdio.h>
#include "executor.h"

doc_id parse_doc_id(const char *str);
char *cdb_trim(char *s);
int execute_command(db **dp, char *cmd, FILE *out);

#endif
