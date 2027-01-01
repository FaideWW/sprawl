#include <float.h>
#include <stdint.h>
#include <string.h>
#include "board.h"
#include "doc.h"
#include "mem_io.h"
#include "page_cache.h"
#include "profile.h"
#include "render_cache.h"
#include "renderer.h"
#include "result.h"
#include "rng.h"
#include "scratch.h"
#include "sprawl_types.h"
#include "store.h"
#include "tests.h"

// io
static mem_io m;

// cache
static u8 pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[BOARD_CACHE_SLOTS];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(BOARD_CACHE_SLOTS)];
static sprawl_cache c;

// store/doc/board
static sprawl_table tables[BOARD_TABLE_COUNT];
static sprawl_store s;
static sprawl_doc d;
static sprawl_board b;

// scratch
static mem_io m_sc;
static u8 pages_sc[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots_sc[SCRATCH_CACHE_SLOTS];
static sprawl_cache_bucket buckets_sc[CACHE_BUCKETS(SCRATCH_CACHE_SLOTS)];
static sprawl_table tables_sc[SCRATCH_TABLE_COUNT];
static sprawl_cache c_sc;
static sprawl_scratch sc;

// render cache 
static sprawl_render_cache_slot slots_rc[RENDER_CACHE_SLOTS];
static sprawl_render_cache_bucket_entry buckets_rc[CACHE_BUCKETS(RENDER_CACHE_SLOTS)];
static sprawl_render_preview_slot preview_slots_rc[RENDER_PREVIEW_SLOTS];
static sprawl_render_cache rc;

// model 
static sprawl_point vram[RENDER_POINTS_MAX];
static u32 uploads_this_frame;
static u32 bytes_this_frame;
static bool reject_uploads;

static bool upload(void *ctx, const sprawl_point *points, u32 first_point, u32 count) {
    UNUSED(ctx);
    CHECK(count >= 4 && count <= CHUNK_POINTS_MAX);
    CHECK(first_point % CHUNK_POINTS_MAX == 0);
    CHECK(first_point + count <= RENDER_POINTS_MAX);
    
    if (reject_uploads) return false;
    u32 bytes = count * sizeof(sprawl_point);
    memcpy(vram + first_point, points, bytes);
    uploads_this_frame++;
    bytes_this_frame += bytes;
    return true;
}

static sprawl_render_cache_config cfg = {
    .slots = slots_rc,
    .slot_count = RENDER_CACHE_SLOTS,
    .buckets = buckets_rc,
    .bucket_count = CACHE_BUCKETS(RENDER_CACHE_SLOTS),
    .preview_slots = preview_slots_rc,
    .preview_slot_count = RENDER_PREVIEW_SLOTS,
    .upload_ctx = NULL,
    .upload = upload,
};

static void draws_ok(const sprawl_rendered_stroke *draws, u32 draw_count) {
    for (u32 i = 0; i < draw_count; i++) {
        CHECK(draws[i].points_count >= 4 && draws[i].points_count <= CHUNK_POINTS_MAX);
        CHECK(draws[i].first_point % CHUNK_POINTS_MAX == 0);
        CHECK(draws[i].first_point + draws[i].points_count <= RENDER_POINTS_MAX);
        CHECK(draws[i].subdivisions >= 1 && draws[i].subdivisions <= 64);
        CHECK(draws[i]._pad == 0);
        CHECK(__builtin_isfinite(draws[i].offset[0]) && __builtin_isfinite(draws[i].offset[1]));
        CHECK(__builtin_isfinite(draws[i].k) && draws[i].k > 0);
        CHECK(__builtin_isfinite(draws[i].radius) && draws[i].radius >= 0);

        for (u32 j = i + 1; j < draw_count; j++) {
            CHECK(draws[i].first_point != draws[j].first_point);
        }
    }
}

static void session_init(u64 *rng) {
    // initialize document with a new writer id
    u64 writer_id;
    do { writer_id = rng_next(rng); } while (writer_id == 0);
    doc_init(&d, &s, writer_id);

    // wipe scratch memory and store
    mem_io_init(&m_sc, MEM_IO_PAGES_MAX, rng_next(rng), MemIOMode_Shuffled);
    cache_init(&c_sc, pages_sc, slots_sc, SCRATCH_CACHE_SLOTS, buckets_sc, CACHE_BUCKETS(SCRATCH_CACHE_SLOTS), mem_io_adapter(&m_sc));
    board_scratch_tables(tables_sc);
    scratch_init(&sc, &c_sc, tables_sc, SCRATCH_TABLE_COUNT);

    // wipe board, render cache, and vram 
    board_init(&b, &d, &sc);
    render_cache_init(&rc, cfg);
    memset(vram, 0, sizeof(vram));
    reject_uploads = false;
    uploads_this_frame = 0;
    bytes_this_frame = 0;
}

static void restart(u64 *rng) {
    // reset fault-injection (do not reset m.pages; those are persisted)
    m.request_queue_size = 0;
    m.fail_call = 0;
    m.fail_all_from_call = 0;

    // reset page cache and table descriptors
    cache_init(&c, pages, slots, BOARD_CACHE_SLOTS, buckets, CACHE_BUCKETS(BOARD_CACHE_SLOTS), mem_io_adapter(&m));
    board_tables(tables);

    // reset store 
    SprawlResult r;
    memset(&s, 0, sizeof(sprawl_store));
    RUN(&c, r, store_open(&s, &c, tables, BOARD_TABLE_COUNT));
    CHECK(r == SprawlResult_OK);

    session_init(rng);
}

static void fresh(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, rng_next(rng), MemIOMode_Shuffled);
    cache_init(&c, pages, slots, BOARD_CACHE_SLOTS, buckets, CACHE_BUCKETS(BOARD_CACHE_SLOTS), mem_io_adapter(&m));

    board_tables(tables);
    memset(&s, 0, sizeof(s));
    u8 doc_id[16] = {0};
    SprawlResult r;
    RUN(&c, r, store_create(&s, &c, tables, BOARD_TABLE_COUNT, doc_id));
    CHECK(r == SprawlResult_OK);

    session_init(rng);
}

static void test_srgb_to_linear(void) {
    u32 srgb_black = 0x00000000u;
    f32 expected_black[4] = { 0, 0, 0, 0 };
    f32 linear_out[4];
    srgb_to_linear(srgb_black, linear_out);
    CHECK(memcmp(linear_out, expected_black, 4 * sizeof(f32)) == 0);

    u32 srgb_white = 0xFFFFFFFFu;
    f32 expected_white[4] = { 1, 1, 1, 1 };
    srgb_to_linear(srgb_white, linear_out);
    CHECK(memcmp(linear_out, expected_white, 4 * sizeof(f32)) == 0);

    for (u32 i = 0; i < 4; i++) {
        u32 srgb = srgb_black | (0xFFu * 1 << ((3-i) * 8));
        f32 expected[4] = { 0, 0, 0, 0 };
        expected[i] = 1;
        
        srgb_to_linear(srgb, linear_out);
        CHECK(memcmp(linear_out, expected, 4 * sizeof(f32)) == 0);
    }

    u32 srgb_grey = 0x80808080u;
    f32 gamma_expected = 0.21586050f;
    f32 linear_expected = 128.0f / 255.0f;
    f32 expected_grey[4] = { gamma_expected, gamma_expected, gamma_expected, linear_expected };
    srgb_to_linear(srgb_grey, linear_out);
    CHECK(memcmp(linear_out, expected_grey, 4 * sizeof(f32)) == 0);
}

static SprawlResult step_frame(const sprawl_render_frame_args *args, sprawl_render_frame_info *info_out) {
    uploads_this_frame = 0;
    bytes_this_frame = 0;
    SprawlResult r = render_cache_prepare(&rc, &b, args, info_out);
    if (r == SprawlResult_OK) {
        draws_ok(args->draws_out, info_out->draw_count);
        CHECK(info_out->draw_count <= args->draws_cap);
        if (args->gesture == NULL) CHECK(bytes_this_frame <= args->upload_budget_bytes);
    }
    return r;
}

static void samples_fill_from_origin(u64 *rng, sprawl_point origin, sprawl_point *samples, u32 sample_count) {
    for (u32 i = 0; i < sample_count; i++) {
        f32 dx = (2.0f + (f32)(rng_next_f64(rng) * 5)) * ((rng_next(rng) % 2 == 0) ? 1 : -1);
        f32 dy = (2.0f + (f32)(rng_next_f64(rng) * 5)) * ((rng_next(rng) % 2 == 0) ? 1 : -1);
        if (i == 0) {
            samples[i].x = origin.x + dx;
            samples[i].y = origin.y + dy;
        } else {
            samples[i].x = samples[i - 1].x + dx;
            samples[i].y = samples[i - 1].y + dy;
        }
        samples[i].p = 1.0f;
    }
}

static void samples_fill(u64 *rng, sprawl_camera camera, sprawl_point *samples, u32 sample_count) {
    samples[0].x = (f32)(rng_next_f64(rng) * camera.width_px);
    samples[0].y = (f32)(rng_next_f64(rng) * camera.height_px);
    samples[0].p = 1.0f;
    if (sample_count > 1) samples_fill_from_origin(rng, samples[0], samples + 1, sample_count - 1);
}

static SprawlResult append_all(sprawl_draw_gesture *g, sprawl_point *samples, u32 sample_count) {
    u32 pos = 0;
    SprawlResult r;
    while (pos < sample_count) {
        r = SprawlResult_Pending;
        u32 remaining = sample_count - pos;
        u32 consumed = 0;
        RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, g, samples + pos, remaining, &consumed));
        CHECK(r == SprawlResult_OK);
        pos += consumed;
    }

    return r;
}

static void check_unprojected_point(const sprawl_rendered_stroke *draw, sprawl_point proj, sprawl_point expected) {
    f32 screen_x = proj.x * draw->k + draw->offset[0];
    f32 screen_y = proj.y * draw->k + draw->offset[1];
    CHECK(__builtin_fabs(expected.x - screen_x) < 1e-2f);
    CHECK(__builtin_fabs(expected.y - screen_y) < 1e-2f);
    CHECK(proj.p == expected.p);
}

static void check_chunk_draw(const sprawl_rendered_stroke *draw, u32 chunk_index, sprawl_point *samples, u32 point_count) {
    u32 chunk_count = board_chunk_count(point_count);
    if (point_count == 1) {
        check_unprojected_point(draw, vram[draw->first_point], samples[0]);
        check_unprojected_point(draw, vram[draw->first_point+1], samples[0]);
        check_unprojected_point(draw, vram[draw->first_point+2], samples[0]);
        check_unprojected_point(draw, vram[draw->first_point+3], samples[0]);
    } else {
        u32 s0 = chunk_index * CHUNK_SEGMENTS_MAX;
        u32 seg_count = draw->points_count - 3;
        for (u32 j = 0; j < draw->points_count; j++) {
            u32 idx;
            if (j == 0) {
                idx = (chunk_index == 0) ? 0 : s0 - 1;
            } else if (j == draw->points_count - 1) {
                idx = (chunk_index == chunk_count - 1) ? (s0 + seg_count) : (s0 + seg_count + 1);
            } else {
                idx = s0 + (j - 1);
            }
            check_unprojected_point(draw, vram[draw->first_point + j], samples[idx]);
        }
    }
}

static void check_draws(sprawl_rendered_stroke *draws, u32 draw_count, sprawl_point *samples, u32 point_count) {
    for (u32 chunk_index = 0; chunk_index < draw_count; chunk_index++) {
        check_chunk_draw(&draws[chunk_index], chunk_index, samples, point_count);
    }
}

static void reproject_samples(sprawl_camera from_cam, sprawl_camera to_cam, sprawl_point *in, sprawl_point *out, u32 count) {
    f64 dx_px = (to_cam.center_x - from_cam.center_x) * from_cam.zoom;
    f64 dy_px = (to_cam.center_y - from_cam.center_y) * from_cam.zoom;
    f64 half_w_from = from_cam.width_px * 0.5;
    f64 half_h_from = from_cam.height_px * 0.5;
    f64 half_w_to = to_cam.width_px * 0.5;
    f64 half_h_to = to_cam.height_px * 0.5;
    f64 zoom_ratio = to_cam.zoom / from_cam.zoom;
    for (u32 i = 0; i < count; i++) {
        out[i].x = (f32)(((f64)in[i].x - dx_px - half_w_from) * zoom_ratio + half_w_to);
        out[i].y = (f32)(((f64)in[i].y - dy_px - half_h_from) * zoom_ratio + half_h_to);
        out[i].p = in[i].p;
    }
}

static void test_render_cache_projection(u64 *rng) {
    fresh(rng);
    sprawl_point samples[32];
    sprawl_camera camera = {
        .center_x = rng_next_f64(rng) * 50001 - 25000,
        .center_y = rng_next_f64(rng) * 50001 - 25000,
        .height_px = 800,
        .width_px = 600,
        .zoom = rng_next_f64(rng) * 256 + 1.0,
    };

    samples_fill(rng, camera, samples, 32);

    sprawl_draw_gesture g;
    SprawlResult r;
    CHECK(board_draw_gesture_begin(&b, &g, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g, samples, 32) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g));
    CHECK(r == SprawlResult_OK);
    CHECK(g.point_count == 32);

    sprawl_chunk_ref chunk_refs[64];
    u32 chunk_count = board_chunk_count(g.point_count);
    
    for (u32 i = 0; i < chunk_count; i++) {
        chunk_refs[i].stroke_id = g.id;
        chunk_refs[i].chunk_index = i;
    }

    sprawl_rendered_stroke draws[32];
    sprawl_render_frame_args args = {
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 32,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunk_refs,
        .visible_count = chunk_count,
    };
    sprawl_render_frame_info info = {0};
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);

    check_draws(draws, info.draw_count, samples, g.point_count);   
   
    u32 dx_px = (u32)rng_next(rng) % 1000;
    u32 dy_px = (u32)rng_next(rng) % 1000;
    sprawl_camera camera2 = {
        .center_x = camera.center_x + dx_px / camera.zoom,
        .center_y = camera.center_y + dy_px / camera.zoom,
        .zoom = camera.zoom * 2,
        .width_px = camera.width_px,
        .height_px = camera.height_px,
    };
    // f32 half_w = (f32)camera.width_px * 0.5f;
    // f32 half_h = (f32)camera.height_px * 0.5f;

    sprawl_point expected2[32];
    reproject_samples(camera, camera2, samples, expected2, 32);
    // for (u32 i = 0; i < 32; i++) {
    //     expected2[i].x = (samples[i].x - (f32)dx_px - half_w) * 2.0f + half_w;
    //     expected2[i].y = (samples[i].y - (f32)dy_px - half_h) * 2.0f + half_h;
    //     expected2[i].p = samples[i].p;
    // }

    args.camera = camera2;
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);

    check_draws(draws, info.draw_count, expected2, g.point_count);   

    // subdivisions - 1 point -> 1 subdivision
    sprawl_draw_gesture g2;
    CHECK(board_draw_gesture_begin(&b, &g2, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g2, samples, 1) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g2));
    CHECK(r == SprawlResult_OK);
    CHECK(g2.point_count == 1);

    chunk_count = board_chunk_count(g2.point_count);
    
    for (u32 i = 0; i < chunk_count; i++) {
        chunk_refs[i].stroke_id = g2.id;
        chunk_refs[i].chunk_index = i;
    }

    memset(draws, 0, sizeof(draws));
    args = (sprawl_render_frame_args){
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 32,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunk_refs,
        .visible_count = chunk_count,
    };
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == 1);

    check_draws(draws, info.draw_count, samples, g2.point_count); 
    CHECK(draws[0].subdivisions == 1);

    // subdivisions - 2 points -> 1 subdivision
    sprawl_draw_gesture g3;
    CHECK(board_draw_gesture_begin(&b, &g3, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g3, samples, 2) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g3));
    CHECK(r == SprawlResult_OK);
    CHECK(g3.point_count == 2);

    chunk_count = board_chunk_count(g3.point_count);
    
    for (u32 i = 0; i < chunk_count; i++) {
        chunk_refs[i].stroke_id = g3.id;
        chunk_refs[i].chunk_index = i;
    }

    memset(draws, 0, sizeof(draws));
    args = (sprawl_render_frame_args){
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 32,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunk_refs,
        .visible_count = chunk_count,
    };
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == 1);

    check_draws(draws, info.draw_count, samples, g3.point_count); 
    CHECK(draws[0].subdivisions == 1);

    // subdivisions - scales with zoom
    sprawl_point curve[4] = {
        {100,100,1},
        {200,100,1},
        {200,200,1},
        {100,200,1},
    };
    sprawl_draw_gesture g4;
    CHECK(board_draw_gesture_begin(&b, &g4, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g4, curve, 4) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g4));
    CHECK(r == SprawlResult_OK);
    CHECK(g4.point_count == 4);
    chunk_count = board_chunk_count(g4.point_count);
    
    for (u32 i = 0; i < chunk_count; i++) {
        chunk_refs[i].stroke_id = g4.id;
        chunk_refs[i].chunk_index = i;
    }

    memset(draws, 0, sizeof(draws));
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    args = (sprawl_render_frame_args){
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 32,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunk_refs,
        .visible_count = chunk_count,
    };
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);
    u32 subdivisions1 = draws[0].subdivisions;
    
    args.camera.zoom *= 0.1;
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);
    u32 subdivisions2 = draws[0].subdivisions;
    CHECK(subdivisions2 < subdivisions1);

    args.camera.zoom *= 100.0;
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);
    u32 subdivisions3 = draws[0].subdivisions;
    CHECK(subdivisions3 > subdivisions1);

    args.camera.zoom *= 1e5;
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == chunk_count);
    u32 subdivisions4 = draws[0].subdivisions;
    CHECK(subdivisions4 == 64);
   
    // invalid: camera
    args.camera.zoom = -1;
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);

    args.camera.zoom = DBL_MIN / 2.0;
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);

    args.camera.zoom = 1;
    args.camera.center_x = __builtin_inf();
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);

    args.camera.center_x = 0;
    args.camera.center_y = __builtin_nanf("");
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);
    
    args.camera.center_y = 0;
    args.camera.width_px = -100;
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);
    
    args.camera.width_px = 800;
    args.camera.center_x = 0x1p500;
    CHECK(step_frame(&args, &info) == SprawlResult_Invalid);

    args.camera.center_x = 0;

    // invalid: empty frame
    args.visible_count = 0;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 0);
    CHECK(!info.pending);
    CHECK(!info.incomplete);

    sprawl_draw_gesture g5;
    camera.center_x = 0x1p180;
    camera.zoom = 0x1p-64;
    CHECK(board_draw_gesture_begin(&b, &g5, 0, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g5, curve, 4) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g5));
    CHECK(r == SprawlResult_OK);
    chunk_count = board_chunk_count(g5.point_count);
    
    for (u32 i = 0; i < chunk_count; i++) {
        chunk_refs[i].stroke_id = g5.id;
        chunk_refs[i].chunk_index = i;
    }

    camera.center_x = 0;
    camera.zoom = 1;
    memset(draws, 0, sizeof(draws));
    memset(&info, 0, sizeof(sprawl_render_frame_info));
    args = (sprawl_render_frame_args){
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 32,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunk_refs,
        .visible_count = chunk_count,
    };
    do { 
        r = step_frame(&args, &info);
        CHECK(r == SprawlResult_OK);
        if (c.in_flight > 0) cache_poll(&c);
    } while (info.pending);
    CHECK(info.draw_count == 0);
}

static void stroke_draw(sprawl_camera camera, u64 now_ms, sprawl_point *samples, u32 sample_count, sprawl_draw_gesture *gesture_out) {
    SprawlResult r;
    CHECK(board_draw_gesture_begin(&b, gesture_out, now_ms, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(gesture_out, samples, sample_count) == SprawlResult_OK);
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, gesture_out));
    CHECK(r == SprawlResult_OK);
}

static void test_render_cache_paging(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    sprawl_point samples[64];
    sprawl_chunk_ref visible_chunks[64];
    sprawl_render_frame_args args = {0};
    sprawl_render_frame_info info = {0};
    sprawl_rendered_stroke draws_out[64];
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    u64 now_ms = 1;
        
    samples_fill(rng, camera, samples, 6);
    samples_fill(rng, camera, samples + 6, 20);

    sprawl_draw_gesture ga, gb;
    stroke_draw(camera, now_ms++, samples, 6, &ga);
    stroke_draw(camera, now_ms++, samples + 6, 20, &gb);

    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    restart(rng);
    
    // byte budget = 47 (fetch pre-check fails; must have at least 4 points (48 bytes))
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;
    args.renderer_gen = 1;
    args.visible_chunks = visible_chunks;
    args.visible_count = 1;
    args.camera = camera;
    args.gesture = NULL;
    args.draws_out = draws_out;
    args.draws_cap = 64;
    args.upload_budget_bytes = 47;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 0);
    CHECK(info.pending);
    CHECK(!info.incomplete);
    CHECK(uploads_this_frame == 0);
    CHECK(c.in_flight == 0);

    // byte budget = 95 (pre-check passes, cache cold, upload still fails since A0 is 96 bytes)
    args.upload_budget_bytes = 95;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    while (c.in_flight > 0) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    } 
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.pending);
    CHECK(info.draw_count == 0);
    CHECK(uploads_this_frame == 0);

    // byte budget = 96 (cache warm, upload success)
    args.upload_budget_bytes = 96;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(!info.pending);
    CHECK(info.draw_count == 1);
    CHECK(bytes_this_frame == 96);
    check_draws(args.draws_out, info.draw_count, samples, 6);

    // multi-chunk upload (no limit, cache cold)
    visible_chunks[1].stroke_id = gb.id;
    visible_chunks[1].chunk_index = 0;
    visible_chunks[2].stroke_id = gb.id;
    visible_chunks[2].chunk_index = 1;
    args.visible_chunks = visible_chunks;
    args.visible_count = 3;
    args.upload_budget_bytes = UINT64_MAX;

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 3);
    check_draws(args.draws_out, 1, samples, 6);
    check_draws(args.draws_out + 1, 2, samples + 6, 20);
   
    // byte budget < chunk total (page cache warm, partial upload (1 chunk))
    args.renderer_gen = 2;
    args.upload_budget_bytes = 263; // (A0: 6 pts=96b + B0: 14 pts=168b)=264b
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 1);
    CHECK(uploads_this_frame == 1);
    CHECK(bytes_this_frame == 96);
    check_draws(args.draws_out, 1, samples, 6);

    // byte budget == chunk total (page cache warm, partial upload (2 chunks))
    args.renderer_gen = 3;
    args.upload_budget_bytes = 264;
    CHECK(step_frame(&args, &info) == SprawlResult_OK); // frame 1
    CHECK(c.in_flight == 0);
    CHECK(info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 2);
    CHECK(uploads_this_frame == 2);
    CHECK(bytes_this_frame == 264);
    CHECK(step_frame(&args, &info) == SprawlResult_OK); // frame 2
    CHECK(c.in_flight == 0);
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 3);
    CHECK(uploads_this_frame == 1);
    CHECK(bytes_this_frame == 132); // (chunk B1: 11 pts)
    check_draws(args.draws_out, 1, samples, 6);
    check_draws(args.draws_out+1, 2, samples + 6, 20);

    // out-of-order caching: B is in render cache, A is not
    restart(rng);
    args.upload_budget_bytes = UINT64_MAX;
    visible_chunks[0].stroke_id = gb.id;
    visible_chunks[0].chunk_index = 0;
    visible_chunks[1].stroke_id = gb.id;
    visible_chunks[1].chunk_index = 1;
    args.visible_chunks = visible_chunks;
    args.visible_count = 2;
    args.renderer_gen = 1;

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(info.draw_count == 2);
    cache_drop_all(&c);

    // byte budget = 0 (draws cached B)
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;
    visible_chunks[1].stroke_id = gb.id;
    visible_chunks[1].chunk_index = 0;
    visible_chunks[2].stroke_id = gb.id;
    visible_chunks[2].chunk_index = 1;
    args.visible_chunks = visible_chunks;
    args.visible_count = 3;
    args.upload_budget_bytes = 0;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.pending);
    CHECK(uploads_this_frame == 0);
    CHECK(info.draw_count == 2);
    check_draws(args.draws_out, 2, samples + 6, 20);

    // single-frame draw during blocking store op (only draws cached B)
    sprawl_draw_gesture gc;
    stroke_draw(camera, now_ms++, samples + 10, 1, &gc);
    CHECK(store_persist(&s) == SprawlResult_Pending); // start, but don't complete, a blocking persist 
    args.upload_budget_bytes = UINT64_MAX;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.pending);
    CHECK(uploads_this_frame == 0);
    CHECK(info.draw_count == 2);
    check_draws(args.draws_out, 2, samples + 6, 20);

    RUN(&c, r, store_persist(&s)); // finish the persist
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    // multi-frame paged draw (A must be fetched, eventually draws A and B, in order)
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    CHECK(info.pending);
    CHECK(uploads_this_frame == 0);
    CHECK(info.draw_count == 2);
    check_draws(args.draws_out, 2, samples + 6, 20);

    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 3);
    check_draws(args.draws_out, 1, samples, 6);
    check_draws(args.draws_out + 1, 2, samples + 6, 20);

    // steady-state: once A and B are cached, prepare does not re-fetch or re-upload
    cache_drop_all(&c);
    u64 reads_before = m.reads;
    m.fail_all_from_call = m.calls + 1; // next IO call will fail
    sprawl_camera camera2 = camera;
    camera2.center_x += 100;
    camera2.center_y -= 50;
    camera2.zoom = 2.0;
    args.camera = camera2;
    args.upload_budget_bytes = 0; // uploads will pend
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 3);
    CHECK(uploads_this_frame == 0);
    CHECK(bytes_this_frame == 0);
    CHECK(m.reads == reads_before);
    CHECK(c.in_flight == 0);

    sprawl_point samples_transformed[64];
    reproject_samples(camera, camera2, samples, samples_transformed, 26);

    check_draws(args.draws_out, 1, samples_transformed, 6);
    check_draws(args.draws_out + 1, 2, samples_transformed + 6, 20);
}

static void test_render_cache_eviction(u64 *rng) {
    fresh(rng);

    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    sprawl_point samples[40];
    sprawl_draw_gesture gestures[10];
    sprawl_chunk_ref chunks[10];
    u64 now_ms = 1;
    for (u32 i = 0; i < 10; i++) {
        sprawl_point *fp = samples + (4 * i);
        samples_fill(rng, camera, fp, 4);
        stroke_draw(camera, now_ms++, fp, 4, gestures + i);
        chunks[i] = (sprawl_chunk_ref){
            .stroke_id = gestures[i].id,
            .chunk_index = 0,
        };
    }
   
    // frame 1: overflow (10 chunks > 8 render cache slots. page cache is warm)
    sprawl_rendered_stroke draws[16];
    sprawl_render_frame_args args = {
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 16,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunks,
        .visible_count = 10,
    };
    sprawl_render_frame_info info;

    

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 8);
    CHECK(info.incomplete);
    CHECK(!info.pending);
    CHECK(uploads_this_frame == 8);
    for (u32 i = 0; i < 8; i++) check_draws(draws + i, 1, samples + (4 * i), 4);

    // frame 1.5: same-frame slot lock prevents eviction 
    sprawl_chunk_ref chunks2[2];
    chunks2[0] = chunks[0];
    chunks2[1] = chunks[8]; 
    args.visible_chunks = chunks2;
    args.visible_count = 2;
    // cache clock clears every slot's referenced tag (including 0). since 
    // 0 already holds a chunk to be drawn this frame, the clock should 
    // not evict it even though it is the first slot with referenced=false
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 2);
    check_draws(&draws[0], 1, samples, 4);
    check_draws(&draws[1], 1, samples + (4 * 8), 4);

    // frame 1.6
    args.renderer_gen++;
    args.visible_chunks = chunks;
    args.visible_count = 8;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 8);
    for (u32 i = 0; i < 8; i++) check_draws(draws + i, 1, samples + (4 * i), 4);

    // cache miss ahead of hits
    sprawl_chunk_ref chunks3[8];
    chunks3[0] = chunks[8];
    for (u32 i = 0; i < 7; i++) chunks3[i + 1] = chunks[i];
    args.visible_chunks = chunks3;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 8);
    CHECK(uploads_this_frame == 1);
    check_draws(&draws[0], 1, samples + 4 * 8, 4);
    for (u32 i = 0; i < 7; i++) check_draws(&draws[i+1], 1, samples + (4 * i), 4);

    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    cache_drop_all(&c);
    
    // resumed fetch ahead of hits
    chunks3[0] = chunks[9];
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.pending);
    CHECK(uploads_this_frame == 0);
    CHECK(info.draw_count == 7);
    u32 total_uploads = 0;
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
        total_uploads += uploads_this_frame;
    }
    CHECK(total_uploads == 1);
    CHECK(info.draw_count == 8);
    check_draws(&draws[0], 1, samples + (4 * 9), 4);
    for (u32 i = 0; i < 7; i++) check_draws(&draws[i+1], 1, samples + (4 * i), 4);

    // restore cache contents before next test
    args.renderer_gen++;
    args.visible_chunks = chunks;
    args.visible_count = 8;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    for (u32 i = 0; i < 8; i++) check_draws(draws + i, 1, samples + (4 * i), 4);

    // frame 2: window shift (from [0..7] -> [2..9]; no longer overflowing)
    args.visible_chunks = chunks + 2;
    args.visible_count = 8;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 8);
    CHECK(!info.incomplete);
    CHECK(!info.pending);
    CHECK(uploads_this_frame == 2); // [2..7] were in render cache already
    for (u32 i = 0; i < 8; i++) check_draws(draws + i, 1, samples + (4 * (i+2)), 4);

    // frame 3: draws_cap exceeded
    args.draws_cap = 3;
    args.visible_count = 6;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 3);
    CHECK(info.incomplete);
    CHECK(!info.pending);
    CHECK(uploads_this_frame == 0); // [2..4] are in render cache already
    for (u32 i = 0; i < 3; i++) check_draws(draws + i, 1, samples + (4 * (i+2)), 4);

    // frame 4: NULL draws doesn't crash
    args.draws_cap = 0;
    args.draws_out = NULL;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(info.draw_count == 0);
    CHECK(info.incomplete);
    CHECK(!info.pending);

    // mid-fetch camera pan
    fresh(rng);
    sprawl_point samples2[96];
    sprawl_draw_gesture gestures2[24];
    sprawl_chunk_ref chunks4[24];
    for (u32 i = 0; i < 24; i++) {
        sprawl_point *fp = samples2 + (4 * i);
        samples_fill(rng, camera, fp, 4);
        stroke_draw(camera, now_ms++, fp, 4, gestures2 + i);
        chunks4[i] = (sprawl_chunk_ref){
            .stroke_id = gestures2[i].id,
            .chunk_index = 0,
        };
    }

    sprawl_rendered_stroke draws2[24];
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    restart(rng);
    args = (sprawl_render_frame_args){
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 16,
        .draws_out = draws2,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunks4,
        .visible_count = 1,
    };
    
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    CHECK(info.pending);

    // simulate pan by changing the visible set (should evict chunks[0] to make room for [1..8])
    args.visible_chunks = chunks4 + 1;
    args.visible_count = 8;
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(info.draw_count == 8);
    CHECK(!info.incomplete);
    for (u32 i = 0; i < 8; i++) check_draws(draws2 + i, 1, samples2 + (4 * (i+1)), 4);

    // device-loss reset (warm cache)
    memset(vram, 0, sizeof(vram));
    args.renderer_gen++;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(uploads_this_frame == 8);
    CHECK(info.draw_count == 8);
    for (u32 i = 0; i < 8; i++) check_draws(draws2 + i, 1, samples2 + (4 * (i+1)), 4);

    // mid-fetch reset  (cold cache)
    cache_drop_all(&c);
    args.renderer_gen++;
    args.visible_chunks = chunks4;
    args.visible_count = 4;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);
    CHECK(info.pending);

    memset(vram, 0, sizeof(vram));
    args.renderer_gen++;
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    for (u32 i = 0; i < 4; i++) check_draws(draws2 + i, 1, samples2 + (4 * i), 4);

    // random churn 
    for (u32 i = 0; i < 80; i++) {
        u32 chunk_count = (u32)(rng_next(rng) % 11);
        u32 chunk_start = (u32)(rng_next(rng) % (24 - chunk_count));
        u32 byte_budget = 72 * (u32)(1 + rng_next(rng) % 3);

        args.upload_budget_bytes = byte_budget;
        args.visible_chunks = chunks4 + chunk_start;
        args.visible_count = chunk_count;

        if (c.in_flight == 0 && rng_next(rng) % 4 == 0) cache_drop_all(&c);

        CHECK(step_frame(&args, &info) == SprawlResult_OK);
        if (c.in_flight > 0 && rng_next(rng) % 3 == 0) {
            cache_poll(&c);
            CHECK(step_frame(&args, &info) == SprawlResult_OK);
            if (i + 1 < 80) continue;
        }

        args.upload_budget_bytes = UINT64_MAX;
        while (info.pending) {
            cache_poll(&c);
            CHECK(step_frame(&args, &info) == SprawlResult_OK);
        }

        CHECK(info.draw_count == (chunk_count > 8 ? 8 : chunk_count));
        CHECK(info.incomplete == (chunk_count > 8));
        for (u32 j = 0; j < info.draw_count; j++) {
            check_draws(args.draws_out + j, 1, samples2 + 4 * (chunk_start + j), 4);
        }
    }
}

static void test_render_cache_gesture_preview(u64 *rng) {
    fresh(rng);
    u64 now_ms = 1;
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    sprawl_point samples[64];
    
    sprawl_draw_gesture ga, gb;
    samples_fill(rng, camera, samples, 4);
    stroke_draw(camera, now_ms++, samples, 4, &ga);
    samples_fill(rng, camera, samples + 4, 4);
    stroke_draw(camera, now_ms++, samples + 4, 4, &gb);

    sprawl_chunk_ref chunks[16];
    chunks[0].stroke_id = ga.id;
    chunks[0].chunk_index = 0;
    chunks[1].stroke_id = gb.id;
    chunks[1].chunk_index = 0;

    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
  
    sprawl_rendered_stroke draws[16];
    sprawl_render_frame_args args = {
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 16,
        .draws_out = draws,
        .gesture = NULL,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = chunks,
        .visible_count = 2,
    };
    sprawl_render_frame_info info;

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 2);
    CHECK(uploads_this_frame == 2);
    CHECK(draws[0].first_point < 112); // 112 = RENDER_CACHE_SLOTS (14) * CHUNK_POINTS_MAX (8)
    CHECK(draws[1].first_point < 112);

    sprawl_draw_gesture g_preview;
    CHECK(board_draw_gesture_begin(&b, &g_preview, now_ms++, camera, 0x0000, 1.0) == SprawlResult_OK);

    sprawl_point preview_samples[64];

    // frame_prepare with 0-point gesture
    args.gesture = &g_preview;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(uploads_this_frame == 0);
    CHECK(!info.pending);
    CHECK(!info.incomplete);

    // frame_prepare with 1-point gesture
    args.upload_budget_bytes = 0; // preview gesture bypasses upload limit
    samples_fill(rng, camera, preview_samples, 64);
    u32 consumed;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g_preview, preview_samples, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(uploads_this_frame == 1);
    CHECK(info.draw_count == 3);
    CHECK(!info.pending);
    CHECK(draws[0].first_point < 112);
    CHECK(draws[1].first_point < 112);
    CHECK(draws[2].first_point >= 112); // preview chunks are put past the end of the committed chunks buffer
    CHECK(draws[2].subdivisions == 1);
    check_chunk_draw(&draws[2], 0, preview_samples, 1);

    // unsealed chunk boundary
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g_preview, preview_samples + 1, 11, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g_preview.point_count == 12);
    CHECK(g_preview.sealed_chunks == 0);
    preview_samples[12].x = preview_samples[11].x + 1.0f;
    preview_samples[12].y = preview_samples[11].y;
    preview_samples[12].p = preview_samples[11].p;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g_preview, preview_samples + 12, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g_preview.point_count == 12);
    CHECK(g_preview.has_pending);
    args.upload_budget_bytes = UINT64_MAX;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(uploads_this_frame == 2); // 12 points + 1 pending point -> 2 unsealed chunks
    CHECK(info.draw_count == 4);
    check_chunk_draw(&draws[2], 0, preview_samples, 13);
    check_chunk_draw(&draws[3], 1, preview_samples, 13);

    preview_samples[12].x = preview_samples[11].x + 3.0f;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g_preview, preview_samples + 12, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g_preview.point_count == 13);
    CHECK(g_preview.sealed_chunks == 1);
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(uploads_this_frame == 2); // sealed chunk 1 [0, 11) + unsealed tail [12, 13)
    CHECK(info.draw_count == 4);
    
    preview_samples[13].x = preview_samples[12].x + 3.0f;
    preview_samples[13].y = preview_samples[12].y;
    preview_samples[13].p = preview_samples[12].p;
    RUN2(&c, &c_sc, r, board_draw_gesture_append(&b, &g_preview, preview_samples + 13, 1, &consumed));
    CHECK(r == SprawlResult_OK);
    CHECK(g_preview.point_count == 14);
    CHECK(g_preview.sealed_chunks == 1);
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(uploads_this_frame == 1); // sealed chunk 1 is cached; unsealed tail [12, 14)
    CHECK(info.draw_count == 4);

    // re-anchor samples
    samples_fill_from_origin(rng, preview_samples[13], preview_samples + 14, 50);

    // cold sealed chunk still draws tail
    RUN(&c_sc, r, cache_write_dirty(&c_sc));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c_sc);
    args.renderer_gen++;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c_sc.in_flight > 0);
    CHECK(info.pending);
    CHECK(info.draw_count == 3);
    check_chunk_draw(&draws[2], 1, preview_samples, 14); 
    
    // when sealed chunk is fetched, it draws before the tail
    while (info.pending) {
        cache_poll(&c_sc);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(info.draw_count == 4);
    check_chunk_draw(&draws[2], 0, preview_samples, 14); 
    check_chunk_draw(&draws[3], 1, preview_samples, 14); 

    for (u32 i = 0; i < 4; i++) {
        sprawl_draw_gesture g;
        sprawl_point *fp = samples + 8 + (4 * i);
        samples_fill(rng, camera, fp, 4);
        stroke_draw(camera, now_ms++, fp, 4, &g);
        chunks[2 + i].stroke_id = g.id;
        chunks[2 + i].chunk_index = 0;
    }

    // preview chunks take precedent over committed chunks 
    // when the draw_cap can't fit everything
    args.visible_count = 6;
    args.draws_cap = 5;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 5);
    CHECK(info.incomplete);
    // 3 committed chunks
    check_chunk_draw(&draws[0], 0, samples, 4);
    check_chunk_draw(&draws[1], 0, samples + 4, 4);
    check_chunk_draw(&draws[2], 0, samples + 8, 4);
    // 2 preview chunks
    check_chunk_draw(&draws[3], 0, preview_samples, 14);
    check_chunk_draw(&draws[4], 1, preview_samples, 14);
    CHECK(draws[3].first_point >= 112);
    CHECK(draws[4].first_point >= 112);

    // newer preview chunks take precedent over older preview chunks
    CHECK(append_all(&g_preview, preview_samples + 14, 11) == SprawlResult_OK);
    CHECK(g_preview.point_count == 25); // board_chunk_count(25) == 3 
    args.draws_cap = 1;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 1);
    CHECK(info.incomplete);
    check_chunk_draw(&draws[0], 2, preview_samples, 25); // preview chunk 2

    // preview gesture > RENDER_PREVIEW_SLOTS
    args.draws_cap = 16;
    CHECK(append_all(&g_preview, preview_samples + 25, 21) == SprawlResult_OK);
    CHECK(g_preview.point_count == 46); // board_chunk_count(46) == 5

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.incomplete);
    CHECK(info.draw_count == 10); // 6 committed + 4 (capped by preview slot cache)
    for (u32 i = 0; i < 4; i++) {
        check_chunk_draw(&draws[6] + i, i + 1, preview_samples, 46); // chunk 0 is dropped for [1..5]
    }


    // preview stays visible while committing
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    CHECK(board_draw_gesture_commit(&b, &g_preview) == SprawlResult_Pending);
    CHECK(g_preview.state <= GestureState_Finish);
    CHECK(step_frame(&args,&info) == SprawlResult_OK);
    CHECK(info.draw_count == 10);
    for (u32 i = 0; i < 4; i++) {
        CHECK(draws[6 + i].first_point >= 112); // preview chunks are still drawn while committing
    }

    // frame with a committed gesture does not emit preview draws
    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &g_preview));
    CHECK(r == SprawlResult_OK);
    CHECK(g_preview.state == GestureState_Done);
    CHECK(step_frame(&args,&info) == SprawlResult_OK);
    CHECK(info.draw_count == 6); 
    CHECK(!info.incomplete);

    // frame with a cancelled gesture does not emit preview draws
    sprawl_draw_gesture g_preview2;
    CHECK(board_draw_gesture_begin(&b, &g_preview2, now_ms++, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&g_preview2, preview_samples + 46, 4) == SprawlResult_OK);
    args.gesture = &g_preview2;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 7); // 6 committed + 1 preview
    RUN2(&c, &c_sc, r, board_draw_gesture_cancel(&b, &g_preview2));
    CHECK(r == SprawlResult_OK);
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.draw_count == 6); 
}

static void test_render_cache_preemption(u64 *rng) {
    fresh(rng);
    u64 now_ms = 1;
    sprawl_point samples[32];
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    u32 sample_next = 0;
    samples_fill(rng, camera, samples, 32);
    sprawl_draw_gesture ga;
    stroke_draw(camera, now_ms++, samples, 4, &ga);
    sample_next += 4;
    
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    sprawl_draw_gesture gp;
    CHECK(board_draw_gesture_begin(&b, &gp, now_ms++, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&gp, samples + sample_next, 14) == SprawlResult_OK);
    sample_next += 14;

    RUN(&c_sc, r, cache_write_dirty(&c_sc));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c_sc);

    // both caches cold -> two fetches dispatched
    sprawl_chunk_ref visible_chunks[64];
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;

    sprawl_rendered_stroke draws[16];
    sprawl_render_frame_args args = {
        .renderer_gen = 1,
        .camera = camera,
        .draws_cap = 16,
        .draws_out = draws,
        .gesture = &gp,
        .visible_chunks = visible_chunks,
        .visible_count = 1,
        .upload_budget_bytes = UINT64_MAX,
    };
    sprawl_render_frame_info info;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.pending);
    CHECK(c.in_flight > 0);
    CHECK(c_sc.in_flight > 0);
    CHECK(d.step != DocStep_None);
    CHECK(sc.step == ScratchStep_Get);
    CHECK(info.draw_count == 1); // gp's unsealed tail still draws

    // preempt render cache 
    render_cache_drop_pending(&rc, &b);
    render_cache_drop_pending(&rc, &b); // check idempotency
    CHECK(d.step == DocStep_None);
    CHECK(sc.step == ScratchStep_None);

    // store mutations during preemption
    sprawl_draw_gesture gb;
    stroke_draw(camera, now_ms++, samples + sample_next, 4, &gb);
    sample_next += 4;

    RUN2(&c, &c_sc, r, board_draw_gesture_commit(&b, &gp));
    CHECK(r == SprawlResult_OK);

    visible_chunks[1].stroke_id = gb.id;
    visible_chunks[1].chunk_index = 0;
    visible_chunks[2].stroke_id = gp.id;
    visible_chunks[2].chunk_index = 0;
    visible_chunks[3].stroke_id = gp.id;
    visible_chunks[3].chunk_index = 1;

    args.gesture = NULL;
    args.visible_count = 4;

    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args,&info) == SprawlResult_OK);
    }

    CHECK(!info.pending);
    CHECK(info.draw_count == 4);
    check_draws(draws, 1, samples, 4); // ga
    check_draws(draws + 1, 1, samples + 18, 4); // gb
    check_draws(draws + 2, 2, samples + 4, 14); // gp
}

static void test_render_cache_upload_fail(u64 *rng) {
    fresh(rng);

    u64 now_ms = 1;
    sprawl_point samples[64];
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    samples_fill(rng, camera, samples, 64);

    sprawl_draw_gesture ga;
    stroke_draw(camera, now_ms++, samples, 4, &ga);
    
    sprawl_draw_gesture gp;
    CHECK(board_draw_gesture_begin(&b, &gp, now_ms++, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&gp, samples + 4, 14) == SprawlResult_OK);

    // reject on warm cache
    reject_uploads = true;  
    sprawl_chunk_ref visible_chunks[16];
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;

    sprawl_rendered_stroke draws[16];

    sprawl_render_frame_args args = {
        .camera = camera,
        .renderer_gen = 1,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = visible_chunks,
        .visible_count = 1,
        .gesture = &gp,
        .draws_out = draws,
        .draws_cap = 16,
    };
    sprawl_render_frame_info info;

    // both caches warm, upload rejected
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(info.pending);
    CHECK(info.draw_count == 0);
    CHECK(uploads_this_frame == 0);
    CHECK(c.in_flight == 0);
    CHECK(c_sc.in_flight == 0);
    
    SprawlResult r;
    reject_uploads = false;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    // start a cold cache fetch
    args.gesture = NULL;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    CHECK(c.in_flight > 0);

    // reject from top-level resume
    reject_uploads = true;
    while (c.in_flight > 0) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(c.in_flight == 0);
    CHECK(info.pending);
    CHECK(info.draw_count == 0);
    CHECK(uploads_this_frame == 0);

    // recovery after rejected upload
    reject_uploads = false;
    args.gesture = &gp;
    CHECK(step_frame(&args, &info) == SprawlResult_OK); // both strokes are cached but not uploaded
    CHECK(!info.pending);
    CHECK(!info.incomplete);
    CHECK(info.draw_count == 3);
    CHECK(uploads_this_frame == 3);
    check_draws(draws, 1, samples, 4);
    check_draws(draws + 1, 2, samples + 4, 14);
}

static void test_render_cache_io_error(u64 *rng) {
    fresh(rng);
    u64 now_ms = 1;
    sprawl_point samples[64];
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 1,
        .width_px = 800,
        .height_px = 600,
    };
    samples_fill(rng, camera, samples, 64);

    sprawl_draw_gesture ga;
    stroke_draw(camera, now_ms++, samples, 20, &ga);
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    sprawl_chunk_ref visible_chunks[16];
    sprawl_rendered_stroke draws[16];

    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;
    visible_chunks[1].stroke_id = ga.id;
    visible_chunks[1].chunk_index = 1;

    sprawl_render_frame_args args = {
        .camera = camera,
        .renderer_gen = 1,
        .upload_budget_bytes = UINT64_MAX,
        .visible_chunks = visible_chunks,
        .visible_count = 2,
        .gesture = NULL,
        .draws_out = draws,
        .draws_cap = 16,
    };
    sprawl_render_frame_info info;


    for (u64 k = 1;; k++) {
        restart(rng);
        m.fail_call = m.calls + k;

        r = step_frame(&args, &info);
        while (r == SprawlResult_OK && info.pending) {
            cache_poll(&c);
            r = step_frame(&args, &info);
        }
        m.fail_call = 0;

        if (r == SprawlResult_OK) {
            CHECK(k > 1);
            CHECK(info.draw_count == 2);
            check_draws(draws, 2, samples, 20);
            break;
        }
        CHECK(r == SprawlResult_IOError);
        render_cache_drop_pending(&rc, &b);
        do {
            cache_poll(&c);
            CHECK(step_frame(&args, &info) == SprawlResult_OK);
        } while (info.pending);
        CHECK(info.draw_count == 2);
        check_draws(draws, 2, samples, 20);
    }

    // io error on scratch preview fetch
    sprawl_draw_gesture gp;
    CHECK(board_draw_gesture_begin(&b, &gp, now_ms++, camera, 0x0000, 1.0) == SprawlResult_OK);
    CHECK(append_all(&gp, samples + 20, 14) == SprawlResult_OK);
    RUN(&c_sc, r, cache_write_dirty(&c_sc));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c_sc);

    m_sc.fail_call = m_sc.calls + 1;
    args.visible_count = 0;
    args.gesture = &gp;
    r = step_frame(&args, &info);
    CHECK(info.pending);
    while (r == SprawlResult_OK && info.pending) {
        cache_poll(&c_sc);
        r = step_frame(&args, &info);
    }
    CHECK(r == SprawlResult_IOError);
    render_cache_drop_pending(&rc, &b);
    m_sc.fail_call = 0;
    do {
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
        cache_poll(&c_sc);
    } while (info.pending);
    CHECK(info.draw_count == 2);
    check_draws(draws, 2, samples + 20, 14);

    RUN(&c_sc, r, board_draw_gesture_cancel(&b, &gp));
    CHECK(r == SprawlResult_OK);


    // corrupt chunk refs
    args.gesture = NULL;
    visible_chunks[0].stroke_id.hlc = 999999;
    visible_chunks[0].stroke_id.writer = 99;
    visible_chunks[0].chunk_index = 0;
    args.visible_count = 1;

    r = step_frame(&args, &info);
    while (r == SprawlResult_OK && info.pending) {
        cache_poll(&c);
        r = step_frame(&args, &info);
    }
    CHECK(r == SprawlResult_Corrupt);

    // out-of-bounds chunk index (cold fetch)
    restart(rng);
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 99;
    r = step_frame(&args, &info);
    while (r == SprawlResult_OK && info.pending) {
        cache_poll(&c);
        r = step_frame(&args, &info);
    }
    CHECK(r == SprawlResult_Corrupt);

    // out-of-bounds chunk index (warm fetch)
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;
    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    visible_chunks[0].chunk_index = 99;
    CHECK(step_frame(&args, &info) == SprawlResult_Corrupt);
    
    visible_chunks[0].stroke_id = ga.id;
    visible_chunks[0].chunk_index = 0;
    visible_chunks[1].stroke_id = ga.id;
    visible_chunks[1].chunk_index = 1;
    args.visible_count = 2;

    CHECK(step_frame(&args, &info) == SprawlResult_OK);
    while (info.pending) {
        cache_poll(&c);
        CHECK(step_frame(&args, &info) == SprawlResult_OK);
    }
    CHECK(info.draw_count == 2);
    check_draws(draws, 2, samples, 20);
}

void test_render_cache(u64 seed) {
    TIMED(test_srgb_to_linear());
    TIMED(test_render_cache_projection(&seed));
    TIMED(test_render_cache_paging(&seed));
    TIMED(test_render_cache_eviction(&seed));
    TIMED(test_render_cache_gesture_preview(&seed));
    TIMED(test_render_cache_preemption(&seed));
    TIMED(test_render_cache_upload_fail(&seed));
    TIMED(test_render_cache_io_error(&seed));
}
