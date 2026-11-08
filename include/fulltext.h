#ifndef CDB_FULLTEXT_H
#define CDB_FULLTEXT_H

#include "defs.h"

typedef struct ft_index ft_index;

ft_index *ft_create(void);
void ft_destroy(ft_index *ft);
int ft_index_add(ft_index *ft, doc_id id, const char *json);
int ft_index_remove(ft_index *ft, doc_id id, const char *json);
int ft_search(ft_index *ft, const char *word, doc_id **out, uint32_t *count);
uint32_t ft_term_count(ft_index *ft);
uint32_t ft_doc_count(ft_index *ft);
void ft_clear(ft_index *ft);

#endif
