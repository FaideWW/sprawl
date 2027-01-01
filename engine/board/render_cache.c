#include <stdint.h>
#include <string.h>
#include "render_cache.h"
#include "board.h"
#include "doc.h"
#include "page_cache.h"
#include "profile.h"
#include "renderer.h"
#include "result.h"
#include "scratch.h"
#include "sprawl_types.h"
#include "store.h"
#include "tile_math.h"

static f32 chunk_max_dd(const sprawl_point points[CHUNK_POINTS_MAX], u32 stored_count) {
    CHECK(stored_count >= 4);
    f32 max_dd = 0.0f;

    for (u32 i = 0; i < stored_count - 2; i++) {
        sprawl_point p0 = points[i];
        sprawl_point p1 = points[i+1];
        sprawl_point p2 = points[i+2];

        if ((p0.x == p1.x && p0.y == p1.y) || (p1.x == p2.x && p1.y == p2.y)) continue;

        f32 len_x = p0.x - 2*p1.x + p2.x;
        f32 len_y = p0.y - 2*p1.y + p2.y;

        f32 dd = __builtin_sqrtf(len_x*len_x + len_y*len_y);
        if (dd > max_dd) max_dd = dd;
    }

    return max_dd;
}

static u32 chunk_subdivisions(f32 max_dd, f32 k) {
    f32 s = __builtin_ceilf(__builtin_sqrtf(0.75f * max_dd * k / 0.25f));
    if (!__builtin_isfinite(s) || s >= 64.0f) return 64;
    if (s <= 1.0f) return 1;
    return (u32)s;
}

static bool anchor_to_screen(sprawl_anchor anchor, sprawl_camera camera, f32 radius_tile, f32 offset_out[2], f32 *k_out, f32 *radius_out) {
    f64 tile_world = f64_exp2(-anchor.scale_l);
    f32 k = (f32)(camera.zoom * tile_world);
    f32 offset_x = (f32)((f64_from_tile(anchor.tile_x) * tile_world - camera.center_x) * camera.zoom + camera.width_px * 0.5);
    f32 offset_y = (f32)((f64_from_tile(anchor.tile_y) * tile_world - camera.center_y) * camera.zoom + camera.height_px * 0.5);
    f32 radius_screen = radius_tile * k;

    if (!__builtin_isfinite(offset_x) || !__builtin_isfinite(offset_y) || !__builtin_isfinite(radius_screen) || !__builtin_isfinite(k)) return false;

    offset_out[0] = offset_x;
    offset_out[1] = offset_y;
    *k_out = k;
    *radius_out = radius_screen;

    return true;
}


void render_cache_init(sprawl_render_cache *rc, sprawl_render_cache_config cfg) {
    CHECK(rc != NULL);
    CHECK(cfg.slots != NULL);
    CHECK(cfg.buckets != NULL);
    CHECK(cfg.preview_slots != NULL);
    CHECK(cfg.upload != NULL);
    CHECK(cfg.preview_slot_count > 0);
    CHECK(cfg.slot_count > 0);
    CHECK(cfg.slot_count <= UINT32_MAX / 2);
    CHECK(cfg.bucket_count >= 2 * cfg.slot_count);
    CHECK((cfg.bucket_count & (cfg.bucket_count - 1)) == 0); // power of 2

    memset(cfg.slots, 0, cfg.slot_count * sizeof(sprawl_render_cache_slot));
    for (u32 i = 0; i < cfg.bucket_count; i++) {
        memset(&cfg.buckets[i].key, 0, sizeof(sprawl_chunk_ref));
        cfg.buckets[i].value = UINT32_MAX;
    }

    for (u32 i = 0; i < cfg.preview_slot_count; i++) {
        memset(&cfg.preview_slots[i], 0, sizeof(sprawl_render_preview_slot));
        cfg.preview_slots[i].chunk_index = UINT32_MAX;
    }
    
    memset(rc, 0, sizeof(sprawl_render_cache));

    rc->slots = cfg.slots;
    rc->slot_count = cfg.slot_count;
    rc->buckets = cfg.buckets;
    rc->bucket_count = cfg.bucket_count;
    rc->preview_slots = cfg.preview_slots;
    rc->preview_slot_count = cfg.preview_slot_count;
    rc->upload = cfg.upload;
    rc->upload_ctx = cfg.upload_ctx;
}

// splitmix64
static u32 chunk_ref_hash(sprawl_chunk_ref ref) {
    u64 h = ref.stroke_id.hlc ^ (ref.stroke_id.writer * 0x9E3779B97F4A7C15ULL) ^ ((u64)ref.chunk_index * 0xBF58476D1CE4E5B9ULL);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return (u32)h;
}

static u32 bucket_find_slot(sprawl_render_cache *rc, sprawl_chunk_ref key) {
    u32 hash = chunk_ref_hash(key);
    u32 home = hash & (rc->bucket_count-1);
    for (u32 i = 0; i < rc->bucket_count; i++) {
        u32 index = (home + i) & (rc->bucket_count-1);
        sprawl_render_cache_bucket_entry entry = rc->buckets[index];

        if (entry.value == UINT32_MAX || chunk_ref_compare(entry.key, key) == 0) return index;
    }
    CHECK(false);
}

static u32 bucket_lookup(sprawl_render_cache *rc, sprawl_chunk_ref key) {
    u32 index = bucket_find_slot(rc, key);
    return rc->buckets[index].value;
}

static void bucket_set(sprawl_render_cache *rc, sprawl_chunk_ref key, u32 value) {
    u32 index = bucket_find_slot(rc, key);
    if (rc->buckets[index].value != UINT32_MAX) {
        // overwrite previous value
        rc->buckets[index].value = value;
        return;
    }
    rc->buckets[index].key = key;
    rc->buckets[index].value = value;
}

static void bucket_delete(sprawl_render_cache *rc, sprawl_chunk_ref key) {
    u32 index = bucket_find_slot(rc, key);
    if (rc->buckets[index].value == UINT32_MAX) return;

    rc->buckets[index].value = UINT32_MAX;
  
    u32 mask = rc->bucket_count - 1;
    u32 hole = index;
    for (u32 step = 1; step < rc->bucket_count; step++) {
        u32 current = (index + step) & mask;
        if (rc->buckets[current].value == UINT32_MAX) return;

        u32 nat = chunk_ref_hash(rc->buckets[current].key) & mask;

        // if the entry belongs in this cluster, shift it
        if (((hole - nat) & mask) <= ((current - nat) & mask)) {
            rc->buckets[hole] = rc->buckets[current];
            hole = current;
            rc->buckets[hole].value = UINT32_MAX;
        }
    }

    CHECK(false);
}

static bool victim(sprawl_render_cache *rc, u32 *idx_out) {
    for (u32 i = 0; i < rc->slot_count * 2; i++) {
        u32 idx = rc->hand;
        sprawl_render_cache_slot *s = &rc->slots[idx];
        rc->hand = (idx + 1) % rc->slot_count;

        if (!s->occupied) {
            *idx_out = idx;
            return true;
        } else {
            if (s->used_frame == rc->frame_id) continue;
            if (!s->referenced) {
                *idx_out = idx;
                return true;
            }
            s->referenced = false;
        }
    }
    
    return false;
}

static SprawlResult step_doc_fetch(sprawl_render_cache *rc, sprawl_board *b, sprawl_point *points_out, u32 *stored_count_out) {
    CHECK(rc->doc_fetch_state != RCDocFetch_None);
    SprawlResult r = SprawlResult_OK;
    bool found;
    if (rc->doc_fetch_state == RCDocFetch_Stroke) {
        sprawl_stroke_record rec;
        r = board_stroke_get(b, rc->fetch_ref.stroke_id, &rec, &found);
        if (r == SprawlResult_Pending) return r; 
        if (r != SprawlResult_OK) {
            rc->doc_fetch_state = RCDocFetch_None;
            return r;
        }

        if (!found || rc->fetch_ref.chunk_index >= board_chunk_count(rec.point_count)) {
            rc->doc_fetch_state = RCDocFetch_None;
            return SprawlResult_Corrupt;
        }
        rc->has_last_rec = true;
        rc->last_rec = rec;
        rc->last_rec_id = rc->fetch_ref.stroke_id;
        rc->doc_fetch_state = RCDocFetch_Chunk;
    } 

    if (rc->doc_fetch_state == RCDocFetch_Chunk) {
        r = board_chunk_get(b, rc->fetch_ref.stroke_id, rc->last_rec.point_count, rc->fetch_ref.chunk_index, points_out, stored_count_out, &found);
        if (r == SprawlResult_Pending) return r;
        if (r != SprawlResult_OK) {
            rc->doc_fetch_state = RCDocFetch_None;
            return r;
        }
        if (!found) {
            rc->doc_fetch_state = RCDocFetch_None;
            return SprawlResult_Corrupt;
        }
        rc->doc_fetch_state = RCDocFetch_None;
    }

    return r;
}

static bool emit_draw(sprawl_anchor anchor, 
                      sprawl_camera camera, 
                      u32 color, 
                      f32 radius, 
                      u32 first_point, 
                      u32 stored_count, 
                      f32 max_dd, 
                      sprawl_rendered_stroke *stroke_out) {
    // skip if we get invalid coordinates 
    if (!anchor_to_screen(anchor, camera, radius, stroke_out->offset, &stroke_out->k, &stroke_out->radius)) return false;

    srgb_to_linear(color, stroke_out->color);
    stroke_out->first_point = first_point;
    stroke_out->points_count = stored_count;
    stroke_out->subdivisions = chunk_subdivisions(max_dd, stroke_out->k);
    stroke_out->_pad = 0;
    return true;
}

static bool evict_and_upload(sprawl_render_cache *rc, const sprawl_point *chunk_points, u32 stored_count, bool mark_used, u32 *slot_idx_out) {
    u32 slot_idx;
    CHECK(victim(rc, &slot_idx));
    sprawl_render_cache_slot slot = {
        .occupied = true,
        .referenced = (mark_used) ? true : false,
        .used_frame = (mark_used) ? rc->frame_id : 0,        
        .stroke_id = rc->fetch_ref.stroke_id,
        .chunk_index = rc->fetch_ref.chunk_index,
        .anchor = rc->last_rec.anchor,
        .color = rc->last_rec.color,
        .radius = rc->last_rec.radius,
        .stored_count = stored_count,
        .max_dd = chunk_max_dd(chunk_points, stored_count),
    };

    if (!rc->upload(rc->upload_ctx, chunk_points, slot_idx * CHUNK_POINTS_MAX, stored_count)) return false;

    if (rc->slots[slot_idx].occupied) {
        sprawl_chunk_ref to_delete = {
            .stroke_id = rc->slots[slot_idx].stroke_id,
            .chunk_index = rc->slots[slot_idx].chunk_index,
        };
        bucket_delete(rc, to_delete);
    }

    rc->slots[slot_idx] = slot;
    bucket_set(rc, rc->fetch_ref, slot_idx);
    *slot_idx_out = slot_idx;
    return true;
}

static void claim_visible(sprawl_render_cache *rc, const sprawl_render_frame_args *args, u32 start_idx, u32 *slots_used_this_frame) {
    // if resident chunks from a previous frame are still visible this frame, update their frame counter
    u32 claim_limit = (args->visible_count < rc->slot_count) ? args->visible_count : rc->slot_count;
    for (u32 i = start_idx; i < claim_limit; i++) {
        u32 slot_idx = bucket_lookup(rc, args->visible_chunks[i]);
        if (slot_idx != UINT32_MAX && rc->slots[slot_idx].used_frame != rc->frame_id) {
            rc->slots[slot_idx].used_frame = rc->frame_id;
            (*slots_used_this_frame)++;
        }
    }
}

static SprawlResult prepare_committed(sprawl_render_cache *rc, 
                                      sprawl_board *b, 
                                      const sprawl_render_frame_args *args,
                                      u32 commit_draw_cap,
                                      u32 slots_used_this_frame,
                                      bool claimed,
                                      sprawl_render_frame_info *info_out,
                                      u64 *bytes_uploaded) {
    bool doc_fetch_available = !info_out->pending && (b->d->s->state == StoreState_Ready) && (b->d->step == DocStep_None);
    SprawlResult r;

    // walk visible chunks and build draw calls
    for (u32 i = 0; i < args->visible_count; i++) {
        u32 slot_idx = bucket_lookup(rc, args->visible_chunks[i]);
        if (slot_idx != UINT32_MAX) {
            // cache hit
            if (rc->slots[slot_idx].used_frame != rc->frame_id) {
                rc->slots[slot_idx].used_frame = rc->frame_id;
                slots_used_this_frame++;
            }
            rc->slots[slot_idx].referenced = true;
        } else {
            // cache miss 
            if (slots_used_this_frame == rc->slot_count) {
                // exceeded chunk limit
                info_out->incomplete = true;
                continue;
            }

            if (!doc_fetch_available) {
                // another fetch is in flight
                info_out->pending = true;
                continue;
            }

            if (*bytes_uploaded + (4 * sizeof(sprawl_point)) > args->upload_budget_bytes) {
                // over upload budget
                info_out->pending = true;
                doc_fetch_available = false;
                continue;
            }
            
            rc->fetch_ref = args->visible_chunks[i];
            if (rc->has_last_rec && sprawl_id_compare(rc->last_rec_id, args->visible_chunks[i].stroke_id) == 0) {
                if (args->visible_chunks[i].chunk_index >= board_chunk_count(rc->last_rec.point_count)) return SprawlResult_Corrupt;
                if (*bytes_uploaded + (board_chunk_points_count(rc->last_rec.point_count, args->visible_chunks[i].chunk_index) * sizeof(sprawl_point)) > args->upload_budget_bytes) {
                    info_out->pending = true;
                    doc_fetch_available = false;
                    continue;
                }

                rc->doc_fetch_state = RCDocFetch_Chunk;
            } else {
                rc->doc_fetch_state = RCDocFetch_Stroke;
            }

            sprawl_point chunk_points[CHUNK_POINTS_MAX];
            u32 stored_count;
            r = step_doc_fetch(rc, b, chunk_points, &stored_count);
            if (r == SprawlResult_Pending) {
                info_out->pending = true;
                doc_fetch_available = false;
                continue;
            } 
            if (r != SprawlResult_OK) return r;
            if (!claimed && rc->slots[rc->hand].occupied) { 
                claim_visible(rc, args, i + 1, &slots_used_this_frame); 
                claimed = true;
            }
            if (*bytes_uploaded + (stored_count * sizeof(sprawl_point)) > args->upload_budget_bytes || !evict_and_upload(rc, chunk_points, stored_count, true, &slot_idx)) {
                info_out->pending = true;
                doc_fetch_available = false;
                continue;
            }

            *bytes_uploaded += stored_count * sizeof(sprawl_point);
            slots_used_this_frame++;
        }

        sprawl_render_cache_slot s = rc->slots[slot_idx];
        sprawl_rendered_stroke stroke;
        if (emit_draw(s.anchor, args->camera, s.color, s.radius, slot_idx * CHUNK_POINTS_MAX, s.stored_count, s.max_dd, &stroke)) {
            if (info_out->draw_count == commit_draw_cap) {
                info_out->incomplete = true;
            }
            if (info_out->draw_count < commit_draw_cap) {
                args->draws_out[info_out->draw_count++] = stroke;
            } 
        }   

    }

    return SprawlResult_OK;
}

static SprawlResult prepare_preview(sprawl_render_cache *rc, 
                                    sprawl_board *b, 
                                    const sprawl_render_frame_args *args,
                                    u32 preview_chunks,
                                    u32 preview_draw_cap,
                                    sprawl_render_frame_info *info_out) {
    CHECK(b->sc != NULL);

    if (!rc->has_preview || sprawl_id_compare(rc->preview_id, args->gesture->id) != 0) {
        CHECK(!rc->preview_fetching);
        // reset preview cache
        for (u32 i = 0; i < rc->preview_slot_count; i++) {
            rc->preview_slots[i].chunk_index = UINT32_MAX;
        }
        rc->has_preview = true;
        rc->preview_id = args->gesture->id;
    }

    u32 first_chunk_index = 0;
    if (preview_chunks > preview_draw_cap) {
        // if we overflow the ringbuffer, prefer newer chunks
        first_chunk_index = preview_chunks - preview_draw_cap;
        info_out->incomplete = true;
    }

    SprawlResult r;
    bool scratch_fetch_available = b->sc->step == ScratchStep_None;
    if (rc->preview_fetching) {
        sprawl_point chunk_points[CHUNK_POINTS_MAX];
        u32 stored_count;

        r = board_draw_gesture_chunk_get(b, args->gesture, rc->preview_fetch_chunk_index, chunk_points, &stored_count);
        if (r == SprawlResult_Pending) {
            info_out->pending = true;
            scratch_fetch_available = false;
        } else if (r != SprawlResult_OK) {
            rc->preview_fetching = false;
            return r;
        } else {
            rc->preview_fetching = false;
            scratch_fetch_available = b->sc->step == ScratchStep_None;

            if (rc->preview_fetch_chunk_index >= first_chunk_index) {
                u32 p = rc->preview_fetch_chunk_index % rc->preview_slot_count;
                if (rc->upload(rc->upload_ctx, chunk_points, (rc->slot_count + p) * CHUNK_POINTS_MAX, stored_count)) {
                    rc->preview_slots[p].chunk_index = rc->preview_fetch_chunk_index;
                    rc->preview_slots[p].stored_count = stored_count;
                    rc->preview_slots[p].max_dd = chunk_max_dd(chunk_points, stored_count);
                } else {
                    info_out->pending = true;
                    scratch_fetch_available = false;
                }
            }
        }
    }

    for (u32 c = first_chunk_index; c < preview_chunks; c++) {
        u32 p = c % rc->preview_slot_count;
        u32 first_point = (rc->slot_count + p) * CHUNK_POINTS_MAX;
        
        sprawl_point chunk_points[CHUNK_POINTS_MAX];
        u32 stored_count;
        f32 max_dd;

        if (c < args->gesture->sealed_chunks) {
            if (rc->preview_slots[p].chunk_index != c) {
                // cache miss: fetch from scratch 
                if (!scratch_fetch_available) {
                    info_out->pending = true;
                    continue;
                }
                r = board_draw_gesture_chunk_get(b, args->gesture, c, chunk_points, &stored_count);
                if (r == SprawlResult_Pending) {
                    rc->preview_fetching = true;
                    rc->preview_fetch_chunk_index = c;
                    info_out->pending = true;
                    scratch_fetch_available = false;
                    continue;
                } 
                if (r != SprawlResult_OK) return r;

                if (!rc->upload(rc->upload_ctx, chunk_points, first_point, stored_count)) {
                    // upload rejected, retry later 
                    info_out->pending = true;
                    scratch_fetch_available = false;
                    continue;
                }

                rc->preview_slots[p].chunk_index = c;
                rc->preview_slots[p].stored_count = stored_count;
                rc->preview_slots[p].max_dd = chunk_max_dd(chunk_points, stored_count);
            }

            max_dd = rc->preview_slots[p].max_dd;
            stored_count = rc->preview_slots[p].stored_count;
        } else {
            // unsealed tail chunk: scratch cache read must not miss
            r = board_draw_gesture_chunk_get(b, args->gesture, c, chunk_points, &stored_count);
            CHECK(r == SprawlResult_OK);
            if (!rc->upload(rc->upload_ctx, chunk_points, first_point, stored_count)) {
                info_out->pending = true;
                continue;
            }
            rc->preview_slots[p].chunk_index = UINT32_MAX;
            max_dd = chunk_max_dd(chunk_points, stored_count);

        }

        const sprawl_draw_gesture *g = args->gesture;
        sprawl_rendered_stroke stroke;
        if (emit_draw(g->anchor, args->camera, g->color, g->radius, first_point, stored_count, max_dd, &stroke)) {
            if (info_out->draw_count == args->draws_cap) {
                info_out->incomplete = true;
            }
            if (info_out->draw_count < args->draws_cap) {
                args->draws_out[info_out->draw_count++] = stroke;
            } 
        }   
    }

    return SprawlResult_OK;
}

SprawlResult render_cache_prepare(sprawl_render_cache *rc, 
                                  sprawl_board *b, 
                                  const sprawl_render_frame_args *args,
                                  sprawl_render_frame_info *info_out) {
    CHECK(rc != NULL);
    CHECK(b != NULL);
    CHECK(args != NULL);
    CHECK(info_out != NULL);
    if (args->visible_count > 0) CHECK(args->visible_chunks != NULL);
    if (args->draws_cap > 0) CHECK(args->draws_out != NULL);
    if (!camera_validate(args->camera)) return SprawlResult_Invalid;
    memset(info_out, 0, sizeof(sprawl_render_frame_info));

    // first-frame (or device reinit) setup
    if (!rc->has_gpu_gen || rc->last_seen_generation != args->renderer_gen) {
        rc->has_gpu_gen = true;
        rc->last_seen_generation = args->renderer_gen;
        rc->hand = 0;

        for (u32 i = 0; i < rc->slot_count; i++)         {
            rc->slots[i].occupied = false; 
            rc->slots[i].referenced = false;
            rc->slots[i].used_frame = 0;
        }
        for (u32 i = 0; i < rc->bucket_count; i++)       rc->buckets[i].value = UINT32_MAX;
        for (u32 i = 0; i < rc->preview_slot_count; i++) rc->preview_slots[i].chunk_index = UINT32_MAX;
    }

    rc->frame_id++;
    u32 slots_used_this_frame = 0;
    u64 bytes_uploaded = 0;
    bool claimed = false;
   
    // resume in-flight fetches
    SprawlResult r = SprawlResult_OK;
    // retry pending fetches
    if (rc->doc_fetch_state != RCDocFetch_None) {
        sprawl_point chunk_points[CHUNK_POINTS_MAX];
        u32 stored_count;
        r = step_doc_fetch(rc, b, chunk_points, &stored_count);
        if (r == SprawlResult_Pending) {
            info_out->pending = true;
        } else if (r != SprawlResult_OK) {
            return r;
        } else if (bucket_lookup(rc, rc->fetch_ref) == UINT32_MAX) {
            if (!claimed && rc->slots[rc->hand].occupied) {
                claim_visible(rc, args, 0, &slots_used_this_frame);
                claimed = true;
            }
            if (slots_used_this_frame < rc->slot_count) {
                if (bytes_uploaded + stored_count * sizeof(sprawl_point) > args->upload_budget_bytes) {
                    // byte budget exceeded
                    info_out->pending = true;
                } else {
                    u32 slot_idx;
                    if (!evict_and_upload(rc, chunk_points, stored_count, false, &slot_idx)) {
                        info_out->pending = true;
                    } else {
                        bytes_uploaded += stored_count * sizeof(sprawl_point);
                    }
                }
            }
        }
    }

    // compute the committed draw budget (preview chunks are prioritized for UX)

    
    u32 preview_points = 0;
    u32 preview_chunks = 0;
    bool gesture_visible = args->gesture != NULL && board_draw_gesture_visible(args->gesture, &preview_points, &preview_chunks);
    if (!gesture_visible) {
        CHECK(!rc->preview_fetching);
        rc->has_preview = false;
    }
    u32 preview_cap = (rc->preview_slot_count < args->draws_cap) ? rc->preview_slot_count : args->draws_cap;
    u32 preview_reserved_chunks = (preview_chunks <= preview_cap) ? preview_chunks : preview_cap;

    u32 commit_cap = args->draws_cap - preview_reserved_chunks;
    r = prepare_committed(rc, b, args, commit_cap, slots_used_this_frame, claimed, info_out, &bytes_uploaded);
    if (r != SprawlResult_OK) return r;

    if (gesture_visible) {
        r = prepare_preview(rc, b, args, preview_chunks, preview_cap, info_out);
        if (r != SprawlResult_OK) return r;
    }

    return SprawlResult_OK;
}

void render_cache_drop_pending(sprawl_render_cache *rc, sprawl_board *b) {
    CHECK(rc != NULL);
    CHECK(b != NULL);
    if (rc->doc_fetch_state == RCDocFetch_Stroke || rc->doc_fetch_state == RCDocFetch_Chunk) {
        CHECK(b->d->step == DocStep_StrokeGet || b->d->step == DocStep_PointsGet);
        doc_op_end(b->d, SprawlResult_OK);
        rc->doc_fetch_state = RCDocFetch_None;
    } 
    if (rc->preview_fetching) {
        CHECK(b->sc != NULL && b->sc->step == ScratchStep_Get);
        cache_unpin_all(b->sc->c);
        b->sc->step = ScratchStep_None;
        rc->preview_fetching = false;
    }
}

static const f32 SRGB8_TO_LINEAR_F32[256] = {
    0.00000000f, 0.00030353f, 0.00060705f, 0.00091058f, 0.00121411f, 0.00151763f, 0.00182116f, 0.00212469f,
    0.00242822f, 0.00273174f, 0.00303527f, 0.00334654f, 0.00367651f, 0.00402472f, 0.00439144f, 0.00477695f,
    0.00518152f, 0.00560539f, 0.00604883f, 0.00651209f, 0.00699541f, 0.00749903f, 0.00802319f, 0.00856813f,
    0.00913406f, 0.00972122f, 0.01032982f, 0.01096009f, 0.01161225f, 0.01228649f, 0.01298303f, 0.01370208f,
    0.01444384f, 0.01520851f, 0.01599629f, 0.01680738f, 0.01764195f, 0.01850022f, 0.01938236f, 0.02028856f,
    0.02121901f, 0.02217388f, 0.02315337f, 0.02415763f, 0.02518686f, 0.02624122f, 0.02732089f, 0.02842604f,
    0.02955683f, 0.03071344f, 0.03189603f, 0.03310477f, 0.03433981f, 0.03560131f, 0.03688945f, 0.03820437f,
    0.03954624f, 0.04091520f, 0.04231141f, 0.04373503f, 0.04518620f, 0.04666509f, 0.04817182f, 0.04970657f,
    0.05126946f, 0.05286065f, 0.05448028f, 0.05612849f, 0.05780543f, 0.05951124f, 0.06124605f, 0.06301002f,
    0.06480327f, 0.06662594f, 0.06847817f, 0.07036010f, 0.07227185f, 0.07421357f, 0.07618538f, 0.07818742f,
    0.08021982f, 0.08228271f, 0.08437621f, 0.08650046f, 0.08865559f, 0.09084171f, 0.09305896f, 0.09530747f,
    0.09758735f, 0.09989873f, 0.10224173f, 0.10461648f, 0.10702310f, 0.10946171f, 0.11193243f, 0.11443537f,
    0.11697067f, 0.11953843f, 0.12213877f, 0.12477182f, 0.12743768f, 0.13013648f, 0.13286832f, 0.13563333f,
    0.13843162f, 0.14126329f, 0.14412847f, 0.14702727f, 0.14995979f, 0.15292615f, 0.15592646f, 0.15896084f,
    0.16202938f, 0.16513219f, 0.16826940f, 0.17144110f, 0.17464740f, 0.17788842f, 0.18116424f, 0.18447499f,
    0.18782077f, 0.19120168f, 0.19461783f, 0.19806932f, 0.20155625f, 0.20507874f, 0.20863687f, 0.21223076f,
    0.21586050f, 0.21952620f, 0.22322796f, 0.22696587f, 0.23074005f, 0.23455058f, 0.23839757f, 0.24228112f,
    0.24620133f, 0.25015828f, 0.25415209f, 0.25818285f, 0.26225066f, 0.26635560f, 0.27049779f, 0.27467731f,
    0.27889426f, 0.28314874f, 0.28744084f, 0.29177065f, 0.29613827f, 0.30054379f, 0.30498731f, 0.30946892f,
    0.31398871f, 0.31854678f, 0.32314321f, 0.32777810f, 0.33245154f, 0.33716362f, 0.34191442f, 0.34670406f,
    0.35153260f, 0.35640014f, 0.36130678f, 0.36625260f, 0.37123768f, 0.37626212f, 0.38132601f, 0.38642943f,
    0.39157248f, 0.39675523f, 0.40197778f, 0.40724021f, 0.41254261f, 0.41788507f, 0.42326767f, 0.42869050f,
    0.43415364f, 0.43965717f, 0.44520119f, 0.45078578f, 0.45641102f, 0.46207700f, 0.46778380f, 0.47353150f,
    0.47932018f, 0.48514994f, 0.49102085f, 0.49693300f, 0.50288646f, 0.50888132f, 0.51491767f, 0.52099557f,
    0.52711513f, 0.53327640f, 0.53947949f, 0.54572446f, 0.55201140f, 0.55834039f, 0.56471151f, 0.57112483f,
    0.57758044f, 0.58407842f, 0.59061884f, 0.59720179f, 0.60382734f, 0.61049557f, 0.61720656f, 0.62396039f,
    0.63075714f, 0.63759687f, 0.64447968f, 0.65140564f, 0.65837482f, 0.66538730f, 0.67244316f, 0.67954247f,
    0.68668531f, 0.69387176f, 0.70110189f, 0.70837578f, 0.71569350f, 0.72305513f, 0.73046074f, 0.73791041f,
    0.74540421f, 0.75294222f, 0.76052450f, 0.76815115f, 0.77582222f, 0.78353779f, 0.79129794f, 0.79910274f,
    0.80695226f, 0.81484657f, 0.82278575f, 0.83076988f, 0.83879901f, 0.84687323f, 0.85499261f, 0.86315721f,
    0.87136712f, 0.87962240f, 0.88792312f, 0.89626935f, 0.90466117f, 0.91309865f, 0.92158186f, 0.93011086f,
    0.93868573f, 0.94730654f, 0.95597335f, 0.96468625f, 0.97344529f, 0.98225055f, 0.99110210f, 1.00000000f
};

void srgb_to_linear(u32 srgb, f32 linear_out[4]) {
    CHECK(linear_out != NULL);
    u8 r = (u8)((srgb >> 24) & 0xFF);
    u8 g = (u8)((srgb >> 16) & 0xFF);
    u8 b = (u8)((srgb >> 8) & 0xFF);
    u8 a = (u8)((srgb) & 0xFF);

    linear_out[0] = SRGB8_TO_LINEAR_F32[r];
    linear_out[1] = SRGB8_TO_LINEAR_F32[g];
    linear_out[2] = SRGB8_TO_LINEAR_F32[b];
    linear_out[3] = (f32)a * (1.0f / 255.0f);
}
