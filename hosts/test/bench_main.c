#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "board.h"
#include "btree.h"
#include "io.h"
#include "page_cache.h"
#include "profile.h"
#include "render_cache.h"
#include "result.h"
#include "rng.h"
#include "sprawl_types.h"
#include "tests.h"

#define RAM_IO_PAGES_MAX KB(80)
#define RAM_IO_QUEUE_MAX (BOARD_CACHE_SLOTS + 2)

_Noreturn void sprawl_panic(const char *file, int line, const char *cond) {
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, cond);
    _Exit(1);
}

typedef struct {
    u8 (*pages)[PAGE_SIZE_BYTES];
    u64 page_cap;
    u64 pages_used;

    sprawl_io_completion *cq;
    u32 cq_cap;
    u32 cq_head;
    u32 cq_count;

    u64 reads;
    u64 writes;
    u64 flushes;
    u32 *write_counts;
} ram_io;

static ram_io rm;
static ram_io rm_sc;
static sprawl_point *vram;

static sprawl_cache_slot slots[BOARD_CACHE_SLOTS];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(BOARD_CACHE_SLOTS)];
static u8 cache_pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache c;

static sprawl_table tables[BOARD_TABLE_COUNT];
static sprawl_store s;
static sprawl_doc d;
static sprawl_board b;

static sprawl_cache_slot slots_sc[SCRATCH_CACHE_SLOTS];
static sprawl_cache_bucket buckets_sc[CACHE_BUCKETS(SCRATCH_CACHE_SLOTS)];
static u8 cache_pages_sc[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_table tables_sc[SCRATCH_TABLE_COUNT];
static sprawl_cache c_sc;
static sprawl_scratch sc;

static sprawl_render_cache_slot slots_rc[RENDER_CACHE_SLOTS];
static sprawl_render_cache_bucket_entry buckets_rc[CACHE_BUCKETS(RENDER_CACHE_SLOTS)];
static sprawl_render_preview_slot preview_slots_rc[RENDER_PREVIEW_SLOTS];
static sprawl_render_cache rc;

static sprawl_chunk_ref vis[VIEW_CHUNKS_MAX];
static u32 vis_count;
static sprawl_rendered_stroke draws[RENDER_STROKES_MAX];

// static u32 total_strokes;
static u32 total_chunks;
// static u32 total_points;
static u32 upload_calls;

static f64 pen_x = 0;
static f64 pen_y = 0;
static f64 col_x = 0;
static u64 line_no = 0;
static u64 clock_ms = 0;


#define RUN_STORE(r, expr) RUN2(&c, &c_sc, (r), (expr))

static inline f64 now_ms(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);

    return ((f64)ts.tv_sec * 1000.0) + ((f64)ts.tv_nsec / 1e6);
}

static void ram_io_init(ram_io *r, u64 page_cap, u32 cq_cap) {
    r->pages = calloc(page_cap, PAGE_SIZE_BYTES);
    CHECK(r->pages != NULL);
    r->page_cap = page_cap;
    r->pages_used = 0;

    r->cq = calloc(cq_cap, sizeof(sprawl_io_completion));
    CHECK(r->cq != NULL);
    r->cq_cap = cq_cap;
    r->cq_count = 0;
    r->cq_head = 0;

    r->reads = 0;
    r->writes = 0;
    r->flushes = 0;
    r->write_counts = calloc(page_cap, sizeof(u32));
    CHECK(r->write_counts != NULL);
}

static void ram_io_reset(ram_io *r) {
    if (r->pages_used > 0) {
        memset(r->pages, 0, r->pages_used * PAGE_SIZE_BYTES);
        memset(r->write_counts, 0, r->pages_used * sizeof(u32));
    }

    r->pages_used = 0;
    r->cq_head = 0;
    r->cq_count = 0;
    r->reads = 0;
    r->writes = 0;
    r->flushes = 0;



}

static void ram_io_submit(void *ctx, sprawl_io_request *req) {
    ram_io *r = (ram_io *)ctx;
    switch (req->op) {
        case IoOp_Read: {
            if (req->page_num < r->page_cap) {
                memcpy(req->page, r->pages[req->page_num], PAGE_SIZE_BYTES); 
            } else {
                memset(req->page, 0, PAGE_SIZE_BYTES);
            }
            r->reads++;
        } break;
        case IoOp_Write: {
            CHECK(req->page_num < r->page_cap);
            memcpy(r->pages[req->page_num], req->page, PAGE_SIZE_BYTES);
            r->write_counts[req->page_num]++;
            r->writes++;
            if (req->page_num + 1 > r->pages_used) r->pages_used = req->page_num + 1;
        } break;
        case IoOp_Flush: {
            r->flushes++;
        } break;
        default: CHECK(false);
    }
    CHECK(r->cq_count < r->cq_cap);
    u32 cq_next = (r->cq_head + r->cq_count++) % r->cq_cap;
    r->cq[cq_next] = (sprawl_io_completion){
        .tag = req->tag,
        .result = SprawlResult_OK,
    };
}

static u32 ram_io_complete(void *ctx, sprawl_io_completion *out, u32 capped_max) {
    ram_io *r = (ram_io *)ctx;
    u32 count = (capped_max < r->cq_count) ? capped_max : r->cq_count;
    for (u32 i = 0; i < count; i++) {
        u32 cq_i = (r->cq_head + i) % r->cq_cap;
        out[i] = r->cq[cq_i];
    }
    r->cq_head = (r->cq_head + count) % r->cq_cap;
    r->cq_count -= count;
    return count;
}

static sprawl_io ram_io_adapter(ram_io *r) {
    return (sprawl_io){ 
        .ctx = r, 
        .submit = ram_io_submit,
        .complete = ram_io_complete,
        .capacity = r->cq_cap,
    };
}

static f64 rng_range(u64 *rng, f64 lo, f64 hi) {
    return lo + (hi - lo) * ((f64)(rng_next(rng) >> 11) * 0x1p-53);
}

static void open_board(bool create) {
    cache_init(&c, cache_pages, slots, BOARD_CACHE_SLOTS, buckets, CACHE_BUCKETS(BOARD_CACHE_SLOTS), ram_io_adapter(&rm));
    cache_init(&c_sc, cache_pages_sc, slots_sc, SCRATCH_CACHE_SLOTS, buckets_sc, CACHE_BUCKETS(SCRATCH_CACHE_SLOTS), ram_io_adapter(&rm_sc));
    memset(&s, 0, sizeof(sprawl_store));

    board_tables(tables);
    board_scratch_tables(tables_sc);

    SprawlResult r;
    u8 doc_id[16] = {0};
    if (create) {
        RUN_STORE(r, store_create(&s, &c, tables, BOARD_TABLE_COUNT, doc_id));
    } else {
        RUN_STORE(r, store_open(&s, &c, tables, BOARD_TABLE_COUNT));
    }
    CHECK(r == SprawlResult_OK);

    doc_init(&d, &s, 1);
    scratch_init(&sc, &c_sc, tables_sc, SCRATCH_TABLE_COUNT);
    board_init(&b, &d, &sc);
}

static void draw_synthetic_stroke(u64 *rng) {
    sprawl_point pts[500];
    f64 local_x = 0;
    f64 local_y = 0;

    u32 point_count;
    bool long_stroke = false;
    if (rng_next(rng) % 100 < 95) {
        point_count = (u32)(rng_next(rng) % 40 + 8);
    } else {
        long_stroke = true;
        point_count = (u32)(rng_next(rng) % 400 + 100);
    }

    f64 angle = rng_range(rng, 0, 6.283185307179586);
    f64 curvature = rng_range(rng, -0.3, 0.3);
    f64 step = rng_range(rng, 2, 4);

    for (u32 i = 0; i < point_count; i++) {
        pts[i].x = (f32)local_x;
        pts[i].y = (f32)local_y;
        pts[i].p = 0.5f;

        curvature *= 0.95;
        if (long_stroke) curvature *= 0.8;
        curvature += rng_range(rng, -0.06, 0.06);

        angle += curvature;

        local_x += cos(angle) * step;
        local_y += sin(angle) * step;
    }

    sprawl_anchor anchor = {
        .scale_l = 0,
        .tile_x = tile_from_i64((i64)pen_x),
        .tile_y = tile_from_i64((i64)pen_y),
    };
    pen_x += rng_range(rng, 14, 30);

    if (pen_x > col_x + 900) {
        pen_x = col_x;
        pen_y += 40;
        line_no++;

        if (line_no % 25 == 0) {
            col_x = rng_range(rng, -8000, 8000);
            pen_y = rng_range(rng, -8000, 8000);
            pen_x = col_x;
        }
    }


    clock_ms += 300;
   
    sprawl_draw_op op;
    SprawlResult r;
    CHECK(board_draw_init(&b, &op, clock_ms, anchor, 0x0000, 1.0, pts, point_count) == SprawlResult_OK);
    RUN(&c, r, board_draw_step(&b, &op));
    CHECK(r == SprawlResult_OK);

    // total_strokes++;
    // total_points += point_count;
    total_chunks += board_chunk_count(point_count);
}

typedef struct {
    u64 branches;
    u64 leaves;
    u64 leaf_entries;
} tree_stats;

static void walk_tree(u64 page_num, const sprawl_table *t, tree_stats *st) {
    u8 *p = rm.pages[page_num];
    u32 level = PAGE_LEVEL(p);
    u32 n = PAGE_COUNT(p);

    if (level == 0) {
        st->leaves++;
        st->leaf_entries += n;
    } else {
        st->branches++;

        u32 cap = (PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (t->key_size + 8u);
        for (u32 i = 0; i < n; i++) {
            u64 child_page_num = get_u64le(p + PAGE_HEADER_SIZE_BYTES + (cap * t->key_size) + (i * 8u));
            walk_tree(child_page_num, t, st);
        }
    }
}

static f64 leaf_fill_ratio(const sprawl_table *t, tree_stats st) {
    u32 leaf_cap = (u32)((PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES) / (t->key_size + t->value_size));
    return 100.0 * (f64)st.leaf_entries / ((f64)st.leaves * leaf_cap);
}

// fnv-1a
static u64 hash_chunk_refs(sprawl_chunk_ref *refs, u32 count) {
    u8 ref_id_hlc[8];
    u8 ref_id_writer[8];
    u8 ref_chunk_idx[4];
    
    u64 h = 1469598103934665603ULL; 
    for (u32 i = 0; i < count; i++) {
        put_u64le(ref_id_hlc, refs[i].stroke_id.hlc);
        put_u64le(ref_id_writer, refs[i].stroke_id.writer);
        put_u32le(ref_chunk_idx, refs[i].chunk_index);

        for (u32 j = 0; j < sizeof(u64); j++) {
            h = (h ^ ref_id_hlc[j]) * 1099511628211ULL;
        }

        for (u32 j = 0; j < sizeof(u64); j++) {
            h = (h ^ ref_id_writer[j]) * 1099511628211ULL;
        }

        for (u32 j = 0; j < sizeof(u32); j++) {
            h = (h ^ ref_chunk_idx[j]) * 1099511628211ULL;
        }
    }   
    return h;
}

static u32 run_query(f64 cx, f64 cy, f64 zoom, u64 *steps_out, bool *incomplete_out, u64 *hash_out) {
    sprawl_view_query q;
    f64 half_w = 960.0 / zoom;
    f64 half_h = 540.0 / zoom;
    sprawl_view_bounds view = {
        .min_x = cx - half_w,
        .max_x = cx + half_w,
        .min_y = cy - half_h,
        .max_y = cy + half_h,
    };

    CHECK(board_view_query_init(&q, view, vis, VIEW_CHUNKS_MAX) == SprawlResult_OK);
    SprawlResult r;
    *steps_out = 0;
    do {
        RUN(&c, r, board_view_query_step(&b, &q, 512));
        (*steps_out)++;
    } while (r == SprawlResult_Continue);

    CHECK(r == SprawlResult_OK);
    CHECK(q.count > 0);
    vis_count = q.count;

    *incomplete_out = q.incomplete;
    *hash_out = hash_chunk_refs(vis, q.count); 

    return q.count;
}

static bool upload(void *ctx, const sprawl_point *points, u32 first_point, u32 count) {
    (void)ctx;
    memcpy(vram + first_point, points, count * sizeof(sprawl_point));
    upload_calls++;
    return true;
}

static void reset(void) {
    ram_io_reset(&rm);
    ram_io_reset(&rm_sc);
    pen_x = 0;
    pen_y = 0;
    col_x = 0;
    line_no = 0;
    clock_ms = 0;
    // total_strokes = 0;
    total_chunks = 0;
    // total_points = 0;
    upload_calls = 0;
}

static void bench_view(u64 *rng, u32 n_strokes) {
    reset();
    open_board(true);
    f64 time_start;
    f64 time_draw = 0.0;
    f64 time_persist = 0.0;
    u32 persists = 0;
    printf("drawing (%d)...\n", n_strokes);
    u32 next_persist = (u32)rng_next(rng) % 98 + 3;
    SprawlResult r;
    for (u32 i = 0; i < n_strokes; i++) {
        time_start = now_ms();
        draw_synthetic_stroke(rng);
        time_draw += (now_ms() - time_start);

        if (i == next_persist) {
            time_start = now_ms();
            RUN(&c, r, store_persist(&s));
            time_persist += (now_ms() - time_start);
            CHECK(r == SprawlResult_OK);
            persists++;
            next_persist = i + (u32)rng_next(rng) % 98 + 3;
        }
    }

    time_start = now_ms();
    RUN(&c, r, store_persist(&s));
    time_persist += (now_ms() - time_start);
    persists++;
    CHECK(r == SprawlResult_OK);

    f64 avg_draw_us = (time_draw / n_strokes) * 1e3;
    f64 avg_persist_us = (time_persist / persists) * 1e3;

    printf("µs/stroke: %4.1f\n", avg_draw_us);
    printf("µs/persist: %4.1f\n", avg_persist_us);
    printf("s.f.page_count: %" PRIu64 "\n", s.f.page_count);
    
    tree_stats st[BOARD_TABLE_COUNT] = {0};
    for (u32 i = 0; i < BOARD_TABLE_COUNT; i++) {
        if (s.trees[i].root == 0) continue;
        walk_tree(s.trees[i].root, &tables[i], &st[i]);
        f64 fill_ratio = leaf_fill_ratio(&tables[i], st[i]);
        printf("table %d fill%%: %.2f\n", i, fill_ratio);
    }

    printf("spatial leaf entries/chunk: %.2f\n", (f64)st[BoardTable_Spatial].leaf_entries / total_chunks);

    printf("hot chunk fetch...\n");
    sprawl_id last_stroke = {
        .hlc = d.hlc_last,
        .writer = 1,
    };
    u8 v[VALUE_SIZE_MAX];
    bool found;
    RUN(&c, r, doc_points_get(&d, last_stroke, 0, v, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);

    time_start = now_ms();
    for (u32 i = 0; i < 20000; i++) {
        RUN(&c, r, doc_points_get(&d, last_stroke, 0, v, &found));
        CHECK(r == SprawlResult_OK && found);
    }
    f64 time_pointget = now_ms() - time_start;

    f64 avg_pointget_us = (time_pointget / 20000) * 1e3;
    printf("µs/fetch: %4.1f\n", avg_pointget_us);

    f64 zooms[4] = { 1.0, 0.5, 0.25, 0.1 };

    printf("view queries...\n");
    for (u32 i = 0; i < 4; i++) {
        u64 steps;
        bool incomplete;
        u64 hash;
        u32 count = run_query(0, 0, zooms[i], &steps, &incomplete, &hash);

        u64 best_steps = 0;
        u32 best_count = 0;
        u32 best_hash = 0;
        f64 fastest = DBL_MAX;
        for (u32 j = 0; j < 5; j++) {
            time_start = now_ms();
            count = run_query(0, 0, zooms[i], &steps, &incomplete, &hash);
            f64 time_query = now_ms() - time_start;
            if (fastest > time_query) {
                fastest = time_query;
                best_steps = steps;
                best_count = count;
                best_hash = (u32)hash;
            }
        }

        printf("zoom=%.2f - vis_count=%d, steps=%" PRIu64 ", time_ms=%.2f, hash=%0x\n", zooms[i], best_count, best_steps, fastest, best_hash);
    }

    printf("render_cache_prepare...\n");
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 0.25,
        .width_px = 1920,
        .height_px = 1080,
    };

    u64 steps;
    bool incomplete;
    u64 hash;
    run_query(camera.center_x, camera.center_y, camera.zoom, &steps, &incomplete, &hash);
    open_board(false);
    sprawl_render_cache_config cfg = {
        .slots = slots_rc,
        .slot_count = RENDER_CACHE_SLOTS,
        .buckets = buckets_rc,
        .bucket_count = RENDER_CACHE_SLOTS * 2,
        .preview_slots = preview_slots_rc,
        .preview_slot_count = RENDER_PREVIEW_SLOTS,
        .upload_ctx = NULL,
        .upload = upload,
    };
    render_cache_init(&rc, cfg);

    sprawl_render_frame_args args = {
        .camera = camera,
        .renderer_gen = 1,
        .upload_budget_bytes = RENDER_UPLOAD_BUDGET_BYTES,
        .visible_chunks = vis,
        .visible_count = vis_count,
        .gesture = NULL,
        .draws_out = draws,
        .draws_cap = RENDER_STROKES_MAX,
    };
    sprawl_render_frame_info info;
    u32 prepare_calls = 1;
    u64 pre_prepare_reads = rm.reads;
    time_start = now_ms();
    CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
    while (info.pending) {
        cache_poll(&c);
        CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
        prepare_calls++;
    }
    f64 prepare_time_cold = now_ms() - time_start;

    printf("prepare calls: %d\n", prepare_calls);
    printf("io reads: %" PRIu64 "\n", rm.reads - pre_prepare_reads);
    printf("[cold] time_ms: %.2fms\n", prepare_time_cold);

    f64 prepare_time_warm = 0.0;
    for (u32 i = 0; i < 50; i++) {
        time_start = now_ms();
        CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
        while (info.pending) {
            cache_poll(&c);
            CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
        }
        prepare_time_warm += (now_ms() - time_start);
    }

    f64 avg_prepare_warm = prepare_time_warm / 50;
    printf("[warm] ms/frame: %.2fms\n", avg_prepare_warm);
}

static void bench_txn(u64 *rng, u32 n_strokes) {
    reset();
    open_board(true);

    f64 time_start = now_ms();
    for (u32 i = 0; i < n_strokes; i++) {
        draw_synthetic_stroke(rng);
    }

    f64 draw_time = now_ms() - time_start;

    printf("persisting (%d)...\n", n_strokes);

    u64 early_writes = rm.writes;
    time_start = now_ms();
    SprawlResult r;
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);
    f64 persist_time = now_ms() - time_start;

    u64 max_page_writes = 0;
    u64 distinct_page_writes = 0;
    for (u32 i = 2; i < rm.pages_used; i++) {
        if (rm.write_counts[i] > 0) distinct_page_writes++;
        if (rm.write_counts[i] > max_page_writes) {
            max_page_writes = rm.write_counts[i];
        }
    }

    printf("s.f.page_count: %" PRIu64 "\n", s.f.page_count);
    printf("early writes: %" PRIu64 "\n", early_writes);
    printf("total writes: %" PRIu64 "\n", rm.writes);
    printf("distinct: %" PRIu64 "\n", distinct_page_writes);
    printf("writes per page: %.1f\n", (f64)rm.writes / (f64)distinct_page_writes);
    printf("max writes: %" PRIu64 "\n", max_page_writes);
    printf("elapsed_ms(draw): %.1f\n", draw_time);
    printf("elapsed_ms(persist): %.1f\n", persist_time);
}

static int qsort_cmp(const void *va, const void *vb) {
    sprawl_chunk_ref *chunk_a = (sprawl_chunk_ref *)va;
    sprawl_chunk_ref *chunk_b = (sprawl_chunk_ref *)vb;
    return chunk_ref_compare(*chunk_a, *chunk_b);
}

static sprawl_chunk_ref have[RENDER_CACHE_SLOTS];
static void bench_evict(u64 *rng, u32 n_strokes) {
    reset();
    open_board(true);

    printf("evicting (%d)...\n", n_strokes);
    SprawlResult r;
    for (u32 i = 0; i < n_strokes; i++) {
        draw_synthetic_stroke(rng);
        if (i % 100 == 0) {
            RUN(&c, r, store_persist(&s));
            CHECK(r == SprawlResult_OK);
        }
    }
    RUN(&c, r, store_persist(&s));
    CHECK(r == SprawlResult_OK);

    sprawl_render_cache_config cfg = {
        .slots = slots_rc,
        .slot_count = RENDER_CACHE_SLOTS,
        .buckets = buckets_rc,
        .bucket_count = RENDER_CACHE_SLOTS * 2,
        .preview_slots = preview_slots_rc,
        .preview_slot_count = RENDER_PREVIEW_SLOTS,
        .upload_ctx = NULL,
        .upload = upload,
    };
    render_cache_init(&rc, cfg);
   
    sprawl_camera camera = {
        .center_x = 0,
        .center_y = 0,
        .zoom = 0.2,
        .width_px = 1920,
        .height_px = 1080,
    };

    u32 total_needed = 0;
    u32 total_uploaded = 0;
    for (u32 k = 0; k < 60; k++) {
        u32 u0 = upload_calls;
        camera.center_x = 3000 * sin(k * 0.15);
        camera.center_y = 3000 * cos(k * 0.11);

        u64 steps;
        bool incomplete;
        u64 hash;
        u32 nv = run_query(camera.center_x, camera.center_y, camera.zoom, &steps, &incomplete, &hash);

        u32 needed = 0;
        u32 have_count = 0;
    
        for (u32 i = 0; i < RENDER_CACHE_SLOTS; i++) {
            if (rc.slots[i].occupied) {
                have[have_count++] = (sprawl_chunk_ref){
                    .stroke_id = rc.slots[i].stroke_id,
                    .chunk_index = rc.slots[i].chunk_index,
                };
            }
        }

        qsort(have, have_count, sizeof(sprawl_chunk_ref), qsort_cmp);

        for (u32 i = 0; i < nv; i++) {
            if (bsearch(&vis[i], have, have_count, sizeof(sprawl_chunk_ref), qsort_cmp) == NULL) needed++;
        }

        sprawl_render_frame_args args = {
            .camera = camera,
            .renderer_gen = 1,
            .upload_budget_bytes = RENDER_UPLOAD_BUDGET_BYTES,
            .visible_chunks = vis,
            .visible_count = vis_count,
            .gesture = NULL,
            .draws_out = draws,
            .draws_cap = RENDER_STROKES_MAX,
        };
        sprawl_render_frame_info info;
        CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
        while (info.pending) {
            cache_poll(&c);
            CHECK(render_cache_prepare(&rc, &b, &args, &info) == SprawlResult_OK);
        }

        if (k >= 20) {
            total_needed += needed;
            total_uploaded += upload_calls - u0;
        }
    }

    printf("total_uploaded / total_needed: %.2f\n", (f64)total_uploaded / (f64)total_needed);
}

int main (int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    u64 seed = argc > 2 ? strtoull(argv[2], NULL, 10) : 42ULL;
    printf("seed %" PRIu64 "\n" , seed);

    ram_io_init(&rm, RAM_IO_PAGES_MAX, BOARD_CACHE_SLOTS + 2);
    ram_io_init(&rm_sc, KB(20), SCRATCH_CACHE_SLOTS + 2);
    vram = calloc(RENDER_POINTS_MAX, sizeof(sprawl_point));
    CHECK(vram != NULL);

    bool run_all = (strcmp(mode, "all") == 0);

    if (run_all || strcmp(mode, "view") == 0) {
        u64 rng = seed;
        TIMED(bench_view(&rng, 40000));
    }

    if (run_all || strcmp(mode, "txn") == 0) {
        u64 rng = seed;
        TIMED(bench_txn(&rng, 60000));
    }

    if (run_all || strcmp(mode, "evict") == 0) {
        u64 rng = seed;
        TIMED(bench_evict(&rng, 60000));
    }

    printf("ok\n");
    return 0;
}
