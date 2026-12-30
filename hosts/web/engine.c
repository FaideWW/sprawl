#include <emscripten.h>
#include <inttypes.h>
#include <stddef.h>
#include <string.h>
#include "bytes.h"
#include "io.h"
#include "opfs.h"
#include "page_cache.h"
#include "profile.h"
#include "render_cache.h"
#include "renderer.h"
#include "result.h"
#include "sprawl_types.h"
#include "store.h"

EM_JS(void, js_panic, (const char *file, int line, const char *cond), {
    console.error(UTF8ToString(file) + ":" + line + ": CHECK failed: " + UTF8ToString(cond));
})

_Noreturn void sprawl_panic(const char *file, int line, const char *cond) {
    js_panic(file, line, cond);
    __builtin_trap();
}

enum {
    EngineGestureMode_Idle = 0,
    EngineGestureMode_Drawing,
    EngineGestureMode_Committing,
    EngineGestureMode_Canceling
};

static u8 cache_pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot cache_slots[BOARD_CACHE_SLOTS];
static sprawl_cache_bucket cache_buckets[CACHE_BUCKETS(BOARD_CACHE_SLOTS)];
static sprawl_io_completion completions[BOARD_CACHE_SLOTS + 2];
static sprawl_cache c;
static opfs_io io_main;

static u8 cache_pages_scratch[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot cache_slots_scratch[SCRATCH_CACHE_SLOTS];
static sprawl_cache_bucket cache_buckets_scratch[CACHE_BUCKETS(SCRATCH_CACHE_SLOTS)];
static sprawl_io_completion completions_scratch[SCRATCH_CACHE_SLOTS + 2];
static sprawl_cache c_sc;
static opfs_io io_scratch;

static sprawl_render_cache_slot render_cache_slots[RENDER_CACHE_SLOTS];
static sprawl_render_cache_bucket_entry render_hashtable_entries[RENDER_CACHE_SLOTS * 2];
static sprawl_render_preview_slot render_preview_slots[RENDER_PREVIEW_SLOTS];

static sprawl_table tables[BOARD_TABLE_COUNT];
static sprawl_table tables_sc[SCRATCH_TABLE_COUNT];

static sprawl_store store;
static sprawl_scratch scratch;
static sprawl_doc doc;
static sprawl_board board;
static sprawl_render_cache render_cache;

static u8 random_buf[24];
static sprawl_point sample_buf[256];
static u8 doc_id[16];

static f32 clear[4];

static u64 writer_id;
static bool opening_is_new;

static bool store_ready;
static u32 fb_w;
static u32 fb_h;
static sprawl_camera camera;

static sprawl_draw_gesture gesture;
static u8 gesture_mode;

static sprawl_view_query vq;
static bool vq_active;
static bool view_dirty;
static sprawl_chunk_ref vis[VIEW_CHUNKS_MAX];
static sprawl_chunk_ref vis_staging[VIEW_CHUNKS_MAX];
static u32 vis_count;
static sprawl_rendered_stroke draws[RENDER_STROKES_MAX];

static bool store_dirty;
static bool persist_arm;
static bool persist_urgent;
static f64 persist_at_ms;

#define RENDERER_RETRY_COUNT 6
static const double renderer_retry_delay_ms[RENDERER_RETRY_COUNT] = { 0, 5000, 15000, 30000, 60000, 120000 };

typedef enum {
    EngineGraphics_OK = 0,
    EngineGraphics_Retrying = 1,
    EngineGraphics_Failed = 2,
} EngineGraphics;

static u32 retries;
static bool renderer_retry_scheduled;
static double renderer_retry_at;

static u32 frames_presented;

static bool renderer_upload(void *ctx, const sprawl_point *points, u32 first_point, u32 count) {
    (void)ctx;
    return renderer_upload_points(points, first_point, count) == 0;
}

void engine_init(u32 w, u32 h);
void engine_init(u32 w, u32 h) {
    renderer_init("#canvas", w, h, RENDER_POINTS_MAX, RENDER_STROKES_MAX);
    srgb_to_linear(0x222222FFu, clear);
    fb_w = w;
    fb_h = h;
}

void engine_open_begin(bool file_is_new);
void engine_open_begin(bool file_is_new) {
    opfs_init(&io_main, 0, completions, BOARD_CACHE_SLOTS + 2);
    opfs_init(&io_scratch, 1, completions_scratch, SCRATCH_CACHE_SLOTS + 2);
    cache_init(&c, cache_pages, cache_slots, BOARD_CACHE_SLOTS, cache_buckets, CACHE_BUCKETS(BOARD_CACHE_SLOTS), opfs_adapter(&io_main));
    cache_init(&c_sc, cache_pages_scratch, cache_slots_scratch, SCRATCH_CACHE_SLOTS, cache_buckets_scratch, CACHE_BUCKETS(SCRATCH_CACHE_SLOTS), opfs_adapter(&io_scratch));

    board_tables(tables);
    board_scratch_tables(tables_sc);

    if (file_is_new) {
        memcpy(doc_id, random_buf, 16);
    }

    writer_id = get_u64le(random_buf + 16);
    if (writer_id == 0) writer_id = 1;

    memset(&store, 0, sizeof(store));
    opening_is_new = file_is_new;
}

SprawlResult engine_open_step(void);
SprawlResult engine_open_step(void) {
    SprawlResult r;
    cache_poll(&c);
    if (opening_is_new) {
        r = store_create(&store, &c, tables, BOARD_TABLE_COUNT, doc_id);
    } else {
        r = store_open(&store, &c, tables, BOARD_TABLE_COUNT);
    }
    if (r != SprawlResult_OK) return r;

    doc_init(&doc, &store, writer_id);
    scratch_init(&scratch, &c_sc, tables_sc, SCRATCH_TABLE_COUNT);
    board_init(&board, &doc, &scratch);

    sprawl_render_cache_config cfg = {
        render_cache_slots, RENDER_CACHE_SLOTS,
        render_hashtable_entries, RENDER_CACHE_SLOTS * 2,
        render_preview_slots, RENDER_PREVIEW_SLOTS,
        NULL, renderer_upload,
    };
    render_cache_init(&render_cache, cfg);

    store_ready = true;
    view_dirty = true;
    return SprawlResult_OK;
}

u8 *engine_random_buffer(void);
u8 *engine_random_buffer(void) {
    return random_buf;
}

sprawl_point *engine_sample_buffer(void);
sprawl_point *engine_sample_buffer(void) {
    return sample_buf;
}

const u8 *engine_doc_id(void);
const u8 *engine_doc_id(void) {
    return store.doc_id;
}

void engine_stroke_begin(f64 now_ms, f64 cx, f64 cy, f64 zoom, u32 color, f32 radius_px);
void engine_stroke_begin(f64 now_ms, f64 cx, f64 cy, f64 zoom, u32 color, f32 radius_px) {
    if (!store_ready || gesture_mode != EngineGestureMode_Idle || fb_w == 0 || fb_h == 0) return;
    if (zoom < 1e-10) zoom = 1e-10;
    if (zoom > 1e10) zoom = 1e10;

    sprawl_camera cam = {
        .center_x = cx,
        .center_y = cy,
        .zoom = zoom,
        .width_px = (f64)fb_w,
        .height_px = (f64)fb_h,
    };
    if (!camera_validate(cam)) return;

    render_cache_drop_pending(&render_cache, &board);

    SprawlResult r = board_draw_gesture_begin(&board, &gesture, (u64)now_ms, cam, color, radius_px);
    if (r != SprawlResult_OK) return;

    gesture_mode = EngineGestureMode_Drawing;
}

static void gesture_commit(void) {
    if (store.state != StoreState_Ready || gesture_mode != EngineGestureMode_Committing || vq_active) return;
    cache_poll(&c);
    cache_poll(&c_sc);
    render_cache_drop_pending(&render_cache, &board);
    
    SprawlResult r = board_draw_gesture_commit(&board, &gesture);
    if (r != SprawlResult_Pending) {
        gesture_mode = EngineGestureMode_Idle;
    }

    if (r == SprawlResult_OK && gesture.committed) {
        view_dirty = true;
        if (!store_dirty) {
            store_dirty = true;
            persist_arm = true;
        }
        
        u32 chunk_count = board_chunk_count(gesture.point_count);
        u32 chunk_idx = 0;
        while (vis_count < VIEW_CHUNKS_MAX && chunk_idx < chunk_count) {
            vis[vis_count++] = (sprawl_chunk_ref){
                .stroke_id = gesture.id,
                .chunk_index = chunk_idx++,
            };
        }
    }
}

void engine_stroke_end(void);
void engine_stroke_end(void) {
    if (gesture_mode != EngineGestureMode_Drawing) return;
    gesture_mode = EngineGestureMode_Committing;
    gesture_commit();
}

static void gesture_cancel(void) {
    if (gesture_mode != EngineGestureMode_Canceling) return;
    cache_poll(&c_sc);
    render_cache_drop_pending(&render_cache, &board);
    
    SprawlResult r = board_draw_gesture_cancel(&board, &gesture);
    if (r != SprawlResult_Pending) {
        gesture_mode = EngineGestureMode_Idle;
    }
}

void engine_stroke_cancel(void);
void engine_stroke_cancel(void) {
    if (gesture_mode != EngineGestureMode_Drawing) return;
    gesture_mode = EngineGestureMode_Canceling;
    gesture_cancel();
}

void engine_stroke_append(u32 count);
void engine_stroke_append(u32 count) {
    if (gesture_mode != EngineGestureMode_Drawing || count == 0) return;
    CHECK(count <= 256);

    cache_poll(&c_sc);
    render_cache_drop_pending(&render_cache, &board);

    u32 consumed;
    SprawlResult r = board_draw_gesture_append(&board, &gesture, sample_buf, count, &consumed);
    if (r == SprawlResult_Pending) {
        cache_unpin_all(&c_sc);
        scratch.step = ScratchStep_None;
    } else if (r == SprawlResult_OK) {
        return;
    } else {
        gesture_mode = EngineGestureMode_Canceling;
        gesture_cancel();
    }
}

void engine_step_persist(void);
void engine_step_persist(void) {
    if (!store_ready) return;
    cache_poll(&c);
    if (store.state >= StoreState_PersistPages && store.state <= StoreState_PersistFlush2) {
        store_persist(&store);
        return;
    }

    if (persist_urgent && store.state == StoreState_Ready && gesture_mode == EngineGestureMode_Idle && !vq_active) {
        render_cache_drop_pending(&render_cache, &board);
        store_dirty = false;
        persist_urgent = false;
        persist_arm = false;
        store_persist(&store);
    }
}

void engine_persist_flush(void);
void engine_persist_flush(void) {
    if (!store_ready) return;
    if (store_dirty || gesture_mode == EngineGestureMode_Committing) {
        persist_urgent = true;
        engine_step_persist();
    }
}

EngineGraphics engine_frame(f64 now_ms, u32 w, u32 h, f64 cx, f64 cy, f64 zoom);
EngineGraphics engine_frame(f64 now_ms, u32 w, u32 h, f64 cx, f64 cy, f64 zoom) {

    // diff camera
    if (w != fb_w || h != fb_h) {
        fb_w = w; fb_h = h;
        renderer_resize(fb_w, fb_h);
        view_dirty = true;
    } 

    if (zoom < 1e-10) zoom = 1e-10;
    if (zoom > 1e10) zoom = 1e10;

    sprawl_camera candidate = {
        .center_x = cx,
        .center_y = cy,
        .width_px = (f64)fb_w,
        .height_px = (f64)fb_h,
        .zoom = zoom,
    };

    if (candidate.center_x != camera.center_x || 
        candidate.center_y != camera.center_y || 
        candidate.width_px != camera.width_px ||
        candidate.height_px != camera.height_px ||
        candidate.zoom != camera.zoom) {

        camera = candidate;
        view_dirty = true;
    }

    // poll & step active operations
    if (store_ready) {
        cache_poll(&c);
        cache_poll(&c_sc);

        if (persist_arm) {
            persist_at_ms = now_ms + 1000.0;
            persist_arm = false;
        }

        if (gesture_mode == EngineGestureMode_Canceling) gesture_cancel();
        if (store.state >= StoreState_PersistPages && store.state <= StoreState_PersistFlush2) store_persist(&store);
        if (store.state == StoreState_Ready) {

            // step gesture_commit
            if (gesture_mode == EngineGestureMode_Committing && !vq_active) gesture_commit();

            // check and run view query
            if (vq_active || ((view_dirty && gesture_mode != EngineGestureMode_Committing) && camera_validate(camera))) {
                render_cache_drop_pending(&render_cache, &board);
                if (!vq_active) {
                    view_dirty = false;
                    f64 half_w = (camera.width_px * 0.5 + 1.5) / camera.zoom;
                    f64 half_h = (camera.height_px * 0.5 + 1.5) / camera.zoom;

                    sprawl_view_bounds view_bounds = {
                        .min_x = camera.center_x - half_w,
                        .max_x = camera.center_x + half_w,
                        .min_y = camera.center_y - half_h,
                        .max_y = camera.center_y + half_h,
                    };
                    

                    if (board_view_query_init(&vq, view_bounds, vis_staging, VIEW_CHUNKS_MAX) == SprawlResult_OK) vq_active = true;
                }

                if (vq_active) {
                    SprawlResult r = board_view_query_step(&board, &vq, 512);
                    if (r == SprawlResult_OK) {
                        memcpy(vis, vis_staging, vq.count * sizeof(sprawl_chunk_ref));
                        vis_count = vq.count;
                        vq_active = false;
                    } else if (r != SprawlResult_Continue && r != SprawlResult_Pending) { 
                        vq_active = false; 
                    }
                }
            }

            // persist
            if ((persist_urgent || (store_dirty && !persist_arm && now_ms >= persist_at_ms)) && gesture_mode == EngineGestureMode_Idle && !vq_active) {
                render_cache_drop_pending(&render_cache, &board);
                store_dirty = false;
                persist_urgent = false;
                store_persist(&store);
            }
        }
    }


    switch (renderer_status()) {
        case RendererStatus_Ready: {
            retries = 0;
            if (renderer_can_frame()) {
                int result;
                if (store_ready && camera_validate(camera)) {
                    sprawl_render_frame_args args = {
                        .camera = camera,
                        .renderer_gen = renderer_generation(),
                        .upload_budget_bytes = RENDER_UPLOAD_BUDGET_BYTES,
                        .visible_chunks = vis,
                        .visible_count = vis_count,
                        .gesture = (gesture_mode == EngineGestureMode_Drawing || gesture_mode == EngineGestureMode_Committing) ? &gesture : NULL,
                        .draws_out = draws,
                        .draws_cap = RENDER_STROKES_MAX,
                    };
                    sprawl_render_frame_info info;

                    if (render_cache_prepare(&render_cache, &board, &args, &info) == SprawlResult_OK)  {
                        result = renderer_frame(draws, info.draw_count, clear);
                    } else {
                        result = renderer_frame(NULL, 0, clear);
                    }
                } else {
                    result = renderer_frame(NULL, 0, clear);
                }

                if (result == 0) frames_presented++;
            }
            return EngineGraphics_OK;
        } break;
        case RendererStatus_Uninitialized: {
            return retries == 0 ? EngineGraphics_OK : EngineGraphics_Retrying;
        } break;
        case RendererStatus_Error: {
            if (retries == RENDERER_RETRY_COUNT) return EngineGraphics_Failed;
            if (!renderer_retry_scheduled) {
                renderer_retry_scheduled = true;
                renderer_retry_at =  now_ms + renderer_retry_delay_ms[retries];
            } else if (now_ms >= renderer_retry_at) {
                renderer_retry_scheduled = false;
                retries++;
                renderer_reinit();
            }
            return EngineGraphics_Retrying;
        } break;
    }
    return EngineGraphics_OK;
}

u32 engine_frames_presented(void);
u32 engine_frames_presented(void) {
    u32 result = frames_presented;
    frames_presented = 0;
    return result;
}
