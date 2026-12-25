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

static u8 cache_pages[BOARD_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot cache_slots[BOARD_CACHE_SLOTS];
static sprawl_io_completion completions[BOARD_CACHE_SLOTS + 2];
static sprawl_cache c;
static opfs_io io_main;

static u8 cache_pages_scratch[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache_slot cache_slots_scratch[SCRATCH_CACHE_SLOTS];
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
static u8 doc_id[16];

static f32 clear[4];

static u64 writer_id;
static bool opening_is_new;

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
}

void engine_resize(u32 w, u32 h);
void engine_resize(u32 w, u32 h) {
    renderer_resize(w, h);
}

EngineGraphics engine_frame(double now);
EngineGraphics engine_frame(double now) {
    switch (renderer_status()) {
        case RendererStatus_Ready: {
            retries = 0;
            if (renderer_can_frame() && renderer_frame(NULL, 0, clear) == 0) frames_presented++;
            return EngineGraphics_OK;
        } break;
        case RendererStatus_Uninitialized: {
            return retries == 0 ? EngineGraphics_OK : EngineGraphics_Retrying;
        } break;
        case RendererStatus_Error: {
            if (retries == RENDERER_RETRY_COUNT) return EngineGraphics_Failed;
            if (!renderer_retry_scheduled) {
                renderer_retry_scheduled = true;
                renderer_retry_at =  now + renderer_retry_delay_ms[retries];
            } else if (now >= renderer_retry_at) {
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

void engine_open_begin(bool file_is_new);
void engine_open_begin(bool file_is_new) {
    opfs_init(&io_main, 0, completions, BOARD_CACHE_SLOTS + 2);
    opfs_init(&io_scratch, 1, completions_scratch, SCRATCH_CACHE_SLOTS + 2);
    cache_init(&c, cache_pages, cache_slots, BOARD_CACHE_SLOTS, opfs_adapter(&io_main));
    cache_init(&c_sc, cache_pages_scratch, cache_slots_scratch, SCRATCH_CACHE_SLOTS, opfs_adapter(&io_scratch));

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
    return SprawlResult_OK;
}

u8 *engine_random_buffer(void);
u8 *engine_random_buffer(void) {
    return random_buf;
}
