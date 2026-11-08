#include "fulltext.h"
#include "cJSON.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define FT_BUCKETS 4096
#define FT_MAX_WORD 64
#define FT_MAX_TERMS 256

typedef struct ft_term {
    char word[FT_MAX_WORD];
    doc_id *ids;
    uint32_t count;
    uint32_t cap;
    uint32_t hash;
    struct ft_term *next;
} ft_term;

struct ft_index {
    ft_term **buckets;
    uint32_t terms;
    uint32_t docs;
    uint32_t bucket_count;
};

static void word_copy(char *dst, const char *src) {
    size_t n = strlen(src);
    if (n >= FT_MAX_WORD) n = FT_MAX_WORD - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint32_t hash_word(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)(unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

ft_index *ft_create(void) {
    ft_index *ft = calloc(1, sizeof(ft_index));
    if (!ft) return NULL;
    ft->buckets = calloc(FT_BUCKETS, sizeof(ft_term *));
    if (!ft->buckets) {
        free(ft);
        return NULL;
    }
    ft->bucket_count = FT_BUCKETS;
    return ft;
}

void ft_destroy(ft_index *ft) {
    if (!ft) return;
    for (uint32_t i = 0; i < ft->bucket_count; i++) {
        ft_term *t = ft->buckets[i];
        while (t) {
            ft_term *next = t->next;
            free(t->ids);
            free(t);
            t = next;
        }
    }
    free(ft->buckets);
    free(ft);
}

static ft_term *ft_find(ft_index *ft, const char *word, uint32_t hash, ft_term **prev) {
    ft_term *t = ft->buckets[hash % ft->bucket_count];
    ft_term *p = NULL;
    while (t) {
        if (t->hash == hash && strcmp(t->word, word) == 0) {
            if (prev) *prev = p;
            return t;
        }
        p = t;
        t = t->next;
    }
    if (prev) *prev = p;
    return NULL;
}

static int term_append(ft_term *t, doc_id id) {
    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 4;
        doc_id *ids = realloc(t->ids, (size_t)cap * sizeof(doc_id));
        if (!ids) return -1;
        t->ids = ids;
        t->cap = cap;
    }
    t->ids[t->count++] = id;
    return 0;
}

static int term_has(ft_term *t, doc_id id) {
    for (uint32_t i = 0; i < t->count; i++) {
        if (t->ids[i] == id) return 1;
    }
    return 0;
}

static int ft_add_word(ft_index *ft, const char *word, doc_id id) {
    uint32_t hash = hash_word(word);
    ft_term *t = ft_find(ft, word, hash, NULL);
    if (!t) {
        t = calloc(1, sizeof(ft_term));
        if (!t) return -1;
        word_copy(t->word, word);
        t->hash = hash;
        uint32_t b = hash % ft->bucket_count;
        t->next = ft->buckets[b];
        ft->buckets[b] = t;
        ft->terms++;
    }
    if (term_has(t, id)) return 0;
    return term_append(t, id);
}

static void ft_remove_word(ft_index *ft, const char *word, doc_id id) {
    uint32_t hash = hash_word(word);
    ft_term *prev = NULL;
    ft_term *t = ft_find(ft, word, hash, &prev);
    if (!t) return;
    for (uint32_t i = 0; i < t->count; i++) {
        if (t->ids[i] == id) {
            t->ids[i] = t->ids[t->count - 1];
            t->count--;
            break;
        }
    }
    if (t->count == 0) {
        uint32_t b = hash % ft->bucket_count;
        if (prev) prev->next = t->next;
        else ft->buckets[b] = t->next;
        free(t->ids);
        free(t);
        ft->terms--;
    }
}

typedef struct {
    char (*words)[FT_MAX_WORD];
    int count;
    int max;
} term_set;

static void term_add(term_set *set, const char *word) {
    if (set->count >= set->max) return;
    for (int i = 0; i < set->count; i++) {
        if (strcmp(set->words[i], word) == 0) return;
    }
    word_copy(set->words[set->count], word);
    set->count++;
}

static void tokenize_into(term_set *set, const char *s) {
    char cur[FT_MAX_WORD];
    size_t len = 0;
    for (const char *p = s; ; p++) {
        unsigned char c = (unsigned char)*p;
        if (c && (isalnum(c) || c == '_')) {
            if (len + 1 < sizeof(cur)) cur[len++] = (char)tolower(c);
            continue;
        }
        if (len > 0) {
            cur[len] = '\0';
            term_add(set, cur);
            len = 0;
        }
        if (!c) break;
    }
}

static void collect_json(cJSON *item, term_set *set) {
    if (!item) return;
    if (cJSON_IsString(item)) {
        if (item->valuestring) tokenize_into(set, item->valuestring);
        return;
    }
    if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
        for (cJSON *child = item->child; child; child = child->next) {
            collect_json(child, set);
        }
    }
}

static int doc_terms(const char *json, term_set *set) {
    set->count = 0;
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    collect_json(root, set);
    cJSON_Delete(root);
    return set->count;
}

int ft_index_add(ft_index *ft, doc_id id, const char *json) {
    if (!ft || !json) return -1;
    char words[FT_MAX_TERMS][FT_MAX_WORD];
    term_set set;
    set.words = words;
    set.count = 0;
    set.max = FT_MAX_TERMS;

    int n = doc_terms(json, &set);
    int added = 0;
    for (int i = 0; i < n; i++) {
        if (ft_add_word(ft, words[i], id) == 0) added++;
    }
    if (n > 0) ft->docs++;
    return added;
}

int ft_index_remove(ft_index *ft, doc_id id, const char *json) {
    if (!ft || !json) return -1;
    char words[FT_MAX_TERMS][FT_MAX_WORD];
    term_set set;
    set.words = words;
    set.count = 0;
    set.max = FT_MAX_TERMS;

    int n = doc_terms(json, &set);
    for (int i = 0; i < n; i++) ft_remove_word(ft, words[i], id);
    if (n > 0 && ft->docs > 0) ft->docs--;
    return n;
}

int ft_search(ft_index *ft, const char *word, doc_id **out, uint32_t *count) {
    if (out) *out = NULL;
    if (count) *count = 0;
    if (!ft || !word) return -1;

    char words[FT_MAX_TERMS][FT_MAX_WORD];
    term_set set;
    set.words = words;
    set.count = 0;
    set.max = 1;
    tokenize_into(&set, word);
    if (set.count == 0) return 0;

    uint32_t hash = hash_word(words[0]);
    ft_term *t = ft_find(ft, words[0], hash, NULL);
    if (!t) return 0;

    doc_id *ids = malloc((size_t)t->count * sizeof(doc_id));
    if (!ids) return -1;
    memcpy(ids, t->ids, (size_t)t->count * sizeof(doc_id));
    if (out) *out = ids;
    else free(ids);
    if (count) *count = t->count;
    return 0;
}

uint32_t ft_term_count(ft_index *ft) {
    return ft ? ft->terms : 0;
}

uint32_t ft_doc_count(ft_index *ft) {
    return ft ? ft->docs : 0;
}

void ft_clear(ft_index *ft) {
    if (!ft) return;
    for (uint32_t i = 0; i < ft->bucket_count; i++) {
        ft_term *t = ft->buckets[i];
        while (t) {
            ft_term *next = t->next;
            free(t->ids);
            free(t);
            t = next;
        }
        ft->buckets[i] = NULL;
    }
    ft->terms = 0;
    ft->docs = 0;
}
