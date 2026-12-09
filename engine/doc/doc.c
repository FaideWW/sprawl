#include "doc.h"
#include "btree.h"
#include "bytes.h"
#include "freelist.h"
#include "page_cache.h"
#include "result.h"
#include "store.h"
#include <stdint.h>
#include <string.h>

// FIXME: stroke_size_bytes and points_size_bytes can be constants
void doc_tables(sprawl_table *tables, uint16_t stroke_size_bytes, uint16_t points_size_bytes) {
    tables[DocTable_Strokes].id = DocTable_Strokes + 1; // table id 0 is reserved for out-of-tree pages
    tables[DocTable_Strokes].key_size = DOC_ID_SIZE;
    tables[DocTable_Strokes].value_size = stroke_size_bytes;
    
    tables[DocTable_Points].id = DocTable_Points + 1;
    tables[DocTable_Points].key_size = DOC_ID_SIZE + sizeof(uint32_t);
    tables[DocTable_Points].value_size = points_size_bytes;
    
    tables[DocTable_Stroke_Dots].id = DocTable_Stroke_Dots + 1;
    tables[DocTable_Stroke_Dots].key_size = DOC_ID_SIZE + DOC_DOT_SIZE;
    tables[DocTable_Stroke_Dots].value_size = 0;
    
    tables[DocTable_Dot_Strokes].id = DocTable_Dot_Strokes + 1;
    tables[DocTable_Dot_Strokes].key_size = DOC_DOT_SIZE;
    tables[DocTable_Dot_Strokes].value_size = DOC_ID_SIZE;
    
    tables[DocTable_Context].id = DocTable_Context + 1;
    tables[DocTable_Context].key_size = sizeof(uint64_t);
    tables[DocTable_Context].value_size = sizeof(uint32_t);
    
    tables[DocTable_Dead].id = DocTable_Dead + 1;
    tables[DocTable_Dead].key_size = DOC_ID_SIZE;
    tables[DocTable_Dead].value_size = 0;
}

void doc_init(sprawl_doc *d, sprawl_store *s, uint64_t writer) {
    CHECK(s->state == StoreState_Ready);
    CHECK(writer != 0);
    d->s = s;
    d->writer = writer;
    d->hlc_last = 0;
    d->seq_last = 0;
    d->step = DocStep_None;
}

static uint64_t hlc_from_now(sprawl_doc *d, uint64_t now_ms) {
    uint64_t ts = now_ms << 16;
    if (ts > d->hlc_last + 1) {
        d->hlc_last = ts;
    } else {
        d->hlc_last += 1;
    }
    return d->hlc_last;
}

sprawl_id doc_id_issue(sprawl_doc *d, uint64_t now_ms) {
    return (sprawl_id){
        .hlc = hlc_from_now(d, now_ms),
        .writer = d->writer,
    };
}

void doc_id_key_put(uint8_t out[DOC_ID_SIZE], sprawl_id id) {
    put_u64be(out, id.hlc);
    put_u64be(out+8, id.writer);
}

sprawl_id doc_id_key_get(const uint8_t in[DOC_ID_SIZE]) {
    return (sprawl_id){
        .hlc = get_u64be(in),
        .writer = get_u64be(in + 8),
    };
}

void doc_id_value_put(uint8_t out[DOC_ID_SIZE], sprawl_id id) {
    put_u64le(out, id.hlc);
    put_u64le(out+8, id.writer);
}

sprawl_id doc_id_value_get(const uint8_t in[DOC_ID_SIZE]) {
    return (sprawl_id){
        .hlc = get_u64le(in),
        .writer = get_u64le(in + 8),
    };
}

static SprawlResult op_begin(sprawl_doc *d, uint8_t step, uint32_t n) {
    CHECK(d->step == DocStep_None || d->step == step);
    if (d->step == DocStep_None) {
        SprawlResult r = cache_reserve(d->s->c, n + FL_RESERVE(n));
        if (r != SprawlResult_OK) return r;
        d->step = step;
    }
    return SprawlResult_OK;
}

static SprawlResult op_read_begin(sprawl_doc *d, uint8_t step, uint32_t n) {
    CHECK(d->step == DocStep_None || d->step == step);
    if (d->step == DocStep_None) {
        SprawlResult r = cache_reserve(d->s->c, n);
        if (r != SprawlResult_OK) return r;
        d->step = step;
    }
    return SprawlResult_OK;
}

static SprawlResult op_end(sprawl_doc *d, SprawlResult r) {
    if (r == SprawlResult_Pending) return r;
    cache_unpin_all(d->s->c);
    d->step = DocStep_None;
    return r;
}

SprawlResult doc_stroke_create(sprawl_doc *d, sprawl_id id, const uint8_t *record) {
    CHECK(id.hlc != 0);
    CHECK(id.writer != 0);
    sprawl_tree *strokes = &d->s->trees[DocTable_Strokes];
    sprawl_tree *dead = &d->s->trees[DocTable_Dead];
    sprawl_alloc alloc = store_alloc(d->s);
    uint8_t k[DOC_ID_SIZE];
    doc_id_key_put(k, id);

    uint32_t total_reserve = 2 * RESERVE_ADD;
    
    SprawlResult r = op_begin(d, DocStep_StrokeCreate, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, btree_insert_prepare(d->s->c, strokes, k));
        r = result_fold(r, btree_insert_prepare(d->s->c, dead, k));
    }
    if (r != SprawlResult_OK) return op_end(d, r);

    btree_insert_apply(d->s->c, &alloc, strokes, k, record);
    btree_insert_apply(d->s->c, &alloc, dead, k, k);
    
    return op_end(d, r);
}

SprawlResult doc_points_put(sprawl_doc *d, sprawl_id id, uint32_t index, const uint8_t *chunk) {
    sprawl_tree *points = &d->s->trees[DocTable_Points];
    sprawl_alloc alloc = store_alloc(d->s);
    uint8_t k[DOC_ID_SIZE + sizeof(index)];
    doc_id_key_put(k, id);
    put_u32be(k + DOC_ID_SIZE, index);

    uint32_t total_reserve = RESERVE_ADD;

    SprawlResult r = op_begin(d, DocStep_PointsPut, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, btree_insert_prepare(d->s->c, points, k));
    }
    if (r != SprawlResult_OK) return op_end(d, r);

    btree_insert_apply(d->s->c, &alloc, points, k, chunk);
    
    return op_end(d, r);
}

SprawlResult doc_stroke_add_dot(sprawl_doc *d, sprawl_id id, sprawl_dot *dot_out) {
    sprawl_tree *stroke_dots = &d->s->trees[DocTable_Stroke_Dots];
    sprawl_tree *dot_strokes = &d->s->trees[DocTable_Dot_Strokes];
    sprawl_tree *dead = &d->s->trees[DocTable_Dead];
    sprawl_tree *context = &d->s->trees[DocTable_Context];
    sprawl_alloc alloc = store_alloc(d->s);

    // we can reuse this array for all key checks:
    // bytes 0-15  -> stroke id 
    //       16-23 -> writer id 
    //       24-27 -> max_seq + 1
    uint8_t id_dot_k[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    doc_id_key_put(id_dot_k, id);

    uint8_t id_v[DOC_ID_SIZE] = {0};
    doc_id_value_put(id_v, id);
    uint8_t context_v[sizeof(uint32_t)];
    put_u32le(context_v, d->seq_last + 1);
    put_u64be(id_dot_k + DOC_ID_SIZE, d->writer);
    put_u32be(id_dot_k + DOC_ID_SIZE + 8, d->seq_last + 1);

    // 1. btree_delete_prepare (dead) - is the stroke in dead (must be true)
    // 2. btree_insert_prepare (stroke_dots)
    // 3. btree_insert_prepare (dot_strokes)
    // 3. btree_insert_prepare (context)
    uint32_t total_reserve = RESERVE_STROKE_ADD_DOT;
    
    bool dead_found;
    SprawlResult r = op_begin(d, DocStep_StrokeAddDot, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, btree_delete_prepare(d->s->c, dead, id_dot_k, &dead_found));
        r = result_fold(r, btree_insert_prepare(d->s->c, stroke_dots, id_dot_k));
        r = result_fold(r, btree_insert_prepare(d->s->c, dot_strokes, id_dot_k + DOC_ID_SIZE));
        r = result_fold(r, btree_insert_prepare(d->s->c, context, id_dot_k + DOC_ID_SIZE));
    }
    if (r != SprawlResult_OK) return op_end(d, r);
    CHECK(dead_found);

    dot_out->writer = d->writer;
    dot_out->seq = ++d->seq_last;
    btree_delete_apply(d->s->c, &alloc, dead, id_dot_k);
    btree_insert_apply(d->s->c, &alloc, stroke_dots, id_dot_k, id_dot_k); // using key as value here is okay because stroke_dots has value_size=0
    btree_insert_apply(d->s->c, &alloc, dot_strokes, id_dot_k + DOC_ID_SIZE, id_v);
    btree_insert_apply(d->s->c, &alloc, context, id_dot_k + DOC_ID_SIZE, context_v);

    return op_end(d, r);
}

SprawlResult doc_stroke_get(sprawl_doc *d, sprawl_id id, uint8_t *stroke_out, bool *found) {
    sprawl_tree *strokes = &d->s->trees[DocTable_Strokes];

    uint8_t k[DOC_ID_SIZE];
    doc_id_key_put(k, id);

    SprawlResult r = op_read_begin(d, DocStep_StrokeGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, strokes, k, stroke_out, found);
    return op_end(d, r);
}

SprawlResult doc_points_get(sprawl_doc *d, sprawl_id id, uint32_t index, uint8_t *chunk_out, bool *found) {
    sprawl_tree *points = &d->s->trees[DocTable_Points];

    uint8_t k[DOC_ID_SIZE + sizeof(uint32_t)];
    doc_id_key_put(k, id);
    put_u32be(k + DOC_ID_SIZE, index);

    SprawlResult r = op_read_begin(d, DocStep_PointsGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, points, k, chunk_out, found);
    return op_end(d, r);
}

SprawlResult doc_context_get(sprawl_doc *d, uint64_t writer, uint32_t *max_seq_out) {
    sprawl_tree *context = &d->s->trees[DocTable_Context];

    uint8_t k[sizeof(uint64_t)] = {0};
    put_u64be(k, writer);

    bool found;
    uint8_t v[sizeof(uint32_t)] = {0};
    SprawlResult r = op_read_begin(d, DocStep_ContextGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, context, k, v, &found);
    if (r != SprawlResult_OK) return op_end(d, r);

    *max_seq_out = (found) ? get_u32le(v) : 0;
    return op_end(d, r);
}

SprawlResult doc_stroke_visible(sprawl_doc *d, sprawl_id id, bool *visible) {
    sprawl_tree *stroke_dots = &d->s->trees[DocTable_Stroke_Dots];

    uint8_t k_in[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    uint8_t k_out[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    doc_id_key_put(k_in, id);

    uint8_t v[1];

    bool found;
    SprawlResult r = op_read_begin(d, DocStep_StrokeVisible, RESERVE_SEEK);
    // seek against the stroke id prefix; if any keys matching this prefix exist, 
    // then the stroke is visible
    if (r == SprawlResult_OK) r = btree_seek(d->s->c, stroke_dots, k_in, k_out, v, &found);
    if (r != SprawlResult_OK) return op_end(d, r);
    
    *visible = (found && memcmp(k_out, k_in, DOC_ID_SIZE) == 0);
    return op_end(d, r);
}
