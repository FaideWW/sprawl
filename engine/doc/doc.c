#include <stdint.h>
#include <string.h>

#include "doc.h"
#include "btree.h"
#include "bytes.h"
#include "freelist.h"
#include "page_cache.h"
#include "result.h"
#include "store.h"

void doc_tables(sprawl_table *tables, u16 stroke_size_bytes, u16 points_size_bytes) {
    tables[DocTable_Strokes].id = DocTable_Strokes + 1; // table id 0 is reserved for out-of-tree pages
    tables[DocTable_Strokes].key_size = DOC_ID_SIZE;
    tables[DocTable_Strokes].value_size = stroke_size_bytes;
    
    tables[DocTable_Points].id = DocTable_Points + 1;
    tables[DocTable_Points].key_size = DOC_ID_SIZE + sizeof(u32);
    tables[DocTable_Points].value_size = points_size_bytes;
    
    tables[DocTable_Stroke_Dots].id = DocTable_Stroke_Dots + 1;
    tables[DocTable_Stroke_Dots].key_size = DOC_ID_SIZE + DOC_DOT_SIZE;
    tables[DocTable_Stroke_Dots].value_size = 0;
    
    tables[DocTable_Dot_Strokes].id = DocTable_Dot_Strokes + 1;
    tables[DocTable_Dot_Strokes].key_size = DOC_DOT_SIZE;
    tables[DocTable_Dot_Strokes].value_size = DOC_ID_SIZE;
    
    tables[DocTable_Context].id = DocTable_Context + 1;
    tables[DocTable_Context].key_size = sizeof(u64);
    tables[DocTable_Context].value_size = sizeof(u32);
    
    tables[DocTable_Dead].id = DocTable_Dead + 1;
    tables[DocTable_Dead].key_size = DOC_ID_SIZE;
    tables[DocTable_Dead].value_size = 0;
}

void doc_init(sprawl_doc *d, sprawl_store *s, u64 writer) {
    CHECK(s->state == StoreState_Ready);
    CHECK(writer != 0);
    d->s = s;
    d->writer = writer;
    d->hlc_last = 0;
    d->seq_last = 0;
    d->step = DocStep_None;
}

static u64 hlc_from_now(sprawl_doc *d, u64 now_ms) {
    u64 ts = now_ms << 16;
    if (ts > d->hlc_last + 1) {
        d->hlc_last = ts;
    } else {
        d->hlc_last += 1;
    }
    return d->hlc_last;
}

sprawl_id doc_id_issue(sprawl_doc *d, u64 now_ms) {
    return (sprawl_id){
        .hlc = hlc_from_now(d, now_ms),
        .writer = d->writer,
    };
}

int sprawl_id_compare(sprawl_id a, sprawl_id b) {
    if (a.hlc < b.hlc) return -1;
    if (a.hlc > b.hlc) return 1;
    if (a.writer < b.writer) return -1;
    if (a.writer > b.writer) return 1;
    return 0;
}

void doc_id_key_put(u8 out[DOC_ID_SIZE], sprawl_id id) {
    put_u64be(out, id.hlc);
    put_u64be(out+8, id.writer);
}

sprawl_id doc_id_key_get(const u8 in[DOC_ID_SIZE]) {
    return (sprawl_id){
        .hlc = get_u64be(in),
        .writer = get_u64be(in + 8),
    };
}

void doc_id_value_put(u8 out[DOC_ID_SIZE], sprawl_id id) {
    put_u64le(out, id.hlc);
    put_u64le(out+8, id.writer);
}

sprawl_id doc_id_value_get(const u8 in[DOC_ID_SIZE]) {
    return (sprawl_id){
        .hlc = get_u64le(in),
        .writer = get_u64le(in + 8),
    };
}

SprawlResult doc_op_begin(sprawl_doc *d, u8 step, u32 n) {
    CHECK(d->step == DocStep_None || d->step == step);
    if (d->step == DocStep_None) {
        SprawlResult r = cache_reserve(d->s->c, n + FL_RESERVE(n));
        if (r != SprawlResult_OK) return r;
        d->step = step;
    }
    return SprawlResult_OK;
}

SprawlResult doc_op_read_begin(sprawl_doc *d, u8 step, u32 n) {
    CHECK(d->step == DocStep_None || d->step == step);
    if (d->step == DocStep_None) {
        SprawlResult r = cache_reserve(d->s->c, n);
        if (r != SprawlResult_OK) return r;
        d->step = step;
    }
    return SprawlResult_OK;
}

SprawlResult doc_op_end(sprawl_doc *d, SprawlResult r) {
    if (r == SprawlResult_Pending) return r;
    cache_unpin_all(d->s->c);
    d->step = DocStep_None;
    return r;
}

SprawlResult doc_stroke_create(sprawl_doc *d, sprawl_id id, const u8 *record) {
    CHECK(id.hlc != 0);
    CHECK(id.writer != 0);
    sprawl_tree *strokes = &d->s->trees[DocTable_Strokes];
    sprawl_tree *dead = &d->s->trees[DocTable_Dead];
    sprawl_alloc alloc = store_alloc(d->s);
    u8 k[DOC_ID_SIZE];
    doc_id_key_put(k, id);

    u32 total_reserve = 2 * RESERVE_PUT;
    
    SprawlResult r = doc_op_begin(d, DocStep_StrokeCreate, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, btree_insert_prepare(d->s->c, strokes, k));
        r = result_fold(r, btree_insert_prepare(d->s->c, dead, k));
    }
    if (r != SprawlResult_OK) return doc_op_end(d, r);

    btree_insert_apply(d->s->c, &alloc, strokes, k, record);
    btree_insert_apply(d->s->c, &alloc, dead, k, k);
    
    return doc_op_end(d, r);
}

SprawlResult doc_points_put(sprawl_doc *d, sprawl_id id, u32 index, const u8 *chunk) {
    u32 total_reserve = RESERVE_PUT;
    SprawlResult r = doc_op_begin(d, DocStep_PointsPut, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, doc_points_put_prepare(d, id, index));
    }
    if (r != SprawlResult_OK) return doc_op_end(d, r);

    doc_points_put_apply(d, id, index, chunk);
    
    return doc_op_end(d, r);
}

SprawlResult doc_points_put_prepare(sprawl_doc *d, sprawl_id id, u32 index) {
    sprawl_tree *points = &d->s->trees[DocTable_Points];
    u8 k[DOC_ID_SIZE + sizeof(index)];
    doc_id_key_put(k, id);
    put_u32be(k + DOC_ID_SIZE, index);

    return btree_insert_prepare(d->s->c, points, k);
}

void doc_points_put_apply(sprawl_doc *d, sprawl_id id, u32 index, const u8 *chunk) {
    sprawl_tree *points = &d->s->trees[DocTable_Points];
    sprawl_alloc alloc = store_alloc(d->s);
    u8 k[DOC_ID_SIZE + sizeof(index)];
    doc_id_key_put(k, id);
    put_u32be(k + DOC_ID_SIZE, index);
    btree_insert_apply(d->s->c, &alloc, points, k, chunk);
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
    u8 id_dot_k[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    doc_id_key_put(id_dot_k, id);

    u8 id_v[DOC_ID_SIZE] = {0};
    doc_id_value_put(id_v, id);
    u8 context_v[sizeof(u32)];
    put_u32le(context_v, d->seq_last + 1);
    put_u64be(id_dot_k + DOC_ID_SIZE, d->writer);
    put_u32be(id_dot_k + DOC_ID_SIZE + 8, d->seq_last + 1);

    // 1. btree_delete_prepare (dead) - is the stroke in dead (must be true)
    // 2. btree_insert_prepare (stroke_dots)
    // 3. btree_insert_prepare (dot_strokes)
    // 3. btree_insert_prepare (context)
    u32 total_reserve = RESERVE_STROKE_ADD_DOT;
    
    bool dead_found;
    SprawlResult r = doc_op_begin(d, DocStep_StrokeAddDot, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&d->s->f, total_reserve));
        r = result_fold(r, btree_delete_prepare(d->s->c, dead, id_dot_k, &dead_found));
        r = result_fold(r, btree_insert_prepare(d->s->c, stroke_dots, id_dot_k));
        r = result_fold(r, btree_insert_prepare(d->s->c, dot_strokes, id_dot_k + DOC_ID_SIZE));
        r = result_fold(r, btree_insert_prepare(d->s->c, context, id_dot_k + DOC_ID_SIZE));
    }
    if (r != SprawlResult_OK) return doc_op_end(d, r);
    CHECK(dead_found);

    dot_out->writer = d->writer;
    dot_out->seq = ++d->seq_last;
    btree_delete_apply(d->s->c, &alloc, dead, id_dot_k);
    btree_insert_apply(d->s->c, &alloc, stroke_dots, id_dot_k, id_dot_k); // using key as value here is okay because stroke_dots has value_size=0
    btree_insert_apply(d->s->c, &alloc, dot_strokes, id_dot_k + DOC_ID_SIZE, id_v);
    btree_insert_apply(d->s->c, &alloc, context, id_dot_k + DOC_ID_SIZE, context_v);

    return doc_op_end(d, r);
}

SprawlResult doc_stroke_get(sprawl_doc *d, sprawl_id id, u8 *stroke_out, bool *found) {
    sprawl_tree *strokes = &d->s->trees[DocTable_Strokes];

    u8 k[DOC_ID_SIZE];
    doc_id_key_put(k, id);

    SprawlResult r = doc_op_read_begin(d, DocStep_StrokeGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, strokes, k, stroke_out, found);
    return doc_op_end(d, r);
}

SprawlResult doc_points_get(sprawl_doc *d, sprawl_id id, u32 index, u8 *chunk_out, bool *found) {
    sprawl_tree *points = &d->s->trees[DocTable_Points];

    u8 k[DOC_ID_SIZE + sizeof(u32)];
    doc_id_key_put(k, id);
    put_u32be(k + DOC_ID_SIZE, index);

    SprawlResult r = doc_op_read_begin(d, DocStep_PointsGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, points, k, chunk_out, found);
    return doc_op_end(d, r);
}

SprawlResult doc_context_get(sprawl_doc *d, u64 writer, u32 *max_seq_out) {
    sprawl_tree *context = &d->s->trees[DocTable_Context];

    u8 k[sizeof(u64)] = {0};
    put_u64be(k, writer);

    bool found;
    u8 v[sizeof(u32)] = {0};
    SprawlResult r = doc_op_read_begin(d, DocStep_ContextGet, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(d->s->c, context, k, v, &found);
    if (r != SprawlResult_OK) return doc_op_end(d, r);

    *max_seq_out = (found) ? get_u32le(v) : 0;
    return doc_op_end(d, r);
}

SprawlResult doc_stroke_visible(sprawl_doc *d, sprawl_id id, bool *visible) {
    sprawl_tree *stroke_dots = &d->s->trees[DocTable_Stroke_Dots];

    u8 k_in[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    u8 k_out[DOC_ID_SIZE + DOC_DOT_SIZE] = {0};
    doc_id_key_put(k_in, id);

    u8 v[1];

    bool found;
    SprawlResult r = doc_op_read_begin(d, DocStep_StrokeVisible, RESERVE_SEEK);
    // seek against the stroke id prefix; if any keys matching this prefix exist, 
    // then the stroke is visible
    if (r == SprawlResult_OK) r = btree_seek(d->s->c, stroke_dots, k_in, k_out, v, &found);
    if (r != SprawlResult_OK) return doc_op_end(d, r);
    
    *visible = (found && memcmp(k_out, k_in, DOC_ID_SIZE) == 0);
    return doc_op_end(d, r);
}
