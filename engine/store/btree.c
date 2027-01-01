#include "btree.h"
#include "bytes.h"
#include "page.h"
#include "page_cache.h"
#include "result.h"
#include <stddef.h>
#include <string.h>

static void tree_check(const sprawl_tree *t) {
    CHECK(t->table != NULL);
    CHECK(t->table->id != 0);
    CHECK(t->table->key_size >= 1 && t->table->key_size <= KEY_SIZE_MAX);
    CHECK(t->table->value_size <= VALUE_SIZE_MAX);
    CHECK(t->height <= TREE_HEIGHT_MAX);
    CHECK((t->height == 0) == (t->root == 0));
}

static u32 node_value_size(const sprawl_table *t, u8 level) {
    return (level == 0) ? t->value_size : 8;
}

static u32 node_cap(const sprawl_table *t, u8 level) {
    return (PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (t->key_size + node_value_size(t, level));
}
static u8 *node_key(u8 *page, const sprawl_table *t, u32 i) {
    return page + PAGE_HEADER_SIZE_BYTES + (i * t->key_size);
}

static u8 *node_value(u8 *page, const sprawl_table *t, u8 level, u32 i) {
    return page + PAGE_HEADER_SIZE_BYTES + (node_cap(t, level) * t->key_size) + (i * node_value_size(t, level));
}

static SprawlResult node_validate(const u8 *page, const sprawl_table *t, u8 level, u32 capacity) {
    u8 page_level = PAGE_LEVEL(page);
    u16 page_count = PAGE_COUNT(page);

    if (page_level != level) return SprawlResult_Corrupt;
    if (page_count < 1 || page_count > capacity) return SprawlResult_Corrupt;
    const u8 *keys = page + PAGE_HEADER_SIZE_BYTES;
    for (u32 i = (level == 0 ? 1 : 2); i < page_count; i++) {
        // keys must be sorted
        if (memcmp(keys + (t->key_size * (i - 1)), keys + (t->key_size * i), t->key_size) >= 0) return SprawlResult_Corrupt;
    }

    return SprawlResult_OK;
}

static bool leaf_find(u8 *page, const sprawl_table *t, const u8 *key, u32 *idx_out) {
    u16 count = PAGE_COUNT(page);
    const u8 *base = node_key(page, t, 0);
    u32 lo = 0;
    u32 hi = count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        int cmp = memcmp(base + (mid * t->key_size), key, t->key_size);
        if (cmp < 0) {
            lo = mid + 1;
        } else if (cmp > 0){
            hi = mid;
        } else {
            *idx_out = mid;
            return true;
        }
    }

    *idx_out = lo;
    return false;
}

static u32 branch_find(u8 *page, const sprawl_table *t, const u8 *key) {
    u16 count = PAGE_COUNT(page);
    const u8 *base = node_key(page, t, 0);
    u32 lo = 0;
    u32 hi = count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        int cmp = memcmp(base + (mid * t->key_size), key, t->key_size);
        if (cmp <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    return lo == 0 ? 0 : (lo - 1);
}

static SprawlResult node_pin(sprawl_cache *c, const sprawl_tree *t, u64 page_num, u8 level, 
                     u8 **page) {
    SprawlResult r = cache_pin(c, page_num, 
                                        level > 0 ? PageKind_Branch : PageKind_Leaf, 
                                        t->table->id, page);
    if (r == SprawlResult_OK) {
        if (cache_validated(c, *page)) {
            if (PAGE_LEVEL(*page) == level && 
                PAGE_COUNT(*page) >= 1 && 
                PAGE_COUNT(*page) <= node_cap(t->table, level)) {
                r = SprawlResult_OK;
            } else {
                r = SprawlResult_Corrupt;
            }
        } else {
            r = node_validate(*page, t->table, level, node_cap(t->table, level));
            if (r == SprawlResult_OK) cache_set_validated(c, *page);
        }
    }
    return r;
}

static SprawlResult walk_and_pin(sprawl_cache *c, const sprawl_tree *t, const u8 *key, 
                                 u8 *path[TREE_HEIGHT_MAX], u32 child_idx[TREE_HEIGHT_MAX]) {
    CHECK(t->height > 0);
    u64 page_num = t->root;
    u8 *page = NULL;
    for (u8 i = 0; i < t->height; i++) {
        u8 level = (u8)(t->height - 1 - i);
        SprawlResult pin_result = node_pin(c, t, page_num, level, &page);
        if (pin_result != SprawlResult_OK) return pin_result;
        
        path[level] = page;

        if (level > 0) {
            child_idx[level] = branch_find(page, t->table, key);
            page_num = get_u64le(node_value(page, t->table, level, child_idx[level]));
        }
    }
    return SprawlResult_OK;
}

static u8 *walk_pinned(sprawl_cache *c, const sprawl_tree *t, const u8 *key,
                       u8 *path[TREE_HEIGHT_MAX], u32 child_idx[TREE_HEIGHT_MAX],
                       bool *rightmost) {
    CHECK(t->height > 0);
    u64 page_num = t->root;
    u8 *page = NULL;
    bool on_right = true;
    for (u8 i = 0; i < t->height - 1; i++) {
        u8 level = (u8)(t->height - 1 - i);
        page = cache_pinned(c, page_num);
        path[level] = page;
        if (rightmost) rightmost[level] = on_right;

        child_idx[level] = branch_find(page, t->table, key);
        on_right = on_right && (child_idx[level] + 1 == PAGE_COUNT(page));
        page_num = get_u64le(node_value(page, t->table, level, child_idx[level]));
    }
    page = cache_pinned(c, page_num);
    path[0] = page;
    if (rightmost) rightmost[0] = on_right;
    return page;
}

SprawlResult btree_get(sprawl_cache *c, const sprawl_tree *t, const u8 *key, 
                       u8 *value_out, bool *found) {
    tree_check(t);
    if (t->height == 0) {
        *found = false;
        return SprawlResult_OK;
    }
    u8 *path[TREE_HEIGHT_MAX];
    u32 child_idx[TREE_HEIGHT_MAX];

    SprawlResult walkdown_result = walk_and_pin(c, t, key, path, child_idx);
    if (walkdown_result != SprawlResult_OK) return walkdown_result;

    u32 idx;
    *found = leaf_find(path[0], t->table, key, &idx);
    if (*found) {
        memcpy(value_out, node_value(path[0], t->table, 0, idx), t->table->value_size);
    }
    return SprawlResult_OK;
}

SprawlResult btree_scan_leaf(sprawl_cache *c, const sprawl_tree *t, const u8 *key, u32 max, 
                             u8 *keys_out, u8 *values_out, u32 *count_out) {
    CHECK(max > 0);
    CHECK(count_out != NULL);
    CHECK(keys_out != NULL);
    tree_check(t);
    if (t->table->value_size > 0) CHECK(values_out != NULL);
    *count_out = 0;
    if (t->height == 0) {
        return SprawlResult_OK;
    }

    u8 *path[TREE_HEIGHT_MAX];
    u32 child_idx[TREE_HEIGHT_MAX];
    SprawlResult walkdown_result = walk_and_pin(c, t, key, path, child_idx);
    if (walkdown_result != SprawlResult_OK) return walkdown_result;

    u8 *leaf = path[0];
    u32 first;
    leaf_find(leaf, t->table, key, &first);

    if (first == PAGE_COUNT(leaf)) {
        // move to the next leaf (walk back up the tree until an ancestor has 
        // a next child to the right, then get that ancestor's leftmost leaf)
        first = 0;

        u8 stop = 1;
        while (stop < t->height && child_idx[stop] + 1 >= PAGE_COUNT(path[stop])) {
            stop++;
        }

        if (stop == t->height) return SprawlResult_OK;

        u8 *page;
        u64 page_num = get_u64le(node_value(path[stop], t->table, stop, child_idx[stop] + 1));
        for (u32 i = 0; i < stop; i++) {
            u8 level = (u8)(stop - 1 - i);
            SprawlResult r = node_pin(c, t, page_num, level, &page);
            if (r != SprawlResult_OK) return r;

            if (level > 0) page_num = get_u64le(node_value(page, t->table, level, 0));
        }

        leaf = page;

        if (memcmp(node_key(leaf, t->table, 0), key, t->table->key_size) < 0) return SprawlResult_Corrupt;
    }

    *count_out = (max < PAGE_COUNT(leaf) - first) ? max : PAGE_COUNT(leaf) - first;
    memcpy(keys_out, node_key(leaf, t->table, first), t->table->key_size * (*count_out));
    if (t->table->value_size > 0) memcpy(values_out, node_value(leaf, t->table, 0, first), t->table->value_size * (*count_out));
    return SprawlResult_OK;
}

SprawlResult btree_seek(sprawl_cache *c, const sprawl_tree *t, const u8 *key,
                        u8 *key_out, u8 *value_out, bool *found) {
    u32 count;
    SprawlResult r = btree_scan_leaf(c, t, key, 1, key_out, value_out, &count);
    if (r != SprawlResult_OK) return r;
    *found = (count > 0);
    return r;
}

SprawlResult btree_insert_prepare(sprawl_cache *c, const sprawl_tree *t, const u8 *key) {
    return btree_insert_batch_prepare(c, t, key, 1);
}

SprawlResult btree_insert_batch_prepare(sprawl_cache *c, const sprawl_tree *t, const u8 *keys, u32 count) {
    CHECK(count >= 1);
    if (t->height >= TREE_HEIGHT_MAX - 1) {
        // guarantee that if we are within one split of max height, we cannot split more than once
        CHECK(2 + count - 1 <= node_cap(t->table, 1));
    }
    tree_check(t);
    if (t->height == 0) return SprawlResult_OK;

    SprawlResult r = SprawlResult_OK;
    for (u32 i = 0; i < count; i++) {
        u8 *path[TREE_HEIGHT_MAX];
        u32 child_idx[TREE_HEIGHT_MAX];
        const u8 *key_i = keys + (i * t->table->key_size);
        
        SprawlResult walk_r = walk_and_pin(c, t, key_i, path, child_idx);
        r = result_fold(r, walk_r);
        u32 idx;
        if (walk_r == SprawlResult_OK && t->height == TREE_HEIGHT_MAX && !leaf_find(path[0], t->table, key_i, &idx)) {
            bool table_full = true;
            for (u8 level = 0; level < t->height; level++) {
                if (PAGE_COUNT(path[level]) + count <= node_cap(t->table, level)) {
                    table_full = false;
                    break;
                }
            }

            if (table_full) r = result_fold(r, SprawlResult_TableFull);
        }
    }

    return r;
}

static u64 page_make_changeable(sprawl_cache *c, sprawl_alloc *a, u8 *page) {
    u64 gen = PAGE_GENERATION(page);
    u64 page_num = PAGE_PAGENUM(page);
    CHECK(gen <= c->generation);

    if (gen == c->generation) {
        // page is fresh; mark dirty 
        cache_mark_dirty(c, page);
        return page_num;
    } else {
        // page is durable; cow
        u64 page_num_new = a->alloc_page(a->ctx);
        a->free_page(a->ctx, page_num);
        cache_cow(c, page, page_num_new);
        return page_num_new;
    }
}

static void page_insert(sprawl_tree *t, u8 *page, u32 idx, const u8 *key, 
                        const u8 *value) {
    u8 level = PAGE_LEVEL(page);
    u32 capacity = node_cap(t->table, level);
    u16 count = PAGE_COUNT(page);
    CHECK(idx <= count);
    CHECK(count < capacity);
    u8 *key_next = node_key(page, t->table, idx);
    memmove(key_next + (t->table->key_size), key_next, (count - idx) * t->table->key_size);
    memcpy(key_next, key, t->table->key_size);
    u8 *value_next = node_value(page, t->table, level, idx);
    u32 value_size = node_value_size(t->table, level);
    memmove(value_next + value_size, value_next, (count - idx) * value_size);
    memcpy(value_next, value, value_size);
    put_u16le(page + 8, count + 1);
}

static u64 node_new(sprawl_cache *c, sprawl_alloc *a, sprawl_tree *t, u8 level, u8 **page_out) {
    u64 new_page_num = a->alloc_page(a->ctx);
    *page_out = cache_pin_new(c, new_page_num);
    sprawl_page_header h = {
        .kind = (level == 0) ? PageKind_Leaf : PageKind_Branch,
        .table = t->table->id,
        .level = level,
        .count = 0,
        .page_num = new_page_num,
        .generation = c->generation,
    };
    page_header_write(*page_out, &h);
    return new_page_num;
}

static void page_remove(sprawl_tree *t, u8 *page, u32 idx) {
    u8 level = PAGE_LEVEL(page);
    u16 count = PAGE_COUNT(page);
    CHECK(idx < count);
    CHECK(count > 1);
    u8 *key_remove = node_key(page, t->table, idx);
    memmove(key_remove, key_remove + (t->table->key_size), (count - idx - 1) * t->table->key_size);
    u8 *value_remove = node_value(page, t->table, level, idx);
    u32 value_size = node_value_size(t->table, level);
    memmove(value_remove, value_remove + value_size, (count - idx - 1) * value_size);
    put_u16le(page + 8, count - 1);
}

static u64 page_split(sprawl_cache *c, sprawl_alloc *a, sprawl_tree *t, 
                           u8 *left_page, u32 idx, const u8 *key, 
                           const u8 *value, bool rightmost, u8 (*separator)[KEY_SIZE_MAX]) {
    sprawl_page_header left_header;
    page_header_read(left_page, &left_header);

    // in the vast majority of cases, insertions are done in order. to take advantage of this, we 
    // apply a biased page split leaving all existing keys in-place and beginning with an 
    // empty page, instead of splitting 50-50 and leaving the left page half-full forever.
    //
    // in the rare case of an out-of-order insertion (during peer reconciliation or network jitter),
    // our full-left split will cause a cascading split up the tree, producing much worse performance.
    // when we encounter a case like this, we apply a 50-50 split instead.
    u16 left_count = (idx == left_header.count && rightmost) 
        ? (u16)(left_header.count - 1) 
        : (left_header.count / 2);
    u16 right_count = left_header.count - left_count;

    left_header.count = left_count;
    page_header_write(left_page, &left_header);

    u8 *right_page;
    u64 right_page_num = node_new(c, a, t, left_header.level, &right_page);

    // copy right keys+values into right page 
    u8 *key_split = node_key(left_page, t->table, left_count);
    u8 *value_split = node_value(left_page, t->table, left_header.level, left_count);

    memcpy(node_key(right_page, t->table, 0), key_split, right_count * t->table->key_size);
    memcpy(node_value(right_page, t->table, left_header.level, 0), value_split, right_count * node_value_size(t->table, left_header.level));
    put_u16le(right_page + 8, right_count);
    if (idx < left_count) {
        page_insert(t, left_page, idx, key, value);
    } else {
        page_insert(t, right_page, idx - left_count, key, value);
    }

    memcpy(separator, node_key(right_page, t->table, 0), t->table->key_size);

    return right_page_num;
}

static void page_free(sprawl_cache *c, sprawl_alloc *a, u8 *page) {
    a->free_page(a->ctx, PAGE_PAGENUM(page));
    cache_drop(c, page);
}

// INFO: even though this is a legal b+tree configuration, a branch root with one child 
// costs an additional page on disk and an extra pin on each operation (since we always 
// follow the path from root->child unconditionally).
// to correct this: before we apply any change, we check the tree for single-child roots 
// and "collapse" them by rewriting root = root->child. since we allow non-root branches 
// to have exactly one child, this collapse must recurse in case one of those one 
// child non-root branches becomes the new root.
static void collapse_root(sprawl_cache *c, sprawl_alloc *a, sprawl_tree *t) {
    if (t->height == 0) return;
    u64 page_num = t->root;
    u8 *page = cache_pinned(c, t->root);

    while (t->height > 1 && PAGE_COUNT(page) == 1) {
        u64 child_page_num = get_u64le(node_value(page, t->table, PAGE_LEVEL(page), 0));
        page_free(c, a, page);
        page = cache_pinned(c, child_page_num);
        page_num = child_page_num;
        t->height--;
    }

    t->root = page_num;
}

void btree_insert_apply(sprawl_cache *c, sprawl_alloc *a, sprawl_tree *t, const u8 *key, 
                        const u8 *value) {
    tree_check(t);
    collapse_root(c, a, t);
    if (t->height == 0) {
        u8 *new_page;
        u64 new_page_num = node_new(c, a, t, 0, &new_page);
        page_insert(t, new_page, 0, key, value);
        t->height = 1;
        t->root = new_page_num;
        return;
    }

    u32 idx = 0;
    u8 *path[TREE_HEIGHT_MAX];
    u32 child_idx[TREE_HEIGHT_MAX]; 
    bool rightmost[TREE_HEIGHT_MAX];

    u8 *page = walk_pinned(c, t, key, path, child_idx, rightmost);
    bool found = leaf_find(page, t->table, key, &idx);

    bool split = false;
    u8 separator[KEY_SIZE_MAX];
    u64 right_page_num;

    u64 old_page_num = PAGE_PAGENUM(page);
    u64 new_page_num = page_make_changeable(c, a, page);

    if (found) {
        // change existing value
        memcpy(node_value(page, t->table, 0, idx), value, t->table->value_size);
    } else if (PAGE_COUNT(page) < node_cap(t->table, 0)) {
        // insert new value
        page_insert(t, page, idx, key, value);
    } else {
        // split page
        split = true;
        right_page_num = page_split(c, a, t, page, idx, key, value, rightmost[0], &separator);
    }

    for (u8 level = 1; level < t->height; level++) {
        if (new_page_num == old_page_num && !split) return;
        u8 *parent = path[level];
        old_page_num = PAGE_PAGENUM(parent);
        u64 new_parent_num = page_make_changeable(c, a, parent);

        u8 *child_value = node_value(parent, t->table, PAGE_LEVEL(parent), child_idx[level]);
        put_u64le(child_value, new_page_num);

        if (split) {
            u8 v[8];
            put_u64le(v, right_page_num);
            if (PAGE_COUNT(parent) < node_cap(t->table, level)) {
                page_insert(t, parent, child_idx[level]+1, separator, v);
                split = false;
            } else {
                u8 parent_separator[KEY_SIZE_MAX];
                right_page_num = page_split(c, a, t, parent, child_idx[level]+1, separator, v, rightmost[level], &parent_separator);
                memcpy(separator, parent_separator, KEY_SIZE_MAX);
            }
        }

        new_page_num = new_parent_num;
    }

    t->root = new_page_num;

    if (split) {
        CHECK(t->height < TREE_HEIGHT_MAX);
        u8 *new_root;
        u64 new_root_num = node_new(c, a, t, t->height, &new_root);
        put_u16le(new_root + 8, 2); // count = 2

        memset(node_key(new_root, t->table, 0), 0, t->table->key_size);
        put_u64le(node_value(new_root, t->table, t->height, 0), new_page_num);
        memcpy(node_key(new_root, t->table, 1), separator, t->table->key_size);
        put_u64le(node_value(new_root, t->table, t->height, 1), right_page_num);

        t->root = new_root_num;
        t->height++;
    }
}

static u8 removal_level(const sprawl_tree *t, u8 *path[TREE_HEIGHT_MAX]) {
    u8 level = 0;
    while (level < t->height && PAGE_COUNT(path[level]) == 1) level++;
    return level;
}

SprawlResult btree_delete_prepare(sprawl_cache *c, const sprawl_tree *t, const u8 *key, 
                                  bool *found) {
    tree_check(t);
    *found = false;
    if (t->height == 0) return SprawlResult_OK;
    u8 *path[TREE_HEIGHT_MAX];
    u32 child_idx[TREE_HEIGHT_MAX];
    SprawlResult walkdown_result = walk_and_pin(c, t, key, path, child_idx);
    if (walkdown_result != SprawlResult_OK) { 
        return walkdown_result; 
    }

    u32 idx;
    *found = leaf_find(path[0], t->table, key, &idx);
    return SprawlResult_OK;
}

void btree_delete_apply(sprawl_cache *c, sprawl_alloc *a, sprawl_tree *t, const u8 *key) {
    tree_check(t);
    collapse_root(c, a, t);

    u32 idx;
    u8 *path[TREE_HEIGHT_MAX];
    u32 child_idx[TREE_HEIGHT_MAX]; 
    u8 *leaf = walk_pinned(c, t, key, path, child_idx, NULL);
    CHECK(leaf_find(leaf, t->table, key, &idx));

    u8 stop = removal_level(t, path);

    for (u8 i = 0; i < stop; i++) {
        page_free(c, a, path[i]);
    }

    if (stop == t->height) {
        // the tree is empty 
        t->root = 0;
        t->height = 0;
        return;
    }

    // simple removal
    u32 i = (stop == 0) ? idx : child_idx[stop];

    u64 old_page_num = PAGE_PAGENUM(path[stop]);
    u64 new_page_num = page_make_changeable(c, a, path[stop]);
    page_remove(t, path[stop], i);
    for (u8 level = stop + 1; level < t->height; level++) {
        if (new_page_num == old_page_num) return;
        old_page_num = PAGE_PAGENUM(path[level]);
        u64 new_parent_num = page_make_changeable(c, a, path[level]);
        put_u64le(node_value(path[level], t->table, level, child_idx[level]), new_page_num);
        new_page_num = new_parent_num;
    }

    t->root = new_page_num;
}

SprawlResult btree_check(sprawl_cache *c, const sprawl_tree *t, btree_check_state *s, 
                         void (*visit)(void *, u64), void *ctx, 
                         u64 *entries_out) {
    tree_check(t);
    if (t->height == 0) {
        *entries_out = 0;
        return SprawlResult_OK;
    }

    if (!s->started) {
        s->entries = 0;
        s->fp = 0;
        s->frames[s->fp++] = (check_frame){
            .page_num = t->root,
            .level = t->height - 1,
            .checked = false,
            .next_child = 0, 
            .gen_max = c->generation,
            .has_lo = false,
            .has_hi = false,
        };
        s->waiting = false;
        s->started = true;
    }

    SprawlResult r = SprawlResult_OK;
    while (s->fp > 0) {
        check_frame *f = &s->frames[s->fp-1];
        u8 *page;

        if (!s->waiting) {
            r = cache_reserve(c, 1);
            if (r != SprawlResult_OK) break;
        }

        r = cache_pin(c, f->page_num, (f->level == 0) ? PageKind_Leaf : PageKind_Branch, t->table->id, &page);
        if (r == SprawlResult_Pending) {
            s->waiting = true;
            return r;
        }
        s->waiting = false;
        if (r != SprawlResult_OK) break; 

        sprawl_page_header h;
        page_header_read(page, &h);
        if (!f->checked) {
            r = node_validate(page, t->table, f->level, node_cap(t->table, f->level));
            if (r != SprawlResult_OK) break;

            // bounds 
            if (f->has_lo || f->has_hi) {
                for (u32 i = (f->level == 0) ? 0 : 1; i < h.count; i++) {
                    if (f->has_lo && memcmp(node_key(page, t->table, i), f->lo, t->table->key_size) < 0) {
                        r = SprawlResult_Corrupt;
                        break;
                    }
                    if (f->has_hi && memcmp(node_key(page, t->table, i), f->hi, t->table->key_size) >= 0) {
                        r = SprawlResult_Corrupt;
                        break;
                    }
                }
            }
            if (r != SprawlResult_OK) break;
            // generation 
            if (h.generation > f->gen_max) {
                r = SprawlResult_Corrupt;
                break;
            }

            visit(ctx, f->page_num);
            if (f->level == 0) s->entries += h.count;
            f->checked = true;
        }

        if (f->level == 0 || f->next_child == h.count) {
            s->fp--;
            cache_unpin_all(c);
            continue;
        }

        u64 child_page_num = get_u64le(node_value(page, t->table, f->level, f->next_child));

        CHECK(s->fp < TREE_HEIGHT_MAX);
        check_frame *child_frame = &s->frames[s->fp];
        child_frame->page_num = child_page_num;
        child_frame->level = f->level - 1;
        child_frame->checked = false;
        child_frame->next_child = 0; 
        child_frame->gen_max = h.generation;
        child_frame->has_lo = false;
        child_frame->has_hi = false;

        if (f->next_child > 0) {
            child_frame->has_lo = true;
            memcpy(child_frame->lo, node_key(page, t->table, f->next_child), t->table->key_size);
        } else {
            child_frame->has_lo = f->has_lo;
            memcpy(child_frame->lo, f->lo, t->table->key_size);
        }
        if (f->next_child + 1 < h.count) {
            child_frame->has_hi = true;
            memcpy(child_frame->hi, node_key(page, t->table, f->next_child+1), t->table->key_size);
        } else {
            child_frame->has_hi = f->has_hi;
            memcpy(child_frame->hi, f->hi, t->table->key_size);
        }

        f->next_child++;

        cache_unpin_all(c);
        s->fp++;
    }


    cache_unpin_all(c);
    if (r != SprawlResult_Pending) {
        s->started = false;
        *entries_out = s->entries;
    }
    return r;
}   
