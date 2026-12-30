#include <stdint.h>
#include <string.h>
#include "btree.h"
#include "bytes.h"
#include "doc.h"
#include "mem_io.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "store.h"
#include "tests.h"

#define STROKE_SIZE_BYTES 16
#define MODEL_STROKES_MAX 64
#define CHUNKS_MAX 8
#define WRITERS_MAX 64

// fixtures
static u8 pages[DOC_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[DOC_CACHE_SLOTS];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(DOC_CACHE_SLOTS)];
static sprawl_table tables[DOC_TABLE_COUNT];
static sprawl_cache c;
static sprawl_store s;
static mem_io m;
static sprawl_doc d;

// model
static struct {
    sprawl_id id;
    u8 stroke[STROKE_SIZE_BYTES];
    u8 chunks[CHUNKS_MAX][CHUNK_SIZE_BYTES];
    bool has_chunk[CHUNKS_MAX];
    sprawl_dot dot;
    bool has_dot;
} model[MODEL_STROKES_MAX];
static u32 model_count;
static struct { 
    u64 id; 
    u32 max_seq;
} writers[WRITERS_MAX];
static u32 writer_count;

static void persist_ok(void) {
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
}

static void restart(u64 *rng) {
    memset(&s, 0, sizeof(s));
    cache_init(&c, pages, slots, DOC_CACHE_SLOTS, buckets, CACHE_BUCKETS(DOC_CACHE_SLOTS), mem_io_adapter(&m));
    doc_tables(tables, STROKE_SIZE_BYTES, CHUNK_SIZE_BYTES);
    SprawlResult r;
    RUN(&c, r, store_open(&s, &c, tables, DOC_TABLE_COUNT));
    CHECK(r == SprawlResult_OK);
    CHECK(writer_count < WRITERS_MAX);
    while (writers[writer_count].id == 0) writers[writer_count].id = rng_next(rng);
    doc_init(&d, &s, writers[writer_count].id); 
    writer_count++;
}

static void fresh(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    memset(&s, 0, sizeof(s));
    cache_init(&c, pages, slots, DOC_CACHE_SLOTS, buckets, CACHE_BUCKETS(DOC_CACHE_SLOTS), mem_io_adapter(&m));
    doc_tables(tables, STROKE_SIZE_BYTES, CHUNK_SIZE_BYTES);

    u8 doc_id[16];
    memset(doc_id, 0, sizeof(doc_id));
    SprawlResult r;
    RUN(&c, r, store_create(&s, &c, tables, DOC_TABLE_COUNT, doc_id));
    CHECK(r == SprawlResult_OK);
    memset(model, 0, sizeof(model));
    model_count = 0;
    memset(writers, 0, sizeof(writers));
    writer_count = 0;

    while (writers[writer_count].id == 0) writers[writer_count].id = rng_next(rng);
    doc_init(&d, &s, writers[writer_count].id); 
    writer_count++;
}

static u32 model_find_by_id(sprawl_id id) {
    for (u32 i = 0; i < model_count; i++) {
        if (sprawl_id_compare(model[i].id, id) == 0) return i;
    }
    CHECK(false);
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

static void check_model(void) {
    SprawlResult r;
    int expected_visible = 0;
    int expected_dead = 0;
    for (u32 i = 0; i < model_count; i++) {
        u8 stroke_out[STROKE_SIZE_BYTES];
        bool stroke_found;
        RUN(&c, r, doc_stroke_get(&d, model[i].id, stroke_out, &stroke_found));
        CHECK(r == SprawlResult_OK);
        CHECK(stroke_found);
        CHECK(memcmp(stroke_out, model[i].stroke, STROKE_SIZE_BYTES) == 0);

        for (u32 j = 0; j < CHUNKS_MAX; j++) {
            u8 chunk_out[CHUNK_SIZE_BYTES];
            bool chunk_found;
            RUN(&c, r, doc_points_get(&d, model[i].id, j, chunk_out, &chunk_found));
            CHECK(r == SprawlResult_OK);
            CHECK(chunk_found == model[i].has_chunk[j]);
            if (chunk_found) CHECK(memcmp(chunk_out, model[i].chunks[j], CHUNK_SIZE_BYTES) == 0);
        }

        bool visible;
        RUN(&c, r, doc_stroke_visible(&d, model[i].id, &visible));
        CHECK(r == SprawlResult_OK);
        CHECK(model[i].has_dot == visible);

        if (model[i].has_dot) expected_visible++;
        else expected_dead++;
    }

    for (u32 i = 0; i < writer_count; i++) {
        u32 max_seq_out;
        RUN(&c, r, doc_context_get(&d, writers[i].id, &max_seq_out));
        CHECK(r == SprawlResult_OK);
        CHECK(writers[i].max_seq == max_seq_out);
    }

    bool seen[MODEL_STROKES_MAX] = {0};
    bool found = true;
    int rows_scanned = 0;
    // DocTable_Stroke_Dots 
    u8 k[KEY_SIZE_MAX] = {0};
    while (found) {
        u8 k_out[KEY_SIZE_MAX] = {0};
        u8 v[VALUE_SIZE_MAX] = {0};
        sprawl_tree t = d.s->trees[DocTable_Stroke_Dots];
        RUN(&c, r, cache_reserve(&c, RESERVE_SEEK));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, btree_seek(&c, &t, k, k_out, v, &found));
        CHECK(r == SprawlResult_OK);
        cache_unpin_all(&c);
        if (!found) break;

        sprawl_id id = doc_id_key_get(k_out);
        u64 writer = get_u64be(k_out + 16);
        u32 seq_num = get_u32be(k_out + 24);
        
        u32 idx = model_find_by_id(id);
        CHECK(!seen[idx]);
        CHECK(model[idx].has_dot);
        CHECK(model[idx].dot.writer == writer);
        CHECK(model[idx].dot.seq == seq_num);

        seen[idx] = true;
        rows_scanned++;

        memcpy(k, k_out, tables[DocTable_Stroke_Dots].key_size);
        key_increment(k, tables[DocTable_Stroke_Dots].key_size);
    }
    CHECK(rows_scanned == expected_visible);

    // DocTable_Dot_Strokes
    memset(seen, 0, sizeof(seen));
    memset(k, 0, KEY_SIZE_MAX);
    found = true;
    rows_scanned = 0;
    while (found) {
        u8 k_out[KEY_SIZE_MAX] = {0};
        u8 v[VALUE_SIZE_MAX] = {0};
        sprawl_tree t = d.s->trees[DocTable_Dot_Strokes];
        RUN(&c, r, cache_reserve(&c, RESERVE_SEEK));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, btree_seek(&c, &t, k, k_out, v, &found));
        CHECK(r == SprawlResult_OK);
        cache_unpin_all(&c);
        if (!found) break;

        sprawl_id id = doc_id_value_get(v);
        u64 writer = get_u64be(k_out);
        u32 seq_num = get_u32be(k_out + 8);
        
        u32 idx = model_find_by_id(id);
        CHECK(!seen[idx]);
        CHECK(model[idx].has_dot);
        CHECK(model[idx].dot.writer == writer);
        CHECK(model[idx].dot.seq == seq_num);

        seen[idx] = true;
        rows_scanned++;

        memcpy(k, k_out, tables[DocTable_Dot_Strokes].key_size);
        key_increment(k, tables[DocTable_Dot_Strokes].key_size);
    }
    CHECK(rows_scanned == expected_visible);
    
    // DocTable_Dead
    memset(seen, 0, sizeof(seen));
    memset(k, 0, KEY_SIZE_MAX);
    found = true;
    rows_scanned = 0;
    while (found) {
        u8 k_out[KEY_SIZE_MAX] = {0};
        u8 v[VALUE_SIZE_MAX] = {0};
        sprawl_tree t = d.s->trees[DocTable_Dead];
        RUN(&c, r, cache_reserve(&c, RESERVE_SEEK));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, btree_seek(&c, &t, k, k_out, v, &found));
        CHECK(r == SprawlResult_OK);
        cache_unpin_all(&c);
        if (!found) break;

        sprawl_id id = doc_id_key_get(k_out);
        
        u32 idx = model_find_by_id(id);
        CHECK(!seen[idx]);
        CHECK(!model[idx].has_dot);

        seen[idx] = true;
        rows_scanned++;

        memcpy(k, k_out, tables[DocTable_Dead].key_size);
        key_increment(k, tables[DocTable_Dead].key_size);
    }
    CHECK(rows_scanned == expected_dead);
}

static void test_doc_id_issue(u64 *rng) {
    fresh(rng);

    sprawl_id id = doc_id_issue(&d, 5);
    CHECK(id.hlc == 327680);
    CHECK(id.writer == writers[writer_count - 1].id);

    id = doc_id_issue(&d, 5);
    CHECK(id.hlc == 327681);
    CHECK(id.writer == writers[writer_count - 1].id);

    id = doc_id_issue(&d, 4);
    CHECK(id.hlc == 327682);
    CHECK(id.writer == writers[writer_count - 1].id);
}

static void test_doc_stroke_create(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    sprawl_id id = {1, writers[writer_count - 1].id};
    u8 stroke[STROKE_SIZE_BYTES];
    for (int i = 0; i < STROKE_SIZE_BYTES; i++) {
        stroke[i] = (u8)rng_next(rng);
    }
    RUN(&c, r, doc_stroke_create(&d, id, stroke));
    CHECK(r == SprawlResult_OK);

    u8 stroke_out[STROKE_SIZE_BYTES];
    bool found;
    RUN(&c, r, doc_stroke_get(&d, id, stroke_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);
    CHECK(memcmp(stroke, stroke_out, STROKE_SIZE_BYTES) == 0);

    sprawl_id id2 = {2, writers[writer_count - 1].id};
    RUN(&c, r, doc_stroke_get(&d, id2, stroke_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(!found);
    
    bool visible;
    RUN(&c, r, doc_stroke_visible(&d, id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);

    u32 max_seq;
    RUN(&c, r, doc_context_get(&d, writers[writer_count - 1].id, &max_seq));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq == 0);
}

static void test_doc_stroke_add_dot(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    sprawl_id id = {1, writers[writer_count - 1].id};
    u8 stroke[STROKE_SIZE_BYTES];
    for (int i = 0; i < STROKE_SIZE_BYTES; i++) {
        stroke[i] = (u8)rng_next(rng);
    }
    RUN(&c, r, doc_stroke_create(&d, id, stroke));
    CHECK(r == SprawlResult_OK);
    
    bool visible;
    RUN(&c, r, doc_stroke_visible(&d, id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);

    sprawl_dot dot;
    RUN(&c, r, doc_stroke_add_dot(&d, id, &dot));
    CHECK(r == SprawlResult_OK);
    CHECK(dot.writer == writers[writer_count - 1].id);
    CHECK(dot.seq == 1);
    
    RUN(&c, r, doc_stroke_visible(&d, id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(visible);

    sprawl_dot last = dot;
    sprawl_dot current;
    for (int i = 0; i < 5; i++) {
        sprawl_id id_next = {(u64)i+2, writers[writer_count - 1].id};
        RUN(&c, r, doc_stroke_create(&d, id_next, stroke));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, doc_stroke_add_dot(&d, id_next, &current));
        CHECK(r == SprawlResult_OK);
        CHECK(current.seq - last.seq == 1);
        CHECK(current.writer == writers[writer_count - 1].id);
        last = current;
    }

    u32 seq;
    RUN(&c, r, doc_context_get(&d, writers[writer_count - 1].id, &seq));
    CHECK(r == SprawlResult_OK);
    CHECK(seq == current.seq);
    
    RUN(&c, r, doc_context_get(&d, writers[writer_count - 1].id + 1, &seq));
    CHECK(r == SprawlResult_OK);
    CHECK(seq == 0);
}

static void test_doc_stroke_visible(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    sprawl_id id_1 = {1, writers[writer_count - 1].id};
    sprawl_id id_2 = {2, writers[writer_count - 1].id};
    sprawl_id id_3 = {3, writers[writer_count - 1].id};
    u8 stroke[STROKE_SIZE_BYTES];
    for (int i = 0; i < STROKE_SIZE_BYTES; i++) {
        stroke[i] = (u8)rng_next(rng);
    }
    RUN(&c, r, doc_stroke_create(&d, id_1, stroke));
    CHECK(r == SprawlResult_OK);
    
    RUN(&c, r, doc_stroke_create(&d, id_2, stroke));
    CHECK(r == SprawlResult_OK);

    sprawl_dot dot;
    RUN(&c, r, doc_stroke_add_dot(&d, id_2, &dot));
    CHECK(r == SprawlResult_OK);
    
    bool visible;
    RUN(&c, r, doc_stroke_visible(&d, id_1, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);

    RUN(&c, r, doc_stroke_visible(&d, id_2, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(visible);

    RUN(&c, r, doc_stroke_visible(&d, id_3, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);
}

static void test_doc_points_chunks(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    sprawl_id id = {1, writers[writer_count - 1].id};
    u8 stroke[STROKE_SIZE_BYTES];
    for (int i = 0; i < STROKE_SIZE_BYTES; i++) {
        stroke[i] = (u8)rng_next(rng);
    }
    RUN(&c, r, doc_stroke_create(&d, id, stroke));
    CHECK(r == SprawlResult_OK);

    u8 chunks[CHUNKS_MAX][CHUNK_SIZE_BYTES];

    for (int i = 0; i < CHUNKS_MAX; i++) {
        for (int j = 0; j < CHUNK_SIZE_BYTES; j++) {
            chunks[i][j] = (u8)rng_next(rng);
        }
    }

    bool found;
    u8 chunk_out[CHUNK_SIZE_BYTES];
    u8 idxs[3] = {5, 0, 2};
    for (int i = 0; i < 3; i++) {
        u8 idx = idxs[i];
        RUN(&c, r, doc_points_put(&d, id, idx, chunks[i]));
        CHECK(r == SprawlResult_OK);
    }
    for (int i = 0; i < 3; i++) {
        u8 idx = idxs[i];
        RUN(&c, r, doc_points_get(&d, id, idx, chunk_out, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(memcmp(chunks[i], chunk_out, CHUNK_SIZE_BYTES) == 0);
        CHECK(found);
    }

    RUN(&c, r, doc_points_get(&d, id, 1, chunk_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(!found);
}

static void stroke_create(u64 *rng) {
    SprawlResult r;
    model[model_count].id = doc_id_issue(&d, 0);
    for (u32 j = 0; j < STROKE_SIZE_BYTES; j++) {
        model[model_count].stroke[j] = (u8)rng_next(rng);
    }

    RUN(&c, r, doc_stroke_create(&d, model[model_count].id, model[model_count].stroke));
    CHECK(r == SprawlResult_OK);

    model_count++;
}

static void stroke_chunks_fill(u64 *rng, u32 model_idx) {
    SprawlResult r;
    for (u32 i = 0; i < CHUNKS_MAX; i++) {
        for (u32 j = 0; j < CHUNK_SIZE_BYTES; j++) {
            model[model_idx].chunks[i][j] = (u8)rng_next(rng);
        }

        RUN(&c, r, doc_points_put(&d, model[model_idx].id, i, model[model_idx].chunks[i]));
        CHECK(r == SprawlResult_OK);

        model[model_idx].has_chunk[i] = true;
    }
}

static void test_doc_random(u64 *rng) {
    fresh(rng);
    SprawlResult r;

    u32 dotless_models[MODEL_STROKES_MAX];
    u32 dotless_count = 0;

    for (int i = 0; i < 400; i++) {
        u8 choice = rng_next(rng) % 4;

        switch (choice) {
            case 0: { // doc_stroke_create
                if (model_count == MODEL_STROKES_MAX) continue;
                stroke_create(rng);
                dotless_models[dotless_count++] = model_count - 1;
            } break;
            case 1: { // doc_points_put
                if (model_count == 0) continue;
                u32 model_idx = (u32)rng_next(rng) % model_count;
                u32 chunk_idx = (u32)rng_next(rng) % CHUNKS_MAX;

                for (u32 j = 0; j < CHUNK_SIZE_BYTES; j++) {
                    model[model_idx].chunks[chunk_idx][j] = (u8)rng_next(rng);
                }

                RUN(&c, r, doc_points_put(&d, model[model_idx].id, chunk_idx, model[model_idx].chunks[chunk_idx]));
                CHECK(r == SprawlResult_OK);

                model[model_idx].has_chunk[chunk_idx] = true;
            } break;
            case 2: { // doc_stroke_add_dot
                if (dotless_count == 0) continue;
                u32 dotless_idx = (u32)rng_next(rng) % dotless_count;
                u32 model_idx = dotless_models[dotless_idx];
                
                RUN(&c, r, doc_stroke_add_dot(&d, model[model_idx].id, &model[model_idx].dot));
                CHECK(r == SprawlResult_OK);
                CHECK(model[model_idx].dot.writer == writers[writer_count-1].id);
          
                writers[writer_count-1].max_seq++;
                CHECK(model[model_idx].dot.seq == writers[writer_count-1].max_seq);
                model[model_idx].has_dot = true;
                dotless_models[dotless_idx] = dotless_models[--dotless_count];
            } break;
            case 3: { // store_persist
                persist_ok();
                
                if (rng_next(rng) % 8 == 0 && writer_count < WRITERS_MAX) {
                    restart(rng);
                    check_model();
                }
            } break;
        }
    }
                    
    check_model();
}

static void test_doc_crash(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    u32 first_writer_idx = writer_count - 1;

    stroke_create(rng);

    persist_ok();

    stroke_create(rng);

    RUN(&c, r, doc_stroke_add_dot(&d, model[model_count - 1].id, &model[model_count - 1].dot));
    CHECK(r == SprawlResult_OK);
    writers[first_writer_idx].max_seq++;

    mem_io_crash(&m, rng);
    restart(rng);

    bool found;
    u8 stroke_out[STROKE_SIZE_BYTES];
    RUN(&c, r, doc_stroke_get(&d, model[0].id, stroke_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);

    bool visible;
    RUN(&c, r, doc_stroke_visible(&d, model[0].id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);

    u8 k[KEY_SIZE_MAX] = {0};
    doc_id_key_put(k, model[0].id);

    u8 v[VALUE_SIZE_MAX] = {0};
    RUN(&c, r, cache_reserve(&c, RESERVE_GET));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, btree_get(&c, &d.s->trees[DocTable_Dead], k, v, &found));
    CHECK(r == SprawlResult_OK);
    cache_unpin_all(&c);
    CHECK(found);

    RUN(&c, r, doc_stroke_get(&d, model[1].id, stroke_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(!found);

    RUN(&c, r, doc_stroke_visible(&d, model[1].id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);

    u32 max_seq_out;
    RUN(&c, r, doc_context_get(&d, writers[first_writer_idx].id, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0); 
}

static void test_doc_io_error(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    
    for (int i = 0; i < MODEL_STROKES_MAX - 1; i++) {
        stroke_create(rng);
        stroke_chunks_fill(rng, (u32)i);

        if (i < MODEL_STROKES_MAX - 2) {
            RUN(&c, r, doc_stroke_add_dot(&d, model[i].id, &model[i].dot));
            CHECK(r == SprawlResult_OK);
            model[i].has_dot = true;
            writers[writer_count - 1].max_seq++;
        }
    }

    persist_ok();

    // prime a stroke to be inserted
    for (int i = 0; i < STROKE_SIZE_BYTES; i++) {
        model[model_count].stroke[i] = (u8)rng_next(rng);
    }
    model[model_count].id = doc_id_issue(&d, 0);

    for (u64 k = 1;; k++) {
        restart(rng);
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        RUN(&c, r, doc_stroke_create(&d, model[model_count].id, model[model_count].stroke));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            // doc_stroke_create must complete without reaching the failure call
            CHECK(m.calls < fail_at);
            // at least one failure path was exercised
            CHECK(k > 1);
            model_count++;
            persist_ok();
            check_model();
            break;
        }
        CHECK(r == SprawlResult_IOError);
        check_model();
        RUN(&c, r, doc_stroke_create(&d, model[model_count].id, model[model_count].stroke));
        CHECK(r == SprawlResult_OK);
    }

    for (u32 j = 0; j < CHUNK_SIZE_BYTES; j++) {
        model[model_count - 1].chunks[0][j] = (u8)rng_next(rng);
    }

    for (u64 k = 1;; k++) {
        restart(rng);
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        RUN(&c, r, doc_points_put(&d, model[model_count - 1].id, 0, model[model_count - 1].chunks[0]));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            // doc_points_put must complete without reaching the failure call
            CHECK(m.calls < fail_at);
            // at least one failure path was exercised
            CHECK(k > 1);
            model[model_count - 1].has_chunk[0] = true;
            persist_ok();
            check_model();
            break;
        }
        CHECK(r == SprawlResult_IOError);
        check_model();
        RUN(&c, r, doc_points_put(&d, model[model_count - 1].id, 0, model[model_count - 1].chunks[0]));
        CHECK(r == SprawlResult_OK);
    }
    
    for (u64 k = 1;; k++) {
        restart(rng);
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;

        RUN(&c, r, doc_stroke_add_dot(&d, model[model_count - 1].id, &model[model_count - 1].dot));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            // doc_stroke_add_dot must complete without reaching the failure call
            CHECK(m.calls < fail_at);
            // at least one failure path was exercised
            CHECK(k > 1);
            model[model_count - 1].has_dot = true;
            writers[writer_count - 1].max_seq++;
            check_model();
            break;
        }
        CHECK(r == SprawlResult_IOError);
        check_model();
        sprawl_dot retry_dot;
        RUN(&c, r, doc_stroke_add_dot(&d, model[model_count - 1].id, &retry_dot));
        CHECK(r == SprawlResult_OK);
        CHECK(retry_dot.seq == 1);
    }
}

void test_doc(u64 seed) {
    TIMED(test_doc_id_issue(&seed));
    TIMED(test_doc_stroke_create(&seed));
    TIMED(test_doc_stroke_add_dot(&seed));
    TIMED(test_doc_stroke_visible(&seed));
    TIMED(test_doc_points_chunks(&seed));
    TIMED(test_doc_random(&seed));
    TIMED(test_doc_crash(&seed));
    TIMED(test_doc_io_error(&seed));
}
