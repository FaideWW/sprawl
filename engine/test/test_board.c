#include "board.h"
#include "btree.h"
#include "bytes.h"
#include "doc.h"
#include "mem_io.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "sprawl_types.h"
#include "store.h"
#include "tests.h"
#include <float.h>
#include <string.h>

#define MODEL_STROKES_MAX 512
#define POINTS_MAX 64
#define CHUNKS_MAX 8
#define WRITERS_MAX 256

// fixtures
static u8 pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[BOARD_CACHE_SLOTS];
static sprawl_table tables[BOARD_TABLE_COUNT];
static sprawl_cache c;
static sprawl_store s;
static mem_io m;
static sprawl_doc d;
static sprawl_board b;

// model
static struct {
    sprawl_id id;
    sprawl_dot dot; 
    sprawl_anchor anchor;
    u32 color;
    f32 radius;
    sprawl_point points[POINTS_MAX];
    u32 point_count;
} model[MODEL_STROKES_MAX];
static u32 model_count;
static struct { 
    u64 id; 
    u32 max_seq;
} writers[WRITERS_MAX];
static u32 writer_count;

static void restart(u64 *rng) {
    memset(&s, 0, sizeof(s));
    cache_init(&c, pages, slots, BOARD_CACHE_SLOTS, mem_io_adapter(&m));
    board_tables(tables);
    SprawlResult r;
    RUN(&c, r, store_open(&s, &c, tables, BOARD_TABLE_COUNT));
    CHECK(r == SprawlResult_OK);
    CHECK(writer_count < WRITERS_MAX);
    while (writers[writer_count].id == 0) writers[writer_count].id = rng_next(rng);
    doc_init(&d, &s, writers[writer_count].id); 
    writer_count++;
    board_init(&b, &d);
}

static void fresh(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    memset(&s, 0, sizeof(s));
    cache_init(&c, pages, slots, BOARD_CACHE_SLOTS, mem_io_adapter(&m));
    board_tables(tables);

    u8 doc_id[16];
    memset(doc_id, 0, sizeof(doc_id));
    SprawlResult r;
    RUN(&c, r, store_create(&s, &c, tables, BOARD_TABLE_COUNT, doc_id));
    CHECK(r == SprawlResult_OK);
    memset(model, 0, sizeof(model));
    model_count = 0;
    memset(writers, 0, sizeof(writers));
    writer_count = 0;

    while (writers[writer_count].id == 0) writers[writer_count].id = rng_next(rng);
    doc_init(&d, &s, writers[writer_count].id); 
    board_init(&b, &d);

    writer_count++;
}

static void points_fill(u64 *rng, sprawl_point *points, u32 point_count) {
    for (u32 i = 0; i < point_count; i++) {
        points[i].x = (f32)(rng_next(rng) % 2000) - 1000.0f;
        points[i].y = (f32)(rng_next(rng) % 2000) - 1000.0f;
        points[i].p = (f32)(rng_next(rng) % 100) / 100.f;
    }
}

static sprawl_draw_op draw_ok(u64 now_ms, sprawl_anchor anchor, u32 color, f32 radius, const sprawl_point *points, u32 point_count) {
    sprawl_draw_op op = {0};
    SprawlResult r = board_draw_init(&b, &op, now_ms, anchor, color, radius, points, point_count);
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);
    return op;
}

static u32 chunk_get_ok(sprawl_id id, u32 point_count, u32 chunk_index, sprawl_point points_out[static CHUNK_POINTS_MAX]) {
    memset(points_out, 0xFF, CHUNK_SIZE_BYTES); // poison every f32 to ensure we aren't reading past our out count
    SprawlResult r;
    u32 stored_count_out;
    bool found_out;
    RUN(&c, r, board_chunk_get(&b, id, point_count, chunk_index, points_out, &stored_count_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    return stored_count_out;
}

static void test_board_chunk_boundaries(u64 *rng) {
    fresh(rng);

    sprawl_point points[POINTS_MAX];
    points_fill(rng, points, POINTS_MAX);

    sprawl_draw_op op = {0};
    sprawl_point points_out[POINTS_MAX] = {0};
    sprawl_anchor anchor = {0};
    u32 stored_count_out;

    // case: 1 point -> 1 chunk, 4 points out [p0,p0,p0,p0]
    op = draw_ok(0, anchor, 0x0000, 1.0f, points, 1);
    stored_count_out = chunk_get_ok(op.id, 1, 0, points_out);
    CHECK(stored_count_out == 4);
    for (u32 i = 0; i < stored_count_out; i++) {
        CHECK(memcmp(&points_out[i], points, sizeof(sprawl_point)) == 0);
    }

    // case: 2 points -> 1 chunk, 4 points out [p0,p0,p1,p1]
    op = draw_ok(0, anchor, 0x0000, 1.0f, points, 2);
    stored_count_out = chunk_get_ok(op.id, 2, 0, points_out);
    CHECK(stored_count_out == 4);
    CHECK(memcmp(&points_out[0], &points[0], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[1], &points[0], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[2], &points[1], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[3], &points[1], sizeof(sprawl_point)) == 0);

    // case: 11 points -> 1 chunk, 13 points out [p0, p0...p10, p10]
    op = draw_ok(0, anchor, 0x0000, 1.0f, points, 11);
    stored_count_out = chunk_get_ok(op.id, 11, 0, points_out);
    CHECK(stored_count_out == 13);
    CHECK(memcmp(&points_out[0], &points[0], sizeof(sprawl_point)) == 0);
    for (u32 i = 0; i < 11; i++) {
        CHECK(memcmp(&points_out[i+1], &points[i], sizeof(sprawl_point)) == 0);
    }
    CHECK(memcmp(&points_out[12], &points[10], sizeof(sprawl_point)) == 0);

    // case: 12 points -> 1 chunk, 14 points out [p0, p0...p11, p11]
    op = draw_ok(0, anchor, 0x0000, 1.0f, points, 12);
    stored_count_out = chunk_get_ok(op.id, 12, 0, points_out);
    CHECK(stored_count_out == 14);
    CHECK(memcmp(&points_out[0], &points[0], sizeof(sprawl_point)) == 0);
    for (u32 i = 0; i < 12; i++) {
        CHECK(memcmp(&points_out[i+1], &points[i], sizeof(sprawl_point)) == 0);
    }
    CHECK(memcmp(&points_out[13], &points[11], sizeof(sprawl_point)) == 0);

    // case: 13 points -> 2 chunks, [14, 4] points out [p0, p0...p11, p12] [p10, p11, p12, p12]
    op = draw_ok(0, anchor, 0x0000, 1.0f, points, 13);
    stored_count_out = chunk_get_ok(op.id, 13, 0, points_out);
    CHECK(stored_count_out == 14);
    CHECK(memcmp(&points_out[0], &points[0], sizeof(sprawl_point)) == 0);
    for (u32 i = 0; i < 12; i++) {
        CHECK(memcmp(&points_out[i+1], &points[i], sizeof(sprawl_point)) == 0);
    }
    CHECK(memcmp(&points_out[13], &points[12], sizeof(sprawl_point)) == 0);

    stored_count_out = chunk_get_ok(op.id, 13, 1, points_out);
    CHECK(stored_count_out == 4);
    CHECK(memcmp(&points_out[0], &points[10], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[1], &points[11], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[2], &points[12], sizeof(sprawl_point)) == 0);
    CHECK(memcmp(&points_out[3], &points[12], sizeof(sprawl_point)) == 0);
}

static const sprawl_point test_curve_points[POINTS_MAX] = {
    // sharp bend 
    {0,0,1},
    {10,0,1},
    {10,1,1},
    {0,1,1},

    // all-negative
    {-100, -100, 1},
    {-150, -120, 1},
    {-150, -140, 1},
    {-100, -160, 1},
};

static void test_board_curve_bounds(u64 *rng) {
    fresh(rng);
    
    SprawlResult r;
    sprawl_draw_op op = {0};
    sprawl_anchor anchor = {0};
    bool found_out;

    // case: 1 point -> 1 chunk, 4 points out [p0,p0,p0,p0]
    op = draw_ok(0, anchor, 0x0000, 1.0f, test_curve_points, 4);

    sprawl_stroke_record rec_out;
    RUN(&c, r, board_stroke_get(&b, op.id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    CHECK(rec_out.bounds.max_x > 10.0f + rec_out.radius);

    memset(&rec_out, 0, sizeof(rec_out));
    op = draw_ok(0, anchor, 0x0000, 1.0f, test_curve_points + 4, 4);

    RUN(&c, r, board_stroke_get(&b, op.id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    CHECK(rec_out.bounds.max_x < 0);
    CHECK(rec_out.bounds.max_y < 0);
}

static void check_chunk_invalid(sprawl_id id, sprawl_stroke_record *rec, u32 chunk_idx, const sprawl_point *chunk_points, u32 stored_points) {
    SprawlResult r;
    sprawl_point points_out[POINTS_MAX];
    u32 stored_count_out;
    bool found_out;
    RUN(&c, r, board_stroke_chunk(&b, id, rec, chunk_idx, chunk_points, stored_points));
    CHECK(r == SprawlResult_Invalid);
    RUN(&c, r, board_chunk_get(&b, id, rec->point_count, 0, points_out, &stored_count_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);
}

static void test_board_invalid_input(u64 *rng) {
    fresh(rng);

    SprawlResult r;
    sprawl_draw_op op = {0};
    sprawl_anchor anchor = {0};
    bool found_out;
    u32 max_seq_out;

    sprawl_point points[POINTS_MAX];
    points_fill(rng, points, POINTS_MAX);

    // scale invalid
    anchor.scale_l = -65;
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    anchor.scale_l = 65;
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);
  
    anchor.scale_l = 0;
    // radius invalid
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, -1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, __builtin_nanf(""), points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, __builtin_inff(), points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);
   
    // no points
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, 0) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    // invalid points
    points[rng_next(rng) % POINTS_MAX].x = __builtin_nanf("");
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    points_fill(rng, points, POINTS_MAX);
    points[rng_next(rng) % POINTS_MAX].y = __builtin_inff();
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    points_fill(rng, points, POINTS_MAX);
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, NULL, 1) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    points_fill(rng, points, POINTS_MAX);
    points[rng_next(rng) % POINTS_MAX].p = -1.0f;
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    points_fill(rng, points, POINTS_MAX);
    points[rng_next(rng) % POINTS_MAX].p = 1.1f;
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);

    // inf bounds 
    points_fill(rng, points, POINTS_MAX);
    points[0].x = 0;
    points[0].y = 0;
    points[1].x = FLT_MAX;
    points[1].y = 1;
    points[2].x = 0;
    points[2].y = 2;
    CHECK(board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points, POINTS_MAX) == SprawlResult_Invalid);
    CHECK(d.step == DocStep_None);
    RUN(&c, r, doc_context_get(b.d, op.id.writer, &max_seq_out));
    CHECK(r == SprawlResult_OK);
    CHECK(max_seq_out == 0);
    points_fill(rng, points, POINTS_MAX);


    // bad id
    sprawl_stroke_record rec = {
        .anchor = anchor,
        .bounds = {
            .min_x = -5000.0f,
            .max_x = 5000.0f,
            .min_y = -50000.0f,
            .max_y = 5000.0f,
        },
        .color = 0x0000,
        .point_count = POINTS_MAX,
        .radius = 1.0f,
    };
    // bad id
    sprawl_id id = {
        .hlc = 0,
        .writer = writers[writer_count-1].id,
    };
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_Invalid);
    sprawl_stroke_record rec_out;
    RUN(&c, r, board_stroke_get(&b, id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    // bad bounds
    id.hlc++;
    rec.bounds.min_x = 5000.0f;
    rec.bounds.max_x = -5000.0f;

    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_Invalid);
    RUN(&c, r, board_stroke_get(&b, id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    rec.bounds.min_x = -5000.0f;
    rec.bounds.max_x = 5000.0f;
    rec.bounds.min_y = __builtin_inff();

    id.hlc++;
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_Invalid);
    RUN(&c, r, board_stroke_get(&b, id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    rec.bounds.min_y = -5000.0f;
    rec.bounds.max_y = __builtin_nanf("");

    id.hlc++;
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_Invalid);
    RUN(&c, r, board_stroke_get(&b, id, &rec_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);
    rec.bounds.max_y = 5000.0f;
   
    sprawl_point chunk_points_1[4] = {
        {0,0,1},
        {0,0,1},
        {0,0,1},
        {0,0,1},
    };

    sprawl_point chunk_points_2[4] = {
        {0,0,1},
        {0,0,1},
        {10,10,1},
        {10,10,1},
    };

    sprawl_stroke_record rec_two_points = {
        .anchor=anchor,
        .color=0x0000,
        .radius=1.0f,
        .bounds={
            .min_x=-5000.0f,
            .max_x=5000.0f,
            .min_y=-5000.0f,
            .max_y=5000.0f,
        },
        .point_count=2,
    };

    sprawl_stroke_record rec_one_point = {
        .anchor=anchor,
        .color=0x0000,
        .radius=1.0f,
        .bounds={
            .min_x=-5000.0f,
            .max_x=5000.0f,
            .min_y=-5000.0f,
            .max_y=5000.0f,
        },
        .point_count=1,
    };

    RUN(&c, r, board_stroke_begin(&b, id, &rec_two_points));
    CHECK(r == SprawlResult_OK);

    // bad ghost points
    rec.point_count = 2;
    chunk_points_2[0].x = -5.0f;
    id.hlc++;
    check_chunk_invalid(id, &rec_two_points, 0, chunk_points_2, 4);

    chunk_points_2[0].x = 0.0f;
    chunk_points_2[3].y = 5.0f;
    id.hlc++;
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_OK);
    check_chunk_invalid(id, &rec_two_points, 0, chunk_points_2, 4);

    chunk_points_2[3].y = 0.0f;
    chunk_points_1[3].x = 5.0f;
    rec.point_count = 1;
    id.hlc++;
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_OK);
    check_chunk_invalid(id, &rec_one_point, 0, chunk_points_2, 4);
    
    // bad bounds 
    rec_one_point.bounds.min_x = -10.0f;
    rec_one_point.bounds.max_x = 10.0f;
    rec_one_point.bounds.min_y = -10.0f;
    rec_one_point.bounds.max_y = 10.0f;
    for (u32 i = 0; i < 4; i++) {
        chunk_points_1[i].x = 500.0f;
        chunk_points_1[i].y = 500.0f;
    }

    RUN(&c, r, board_stroke_begin(&b, id, &rec_one_point));
    CHECK(r == SprawlResult_OK);

    id.hlc++;
    check_chunk_invalid(id, &rec_one_point, 0, chunk_points_1, 4);

    // bad chunk index
    id.hlc++;
    check_chunk_invalid(id, &rec_one_point, 1, chunk_points_1, 4);

    // bad stored count
    id.hlc++;
    check_chunk_invalid(id, &rec_one_point, 0, chunk_points_1, 5);
}

static void stroke_create_corrupt(sprawl_id id, const u8 *record) {
    SprawlResult r;
    RUN(&c, r, doc_stroke_create(b.d, id, record));
    CHECK(r == SprawlResult_OK);

    sprawl_stroke_record rec_out;
    bool found_out;
    RUN(&c, r, board_stroke_get(&b, id, &rec_out, &found_out));
    CHECK(r == SprawlResult_Corrupt);
}

static void points_put_corrupt(sprawl_id id, const u8 *chunk) {
    SprawlResult r;
    RUN(&c, r, doc_points_put(&d, id, 0, chunk));
    CHECK(r == SprawlResult_OK);

    sprawl_point points_out[CHUNK_POINTS_MAX];
    u32 stored_count_out;
    bool found_out;
    RUN(&c, r, board_chunk_get(&b, id, 2, 0, points_out, &stored_count_out, &found_out));
    CHECK(r == SprawlResult_Corrupt);

}

static void test_board_corrupt_load(u64 *rng) {
    fresh(rng);


    SprawlResult r;
    sprawl_anchor anchor = {0};
    sprawl_point points[2] = {
        {10,10,1},
        {-10,-10,1},
    };

    sprawl_draw_op op = draw_ok(0, anchor, 0x0000, 1.0f, points, 2);
    sprawl_id id = op.id;
    
    bool found;
    u8 record[STROKE_RECORD_SIZE_BYTES];
    u8 chunk[CHUNK_SIZE_BYTES];

    RUN(&c, r, doc_stroke_get(&d, id, record, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);
    RUN(&c, r, doc_points_get(&d, id, 0, chunk, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);

    u8 bad_record[STROKE_RECORD_SIZE_BYTES];
    memcpy(bad_record, record, STROKE_RECORD_SIZE_BYTES);

    id.hlc++;
    bad_record[SR_OFFSET_SCALEL] = 99;
    stroke_create_corrupt(id, bad_record);

    id.hlc++;
    memcpy(bad_record, record, STROKE_RECORD_SIZE_BYTES);
    put_f32le(bad_record + SR_OFFSET_RADIUS, -1.0f);
    stroke_create_corrupt(id, bad_record);

    id.hlc++;
    memcpy(bad_record, record, STROKE_RECORD_SIZE_BYTES);
    put_f32le(bad_record + SR_OFFSET_RADIUS, __builtin_nanf(""));
    stroke_create_corrupt(id, bad_record);

    id.hlc++;
    memcpy(bad_record, record, STROKE_RECORD_SIZE_BYTES);
    put_f32le(bad_record + SR_OFFSET_BOUNDS, 5000.0f); // min_x
    put_f32le(bad_record + SR_OFFSET_BOUNDS + 4, -5000.0f); // max_x
    stroke_create_corrupt(id, bad_record);

    id.hlc++;
    memcpy(bad_record, record, STROKE_RECORD_SIZE_BYTES);
    put_u32le(bad_record + SR_OFFSET_POINTCOUNT, 0);
    stroke_create_corrupt(id, bad_record);

    u8 bad_chunk[CHUNK_SIZE_BYTES];
    memcpy(bad_chunk, chunk, CHUNK_SIZE_BYTES);

    id.hlc++;
    bad_chunk[4 * sizeof(sprawl_point)] = 1; // non-zero trailing byte
    points_put_corrupt(id, bad_chunk);

    id.hlc++;
    memcpy(bad_chunk, chunk, CHUNK_SIZE_BYTES);
    put_f32le(bad_chunk + 8, 2.0f); // pressure > 1
    points_put_corrupt(id, bad_chunk);

    id.hlc++;
    memcpy(bad_chunk, chunk, CHUNK_SIZE_BYTES);
    put_f32le(bad_chunk, -999.0f); // bad ghost point
    points_put_corrupt(id, bad_chunk);
}

static void check_model(void) {
    SprawlResult r;
    for (u32 i = 0; i < model_count; i++) {
        bool visible_out;
        RUN(&c, r, doc_stroke_visible(b.d, model[i].id, &visible_out));
        CHECK(r == SprawlResult_OK);
        CHECK(visible_out);
    
        sprawl_stroke_record rec_out;
        bool found_out;
        RUN(&c, r, board_stroke_get(&b, model[i].id, &rec_out, &found_out));
        CHECK(r == SprawlResult_OK);
        CHECK(found_out);

        CHECK(rec_out.anchor.scale_l == model[i].anchor.scale_l);
        CHECK(rec_out.anchor.tile_x.lo == model[i].anchor.tile_x.lo);
        CHECK(rec_out.anchor.tile_x.hi == model[i].anchor.tile_x.hi);
        CHECK(rec_out.anchor.tile_y.lo == model[i].anchor.tile_y.lo);
        CHECK(rec_out.anchor.tile_y.hi == model[i].anchor.tile_y.hi);
        CHECK(rec_out.color == model[i].color);
        CHECK(rec_out.radius == model[i].radius);
        CHECK(rec_out.point_count == model[i].point_count);
        for (u32 j = 0; j < model[i].point_count; j++) {
            sprawl_point p = model[i].points[j];
            CHECK(rec_out.bounds.min_x <= p.x-model[i].radius && rec_out.bounds.max_x >= p.x+model[i].radius);
            CHECK(rec_out.bounds.min_y <= p.y-model[i].radius && rec_out.bounds.max_y >= p.y+model[i].radius);
        }
        u32 max_seq_out;
        RUN(&c, r, doc_context_get(b.d, model[i].dot.writer, &max_seq_out));
        CHECK(r == SprawlResult_OK);
        CHECK(1 <= model[i].dot.seq && model[i].dot.seq <= max_seq_out);

        u32 model_pt_index = 0;
        for (u32 k = 0; k < board_chunk_count(model[i].point_count); k++) {
            sprawl_point points_out[CHUNK_POINTS_MAX];
            u32 stored_count = chunk_get_ok(model[i].id, model[i].point_count, k, points_out);
            if (model[i].point_count == 1) {
                CHECK(stored_count == 4);
                CHECK(memcmp(&points_out[1], &model[i].points[model_pt_index++], sizeof(sprawl_point)) == 0);
            } else {
                u32 chunk_slot_index = 1;
                if (k > 0) {
                    chunk_slot_index = 2; // slot 2 is the next unchecked point in the model
                    sprawl_point prev_point = model[i].points[model_pt_index - 1];
                    CHECK(memcmp(&points_out[1], &prev_point, sizeof(sprawl_point)) == 0);
                } 

                for (; chunk_slot_index < stored_count - 1; chunk_slot_index++) {
                    sprawl_point model_point = model[i].points[model_pt_index++];
                    CHECK(memcmp(&points_out[chunk_slot_index], &model_point, sizeof(sprawl_point)) == 0);
                }
            }
        }

        CHECK(model_pt_index == model[i].point_count);
    }

    for (u32 i = 0; i < writer_count; i++) {
        u32 max_seq_out;
        RUN(&c, r, doc_context_get(b.d, writers[i].id, &max_seq_out));
        CHECK(r == SprawlResult_OK);
        CHECK(writers[i].max_seq == max_seq_out);
    }
}

static void persist_ok(void) {
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
}

static void test_board_random(u64 *rng) {
    fresh(rng);
    u64 now_ms = 0;
    for (u32 i = 0; i < 400; i++) {
        CHECK(model_count < MODEL_STROKES_MAX);

        model[model_count].point_count = 1 + (u32)rng_next(rng) % POINTS_MAX;
        points_fill(rng, model[model_count].points, model[model_count].point_count);


        model[model_count].anchor = (sprawl_anchor){
            .scale_l = (i8)(rng_next(rng) % 129 - 64),
            .tile_x = {
                .lo = rng_next(rng),
                .hi = (i64)rng_next(rng),
            },
            .tile_y = {
                .lo = rng_next(rng),
                .hi = (i64)rng_next(rng),
            },
        };
        model[model_count].color = (u32)rng_next(rng);
        model[model_count].radius = (f32)(rng_next(rng) % 500) / 10.0f;
        if (model[model_count].radius < 0.0f) model[model_count].radius *= -1.0f;

        now_ms += rng_next(rng) % 10000;

        sprawl_draw_op op = draw_ok(now_ms, 
                                    model[model_count].anchor, 
                                    model[model_count].color, 
                                    model[model_count].radius, 
                                    model[model_count].points, 
                                    model[model_count].point_count);
        
        model[model_count].id = op.id;

        writers[writer_count-1].max_seq++;
        CHECK(op.dot.writer == writers[writer_count-1].id);
        CHECK(op.dot.seq == writers[writer_count-1].max_seq);
        model[model_count].dot = op.dot;
        model_count++;

        if (i % 8 == 0 && writer_count < WRITERS_MAX) {
            persist_ok();
            restart(rng);
            check_model();
        }
    }
    check_model();
}

static void test_board_io_error(u64 *rng) {
    fresh(rng);
    SprawlResult r;

    for (int i = 0; i < 32; i++) {
        model[i].radius = 1.0f;
        points_fill(rng, model[i].points, POINTS_MAX);
        model[i].point_count = POINTS_MAX;
        sprawl_draw_op op = draw_ok(0, model[i].anchor, 0x0000, 1.0f, model[i].points, POINTS_MAX);
        model[model_count].id = op.id;

        writers[writer_count-1].max_seq++;
        CHECK(op.dot.writer == writers[writer_count-1].id);
        CHECK(op.dot.seq == writers[writer_count-1].max_seq);
        model[model_count].dot = op.dot;
        model_count++;
    }
    persist_ok();
    check_model();

    CHECK(model_count < MODEL_STROKES_MAX);
    // prime a stroke to be drawn 

    model[model_count].radius = 1.0f;
    points_fill(rng, model[model_count].points, POINTS_MAX);
    model[model_count].point_count = POINTS_MAX;
    
    for (u64 k = 1;; k++) {
        restart(rng);
        sprawl_draw_op op;
        r = board_draw_init(&b, &op, 0, model[model_count].anchor, 0x0000, 1.0f, model[model_count].points, POINTS_MAX);
        CHECK(r == SprawlResult_OK);
        model[model_count].id = op.id;
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        RUN(&c, r, board_draw_step(&b, &op));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(m.calls < fail_at);
            CHECK(k > 1);
            model[model_count].id = op.id;
            model[model_count].dot = op.dot;
            writers[writer_count-1].max_seq++;
            model_count++;
            persist_ok();
            check_model();
            break;
        }

        CHECK(r == SprawlResult_IOError);
        check_model();
        RUN(&c, r, board_draw_step(&b, &op));
        CHECK(r == SprawlResult_OK);
    }
}

void test_board(u64 seed) {
    TIMED(test_board_chunk_boundaries(&seed));
    TIMED(test_board_curve_bounds(&seed));
    TIMED(test_board_invalid_input(&seed));
    TIMED(test_board_corrupt_load(&seed));
    TIMED(test_board_random(&seed));
    TIMED(test_board_io_error(&seed));
}
