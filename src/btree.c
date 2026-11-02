#include "btree.h"

#include <stdlib.h>
#include <string.h>

#define BUCKET_CAP ((PAGE_SIZE - sizeof(btree_bucket)) / sizeof(doc_id))

static btree_node *get_node(btree *bt, page_id pg) {
    uint8_t *raw = bp_fetch(bt->bp, pg);
    if (!raw) return NULL;
    return (btree_node *)raw;
}

static btree_bucket *get_bucket(btree *bt, page_id pg) {
    uint8_t *raw = bp_fetch(bt->bp, pg);
    if (!raw) return NULL;
    return (btree_bucket *)raw;
}

static void touch(btree *bt, page_id pg) {
    bp_mark_dirty(bt->bp, pg);
}

static int leaf_lower_bound(btree_node *n, int64_t key) {
    int lo = 0;
    int hi = n->num_keys;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (n->keys[mid] < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static int internal_upper_bound(btree_node *n, int64_t key) {
    int lo = 0;
    int hi = n->num_keys;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (n->keys[mid] <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static page_id find_leaf(btree *bt, int64_t key) {
    page_id cur = bt->root;
    while (cur != INVALID_PAGE) {
        btree_node *n = get_node(bt, cur);
        if (!n) return INVALID_PAGE;
        if (n->is_leaf) return cur;
        int i = internal_upper_bound(n, key);
        cur = n->children[i];
    }
    return INVALID_PAGE;
}

static page_id alloc_bucket(btree *bt) {
    page_id b = pager_alloc_page(bt->pg);
    if (b == INVALID_PAGE) return INVALID_PAGE;
    btree_bucket *bk = get_bucket(bt, b);
    if (!bk) return INVALID_PAGE;
    bk->count = 0;
    bk->reserved = 0;
    bk->next = INVALID_PAGE;
    touch(bt, b);
    return b;
}

static void bucket_add(btree *bt, page_id bucket_page, doc_id value) {
    btree_bucket *bk = get_bucket(bt, bucket_page);
    if (!bk) return;
    if (bk->count < BUCKET_CAP) {
        bk->ids[bk->count++] = value;
        touch(bt, bucket_page);
        return;
    }
    page_id next = bk->next;
    page_id nb = pager_alloc_page(bt->pg);
    if (nb == INVALID_PAGE) return;
    btree_bucket *nk = get_bucket(bt, nb);
    if (!nk) return;
    nk->count = 1;
    nk->reserved = 0;
    nk->next = next;
    nk->ids[0] = value;
    touch(bt, nb);

    bk = get_bucket(bt, bucket_page);
    if (!bk) return;
    bk->next = nb;
    touch(bt, bucket_page);
}

typedef struct {
    bool split;
    int64_t key;
    page_id right;
} split_result;

static split_result no_split(void) {
    split_result r;
    r.split = false;
    r.key = 0;
    r.right = INVALID_PAGE;
    return r;
}

static split_result split_leaf(btree *bt, page_id page) {
    split_result res = no_split();
    btree_node *n = get_node(bt, page);
    if (!n) return res;
    page_id right_page = pager_alloc_page(bt->pg);
    if (right_page == INVALID_PAGE) return res;
    btree_node *right = get_node(bt, right_page);
    if (!right) return res;

    int mid = n->num_keys / 2;
    right->is_leaf = 1;
    right->num_keys = (uint8_t)(n->num_keys - mid);
    right->parent = n->parent;
    right->next = n->next;
    right->reserved = 0;
    for (int i = 0; i < right->num_keys; i++) {
        right->keys[i] = n->keys[mid + i];
        right->buckets[i] = n->buckets[mid + i];
    }
    n->num_keys = (uint8_t)mid;
    n->next = right_page;
    touch(bt, page);
    touch(bt, right_page);

    res.split = true;
    res.key = right->keys[0];
    res.right = right_page;
    return res;
}

static split_result split_internal(btree *bt, page_id page) {
    split_result res = no_split();
    btree_node *n = get_node(bt, page);
    if (!n) return res;

    page_id right_page = pager_alloc_page(bt->pg);
    if (right_page == INVALID_PAGE) return res;

    int mid = n->num_keys / 2;
    int64_t up = n->keys[mid];
    uint16_t nkeys = n->num_keys;
    page_id parent = n->parent;

    page_id moved_children[BTREE_MAX_KEYS + 2];
    int moved = nkeys - mid;
    for (int i = 0; i < moved; i++) {
        moved_children[i] = n->children[mid + 1 + i];
    }

    n->num_keys = (uint8_t)mid;
    touch(bt, page);

    btree_node *right = get_node(bt, right_page);
    if (!right) return res;
    right->is_leaf = 0;
    right->num_keys = (uint8_t)(nkeys - mid - 1);
    right->parent = parent;
    right->next = 0;
    right->reserved = 0;
    for (int i = 0; i < right->num_keys; i++) {
        right->keys[i] = n->keys[mid + 1 + i];
    }
    for (int i = 0; i < moved; i++) {
        right->children[i] = moved_children[i];
    }
    touch(bt, right_page);

    for (int i = 0; i < moved; i++) {
        btree_node *child = get_node(bt, moved_children[i]);
        if (child) {
            child->parent = right_page;
            touch(bt, moved_children[i]);
        }
    }

    res.split = true;
    res.key = up;
    res.right = right_page;
    return res;
}

static split_result insert_leaf(btree *bt, page_id page, int64_t key, doc_id value) {
    btree_node *n = get_node(bt, page);
    if (!n) return no_split();
    int i = leaf_lower_bound(n, key);

    if (i < n->num_keys && n->keys[i] == key) {
        page_id b = n->buckets[i];
        if (b == INVALID_PAGE) {
            b = alloc_bucket(bt);
            if (b == INVALID_PAGE) return no_split();
            n = get_node(bt, page);
            n->buckets[i] = b;
            touch(bt, page);
        }
        bucket_add(bt, b, value);
        return no_split();
    }

    for (int j = n->num_keys; j > i; j--) {
        n->keys[j] = n->keys[j - 1];
        n->buckets[j] = n->buckets[j - 1];
    }
    n->keys[i] = key;
    n->buckets[i] = INVALID_PAGE;
    n->num_keys++;
    touch(bt, page);

    page_id b = alloc_bucket(bt);
    if (b == INVALID_PAGE) return no_split();
    n = get_node(bt, page);
    n->buckets[i] = b;
    touch(bt, page);
    uint16_t count = n->num_keys;
    bucket_add(bt, b, value);

    if (count > BTREE_MAX_KEYS) {
        return split_leaf(bt, page);
    }
    return no_split();
}

static split_result insert_rec(btree *bt, page_id page, int64_t key, doc_id value) {
    btree_node *n = get_node(bt, page);
    if (!n) return no_split();
    if (n->is_leaf) return insert_leaf(bt, page, key, value);

    int i = internal_upper_bound(n, key);
    page_id child = n->children[i];
    split_result sub = insert_rec(bt, child, key, value);
    if (!sub.split) return no_split();

    n = get_node(bt, page);
    if (!n) return no_split();
    for (int j = n->num_keys; j > i; j--) {
        n->keys[j] = n->keys[j - 1];
        n->children[j + 1] = n->children[j];
    }
    n->keys[i] = sub.key;
    n->children[i + 1] = sub.right;
    n->num_keys++;
    uint16_t count = n->num_keys;
    touch(bt, page);

    btree_node *right_child = get_node(bt, sub.right);
    if (right_child) {
        right_child->parent = page;
        touch(bt, sub.right);
    }

    if (count > BTREE_MAX_KEYS) {
        return split_internal(bt, page);
    }
    return no_split();
}

void btree_init(btree *bt, pager *pg, buffer_pool *bp) {
    if (!bt) return;
    memset(bt, 0, sizeof(*bt));
    bt->pg = pg;
    bt->bp = bp;
    bt->root = INVALID_PAGE;
    bt->height = 0;
}

int btree_insert(btree *bt, int64_t key, doc_id value) {
    if (!bt || !bt->pg || !bt->bp) return -1;

    if (bt->root == INVALID_PAGE) {
        page_id r = pager_alloc_page(bt->pg);
        if (r == INVALID_PAGE) return -1;
        btree_node *root = get_node(bt, r);
        if (!root) return -1;
        memset(root, 0, sizeof(btree_node));
        root->is_leaf = 1;
        root->parent = INVALID_PAGE;
        root->next = INVALID_PAGE;
        touch(bt, r);
        bt->root = r;
        bt->height = 1;
    }

    split_result res = insert_rec(bt, bt->root, key, value);
    if (res.split) {
        page_id nr = pager_alloc_page(bt->pg);
        if (nr == INVALID_PAGE) return -1;
        btree_node *root = get_node(bt, nr);
        if (!root) return -1;
        memset(root, 0, sizeof(btree_node));
        root->is_leaf = 0;
        root->num_keys = 1;
        root->keys[0] = res.key;
        root->children[0] = bt->root;
        root->children[1] = res.right;
        root->parent = INVALID_PAGE;
        root->next = 0;
        touch(bt, nr);

        btree_node *left = get_node(bt, bt->root);
        if (left) {
            left->parent = nr;
            touch(bt, bt->root);
        }
        btree_node *right = get_node(bt, res.right);
        if (right) {
            right->parent = nr;
            touch(bt, res.right);
        }

        bt->root = nr;
        bt->height++;
    }
    return 0;
}

int btree_search(btree *bt, int64_t key, doc_id *out, uint32_t max_out, uint32_t *found) {
    if (!bt || !out || !found) return -1;
    *found = 0;
    page_id leaf_page = find_leaf(bt, key);
    if (leaf_page == INVALID_PAGE) return 0;

    btree_node *leaf = get_node(bt, leaf_page);
    if (!leaf) return -1;
    int i = leaf_lower_bound(leaf, key);
    if (i >= leaf->num_keys || leaf->keys[i] != key) return 0;

    page_id b = leaf->buckets[i];
    while (b != INVALID_PAGE && *found < max_out) {
        btree_bucket *bk = get_bucket(bt, b);
        if (!bk) break;
        uint16_t count = bk->count;
        page_id next = bk->next;
        doc_id local[BUCKET_CAP];
        if (count > BUCKET_CAP) count = BUCKET_CAP;
        memcpy(local, bk->ids, (size_t)count * sizeof(doc_id));
        for (uint16_t j = 0; j < count && *found < max_out; j++) {
            out[(*found)++] = local[j];
        }
        b = next;
    }
    return 0;
}

int btree_range(btree *bt, int64_t lo, int64_t hi, btree_visit cb, void *ctx) {
    if (!bt || !cb || lo > hi) return 0;
    page_id leaf_page = find_leaf(bt, lo);
    while (leaf_page != INVALID_PAGE) {
        btree_node *leaf = get_node(bt, leaf_page);
        if (!leaf) return -1;
        page_id next = leaf->next;
        uint16_t count = leaf->num_keys;
        int start = leaf_lower_bound(leaf, lo);

        for (int i = start; i < count; i++) {
            leaf = get_node(bt, leaf_page);
            if (!leaf || i >= leaf->num_keys) break;
            if (leaf->keys[i] > hi) return 0;
            page_id b = leaf->buckets[i];
            while (b != INVALID_PAGE) {
                btree_bucket *bk = get_bucket(bt, b);
                if (!bk) break;
                uint16_t bc = bk->count;
                page_id nb = bk->next;
                doc_id local[BUCKET_CAP];
                if (bc > BUCKET_CAP) bc = BUCKET_CAP;
                memcpy(local, bk->ids, (size_t)bc * sizeof(doc_id));
                for (uint16_t j = 0; j < bc; j++) {
                    cb(local[j], ctx);
                }
                b = nb;
            }
        }
        leaf_page = next;
    }
    return 0;
}

page_id btree_seek_leaf(btree *bt, int64_t key) {
    if (!bt) return INVALID_PAGE;
    return find_leaf(bt, key);
}
