#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "btree.h"
#include "bytes.h"
#include "mem_io.h"
#include "page.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "simple_alloc.h"
#include "store.h"
#include "tests.h"

#define ENTRY_COUNT 256
#define TEST_KEY_SIZE_BYTES 8
#define TEST_VALUE_SIZE_BYTES 8
#define TEST_CACHE_SLOTS_MAX 64
_Static_assert(TEST_CACHE_SLOTS_MAX >= STORE_CACHE_SLOTS_MIN, "arrays too small for cache");

static u8 pages[TEST_CACHE_SLOTS_MAX][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[TEST_CACHE_SLOTS_MAX];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(TEST_CACHE_SLOTS_MAX)];
static sprawl_cache c;
static mem_io m;
static simple_alloc sa;
static sprawl_alloc a;

static sprawl_table table;
static sprawl_tree tree;

static bool reachable[MEM_IO_PAGES_MAX];
static bool present[ENTRY_COUNT];
static u32 values[ENTRY_COUNT];
static u32 keys_in_tree;

static u32 insert_order[ENTRY_COUNT];
static u32 delete_order[ENTRY_COUNT];
static u32 delete_next;

static void advance(void) {
    SprawlResult r;
    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, cache_flush(&c));
    CHECK(r == SprawlResult_OK);
    c.generation++;
    simple_alloc_advance(&sa);
}

static void check_all(u32 count) {
    for (u32 i = 0; i < count; i++) {
        u8 k[KEY_SIZE_MAX] = {0};
        u8 v[KEY_SIZE_MAX] = {0};
        put_u32be(k, i);
        put_u32le(v, values[i]);
        bool found;
        u8 value_out[TEST_VALUE_SIZE_BYTES];
        SprawlResult r;
        RUN(&c, r, cache_reserve(&c, TREE_HEIGHT_MAX));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, btree_get(&c, &tree, k, value_out, &found));
        CHECK(r == SprawlResult_OK);

        if (present[i]) {
            CHECK(found == true);
            CHECK(memcmp(value_out, v, sizeof(u32)) == 0);
        } else {
            CHECK(found == false);
        }
        cache_unpin_all(&c);
    }
}

static void visit(void *ctx, u64 n) {
    (void)ctx;
    CHECK(n < MEM_IO_PAGES_MAX);
    CHECK(!reachable[n]);
    reachable[n] = true;
}

static u8 *t_key(u8 *page, u32 i) {
    return page + PAGE_HEADER_SIZE_BYTES + (i * table.key_size);
}

static u8 *t_value(u8 *page, u8 level, u32 i) {
    u32 value_size = (level == 0) ? table.value_size : 8;
    u32 cap = (u32)(PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (table.key_size + value_size);
    return page + PAGE_HEADER_SIZE_BYTES + (cap * table.key_size) + (i * value_size);
}

static u64 t_child(u8 *page, u32 i) {
    return get_u64le(t_value(page, 1, i));
}

static SprawlResult run_check(u64 *entries) {
    cache_drop_all(&c);
    memset(reachable, 0, sizeof(reachable));
    btree_check_state s = {0};
    SprawlResult r;
    RUN(&c, r, btree_check(&c, &tree, &s, visit, NULL, entries));
    return r;
}

static bool alloc_matches_tree(void) {
    for (u64 n = 2; n < sa.counter; n++) {
        if (reachable[n] == sa.freed[n]) return false;
    }
    return true;
}

static void check_tree(u64 inserted) {
    u64 entries;
    CHECK(run_check(&entries) == SprawlResult_OK);
    CHECK(entries == inserted);

    CHECK(alloc_matches_tree());
}

static void check_model(void) {
    advance();
    check_all(ENTRY_COUNT);
    check_tree(keys_in_tree);
}

static u32 model_next(u32 from) {
    for (u32 i = from; i < ENTRY_COUNT; i++) {
        if (present[i]) return i;
    }

    return ENTRY_COUNT;
}

static u32 leaf_cap(void) {
    return ((u32)PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (table.key_size + table.value_size);
}

static void insert_one(u32 key, u32 value) {
    u8 k[KEY_SIZE_MAX] = {0};
    u8 v[KEY_SIZE_MAX] = {0};
    put_u32be(k, key);
    put_u32le(v, value);
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, (u32)(2 * tree.height + 1)));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, btree_insert_prepare(&c, &tree, k));
    CHECK(r == SprawlResult_OK);
    btree_insert_apply(&c, &a, &tree, k, v);
    cache_unpin_all(&c);

    if (!present[key]) keys_in_tree++;
    present[key] = true;
}

static void delete_one(u32 key) {
    u8 k[KEY_SIZE_MAX] = {0};
    put_u32be(k, key);
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, tree.height));
    CHECK(r == SprawlResult_OK);
    bool found;
    RUN(&c, r, btree_delete_prepare(&c, &tree, k, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);
    btree_delete_apply(&c, &a, &tree, k);
    cache_unpin_all(&c);
    present[key] = false;
    keys_in_tree--;
}

static void test_btree_init(u64 *rng, u32 cache_size, u16 key_size) {
    CHECK(cache_size <= TEST_CACHE_SLOTS_MAX);
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    sprawl_io io = mem_io_adapter(&m);
    cache_init(&c, pages, slots, cache_size, buckets, CACHE_BUCKETS(cache_size), io);
    c.generation = 2;

    simple_alloc_init(&sa);
    a = simple_alloc_adapter(&sa);
    table = (sprawl_table){
        .id = 1,
        .key_size = key_size,
        .value_size = TEST_VALUE_SIZE_BYTES,
    };

    tree = (sprawl_tree){
        .table = &table,
        .root = 0,
        .height = 0,
    };

    keys_in_tree = 0;
}

static void shuffle(u32 *arr, u32 count, u64 *rng) {
    for (u32 i = 0; i < count - 1; i++) {
        u32 j = (u32)(i + rng_next(rng) / (UINT64_MAX / (count - i) + 1));
        u32 tmp = arr[j];
        arr[j] = arr[i];
        arr[i] = tmp;
    }
}

static void populate(u64 *rng, u32 inserts) {
    memset(present, 0, sizeof(present));
    for (u32 i = 0; i < ENTRY_COUNT; i++) {
        values[i] = (u32)rng_next(rng);
        insert_order[i] = i;
    }

    shuffle(insert_order, ENTRY_COUNT, rng);

    // check
    for (u32 i = 0; i < inserts; i++) {
        u32 idx = insert_order[i];
        insert_one(idx, values[idx]);
        if (i % 5 == 0) advance();
    }

    advance();
    cache_drop_all(&c);
}

static void shuffle_deletes(u64 *rng) {
    delete_next = 0;
    for (u32 i = 0; i < ENTRY_COUNT; i++) {
        delete_order[i] = i;
    }

    shuffle(delete_order, ENTRY_COUNT, rng);
}

static bool next_delete(u32 *key_out) {
    for (u32 i = delete_next; i < ENTRY_COUNT; i++) {
        u32 key = delete_order[i];
        if (present[key]) {
            *key_out = key;
            delete_next = i + 1;
            return true;
        }
    }
    
    return false; // tree is empty
}

static void prune_random(u64 *rng, u32 deletes) {
    CHECK(deletes < keys_in_tree);
    shuffle_deletes(rng);

    for (u32 i = 0; i < deletes; i++) {
        u32 idx;
        CHECK(next_delete(&idx));
        delete_one(idx);
    }

    advance();
    cache_drop_all(&c);
}

static void build_tree(u64 *rng, u8 key_size, u32 n) {
    test_btree_init(rng, STORE_CACHE_SLOTS_MIN, key_size);
    populate(rng, n);
    check_model();
}

static void build_small_tree(u64 *rng) {
    test_btree_init(rng, STORE_CACHE_SLOTS_MIN, TEST_KEY_SIZE_BYTES);
    populate(rng, leaf_cap() * 3);
    check_model();
}

static void test_btree_get(u64 *rng) {
    test_btree_init(rng, STORE_CACHE_SLOTS_MIN, TEST_KEY_SIZE_BYTES);
    u32 inserts = leaf_cap() * 3;
    populate(rng, inserts);
    check_model();

    u32 reinsert_count = (u32)(1 + rng_next(rng) % inserts);
    for (u32 i = 0; i < reinsert_count; i++) {
        u32 idx = insert_order[rng_next(rng) % inserts];
        values[idx] = (u32)rng_next(rng);

        insert_one(idx, values[idx]);

        if (i % 5 == 0) advance();
    }

    advance();
    cache_drop_all(&c);

    check_model();
}

static bool key_increment(u8 *key, u32 size) {
    bool carry = false;
    for (u32 i = 0; i < size; i++) {
        u32 byte = size - 1 - i;
        carry = key[byte] == 0xFF;
        key[byte]++;
        if (!carry) return true;
    }

    return !carry;
}

static void scan_all(u32 entries_in_tree) {
    bool found;
    u8 k[KEY_SIZE_MAX] = {0};
    u8 k_out[KEY_SIZE_MAX] = {0};
    u8 v[VALUE_SIZE_MAX] = {0};

    u8 k_prev[KEY_SIZE_MAX] = {0};
    u32 next = 0;
    u32 seen = 0;
    bool more = true;
    while (more) {
        SprawlResult r;
        RUN(&c, r, cache_reserve(&c, tree.height * 2));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, btree_seek(&c, &tree, k, k_out, v, &found));
        CHECK(r == SprawlResult_OK);
        cache_unpin_all(&c);

        u32 model_key = model_next(next);
        if (model_key == ENTRY_COUNT) { 
            CHECK(!found); 
            break;
        }

        CHECK(found);
        u32 key_received = get_u32be(k_out);
        CHECK(key_received == model_key);
        CHECK(get_u32le(v) == values[model_key]); 
        CHECK(seen == 0 || memcmp(k_prev, k_out, table.key_size) < 0); // in-order check
        memcpy(k_prev, k_out, table.key_size);
        seen++;
        next = key_received + 1;

        memcpy(k, k_out, table.key_size);
        more = key_increment(k, table.key_size);
    }

    CHECK(seen == entries_in_tree);
}

static void test_btree_seek(u64 *rng) {
    // Seek on an empty tree
    {
        test_btree_init(rng, STORE_CACHE_SLOTS_MIN, TEST_KEY_SIZE_BYTES);

        bool found;
        u8 k[KEY_SIZE_MAX] = {0};
        u8 v[VALUE_SIZE_MAX] = {0};

        SprawlResult r;
        RUN(&c, r, btree_seek(&c, &tree, k, k, v, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(!found);
    }

    // Returns the right values
    {
        u32 key_count = ENTRY_COUNT / 2;
        build_tree(rng, KEY_SIZE_MAX, key_count);


        for (u32 i = 0; i < key_count + 1; i++) {
            u8 k[KEY_SIZE_MAX] = {0};
            put_u32be(k, i);
            bool found;
            u8 key_out[KEY_SIZE_MAX] = {0};
            u8 value_out[VALUE_SIZE_MAX] = {0};

            SprawlResult r;
            RUN(&c, r, cache_reserve(&c, tree.height * 2));
            CHECK(r == SprawlResult_OK);
            RUN(&c, r, btree_seek(&c, &tree, k, key_out, value_out, &found));
            CHECK(r == SprawlResult_OK);
            cache_unpin_all(&c);

            u32 key_received = get_u32be(key_out);
            u32 value_received = get_u32le(value_out);
            u32 model_key = model_next(i);

            if (model_key == ENTRY_COUNT) {
                CHECK(!found);
            } else {
                CHECK(found);
                CHECK(key_received == model_key);
                CHECK(value_received == values[model_key]);
            }
        }
    }

    // Scan returns all keys
    {
        u32 key_count = ENTRY_COUNT / 2;
        build_tree(rng, KEY_SIZE_MAX, key_count);
        scan_all(key_count);
    }

    // scan after random deletes
    {
        u32 key_count = ENTRY_COUNT / 2;
        build_tree(rng, KEY_SIZE_MAX, key_count);
        
        u32 deletes = (u32)(1 + rng_next(rng) % (key_count - 1));
        prune_random(rng, deletes);
        check_model();
        scan_all((key_count) - deletes);
    }
}

static void test_btree_delete(u64 *rng) {
    // Delete all keys in a tree
    {
        build_small_tree(rng);
        u32 deletes = 0;
        u32 to_delete[ENTRY_COUNT];

        u32 i = 0;
        while (i < ENTRY_COUNT && deletes < keys_in_tree) {
            if (present[i]) {
                to_delete[deletes++] = i;
            }
            i++;
        }

        CHECK(deletes == keys_in_tree);
        shuffle(to_delete, deletes, rng);

        for (i = 0; i < deletes; i++) {
            delete_one(to_delete[i]);
            check_model();
        }

        CHECK(tree.height == 0);
        CHECK(tree.root == 0);
    }

    // Try to delete a key that doesn't exist
    {
        build_small_tree(rng);

        u32 to_delete = ENTRY_COUNT;
        for (u32 i = 0; i < ENTRY_COUNT; i++) {
            if (!present[i]) {
                to_delete = i;
                break;
            }
        }
        CHECK(to_delete < ENTRY_COUNT);

        SprawlResult r;
        RUN(&c, r, cache_reserve(&c, tree.height));
        CHECK(r == SprawlResult_OK);
        u8 key[KEY_SIZE_MAX] = {0};
        put_u32be(key, to_delete);
        bool found;
        RUN(&c, r, btree_delete_prepare(&c, &tree, key, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(!found);
        cache_unpin_all(&c);
        check_model();
    }

    // Forced multi-level collapse
    {
        build_tree(rng, KEY_SIZE_MAX, ENTRY_COUNT);
        u32 to_delete[ENTRY_COUNT - 2];
        u32 i = 0;
        for (u32 j = 1; j < ENTRY_COUNT - 1; j++) {
            to_delete[i++] = j;
        }

        shuffle(to_delete, ENTRY_COUNT - 2, rng);

        CHECK(tree.height >= 3);
        u8 initial_height = tree.height;

        // delete a range of keys to empty out pages one-by-one
        for (i = 0; i < ENTRY_COUNT - 2; i++) {
            u32 key = to_delete[i];
            delete_one(key);
            check_model();
            CHECK(tree.height == initial_height);
        }

        // the tree root now has children 0 and 255 at full height
        CHECK(keys_in_tree == 2);

        // delete 0; the tree should collapse down to a leaf root with 255 only
        delete_one(0);

        advance();
        CHECK(tree.height == initial_height);
        check_tree(1);

        // re-insert key 0 to force a root collapse 
        insert_one(0, values[0]);
        advance();

        CHECK(tree.height == 1);
        check_tree(2);
        check_all(ENTRY_COUNT);
    }
}

static void test_btree_batched_ops(u64 *rng) {
    u32 cache_size = 64;
    test_btree_init(rng, cache_size, KEY_SIZE_MAX);
    populate(rng, 100);

    u32 batch_max = ((u32)PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (table.key_size + 8) - 1;
    CHECK(batch_max <= 16);

    u32 root_splits = 0;
    u32 root_collapses = 0;
    for (u32 step = 0; step < 2000; step++) {
        u32 batch_size = (u32)(1 + rng_next(rng) % batch_max);

        u8 op = rng_next(rng) % 2;
        if (tree.height == 0) op = 0;

        u8 initial_height = tree.height;
        switch (op) {
        case 0: {
                // insert
                SprawlResult r;
                RUN(&c, r, cache_reserve(&c, batch_size * (u32)(2 * tree.height + 1)));
                CHECK(r == SprawlResult_OK);
                u32 new_keys[16];
                u32 new_values[16];

                for (u32 i = 0; i < batch_size; i++) {
                    new_keys[i] = (u32)(rng_next(rng) % ENTRY_COUNT);
                    new_values[i] = (u32)rng_next(rng);
                    u8 k[KEY_SIZE_MAX] = {0};
                    put_u32be(k, new_keys[i]);
                    RUN(&c, r, btree_insert_prepare(&c, &tree, k));
                    CHECK(r == SprawlResult_OK);
                }

                for (u32 i = 0; i < batch_size; i++) {
                    u8 k[KEY_SIZE_MAX] = {0};
                    u8 v[KEY_SIZE_MAX] = {0};
                    put_u32be(k, new_keys[i]);
                    put_u32le(v, new_values[i]);
                    btree_insert_apply(&c, &a, &tree, k, v);

                    if (!present[new_keys[i]]) {
                        keys_in_tree++;
                    }
                    present[new_keys[i]] = true;
                    values[new_keys[i]] = new_values[i];
                }
            } break;
        case 1: {
                // delete
                shuffle_deletes(rng);
                if (batch_size > keys_in_tree) batch_size = keys_in_tree;

                SprawlResult r;
                RUN(&c, r, cache_reserve(&c, batch_size * tree.height));
                CHECK(r == SprawlResult_OK);

                u32 to_delete[16];
                for (u32 i = 0; i < batch_size; i++) {
                    CHECK(next_delete(&to_delete[i]));
                    u8 k[KEY_SIZE_MAX] = {0};
                    put_u32be(k, to_delete[i]);
                    bool found;
                    RUN(&c, r, btree_delete_prepare(&c, &tree, k, &found));
                    CHECK(r == SprawlResult_OK);
                    CHECK(found);
                }

                for (u32 i = 0; i < batch_size; i++) {
                    u8 k[KEY_SIZE_MAX] = {0};
                    put_u32be(k, to_delete[i]);
                    btree_delete_apply(&c, &a, &tree, k);

                    keys_in_tree--;
                    present[to_delete[i]] = false;
                }
            } break;
        }
        cache_unpin_all(&c);
        advance();

        if (tree.height > initial_height) root_splits++;
        if (tree.height < initial_height) root_collapses++;
        if (step % 3 == 0) check_model();
    }

    check_model();

    CHECK(root_splits > 0);
    CHECK(root_collapses > 0);
}

static u64 find_leaf(u32 i) {
    u64 n = tree.root;
    for (u8 level = (u8)(tree.height - 1); level > 0; level--) {
        n = t_child(m.pages[n], i);
    }
    return n;
}

static void test_btree_check(u64 *rng) {
    u64 entries;
    // case 1: leaf key swap
    {
        build_small_tree(rng);
        u8 *leaf = m.pages[find_leaf(0)];
        u8 *key0 = t_key(leaf, 0);
        u8 *key1 = t_key(leaf, 1);
        u8 tmp[KEY_SIZE_MAX];
        memcpy(tmp, key0, table.key_size);
        memcpy(key0, key1, table.key_size);
        memcpy(key1, tmp, table.key_size);

        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 2: leaf->count = 0   
    {
        build_small_tree(rng);
        u8 *leaf = m.pages[find_leaf(0)];
        sprawl_page_header h;
        page_header_read(leaf, &h);
        h.count = 0;
        page_header_write(leaf, &h);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 3: leaf->count > cap
    {
        build_small_tree(rng);
        u64 n = tree.root;
        for (u8 level = (u8)(tree.height - 1); level > 0; level--) {
            u8 *branch = m.pages[n];
            n = t_child(branch, (u32)PAGE_COUNT(branch) - 1);
        }

        u8 *leaf = m.pages[n];
        sprawl_page_header h;
        page_header_read(leaf, &h);

        for (u32 i = h.count; i <= leaf_cap(); i++) {
            memset(t_key(leaf, i), 0, table.key_size);
            put_u32be(t_key(leaf, i), ENTRY_COUNT + i);
        }

        h.count = (u16)leaf_cap();
        page_header_write(leaf, &h);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_OK);

        h.count = (u16)(leaf_cap() + 1);
        page_header_write(leaf, &h);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 4: separator too high
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        u8 *child = m.pages[t_child(root, 1)];
        memcpy(t_key(root, 1), t_key(child, 1), table.key_size);
        page_checksum_write(root);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 5: high bound key mismatch
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        u8 *child = m.pages[t_child(root, 0)];
        u16 child_count = get_u16le(child + 8);
        memcpy(t_key(child, child_count - 1), t_key(root, 1), table.key_size);
        page_checksum_write(child);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 6: pagenum mismatch
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        u8 *child1 = m.pages[t_child(root, 1)];
        sprawl_page_header h;
        page_header_read(child1, &h);
        h.page_num = get_u64le(t_value(root, tree.height-1, 0));
        page_header_write(child1, &h);
        page_checksum_write(child1);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 7: child key mismatch
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        put_u64le(t_value(root, 1, 0), t_child(root, 1));
        page_checksum_write(root);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 8: kind mismatch
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        put_u64le(t_value(root, tree.height-1, 0), tree.root);
        page_checksum_write(root);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 9: out-of-bounds page
    {
        build_small_tree(rng);
        u8 *root = m.pages[tree.root];
        put_u64le(t_value(root, tree.height-1, 0), sa.counter + 10);
        page_checksum_write(root);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 10: leaf level mismatch
    {
        build_small_tree(rng);
        u8 *leaf = m.pages[find_leaf(0)];
        leaf[6] = 1; // bypass page_header_write, which checks kind before writing
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 11: generation mismatch
    {
        build_small_tree(rng);
        u8 *leaf = m.pages[find_leaf(0)];
        sprawl_page_header h;
        page_header_read(leaf, &h);
        h.generation = c.generation; // child has newer generation than parent
        page_header_write(leaf, &h);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }

    // case 12: entries mismatch
    {
        build_small_tree(rng);
        u8 *leaf = m.pages[find_leaf(0)];
        sprawl_page_header h;
        page_header_read(leaf, &h);
        h.count--;
        page_header_write(leaf, &h);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_OK);
        CHECK(entries == keys_in_tree - 1);
    }

    // case 13: inherited lower-bound mismatch
    {
        test_btree_init(rng, STORE_CACHE_SLOTS_MIN, KEY_SIZE_MAX);
        populate(rng, ENTRY_COUNT);
        CHECK(tree.height >= 3);

        u64 n = t_child(m.pages[tree.root], 1);
        for (u8 level = (u8)(tree.height - 2); level > 0; level--) {
            n = t_child(m.pages[n], 0);
        }

        u8 *leaf = m.pages[n];
        memset(t_key(leaf, 0), 0, table.key_size);
        page_checksum_write(leaf);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);

    }

    // case 14: branch level mismatch 
    {
        test_btree_init(rng, STORE_CACHE_SLOTS_MIN, KEY_SIZE_MAX);
        populate(rng, ENTRY_COUNT);
        CHECK(tree.height >= 3);

        u8 *branch = m.pages[t_child(m.pages[tree.root], 0)];
        sprawl_page_header h;
        page_header_read(branch, &h);
        h.level++;
        page_header_write(branch, &h);
        page_checksum_write(branch);
        CHECK(run_check(&entries) == SprawlResult_Corrupt);
    }
}

static void test_btree_random(u64 *rng) {
    test_btree_init(rng, STORE_CACHE_SLOTS_MIN, 64);
    populate(rng, ENTRY_COUNT / 2);

    for (u32 i = 0; i < 10000; i++) {
        u32 key = rng_next(rng) % ENTRY_COUNT;
        if (present[key]) {
            // replace or delete
            if (rng_next(rng) % 2 == 0) {
                values[key] = (u32)rng_next(rng);
                insert_one(key, values[key]);
            } else {
                delete_one(key);
            }
        } else {
            // insert (or attempt delete)
            if (rng_next(rng) % 10 > 0) {
                values[key] = (u32)rng_next(rng);
                insert_one(key, values[key]);
            } else {
                SprawlResult r;
                RUN(&c, r, cache_reserve(&c, tree.height * 2));
                CHECK(r == SprawlResult_OK);
                u8 k[KEY_SIZE_MAX] = {0};
                put_u32be(k, key);
                bool found;
                RUN(&c, r, btree_delete_prepare(&c, &tree, k, &found));
                CHECK(r == SprawlResult_OK);
                CHECK(!found);
                cache_unpin_all(&c);
            }
        } 
        if (i % 5 == 0) advance();
        if (i % 100 == 0) {
            advance();
            check_model();
        }
    }

    advance();
    cache_drop_all(&c);

    check_model();
}

void test_btree(u64 seed) {
    TIMED(test_btree_get(&seed));
    TIMED(test_btree_seek(&seed));
    TIMED(test_btree_delete(&seed));
    TIMED(test_btree_batched_ops(&seed));
    TIMED(test_btree_check(&seed));
    TIMED(test_btree_random(&seed));
}
