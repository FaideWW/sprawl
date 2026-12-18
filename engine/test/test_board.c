#include "board.h"
#include "btree.h"
#include "bytes.h"
#include "doc.h"
#include "freelist.h"
#include "mem_io.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "scratch.h"
#include "sprawl_types.h"
#include "store.h"
#include "tests.h"
#include "tile_math.h"
#include <float.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define MODEL_STROKES_MAX 512
#define POINTS_MAX 64
#define CHUNKS_MAX 8
#define WRITERS_MAX 256

#define RUN2(c1, c2, r, expr) \
    while (((r) = (expr)) == SprawlResult_Pending) { CHECK((c1)->in_flight > 0 || (c2)->in_flight > 0); if ((c1)->in_flight > 0) { cache_poll(c1); } if ((c2)->in_flight > 0) {cache_poll(c2); } }

// fixtures
static u8 pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[BOARD_CACHE_SLOTS];
static sprawl_table tables[BOARD_TABLE_COUNT];
static sprawl_cache c;
static sprawl_store s;
static mem_io m;
static sprawl_doc d;
static sprawl_board b;

// scratch
static mem_io m_sc;
static u8 pages_sc[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots_sc[SCRATCH_CACHE_SLOTS];
static sprawl_cache c_sc;
static sprawl_table tables_sc[SCRATCH_TABLE_COUNT];
static sprawl_scratch sc;

// model
static struct {
    sprawl_id id;
    sprawl_dot dot; 
    sprawl_anchor anchor;
    u32 color;
    f32 radius;
    sprawl_point points[POINTS_MAX];
    u32 point_count;
    bool clustered;
} model[MODEL_STROKES_MAX];
static u32 model_count;
static struct { 
    u64 id; 
    u32 max_seq;
} writers[WRITERS_MAX];
static u32 writer_count;

static sprawl_chunk_ref view_out[MODEL_STROKES_MAX * CHUNKS_MAX];
static sprawl_chunk_ref view_out2[MODEL_STROKES_MAX * CHUNKS_MAX];

static void test_tile_from_f64(f64 s_f64, i64 exp_hi, u64 exp_lo, f64 exp_frac, f64 exp_roundtrip) {
    f64 t_frac;
    sprawl_tile t = tile_from_f64(s_f64, &t_frac);
    CHECK(t.hi == exp_hi);
    CHECK(t.lo == exp_lo);
    CHECK(t_frac == exp_frac);
    CHECK(f64_from_tile(t) == exp_roundtrip);
}

static void test_tile_math(void) {
    CHECK(f64_exp2(-2) == 0.25);
    CHECK(f64_exp2(0) == 1.0);
    CHECK(f64_exp2(3) == 8.0);
    for (i32 e = -1022; e < 1024; e++) {
        f64 x = f64_exp2(e);
        CHECK(f64_floor_log2(x) == e);
        CHECK(f64_ceil_log2(x) == e);
        if (e < 1023) {
            f64 x_up = f64_from_u64(u64_from_f64(x) + 1);
            CHECK(f64_floor_log2(x_up) == e);
            CHECK(f64_ceil_log2(x_up) == e + 1);
        }
        if (e > -1022) {
            f64 x_down = f64_from_u64(u64_from_f64(x) - 1);
            CHECK(f64_floor_log2(x_down) == e - 1);
            CHECK(f64_ceil_log2(x_down) == e);
        }
    }

    test_tile_from_f64(+0.0, 0, 0, 0.0, 0.0);
    test_tile_from_f64(-0.0, 0, 0, 0.0, 0.0);
    test_tile_from_f64(-0.25, -1, UINT64_MAX, 0.75, -1.0);
    test_tile_from_f64(-1.0, -1, UINT64_MAX, 0.0, -1.0);
    test_tile_from_f64(0x1p52 - 0.5, 0, (1ULL << 52) - 1, 0.5, 0x1p52 - 1.0);
    test_tile_from_f64(-(0x1p52 - 0.5), -1, (u64)(-1ULL << 52), 0.5, -0x1p52);
    test_tile_from_f64(0x1p52, 0, (1ULL << 52), 0.0, 0x1p52);
    test_tile_from_f64(-0x1p52, -1, (u64)(-(1LL << 52)), 0.0, -0x1p52);
    test_tile_from_f64(0x1p64, 1, 0, 0.0, 0x1p64);
    test_tile_from_f64(-0x1p64, -1, 0, 0.0, -0x1p64);
    test_tile_from_f64(-(0x1p64 + 0x1p12), -2, (u64)(-4096LL), 0.0, -(0x1p64 + 0x1p12));
    test_tile_from_f64(-0x1p127, INT64_MIN, 0, 0.0, -0x1p127);

    sprawl_tile before, after;
    before = (sprawl_tile){ .hi = 0, .lo = UINT64_MAX };
    after = tile_inc(before);
    CHECK(after.hi == 1 && after.lo == 0);
    CHECK(tile_compare(before, after) < 0);

    before = tile_from_i64(-1);
    after = tile_inc(before);
    CHECK(after.hi == 0 && after.lo == 0);
    CHECK(tile_compare(before, after) < 0);

    CHECK(i192_fits_i128(i192_from_tile(SPRAWL_TILE_MAX)) == true);
    CHECK(i192_fits_i128(i192_add(i192_from_tile(SPRAWL_TILE_MAX), (i192){{1, 0, 0}})) == false);
    CHECK(i192_fits_i128(i192_from_tile(SPRAWL_TILE_MIN)) == true);
    CHECK(i192_fits_i128(i192_add(i192_from_tile(SPRAWL_TILE_MIN), (i192){{UINT64_MAX, UINT64_MAX, UINT64_MAX}})) == false);

    i192 s_minus3 = i192_from_i64(-3);
    i192 s_ashr_0 = i192_ashr(s_minus3, 0);
    CHECK(s_ashr_0.w[0] == UINT64_MAX - 2 && s_ashr_0.w[1] == UINT64_MAX && s_ashr_0.w[2] == (u64)-1);
    CHECK(i192_rem_div_2k(s_minus3, 0, 0.25) == 0.25);
    
    i192 s_minus3_ashr_2 = i192_ashr(s_minus3, 2);
    CHECK(s_minus3_ashr_2.w[0] == (u64)-1 && s_minus3_ashr_2.w[1] == UINT64_MAX && s_minus3_ashr_2.w[2] == UINT64_MAX);
    CHECK(i192_rem_div_2k(s_minus3, 2, 0.25) == 0.3125);

    i192 s_minus2e64 = (i192){{0, UINT64_MAX, UINT64_MAX}};
    i192 s_ashr_64 = i192_ashr(s_minus2e64, 64);
    sprawl_tile tile_s_ashr_64 = tile_from_i192(s_ashr_64);
    CHECK(tile_s_ashr_64.hi == -1);
    CHECK(tile_s_ashr_64.lo == UINT64_MAX);
    CHECK(i192_rem_div_2k(s_minus2e64, 64, 0.0) == 0.0);

    i192 s_minus2e64_ashr_65 = i192_ashr(s_minus2e64, 65);
    sprawl_tile tile_s_ashr_65 = tile_from_i192(s_minus2e64_ashr_65);
    CHECK(tile_s_ashr_65.hi == -1);
    CHECK(tile_s_ashr_65.lo == UINT64_MAX);
    CHECK(i192_rem_div_2k(s_minus2e64, 65, 0.0) == 0.5);
}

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

    mem_io_init(&m_sc, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    cache_init(&c_sc, pages_sc, slots_sc, SCRATCH_CACHE_SLOTS, mem_io_adapter(&m_sc));
    scratch_init(&sc, &c_sc, tables_sc, SCRATCH_TABLE_COUNT);

    board_init(&b, &d, &sc);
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

    // init scratch store structs
    mem_io_init(&m_sc, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    cache_init(&c_sc, pages_sc, slots_sc, SCRATCH_CACHE_SLOTS, mem_io_adapter(&m_sc));
    board_scratch_tables(tables_sc);
    memset(&sc, 0, sizeof(sc));

    scratch_init(&sc, &c_sc, tables_sc, SCRATCH_TABLE_COUNT);
    doc_init(&d, &s, writers[writer_count].id); 
    board_init(&b, &d, &sc);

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

    sprawl_view_query q;
    sprawl_chunk_ref out[1];
    CHECK(board_view_query_init(&q, (sprawl_view_bounds){ __builtin_nanf(""), 1.0, 0.0, 1.0}, out, 1) == SprawlResult_Invalid);
    CHECK(board_view_query_init(&q, (sprawl_view_bounds){ 0.0, 1.0, 0.0, __builtin_inff()}, out, 1) == SprawlResult_Invalid);
    CHECK(board_view_query_init(&q, (sprawl_view_bounds){ 0.0, 1.0, -__builtin_inff(), 1.0}, out, 1) == SprawlResult_Invalid);
    CHECK(board_view_query_init(&q, (sprawl_view_bounds){ 0.0, 1.0, 2.0, 1.0}, out, 1) == SprawlResult_Invalid);
    CHECK(board_view_query_init(&q, (sprawl_view_bounds){ 0.0, -100.0, 0.0, 1.0}, out, 1) == SprawlResult_Invalid);
    
    sprawl_draw_gesture g;
    sprawl_camera camera = {
        .center_x = 0.0,
        .center_y = 0.0,
        .width_px = 800.0,
        .height_px = 600.0,
        .zoom = 0.0,
    };
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_Invalid);
    camera.zoom = 1.0;
    camera.width_px = 0.0;
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_Invalid);
    camera.width_px = 800;
    camera.center_x = 0x1p256;
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_Invalid);
    camera.center_x = 0;
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, -1.0) == SprawlResult_Invalid);
    
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    sprawl_point samples[4] = {
        {__builtin_inf(), 0.0, 1.0},
        {0.0, __builtin_nanf(""), 1.0},
        {0.0, 0.0, 2.0},
        {0x1p126f, 0.0, 1.0},
    };
    u32 consumed_out;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 1, &consumed_out));
    CHECK(r == SprawlResult_Invalid);
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 1, 1, &consumed_out));
    CHECK(r == SprawlResult_Invalid);
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 2, 1, &consumed_out));
    CHECK(r == SprawlResult_Invalid);
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, NULL, 1, &consumed_out));
    CHECK(r == SprawlResult_Invalid);
    camera.center_x = 0x1p126f;
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 3, 1, &consumed_out));
    CHECK(r == SprawlResult_Invalid);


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

static void spatial_insert(sprawl_spatial_key key, sprawl_bounds val) {
    u8 k[SPATIAL_KEY_SIZE_BYTES];
    u8 v[SPATIAL_VALUE_SIZE_BYTES];
    board_spatial_key_put(k, key);
    board_spatial_value_put(v, val);
    u32 total_reserve = RESERVE_STROKE_CHUNK;
    SprawlResult r;
    RUN(&c, r, doc_op_begin(&d, BoardStep_StrokeChunk, total_reserve));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, freelist_prepare(&s.f, total_reserve));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, btree_insert_prepare(&c, &s.trees[BoardTable_Spatial], k));
    CHECK(r == SprawlResult_OK);
    sprawl_alloc alloc = store_alloc(&s);
    btree_insert_apply(&c, &alloc, &s.trees[BoardTable_Spatial], k, v);
    CHECK(doc_op_end(&d, r) == SprawlResult_OK);
}

static void view_query_corrupt(sprawl_view_bounds view) {
    sprawl_view_query q;
    sprawl_chunk_ref out[1];
    SprawlResult r = board_view_query_init(&q, view, out, 1);
    CHECK(r == SprawlResult_OK);
    bool done;
    RUN(&c, r, board_view_query_step(&b, &q, 100, &done));
    CHECK(r == SprawlResult_Corrupt);
}

static void samples_fill(sprawl_point *samples, u32 sample_count) {
    samples[0] = (sprawl_point){0,0,1};
    for (u32 i = 1; i < sample_count; i++) {
        samples[i].x = (f32)i * 3.0f;
        samples[i].y = (f32)(f32)(i % 7);
        samples[i].p = 1.0;
    }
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

    id.hlc++;
    restart(rng);
    sprawl_spatial_key key = {
        .level = -194,
        .cell_y = tile_from_i64(0),
        .cell_x = tile_from_i64(0),
        .stroke_id = id,
        .chunk_index = 0,
    };
    sprawl_bounds rel_bounds = {-1, 1, -1, 1};
    sprawl_view_bounds view = {-1000, 1000, -1000, 1000};
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    key.level = 65;
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    key.level = 0;
    key.stroke_id = (sprawl_id){0, writers[writer_count-1].id};
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    key.stroke_id = (sprawl_id){id.hlc, 0};
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    key.stroke_id = id;
    rel_bounds.min_x = 1;
    rel_bounds.max_x = -1;
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    rel_bounds.min_x = -1;
    rel_bounds.max_x = 1;
    rel_bounds.min_y = -2;
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    rel_bounds.min_y = -1;
    rel_bounds.max_y = 300;
    spatial_insert(key, rel_bounds);
    view_query_corrupt(view);   

    restart(rng);
    sprawl_draw_gesture g;
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1.0,
        .width_px = 800,
        .height_px = 600,
    };

    r = board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);
    sprawl_point samples[13];
    samples_fill(samples, 13);
    u32 consumed_out;

    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 13, &consumed_out));
    CHECK(r == SprawlResult_OK);
    CHECK(g.sealed_chunks == 1);

    u8 gesture_key[GESTURE_CHUNK_KEY_SIZE_BYTES];
    u8 gesture_value[CHUNK_SIZE_BYTES];
    doc_id_key_put(gesture_key, g.id);
    put_u32be(gesture_key + DOC_ID_SIZE, 0);

    bool found_out;
    RUN2(&c, &c_sc, r, scratch_get(&sc, ScratchTable_GestureChunks, gesture_key, gesture_value, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);

    put_f32le(gesture_value + 8, 2.0f);
    RUN2(&c, &c_sc, r, scratch_put(&sc, ScratchTable_GestureChunks, gesture_key, gesture_value));
    CHECK(r == SprawlResult_OK);

    sprawl_point points_out[CHUNK_POINTS_MAX];
    u32 stored_out;
    RUN2(&c, &c_sc, r, board_draw_gesture_chunk_get(&b, &g, 0, points_out, &stored_out));
    CHECK(r == SprawlResult_Corrupt);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_Corrupt);

    restart(rng);
    r = board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 13, &consumed_out));
    CHECK(r == SprawlResult_OK);

    RUN(&c_sc, r, cache_write_dirty(&c_sc));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c_sc);

    u8 *page = m_sc.pages[sc.trees[ScratchTable_GestureChunks].root];
    put_f32le(page + 8, FLT_MAX);

    RUN2(&c, &c_sc, r, board_draw_gesture_chunk_get(&b, &g, 0, points_out, &stored_out));
    CHECK(r == SprawlResult_Corrupt);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_Corrupt);
}

static int chunk_ref_compare(sprawl_chunk_ref ref1, sprawl_chunk_ref ref2) {
    if (ref1.stroke_id.hlc < ref2.stroke_id.hlc) return -1;
    if (ref1.stroke_id.hlc > ref2.stroke_id.hlc) return 1;
    if (ref1.stroke_id.writer < ref2.stroke_id.writer) return -1;
    if (ref1.stroke_id.writer > ref2.stroke_id.writer) return 1;
    if (ref1.chunk_index < ref2.chunk_index) return -1;
    if (ref1.chunk_index > ref2.chunk_index) return 1;
    return 0;
}

static void check_view_query(sprawl_view_query q, sprawl_view_bounds view, sprawl_chunk_ref *out) {
    sprawl_chunk_ref last = {0};
    for (u32 i = 0; i < q.count; i++) {
        CHECK(chunk_ref_compare(last, out[i]) < 0);

        bool matched = false;
        for (u32 j = 0; j < model_count; j++) {
            if (model[j].id.hlc == out[i].stroke_id.hlc && model[j].id.writer == out[i].stroke_id.writer) {
                u32 chunk_count = board_chunk_count(model[j].point_count);
                if (out[i].chunk_index < chunk_count) {
                    matched = true;
                    break;
                }
            }
        }
        CHECK(matched);
        last = out[i];
    }
    
    if (!q.incomplete) {
        sprawl_chunk_ref in_query[MODEL_STROKES_MAX];
        u32 id_count = 0;
        for (u32 i = 0; i < model_count; i++) {
            if (!model[i].clustered) continue;
            for (u32 j = 0; j < model[i].point_count; j++) {
                sprawl_point p = model[i].points[j];
                f64 p_world_x = (f64_from_tile(model[i].anchor.tile_x) + (f64)p.x) * f64_exp2(-model[i].anchor.scale_l);
                f64 p_world_y = (f64_from_tile(model[i].anchor.tile_y) + (f64)p.y) * f64_exp2(-model[i].anchor.scale_l);
                u32 chunk_index;
                if (model[i].point_count == 1) { 
                    chunk_index = 0; 
                } else {
                    chunk_index = j < model[i].point_count - 1 ? j / CHUNK_SEGMENTS_MAX : (model[i].point_count - 2) / CHUNK_SEGMENTS_MAX;
                }
                if ((p_world_x >= view.min_x && p_world_x <= view.max_x) && 
                    (p_world_y >= view.min_y && p_world_y <= view.max_y)) {
                    in_query[id_count++] = (sprawl_chunk_ref){ model[i].id, chunk_index };
                    break;
                }
            }
        }

        bool all_ids_found = true;
        for (u32 i = 0; i < id_count; i++) {
            sprawl_chunk_ref model_ref = in_query[i];
            bool found = false;
            for (u32 j = 0; j < q.count; j++) {
                if (chunk_ref_compare(out[j], model_ref) == 0) {
                    found = true;
                    break;
                }
            }

            if (!found) {
                all_ids_found = false;
                break;
            }
        }

        CHECK(all_ids_found);
    }
}

static void check_model(u64 *rng) {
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

    sprawl_view_bounds view;
    i64 x0 = (i64)(rng_next(rng) % 2049) - 1024;
    i64 x1 = (i64)(rng_next(rng) % 2049) - 1024;
    i64 y0 = (i64)(rng_next(rng) % 2049) - 1024;
    i64 y1 = (i64)(rng_next(rng) % 2049) - 1024;
    view.min_x = (f64)(x0 < x1 ? x0 : x1);
    view.max_x = (f64)(x0 < x1 ? x1 : x0);
    view.min_y = (f64)(y0 < y1 ? y0 : y1);
    view.max_y = (f64)(y0 < y1 ? y1 : y0);

    sprawl_view_query q;
    bool done;
    memset(view_out, 0, sizeof(view_out));
    memset(view_out2, 0, sizeof(view_out2));
    r = board_view_query_init(&q, view, view_out, MODEL_STROKES_MAX * CHUNKS_MAX);
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_view_query_step(&b, &q, UINT32_MAX, &done));
    CHECK(r == SprawlResult_OK);
    CHECK(done);
    CHECK(!q.incomplete);
    check_view_query(q, view, view_out);
    
    done = false;
    sprawl_view_query q2;
    r = board_view_query_init(&q2, view, view_out2, MODEL_STROKES_MAX * CHUNKS_MAX);
    CHECK(r == SprawlResult_OK);
    while (!done) {
        RUN(&c, r, board_view_query_step(&b, &q2, 4, &done));
        CHECK(r == SprawlResult_OK);
    }
    CHECK(done);
    CHECK(q.count == q2.count);
    CHECK(q.incomplete == q2.incomplete);
    CHECK(memcmp(view_out, view_out2, sizeof(view_out)) == 0);
    check_view_query(q, view, view_out2);
}

static void persist_ok(void) {
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
}

static SprawlResult append_batches(u64 *rng, sprawl_draw_gesture *g, sprawl_point *samples, u32 sample_count) {
    u32 pos = 0;
    u32 consumed = 0;
    SprawlResult r;
    while (pos < sample_count) {
        u32 batch_size = (u32)(rng_next(rng) % CHUNK_POINTS_MAX) + 1;
        if (batch_size > sample_count - pos) batch_size = sample_count - pos;
        u32 remaining_in_batch = batch_size;
        r = SprawlResult_Pending;
        while (remaining_in_batch > 0 && r == SprawlResult_Pending) {
            r = board_draw_gesture_append(&b, g, samples + pos, remaining_in_batch, &consumed);
            pos += consumed;
            remaining_in_batch -= consumed;
            if (r == SprawlResult_Pending) cache_poll(&c_sc);
        }
        CHECK(r == SprawlResult_OK);
    }

    return r;
}

static void test_board_random(u64 *rng) {
    fresh(rng);
    u64 now_ms = 0;
    for (u32 i = 0; i < 400; i++) {
        CHECK(model_count < MODEL_STROKES_MAX);

        sprawl_anchor anchor;
        now_ms += rng_next(rng) % 10000;

        if (i % 2 == 0) {
            model[model_count].point_count = 1 + (u32)rng_next(rng) % POINTS_MAX;
            points_fill(rng, model[model_count].points, model[model_count].point_count);

            // random points
            anchor.scale_l = (i8)(rng_next(rng) % 129 - 64);
            anchor.tile_x.lo = rng_next(rng);
            anchor.tile_x.hi = (i64)rng_next(rng);
            anchor.tile_y.lo = rng_next(rng);
            anchor.tile_y.hi = (i64)rng_next(rng);
            model[model_count].clustered = false;
            model[model_count].anchor = anchor;
            model[model_count].color = (u32)rng_next(rng);
            model[model_count].radius = (f32)(rng_next(rng) % 500) / 10.0f;
            if (model[model_count].radius < 0.0f) model[model_count].radius *= -1.0f;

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
        } else {
            i8 scale_l = (i8)((i64)(rng_next(rng) % 33) - 16);
            f64 q = 1.0 + (f64)(rng_next(rng) % 100) / 100.0;
            f64 inv_q = 1.0 / q;
            sprawl_camera camera = {
                .center_x = (f32)((i64)(rng_next(rng) % 1025) - 512),
                .center_y = (f32)((i64)(rng_next(rng) % 1025) - 512),
                .zoom = f64_exp2(scale_l) * q,
                .width_px = 800,
                .height_px = 600,
            };

            sprawl_point samples[POINTS_MAX];
            sprawl_point filtered_points[POINTS_MAX];
            u32 sample_count = 1 + (rng_next(rng) % POINTS_MAX);

            samples[0].x = 0;
            samples[0].y = 0;
            samples[0].p = 1.0;
            filtered_points[0] = samples[0];
            u32 expected_count = 1;

            f64 center_fx, center_fy;
            sprawl_tile center_tile_x = tile_from_f64(camera.center_x * f64_exp2(scale_l), &center_fx);
            sprawl_tile center_tile_y = tile_from_f64(camera.center_y * f64_exp2(scale_l), &center_fy);
            f64 frac_x, frac_y;
            sprawl_tile offset0_tile_x = tile_from_f64(center_fx + ((f64)samples[0].x - camera.width_px * 0.5) * inv_q, &frac_x);
            sprawl_tile offset0_tile_y = tile_from_f64(center_fy + ((f64)samples[0].y - camera.height_px * 0.5) * inv_q, &frac_y);

            i192 center_i192_x = i192_from_tile(center_tile_x);
            i192 center_i192_y = i192_from_tile(center_tile_y);
            i192 offset0_i192_x = i192_from_tile(offset0_tile_x);
            i192 offset0_i192_y = i192_from_tile(offset0_tile_y);

            anchor.scale_l = scale_l;
            anchor.tile_x = tile_from_i192(i192_add(center_i192_x, offset0_i192_x));
            anchor.tile_y = tile_from_i192(i192_add(center_i192_y, offset0_i192_y));

            for (u32 j = 1; j < sample_count; j++) {
                samples[j].p = 1.0;
                if (j % 8 == 0) {
                    samples[j].x = samples[j-1].x + 0.5f;
                    samples[j].y = samples[j-1].y;
                } else {
                    samples[j].x = (f32)j * 3.0f;
                    samples[j].y = (f32)(j % 7);

                }
                if (j % 8 != 0 || j == sample_count - 1) {
                    filtered_points[expected_count++] = samples[j];
                }
            }

            for (u32 j = 0; j < expected_count; j++) {
                filtered_points[j].x = (f32)(frac_x + ((f64)filtered_points[j].x - (f64)samples[0].x) * inv_q);
                filtered_points[j].y = (f32)(frac_y + ((f64)filtered_points[j].y - (f64)samples[0].y) * inv_q);
            }

            u32 color = (u32)rng_next(rng);
            f32 radius_px = (f32)(rng_next(rng) % 100) / 100.0f;

            // clustered points (drawn via gesture)
            sprawl_draw_gesture g;
            SprawlResult r;
            CHECK(board_draw_gesture_begin(&b, &g, now_ms, camera, color, radius_px) == SprawlResult_OK);
            CHECK(append_batches(rng, &g, samples, sample_count) == SprawlResult_OK);

            if (i % 20 == 1) {
                RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g));
                CHECK(r == SprawlResult_OK);
                CHECK(!g.committed);
                sprawl_stroke_record rec;
                bool found, visible;
                RUN(&c, r, board_stroke_get(&b, g.id, &rec, &found));
                CHECK(r == SprawlResult_OK);
                CHECK(!found);
                RUN(&c, r, doc_stroke_visible(&d, g.id, &visible));
                CHECK(r == SprawlResult_OK);
                CHECK(!visible);
            } else {
                RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
                CHECK(r == SprawlResult_OK);
                CHECK(g.committed);
                CHECK(g.rec.point_count == expected_count);
                model[model_count].id = g.id;
                model[model_count].dot = g.dot;
                model[model_count].anchor = anchor;
                model[model_count].color = color;
                model[model_count].radius = radius_px / (f32)q;
                model[model_count].point_count = expected_count;
                model[model_count].clustered = true;
                memcpy(model[model_count].points, filtered_points, expected_count * sizeof(sprawl_point));

                writers[writer_count-1].max_seq++;
                CHECK(g.dot.writer == writers[writer_count-1].id);
                CHECK(g.dot.seq == writers[writer_count-1].max_seq);
                model_count++;
            }
        }


        if (i % 16 == 0 && writer_count < WRITERS_MAX) {
            persist_ok();
            restart(rng);
        }
        if (i % 50 == 0 && writer_count < WRITERS_MAX) {
            persist_ok();
            restart(rng);
            check_model(rng);
        }
    }
    check_model(rng);
}

static void test_board_io_error(u64 *rng) {
    fresh(rng);
    SprawlResult r;

    for (int i = 0; i < 8; i++) {
        model[model_count].radius = 1.0f;
        points_fill(rng, model[model_count].points, 20);
        model[model_count].point_count = 20;
        model[model_count].clustered = true;
        sprawl_draw_op op = draw_ok(0, model[model_count].anchor, 0x0000, 1.0f, model[model_count].points, model[model_count].point_count);
        model[model_count].id = op.id;

        writers[writer_count-1].max_seq++;
        CHECK(op.dot.writer == writers[writer_count-1].id);
        CHECK(op.dot.seq == writers[writer_count-1].max_seq);
        model[model_count].dot = op.dot;
        model_count++;
    }
    persist_ok();
    check_model(rng);

    CHECK(model_count < MODEL_STROKES_MAX);
    // prime a stroke to be drawn 

    model[model_count].radius = 1.0f;
    points_fill(rng, model[model_count].points, 20);
    model[model_count].clustered = true;
    model[model_count].point_count = 20;
    
    for (u64 k = 1;; k++) {
        restart(rng);
        sprawl_draw_op op;
        r = board_draw_init(&b, &op, 0, model[model_count].anchor, 0x0000, 1.0f, model[model_count].points, model[model_count].point_count);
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
            check_model(rng);
            break;
        }

        CHECK(r == SprawlResult_IOError);
        check_model(rng);
        RUN(&c, r, board_draw_step(&b, &op));
        CHECK(r == SprawlResult_OK);
    }

    sprawl_view_bounds view = {-1000, 1000, -1000, 1000};
    sprawl_view_query q_ref;
    bool done;
    memset(view_out, 0, sizeof(view_out));
    r = board_view_query_init(&q_ref, view, view_out, MODEL_STROKES_MAX * CHUNKS_MAX);
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_view_query_step(&b, &q_ref, UINT32_MAX, &done));
    CHECK(r == SprawlResult_OK);
    CHECK(done);
    CHECK(q_ref.count > 0);
    
    for (u64 k = 1;; k++) {
        memset(view_out2, 0, sizeof(view_out2));
        sprawl_view_query q;
        cache_drop_all(&c);
        r = board_view_query_init(&q, view, view_out2, MODEL_STROKES_MAX * CHUNKS_MAX);
        CHECK(r == SprawlResult_OK);

        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        done = false;
        while (!done) {
            RUN(&c, r, board_view_query_step(&b, &q, 2, &done));
            if (r != SprawlResult_OK) break;
        }
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(m.calls < fail_at);
            CHECK(k > 1);
            CHECK(q.count == q_ref.count);
            CHECK(memcmp(view_out2, view_out, sizeof(view_out2)) == 0);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        while (!done) {
            RUN(&c, r, board_view_query_step(&b, &q, 2, &done));
            CHECK(r == SprawlResult_OK);
        }
        CHECK(q.count == q_ref.count);
        CHECK(memcmp(view_out2, view_out, sizeof(view_out2)) == 0);
    }

    restart(rng);
    m_sc.fail_call = 1;
    sprawl_draw_gesture g;
    sprawl_camera camera = { 0,0,1.0,800,600 };
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0f) == SprawlResult_OK);
    sprawl_point samples[450];
    samples_fill(samples, 450);

    u32 pos = 0;
    u32 consumed = 0;
    r = SprawlResult_OK;
    while (pos < 450) {
        r = board_draw_gesture_append(&b, &g, samples + pos, 450 - pos, &consumed);
        pos += consumed;
        if (r == SprawlResult_Pending) { 
            cache_poll(&c_sc); 
            continue;
        }
        if (r != SprawlResult_OK) break;
    }

    CHECK(r == SprawlResult_IOError);
    m_sc.fail_call = 0;
    CHECK(append_batches(rng, &g, samples + pos, 450 - pos) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(g.rec.point_count == 450);

    for (u64 k = 1;; k++) {
        restart(rng);
        CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0f) == SprawlResult_OK);
        CHECK(append_batches(rng, &g, samples, 60) == SprawlResult_OK);

        RUN(&c_sc, r, cache_write_dirty(&c_sc));
        CHECK(r == SprawlResult_OK);
        cache_drop_all(&c_sc);

        m_sc.fail_call = m_sc.calls + k;
        RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g));
        m_sc.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(k > 1);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g));
        CHECK(r == SprawlResult_OK);
        bool found;
        sprawl_stroke_record rec;
        RUN(&c, r, board_stroke_get(&b, g.id, &rec, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(!found);
    }

    for (u64 k = 1;; k++) {
        restart(rng);
        CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0f) == SprawlResult_OK);
        CHECK(append_batches(rng, &g, samples, 60) == SprawlResult_OK);

        m.fail_call = m.calls + k;
        RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(k > 1);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        bool visible;
        RUN2(&c, &c_sc, r, doc_stroke_visible(&d, g.id, &visible));
        CHECK(r == SprawlResult_OK);
        CHECK(!visible);
        check_model(rng);
        RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
        CHECK(r == SprawlResult_OK);
    }
    
    for (u64 k = 1;; k++) {
        restart(rng);
        CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0f) == SprawlResult_OK);
        CHECK(append_batches(rng, &g, samples, 60) == SprawlResult_OK);

        RUN(&c_sc, r, cache_write_dirty(&c_sc));
        CHECK(r == SprawlResult_OK);
        cache_drop_all(&c_sc);

        m_sc.fail_call = m_sc.calls + k;
        RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
        m_sc.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(k > 1);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        bool visible;
        RUN2(&c, &c_sc, r, doc_stroke_visible(&d, g.id, &visible));
        CHECK(r == SprawlResult_OK);
        CHECK(!visible);
        check_model(rng);
        RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
        CHECK(r == SprawlResult_OK);
    }

    
}

static sprawl_view_query query_view(sprawl_view_bounds view, sprawl_chunk_ref *out, u32 out_cap, bool *done_out) {
    sprawl_view_query q;
    SprawlResult r = board_view_query_init(&q, view, out, out_cap);
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_view_query_step(&b, &q, 100, done_out));
    CHECK(r == SprawlResult_OK);
    CHECK(q.state == SprawlViewQueryState_Done);
    return q;
}

static bool sprawl_id_eq(sprawl_id id1, sprawl_id id2) {
    return (id1.hlc == id2.hlc && id1.writer == id2.writer);
}

static void test_board_view_query(u64 *rng) {
    fresh(rng);

    SprawlResult r;
    bool done;
    sprawl_chunk_ref out[64];
    sprawl_view_bounds view = { .min_x = -100, .max_x = 100, .min_y = -100, .max_y = 100 };
    sprawl_view_query q = query_view(view, out, 64, &done);
    CHECK(done);
    CHECK(!q.incomplete);
    CHECK(q.count == 0);

    sprawl_anchor anchor = {0};
    sprawl_point points[13] = {
        {105.0, 100.0, 1.0},
        {100.0, 105.0, 1.0},

        {105.0, -100.0, 1.0},
        {100.0, -105.0, 1.0},

        {-105.0, -100.0, 1.0},
        {-100.0, -105.0, 1.0},

        {-105.0, 100.0, 1.0},
        {-100.0, 105.0, 1.0},

        {-5.0, 5.0, 1.0},
        {5.0, 0.0, 1.0},
        {-5.0, -5.0, 1.0},

        {-5.0, -5.0, 1.0},
        {5.0, 5.0, 1.0},
        
    };
    sprawl_draw_op op;
    for (u32 i = 0; i < 4; i++) {
        r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + (i * 2), 2);
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, board_draw_step(&b, &op));
        CHECK(r == SprawlResult_OK);

    }

    // disjoint views
    q = query_view((sprawl_view_bounds){106.1, 107.0, 100.0, 105.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){98.0, 98.9, 100.0, 105.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){100.0, 105.0, 106.1, 107.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){100.0, 105.0, 98.0, 98.9}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){-107.0, -106.1, -105.0, -100.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){-98.9, -98.0, -105.0, -100.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){-105.0, -100.0, -107.0, -106.1}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);

    q = query_view((sprawl_view_bounds){-105.0, -100.0, -98.9, -98.0}, out, 64, &done);
    CHECK(done); CHECK(!q.incomplete); CHECK(q.count == 0);


    restart(rng);

    r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + 8, 3);
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);

    // deduplication: all four cells
    q = query_view((sprawl_view_bounds){ -5.0, 5.0, -5.0, 5.0 }, out, 64, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 1);

    // deduplication: bottom right cell only
    q = query_view((sprawl_view_bounds){ 0.5, 5.0, 0.5, 5.0 }, out, 64, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 1);

    // AABB cull
    q = query_view((sprawl_view_bounds){ 6.1, 9.0, -5.0, 5.0 }, out, 64, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 0);

    restart(rng);

    // dead stroke filtering
    sprawl_id id = doc_id_issue(&d, 0);
    sprawl_stroke_record rec = {
        .anchor=anchor,
        .color=0x0000,
        .radius=1.0f,
        .bounds={ -6.0, 6.0, -6.0, 6.0 }, 
        .point_count=2,
    };
    sprawl_point chunk_points[4] = {points[11], points[11], points[12], points[12]};
    RUN(&c, r, board_stroke_begin(&b, id, &rec));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_stroke_chunk(&b, id, &rec, 0, chunk_points, 4));
    CHECK(r == SprawlResult_OK);

    q = query_view((sprawl_view_bounds){ -5.0, 5.0, -5.0, 5.0 }, out, 64, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 0);

    sprawl_dot dot;
    RUN(&c, r, board_stroke_finish(&b, id, &dot));
    CHECK(r == SprawlResult_OK);

    q = query_view((sprawl_view_bounds){ -5.0, 5.0, -5.0, 5.0 }, out, 64, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 1);

    restart(rng);

    // G-level sorting
    anchor.scale_l = 4;
    r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + 11, 2);
    sprawl_id fine_1 = op.id;
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);
    
    anchor.scale_l = -2;
    r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + 11, 2);
    sprawl_id coarse_2 = op.id;
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);
    
    anchor.scale_l = 4;
    r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + 11, 2);
    sprawl_id fine_2 = op.id;
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);
    
    anchor.scale_l = -4;
    r = board_draw_init(&b, &op, 0, anchor, 0x0000, 1.0f, points + 11, 2);
    sprawl_id coarse_1 = op.id;
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);
   
    sprawl_id dead_id = doc_id_issue(&d, 0);
    rec.anchor.scale_l = -6;
    RUN(&c, r, board_stroke_begin(&b, dead_id, &rec));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, board_stroke_chunk(&b, dead_id, &rec, 0, chunk_points, 4));
    CHECK(r == SprawlResult_OK);

    // strokes return in insert order 
    q = query_view((sprawl_view_bounds){ -10, 10, -10, 10}, out, 4, &done);
    CHECK(done); 
    CHECK(!q.incomplete);
    CHECK(q.count == 4);
    CHECK(sprawl_id_eq(out[0].stroke_id, fine_1));
    CHECK(sprawl_id_eq(out[1].stroke_id, coarse_2));
    CHECK(sprawl_id_eq(out[2].stroke_id, fine_2));
    CHECK(sprawl_id_eq(out[3].stroke_id, coarse_1));

    // coarse-first truncation (coarse G strokes are returned first if the seek doesn't complete)
    q = query_view((sprawl_view_bounds){ -10, 10, -10, 10}, out, 2, &done);
    CHECK(done); 
    CHECK(q.incomplete);
    CHECK(q.count == 2);
    CHECK(sprawl_id_eq(out[0].stroke_id, coarse_2));
    CHECK(sprawl_id_eq(out[1].stroke_id, coarse_1));

    // resumability and staged reads
    persist_ok();
    cache_drop_all(&c);
    done = false;
    memset(out, 0, sizeof(out));
    r = board_view_query_init(&q, view, out, 2);
    CHECK(r == SprawlResult_OK);
    u32 steps = 0;
    while (!done) {
        RUN(&c, r, board_view_query_step(&b, &q, 1, &done));
        CHECK(r == SprawlResult_OK);
        if (!done) {
            CHECK(q.state != SprawlViewQueryState_Done);
            CHECK(!q.incomplete);
        } else {
            CHECK(q.state == SprawlViewQueryState_Done);
            CHECK(q.incomplete);
        }
        steps++;
    }
    CHECK(steps > 1);
    CHECK(q.count == q.cap);
    CHECK(sprawl_id_eq(out[0].stroke_id, coarse_2));
    CHECK(sprawl_id_eq(out[1].stroke_id, coarse_1));
    CHECK(done);
    CHECK(q.incomplete);
}

static void test_board_gesture(u64 *rng) {
    fresh(rng);
    sprawl_draw_gesture g;
    sprawl_camera cam = {
        .zoom = 1.0,
        .width_px = 800,
        .height_px = 600,
    };
    SprawlResult r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);

    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(!g.committed);
    bool visible, found;
    RUN(&c, r, doc_stroke_visible(b.d, g.id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);
    u8 value[STROKE_RECORD_SIZE_BYTES];
    RUN(&c, r, doc_stroke_get(b.d, g.id, value, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(!found);

    r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);

    RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(!g.committed);
    RUN(&c, r, doc_stroke_visible(b.d, g.id, &visible));
    CHECK(r == SprawlResult_OK);
    CHECK(!visible);
    RUN(&c, r, doc_stroke_get(b.d, g.id, value, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(!found);

    sprawl_point samples[512];
    r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);
    u32 consumed;
    samples[0] = (sprawl_point){
        .x = 5.0,
        .y = 5.0,
        .p = 1.0,
    };
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 1, &consumed));
    CHECK(r == SprawlResult_OK);

    sprawl_point points_out[512];
    u32 stored_count;
    RUN2(&c, &c_sc, r, board_draw_gesture_chunk_get(&b, &g, 0, points_out, &stored_count));
    CHECK(r == SprawlResult_OK);
    CHECK(g.point_count == 1);
    CHECK(stored_count == 4);

    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(g.committed);
    CHECK(g.rec.point_count == 1);

    u32 point_count, chunk_count;
    CHECK(!board_draw_gesture_visible(&g, &point_count, &chunk_count));

    r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    samples[1] = (sprawl_point){
        .x = 6.0,
        .y = 5.0,
        .p = 1.0,
    };
    samples[2] = (sprawl_point){
        .x = 7.0,
        .y = 5.0,
        .p = 1.0,
    };

    u32 pre_pending_count, pending_count, post_pending_count;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g.point_count == 1);

    CHECK(board_draw_gesture_visible(&g, &pre_pending_count, &chunk_count));

    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 1, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g.point_count == 1);
    CHECK(board_draw_gesture_visible(&g, &pending_count, &chunk_count));
    
    CHECK(pre_pending_count < pending_count);

    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 2, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g.point_count == 2);
    
    CHECK(board_draw_gesture_visible(&g, &post_pending_count, &chunk_count));
    CHECK(pending_count == post_pending_count);

    restart(rng);
    r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    for (u32 i = 0; i < 12; i++) {
        samples[i] = (sprawl_point){
            .x = (f32)i * 2,
            .y = (f32)i,
            .p = 1.0,
        };
    }

    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples, 12, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g.tail_len == 13);
    samples[12] = samples[11];
    samples[12].x += (f32)0.5;

    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g, samples + 12, 1, &consumed));
    CHECK(r == SprawlResult_OK);

    CHECK(board_draw_gesture_visible(&g, &point_count, &chunk_count));
    CHECK(point_count == 13);
    CHECK(chunk_count == 2);
    CHECK(g.sealed_chunks == 0);

    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_OK);

    sprawl_stroke_record rec;
    RUN(&c, r, board_stroke_get(&b, g.id, &rec, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);
    CHECK(rec.point_count == 13);

    restart(rng);
    sprawl_point chunks[64][CHUNK_POINTS_MAX];
    u32 saved_counts[64];
    samples_fill(samples, 450);

    r = board_draw_gesture_begin(&b, &g, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);

    CHECK(append_batches(rng, &g, samples, 450) == SprawlResult_OK);

    CHECK(board_draw_gesture_visible(&g, &point_count, &chunk_count));
    CHECK(point_count == 450);
    CHECK(chunk_count == board_chunk_count(450));

    for (u32 i = 0; i < board_chunk_count(point_count); i++) {
        RUN2(&c, &c_sc, r, board_draw_gesture_chunk_get(&b, &g, i, chunks[i], &saved_counts[i]));
        CHECK(r == SprawlResult_OK);
    }

    r = board_draw_gesture_cancel(&b, &g);
    CHECK(!board_draw_gesture_visible(&g, &point_count, &chunk_count));
    if (r == SprawlResult_Pending) RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(!g.committed);
    RUN(&c, r, board_stroke_get(&b, g.id, &rec, &found));
    CHECK(!found);
    u64 watermark = sc.next_page;
    CHECK(watermark > SCRATCH_CACHE_SLOTS);

    sprawl_draw_gesture g2;    
    r = board_draw_gesture_begin(&b, &g2, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);

    CHECK(append_batches(rng, &g2, samples, 450) == SprawlResult_OK);
    CHECK(sc.next_page <= watermark);

    persist_ok();
    cache_drop_all(&c);
    r = SprawlResult_Pending;
    while (r == SprawlResult_Pending) {
        r = board_draw_gesture_commit(&b, &g2);
        if (r == SprawlResult_Pending && g2.state <= GestureState_Finish) {
            CHECK(board_draw_gesture_visible(&g2, &point_count, &chunk_count));
        } else if (r == SprawlResult_Pending && g2.state == GestureState_Cleanup) {
            CHECK(!board_draw_gesture_visible(&g2, &point_count, &chunk_count));
        }
        if (r == SprawlResult_Pending) {
            CHECK(c.in_flight > 0 || c_sc.in_flight > 0);

            if (c.in_flight > 0) cache_poll(&c);
            if (c_sc.in_flight > 0) cache_poll(&c_sc);
        }
    }

    CHECK(r == SprawlResult_OK);        
    CHECK(!board_draw_gesture_visible(&g2, &point_count, &chunk_count));

    CHECK(g2.committed);
    RUN(&c, r, board_stroke_get(&b, g2.id, &rec, &found));
    CHECK(found);
    CHECK(rec.point_count == 450);
    for (u32 i = 0; i < board_chunk_count(rec.point_count); i++) {
        sprawl_point chunk_points[CHUNK_POINTS_MAX];
        RUN(&c, r, board_chunk_get(&b, g2.id, rec.point_count, i, chunk_points, &stored_count, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(stored_count == saved_counts[i]);
        CHECK(memcmp(chunk_points, chunks[i], stored_count * sizeof(sprawl_point)) == 0);
    }

    CHECK(sc.next_page == watermark);

    sprawl_draw_gesture g3;    
    r = board_draw_gesture_begin(&b, &g3, 0, cam, 0x0000, 1.0);
    CHECK(r == SprawlResult_OK);

    CHECK(append_batches(rng, &g3, samples, 450) == SprawlResult_OK);
    CHECK(sc.next_page == watermark);

}

void test_board(u64 seed) {
    TIMED(test_tile_math());
    TIMED(test_board_chunk_boundaries(&seed));
    TIMED(test_board_curve_bounds(&seed));
    TIMED(test_board_invalid_input(&seed));
    TIMED(test_board_corrupt_load(&seed));
    TIMED(test_board_random(&seed));
    TIMED(test_board_io_error(&seed));
    TIMED(test_board_view_query(&seed));
    TIMED(test_board_gesture(&seed));
}
