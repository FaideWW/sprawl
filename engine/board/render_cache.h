#ifndef SPRAWL_RENDER_CACHE_H_
#define SPRAWL_RENDER_CACHE_H_

#include "board.h"
#include "doc.h"
#include "renderer.h"
#include "result.h"
#include "sprawl_types.h"

enum {
    RCDocFetch_None = 0,
    RCDocFetch_Stroke,
    RCDocFetch_Chunk,
};

typedef bool (*sprawl_render_cache_upload_fn)(void *ctx, const sprawl_point *points, u32 first_point, u32 count);

typedef struct {
    bool occupied;
    bool referenced;
    u64 used_frame;
    sprawl_id stroke_id;
    u32 chunk_index;
    sprawl_anchor anchor;
    u32 color;
    f32 radius;
    u32 stored_count;
    f32 max_dd;
} sprawl_render_cache_slot;

typedef struct {
    sprawl_chunk_ref key;
    u32 value;
} sprawl_render_cache_bucket_entry;

typedef struct {
    u32 chunk_index;
    u32 stored_count;
    f32 max_dd;
} sprawl_render_preview_slot;

typedef struct {
    sprawl_render_cache_slot *slots;
    u32 slot_count;
    u32 hand; // cache clock
    
    sprawl_render_cache_bucket_entry *buckets;
    u32 bucket_count;

    sprawl_render_preview_slot *preview_slots;
    u32 preview_slot_count;
    
    void *upload_ctx;
    sprawl_render_cache_upload_fn upload;

    u32 last_seen_generation;
    bool has_gpu_gen;
    u64 frame_id;

    u8 doc_fetch_state;
    sprawl_chunk_ref fetch_ref;
    bool has_last_rec;
    sprawl_id last_rec_id;
    sprawl_stroke_record last_rec;
    
    bool has_preview;
    sprawl_id preview_id;
    bool preview_fetching;
    u32 preview_fetch_chunk_index;
} sprawl_render_cache;

typedef struct {
    u32 draw_count;

    // the frame is incomplete due to a transient problem:
    //  - waiting for IO/store
    //  - byte upload budget reached 
    //  - upload rejected
    bool pending; 

    // the frame is incomplete due to a non-transient problem:
    //  - chunk limit exceeded in render cache (or preview render cache)
    //  - draw cap exceeded
    bool incomplete;
} sprawl_render_frame_info;

void srgb_to_linear(u32 srgb, f32 linear_out[4]);

typedef struct {
    sprawl_render_cache_slot *slots;
    u32 slot_count;
    sprawl_render_cache_bucket_entry *buckets;
    u32 bucket_count;
    sprawl_render_preview_slot *preview_slots;
    u32 preview_slot_count;
    void *upload_ctx;
    sprawl_render_cache_upload_fn upload;
} sprawl_render_cache_config;

void render_cache_init(sprawl_render_cache *rc, sprawl_render_cache_config cfg);

typedef struct {
    sprawl_camera camera;
    u32 renderer_gen; 
    u64 upload_budget_bytes; 
    const sprawl_chunk_ref *visible_chunks; 
    u32 visible_count; 
    const sprawl_draw_gesture *gesture;
    sprawl_rendered_stroke *draws_out;
    u32 draws_cap;
} sprawl_render_frame_args;

// called every frame to stage a board's stroke and point data for rendering, 
// and writes out a list of `sprawl_rendered_strokes` that should be drawn, respecting 
// the declared point buffer cache size limits, upload transfer byte limit, and 
// stroke draw limit. 
// returns OK if preparation was successful and the draw can proceed, or the underlying 
// error otherwise. the state of the render cache is written to info_out.
//
// points are uploaded as-is (in their stroke's anchor-space coordinates) to 
// the renderer's point buffer using the `upload` callback provided at initialization.
// stroke draw calls are projected from anchor-space to screen-space when they are 
// returned, and strokes that produce an invalid or out-of-bounds screenspace coordinate
// during this projection are skipped.
//
// the active preview gesture is also prepared; if present, the upload call limit 
// is ignored and space under the draw limit is reserved for preview chunks to ensure the 
// active gesture is always shown (and further, newer chunks are prioritized if the 
// preview gesture exceeds the draw cap on its own). The preview stroke has a separate 
// point buffer cache that is sized independently (`preview_slot_count`) from the 
// committed points buffer.
SprawlResult render_cache_prepare(sprawl_render_cache *rc, 
                                  sprawl_board *b, 
                                  const sprawl_render_frame_args *args,
                                  sprawl_render_frame_info *info_out);

//
void render_cache_drop_pending(sprawl_render_cache *rc, sprawl_board *b);

#endif // SPRAWL_RENDER_CACHE_H_
