#include <stdint.h>
#include <string.h>
#include "alloc.h"
#include "btree.h"
#include "bytes.h"
#include "freelist.h"
#include "mem_io.h"
#include "page.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "store.h"
#include "tests.h"

#define TEST_CACHE_SLOTS_MAX 64
#define TABLE_KEY_SIZE 8
#define TABLE_VALUE_SIZE 8
#define BATCH_SIZE 40
#define PATCH_CASES 13
#define SEQ_MAX 2048
#define BIG_TXN_BATCH_COUNT 8

// io
static mem_io m;

// cache
static u8 pages[TEST_CACHE_SLOTS_MAX][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[TEST_CACHE_SLOTS_MAX];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(TEST_CACHE_SLOTS_MAX)];
static sprawl_cache c;
static sprawl_store s;

// store
static sprawl_table tables[STORE_TABLES_MAX];
static sprawl_table bad[STORE_TABLES_MAX];
static u8 doc_a[16];
static u8 doc_b[16];

// model
static u32 batches;
static u32 batches_max;
static u64 seq_model;
static u32 batches_at[SEQ_MAX];

// test scratch
static bool seen[MEM_IO_PAGES_MAX];
static u8 table_count;
static const u8 *doc;
static u32 patch_case;

// reset store state
static void restart(void) {
    memset(&s, 0, sizeof(s));
    cache_init(&c, pages, slots, STORE_CACHE_SLOTS_MIN, buckets, CACHE_BUCKETS(STORE_CACHE_SLOTS_MIN), mem_io_adapter(&m));
}

// reset model state
static void fresh(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    restart();
    batches = 0;
    batches_max = 0;
    seq_model = 0;
    memset(batches_at, 0xFF, sizeof(batches_at));
}

// insert one key into the document
static SprawlResult insert_one(sprawl_tree *t, u32 key) {
    u8 k[KEY_SIZE_MAX] = {0};
    u8 v[VALUE_SIZE_MAX] = {0};
    put_u32be(k, key);
    put_u32be(v, key * 7 + 1);
    u32 n = 2u * t->height + 1;

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, n + FL_RESERVE(n)));
    if (r != SprawlResult_OK) return r;
    RUN(&c, r, freelist_prepare(&s.f, n));
    if (r != SprawlResult_OK) return r;
    RUN(&c, r, btree_insert_prepare(&c, t, k));
    if (r != SprawlResult_OK) return r;

    sprawl_alloc a = store_alloc(&s);
    btree_insert_apply(&c, &a, t, k, v);
    cache_unpin_all(&c);

    return SprawlResult_OK;
}

static void insert_one_ok(sprawl_tree *t, u32 key) {
    SprawlResult r = insert_one(t, key);
    CHECK(r == SprawlResult_OK);
}

// insert the next batch of keys into the document
static void insert_batch(void) {
    CHECK(table_count > 0);
    sprawl_tree *t = &s.trees[batches % table_count];
    for (u32 i = 0; i < BATCH_SIZE ; i++) {
        insert_one_ok(t, batches * BATCH_SIZE + i);
    }
    batches++;
    if (batches_max < batches) batches_max = batches;
}

// create and verify success
static void create_ok(const u8 *d, u8 count) {
    table_count = count;
    doc = d;
    SprawlResult r;
    RUN(&c, r, store_create(&s, &c, tables, count, d));
    CHECK(r == SprawlResult_OK);
    seq_model = 1;
    batches_at[1] = 0;
}

// persist and verify success
static void persist_ok(void) {
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);

    for (u32 i = 0; i < MEM_IO_PAGES_MAX; i++) {
        CHECK(!m.unflushed[i]);
    }

    seq_model++;
    CHECK(s.seq_num == seq_model);
    batches_at[seq_model] = batches;
}

// check that document tree contents match the test model's data
static void check_data(void) {
    for (u32 b = 0; b < batches_max; b++) {
        const sprawl_tree *t = &s.trees[b % table_count];
        for (u32 j = 0; j < BATCH_SIZE; j++) {
            u32 key = (b * BATCH_SIZE) + j;
            u8 k[KEY_SIZE_MAX] = {0};
            u8 v[VALUE_SIZE_MAX] = {0};
            put_u32be(k, key);
            bool found;
            SprawlResult r;
            RUN(&c, r, cache_reserve(&c, TREE_HEIGHT_MAX));
            CHECK(r == SprawlResult_OK);
            RUN(&c, r, btree_get(&c, t, k, v, &found));
            CHECK(r == SprawlResult_OK);
            cache_unpin_all(&c);

            CHECK(found == (b < batches));
            if (found) CHECK(get_u32be(v) == key * 7 + 1);
        }
    }
}

static void visit(void *ctx, u64 n) {
    (void)ctx;
    CHECK(2 <= n && n < s.f.page_count);
    CHECK(!seen[n]);
    seen[n] = true;
}   

// check btree and freelist integrity, and verify 
// that there are no orphaned pages 
static void check_partition(void) {
    memset(seen, 0, sizeof(seen));
    SprawlResult r;
    for (u32 i = 0; i < s.table_count; i++) {
        btree_check_state bcs = {0};
        u64 entries;
        RUN(&c, r, btree_check(&c, &s.trees[i], &bcs, visit, NULL, &entries));
        CHECK(r == SprawlResult_OK);

        u64 expected = 0;
        for (u32 b = i; b < batches; b += table_count) expected += BATCH_SIZE;
        CHECK(entries == expected); 
    }
    
    freelist_check_state flcs = {0};
    u64 fl_entries;
    RUN(&c, r, freelist_check(&s.f, &flcs, visit, NULL, &fl_entries));
    CHECK(r == SprawlResult_OK);
        
    for (u64 n = 2; n < s.f.page_count; n++) {
        CHECK(seen[n]);
    }
}

// attempt to open the saved document and return the response
static SprawlResult reopen(const sprawl_table *t, u8 count) {
    restart();
    SprawlResult r;
    RUN(&c, r, store_open(&s, &c, t, count));
    return r;
}

// open the saved document and verify its integrity. 
// opened document must have seq_num between seq_lo and seq_hi.
// advances the model to the opened document
static u64 reopen_ok(u64 seq_lo, u64 seq_hi) {
    CHECK(reopen(tables, table_count) == SprawlResult_OK);
    CHECK(seq_lo <= s.seq_num && s.seq_num <= seq_hi);
    CHECK(memcmp(s.doc_id, doc, 16) == 0);
    CHECK(batches_at[s.seq_num] != UINT32_MAX);

    for (u32 i = 0; i < MEM_IO_PAGES_MAX; i++) {
        CHECK(!m.unflushed[i]);
    }

    seq_model = s.seq_num;
    batches = batches_at[s.seq_num];

    check_data();
    check_partition();
    return s.seq_num;
}

static void damage(u64 *rng, u64 page_num) {
    m.pages[page_num][rng_next(rng) % PAGE_SIZE_BYTES] ^= 0xFF;
}

// verify that corrupting either page does not brick the entire file.
// at most, one persist is lost (if the newer superblock is damaged)
static void each_page_loss(u64 *rng, void (*mutate)(u64 *,u64)) {
    u64 newest = seq_model;
    u64 opened[2];

    // find the persists for both pages. we force reopen to load each 
    // page by invalidating the other one, and then record the seq_num 
    // of the valid page.
    for (u64 p = 0; p < 2; p++) {
        u8 saved[PAGE_SIZE_BYTES];
        memcpy(saved, m.pages[p], PAGE_SIZE_BYTES);
        mutate(rng, p);

        if (reopen(tables, table_count) == SprawlResult_Corrupt) {
            opened[p] = 0;
        } else {
            opened[p] = reopen_ok(newest - 1, newest);
        }
        memcpy(m.pages[p], saved, PAGE_SIZE_BYTES);
    }

    u64 lo = opened[0] < opened[1] ? opened[0] : opened[1];
    u64 hi = opened[0] < opened[1] ? opened[1] : opened[0];
    CHECK(hi == newest);
    CHECK(lo == newest - 1);

    reopen_ok(newest, newest);
}

// new documents open at seq 1 with no rows
static void test_store_new_document_is_empty(u64 *rng) {
    const u8 counts[] = { 0, 1, 2, STORE_TABLES_MAX };
    for (u32 i = 0; i < sizeof(counts); i++) {
        fresh(rng);
        create_ok(doc_a, counts[i]);
        reopen_ok(1, 1);
    }
}

// after any sequence of persists, reopening the file always matches the most recent
static void test_store_reopen(u64 *rng, u8 count) {
    fresh(rng);
    create_ok(doc_a, count);
    for (u32 i = 0; i < 16; i++) {
        if (rng_next(rng) % 4 != 0) insert_batch();
        persist_ok();
        if (rng_next(rng) % 2 == 0) reopen_ok(seq_model, seq_model);
    }
    reopen_ok(seq_model, seq_model);
}

// superblock damage should lose at most one persist of writes
static void test_store_damaged_superblock(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    each_page_loss(rng, damage);

    for (u32 i = 0; i < 6; i++) {
        insert_batch();
        persist_ok();
        each_page_loss(rng, damage);
    }
}

// a damaged superblock should be replaced with a corrected one 
// on the next persist
static void test_store_superblock_repair(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    for (u32 i = 0; i < 3; i++) {
        insert_batch();
        persist_ok();
    }

    u64 newest = seq_model;

    // damage the newer page to force-open the older one
    u8 saved[PAGE_SIZE_BYTES];
    memcpy(saved, m.pages[0], PAGE_SIZE_BYTES);
    damage(rng, 0);

    if (reopen_ok(newest - 1, newest) == newest) {
        memcpy(m.pages[0], saved, PAGE_SIZE_BYTES);
        damage(rng, 1);
        reopen_ok(newest - 1, newest - 1);
    }

    // write and persist should repair and replace the damaged new page, 
    // and retain the seq_num adjacency
    insert_batch();
    persist_ok();
    CHECK(seq_model == newest);
    reopen_ok(newest, newest);
    each_page_loss(rng, damage);
}

// files with no superblock (or with damage to both superblocks) should 
// refuse to open
static void test_store_no_superblock(u64 *rng) {
    fresh(rng);
    // open a file that has never been created
    CHECK(reopen(tables, 2) == SprawlResult_Corrupt);

    fresh(rng);
    create_ok(doc_a, 2);
    insert_batch();
    persist_ok();

    // corrupt both pages
    damage(rng, 0);
    damage(rng, 1);
    CHECK(reopen(tables, table_count) == SprawlResult_Corrupt);
}

// creating a new file on top of an old one should refuse to open
static void test_store_document_overwrite(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    insert_batch();
    persist_ok();
    restart();
    create_ok(doc_b, 2);
    CHECK(reopen(tables, table_count) == SprawlResult_Corrupt);
}

// opening documents with mismatched table data should fail
static void test_store_bad_tables(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    insert_batch();
    persist_ok();
    insert_batch();
    persist_ok();

    // different counts
    CHECK(reopen(tables, 1) == SprawlResult_Corrupt);
    CHECK(reopen(tables, 3) == SprawlResult_Corrupt);

    // different id
    memcpy(bad, tables, sizeof(bad));
    bad[1].id = 9;
    CHECK(reopen(bad, 2) == SprawlResult_Corrupt);

    // different key/value sizes
    memcpy(bad, tables, sizeof(bad));
    bad[1].key_size = TABLE_KEY_SIZE + 1;
    CHECK(reopen(bad, 2) == SprawlResult_Corrupt);

    memcpy(bad, tables, sizeof(bad));
    bad[1].value_size = TABLE_VALUE_SIZE + 1;
    CHECK(reopen(bad, 2) == SprawlResult_Corrupt);

    // refused opens should not modify the file; a normal 
    // open should succeed
    reopen_ok(seq_model, seq_model);
}

// io errors on open are reported correctly to the caller 
// as IOError
static void test_store_open_io_error(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    insert_batch();
    persist_ok();

    u64 newest = seq_model;

    // force failures on the kth io call, increasing k until 
    // open returns OK
    for (u64 k = 1;; k++) {
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        SprawlResult r = reopen(tables, table_count);
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            // open must complete without 
            // reaching the failure call
            CHECK(m.calls < fail_at);
            // at least one failure path was 
            // exercised
            CHECK(k > 1);
            reopen_ok(newest, newest);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        reopen_ok(newest, newest);
    }
}

// io errors on persist are reported correctly to the caller 
// as IOError. the store latches into a failed state and does 
// not re-attempt to persist when asked (until re-opened)
static void test_store_persist_io_error(u64 *rng) {
    for (u64 k = 1;; k++) {
        fresh(rng);
        create_ok(doc_a, 2);
        insert_batch();
        persist_ok();

        // test against "store that was just opened" vs "store 
        // that was just persisted to"
        if (rng_next(rng) % 2 == 0) reopen_ok(seq_model, seq_model);

        u64 before = seq_model;
        insert_batch();
        batches_at[before + 1] = batches;
        
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        SprawlResult r;
        RUN(&c, r, store_persist(&s));
        if (r == SprawlResult_OK) {
            // as in the open_io_error tests: persist must 
            // complete without reaching the failure call,
            // and must have exercised at least one failure 
            // path before reaching here
            CHECK(m.calls < fail_at);
            CHECK(k > 1);
            m.fail_call = 0;
            reopen_ok(before + 1, before + 1);
            break;
        }
        CHECK(r == SprawlResult_IOError);

        // re-persisting does not try to write again
        CHECK(store_persist(&s) == SprawlResult_IOError);
        CHECK(m.request_queue_size == 0);

        m.fail_call = 0;
        reopen_ok(before, before + 1);
    }
}

// violate a superblock invariant and write a valid checksum to the given page.
static void patch(u64 *rng, u64 page_num) {
    u8 *p = m.pages[page_num];
    u8 *t1 = p + SB_OFFSET_TABLES + SB_TABLE_SIZE;
    u64 seq = get_u64le(p + SB_OFFSET_SEQNUM);
    u64 page_count = get_u64le(p + SB_OFFSET_PAGECOUNT);

    switch (patch_case) {
        // bad pagecount
        case 0: put_u64le(p + SB_OFFSET_PAGECOUNT, 1); break;
        // bad document version
        case 1: put_u16le(p + SB_OFFSET_VERSION, SPRAWL_DOCUMENT_VERSION + 1); break;
        // page_num slot mismatch (page 0 = even, page 1 = odd)
        case 2: put_u64le(p + 16, 1 - page_num); break;
        // seq_num and header generation mismatch
        case 3: put_u64le(p + SB_OFFSET_SEQNUM, seq + 2); break;
        // seq_num slot mismatch (page 0 = even, page 1 = odd)
        case 4: {
            put_u64le(p + SB_OFFSET_SEQNUM, seq + 1); 
            put_u64le(p + 24, seq + 1); 
        } break;
        // too many tables
        case 5: p[SB_OFFSET_TABLECOUNT] = STORE_TABLES_MAX + 1; break;
        // bad reserved bytes
        case 6: p[SB_OFFSET_VERSION + 2 + rng_next(rng) % 6] = 1; break;
        case 7: p[SB_OFFSET_TABLECOUNT + 1 + rng_next(rng) % 3] = 1; break;
        // tree too tall
        case 8: t1[9] = TREE_HEIGHT_MAX + 1; break;
        // tree root/leaf mismatch
        case 9: t1[9] = 0; break;
        // root page is past the end of the file
        case 10: put_u64le(t1, page_count); break;
        // bad reserved bytes in table
        case 11: t1[14 + rng_next(rng) % 2] = 1; break;
        // freelist head is past the end of the file
        case 12: put_u64le(p + SB_OFFSET_FLHEAD, page_count); break;
        default: CHECK(false);
    }
    page_checksum_write(p);
}

// a superblock with a valid checksum but still contains bad data is 
// skipped
static void test_store_invalid_superblock(u64 *rng) {
    // an empty document can only have a bad pagecount
    fresh(rng);
    create_ok(doc_a, 2);
    persist_ok();
    patch_case = 0;
    each_page_loss(rng, patch);

    fresh(rng);
    create_ok(doc_a, 2);
    for (u32 i = 0; i < 3; i++) {
        insert_batch();
        persist_ok();
    }
    
    for (patch_case = 1; patch_case < PATCH_CASES; patch_case++) {
        each_page_loss(rng, patch);
    }
}

static void test_store_superblock_format(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, 2);
    for (u32 i = 0; i < 3; i++) {
        insert_batch();
        persist_ok();
    }

    // three persists puts us at seq 4 => page 0
    const u8 *p = m.pages[0];
    CHECK(get_u32le(p) == crc32c(p + 4, PAGE_SIZE_BYTES - 4)); // checksum
    CHECK(p[4] == 1);                           // kind: superblock
    CHECK(p[5] == 0);                           // table: none
    CHECK(get_u64le(p + 16) == 0);              // page_num
    CHECK(get_u64le(p + 24) == 4);              // generation = seq
    CHECK(get_u16le(p + 32) == 1);              // version
    CHECK(memcmp(p + 40, doc_a, 16) == 0);      // doc_id

    // seq_num, in LE byte order
    static const u8 seq_bytes[8] = {4, 0, 0, 0, 0, 0, 0, 0};
    CHECK(memcmp(p + 56, seq_bytes, 8) == 0);

    fl_cursor head = freelist_head(&s.f);
    CHECK(get_u64le(p + 64) == s.f.page_count);
    CHECK(get_u64le(p + 72) == head.page);
    CHECK(get_u32le(p + 80) == head.remaining);
    CHECK(p[84] == 2);                          // table_count

    for (u32 i = 0; i < 2; i++) {
        const u8 *t = p + 88 + (16 * i);
        CHECK(get_u64le(t) == s.trees[i].root);
        CHECK(t[8] == i + 1);                   // table_id
        CHECK(t[9] == s.trees[i].height);
        CHECK(get_u16le(t + 10) == TABLE_KEY_SIZE);
        CHECK(get_u16le(t + 12) == TABLE_VALUE_SIZE);
    }
}

// similar to mem_io_crash, but deterministically flushes superblocks only.
// all other unflushed pages are dropped
static void crash_keep_superblocks(void) {
    CHECK(m.request_queue_size == 0);
    for (u32 i = 0; i < MEM_IO_PAGES_MAX; i++) {
        if (!m.unflushed[i]) continue;
        if (i < 2) memcpy(m.flushed[i], m.pages[i], PAGE_SIZE_BYTES);
        else memcpy(m.pages[i], m.flushed[i], PAGE_SIZE_BYTES);
        m.unflushed[i] = false;
    }
}

// crashes during or after a persist should preserve the latest 
// on-disk persist, or the persist in progress if it made it to disk
// after the crash
static void test_store_crash(u64 *rng) {
    for (u64 i = 1;; i++) {
        fresh(rng);
        create_ok(doc_a, 2);
        insert_batch();
        persist_ok();

        u64 durable = seq_model;

        // power outage during a persist. any non-flushed page is at risk
        u64 attempt = durable + 1;
        insert_batch();
        batches_at[attempt] = batches;

        m.fail_all_from_call = m.calls + i;
        SprawlResult r;
        RUN(&c, r, store_persist(&s));
        m.fail_all_from_call = 0;

        // if the persist completed, only check the latest persist
        if (r == SprawlResult_OK) durable = attempt;
        crash_keep_superblocks();

        // as above: either the most recent persist survived (attempt), or 
        // the previous persist survived (durable)
        reopen_ok(durable, attempt);
        if (r == SprawlResult_OK) break;
    }
}

static SprawlResult run_big_transaction(void) {
    batches_max = batches + BIG_TXN_BATCH_COUNT;
    for (u32 i = batches; i < batches + BIG_TXN_BATCH_COUNT; i++) {
        u32 idx = i % table_count;
        for (u32 j = i * BATCH_SIZE; j < (i+1) * BATCH_SIZE; j++) {
            SprawlResult r = insert_one(&s.trees[idx], j);
            if (r != SprawlResult_OK) return r;
        }
    }

    return SprawlResult_OK;
}

// aborting a transaction that forced early writes restores the 
// store to its prior state
static void test_txn_large_abort(u64 *rng) {
    SprawlResult r;
    for (u32 k = 1;; k++) {
        fresh(rng);
        create_ok(doc_a, STORE_TABLES_MAX);
        insert_batch();
        persist_ok();

        
        u64 last_writes = m.writes;
        txn_begin(&s);
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        // fill the cache
        r = run_big_transaction();
        m.fail_call = 0;

        if (r == SprawlResult_OK) {
            CHECK(m.writes > last_writes);
            CHECK(k > 1);
            break;
        } else {
            CHECK(r == SprawlResult_IOError);
        }

        RUN(&c, r, txn_abort(&s));
        CHECK(r == SprawlResult_OK);
        check_data();
        check_partition();

        batches = batches_at[seq_model];
        insert_batch();
        persist_ok();
        reopen_ok(seq_model, seq_model);
    }

    RUN(&c, r, txn_abort(&s));
    CHECK(r == SprawlResult_OK);

    check_data();
    check_partition();
    batches = batches_at[seq_model];
    insert_batch();
    persist_ok();
    reopen_ok(seq_model, seq_model);
}

// aborting a transaction after the disk refuses a write 
// restores to pre-transaction state
static void test_txn_disk_full(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, STORE_TABLES_MAX);
    insert_batch();
    persist_ok();

    txn_begin(&s);

    u64 page_count = s.f.page_count;
    m.pages_count = (u32)s.f.page_count;

    SprawlResult r = run_big_transaction();
    CHECK(r == SprawlResult_NoSpace);
    
    RUN(&c, r, txn_abort(&s));
    CHECK(r == SprawlResult_OK);

    check_data();
    check_partition();
    CHECK(s.f.page_count == page_count);

    m.pages_count = MEM_IO_PAGES_MAX;
    insert_batch();
    persist_ok();
    reopen_ok(seq_model, seq_model);
}

// reopening after a crash mid-transaction restores pre-transaction state
static void test_txn_crash(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, STORE_TABLES_MAX);
    insert_batch();
    persist_ok();

    txn_begin(&s);

    u64 page_count = s.f.page_count;
    u64 writes = m.writes;
    SprawlResult r = run_big_transaction();
    CHECK(r == SprawlResult_OK);
    CHECK(m.writes > writes);
    mem_io_crash(&m, rng);

    reopen_ok(seq_model, seq_model);
    CHECK(s.f.page_count == page_count);
}

// a persisted transaction is durable
static void test_txn_commit(u64 *rng) {
    fresh(rng);
    create_ok(doc_a, STORE_TABLES_MAX);
    insert_batch();
    persist_ok();

    txn_begin(&s);
    SprawlResult r = run_big_transaction();
    CHECK(r == SprawlResult_OK);
   
    txn_commit(&s);
    batches += BIG_TXN_BATCH_COUNT;
    check_data();
    check_partition();
    persist_ok();
    u64 page_count = s.f.page_count;
    reopen_ok(seq_model, seq_model);
    CHECK(s.f.page_count == page_count);
}

void test_store(u64 seed) {
    for (u8 i = 0; i < 16; i++) {
        doc_a[i] = (u8)(0xA0 + i);
        doc_b[i] = (u8)(0xB0 + i);
    }

    for (u8 i = 0; i < STORE_TABLES_MAX; i++) {
        tables[i] = (sprawl_table){
            .id = (u8)(i + 1),
            .key_size = TABLE_KEY_SIZE,
            .value_size = TABLE_VALUE_SIZE,
        };
    }

    TIMED(test_store_new_document_is_empty(&seed));
    TIMED(test_store_reopen(&seed, 2));
    TIMED(test_store_reopen(&seed, STORE_TABLES_MAX));
    TIMED(test_store_damaged_superblock(&seed));
    TIMED(test_store_superblock_repair(&seed));
    TIMED(test_store_no_superblock(&seed));
    TIMED(test_store_document_overwrite(&seed));
    TIMED(test_store_bad_tables(&seed));
    TIMED(test_store_open_io_error(&seed));
    TIMED(test_store_persist_io_error(&seed));
    TIMED(test_store_invalid_superblock(&seed));
    TIMED(test_store_superblock_format(&seed));
    TIMED(test_store_crash(&seed));

    TIMED(test_txn_large_abort(&seed));
    TIMED(test_txn_disk_full(&seed));
    TIMED(test_txn_crash(&seed));
    TIMED(test_txn_commit(&seed));
}
