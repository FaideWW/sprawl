#include "board.h"
#include "btree.h"
#include "bytes.h"
#include "doc.h"
#include "profile.h"
#include "result.h"
#include "scratch.h"
#include "sprawl_types.h"
#include "store.h"
#include "tile_math.h"
#include <float.h>
#include <stdint.h>
#include <string.h>

#define U64_SIGNBIAS 0x8000000000000000ULL

typedef struct {
    f32 x;
    f32 y;
} vec2f;

void board_tables(sprawl_table tables[BOARD_TABLE_COUNT]) {
    // [0..5] are DocTables
    doc_tables(tables, STROKE_RECORD_SIZE_BYTES, CHUNK_SIZE_BYTES);
    // 6 is BoardTable_Spatial 
    tables[BoardTable_Spatial].id = BoardTable_Spatial + 1;
    tables[BoardTable_Spatial].key_size = SPATIAL_KEY_SIZE_BYTES;
    tables[BoardTable_Spatial].value_size = SPATIAL_VALUE_SIZE_BYTES;
}

void board_scratch_tables(sprawl_table tables[SCRATCH_TABLE_COUNT]) {
    tables[ScratchTable_GestureChunks].id = ScratchTable_GestureChunks + 1;
    tables[ScratchTable_GestureChunks].key_size = GESTURE_CHUNK_KEY_SIZE_BYTES;
    tables[ScratchTable_GestureChunks].value_size = CHUNK_SIZE_BYTES;

}

void board_init(sprawl_board *b, sprawl_doc *doc, sprawl_scratch *scratch) {
    b->d = doc;
    b->sc = scratch;
}

u32 board_chunk_count(u32 point_count) {
    CHECK(point_count >= 1);
    u32 total_segments = (point_count == 1) ? 1 : (point_count - 1);
    u32 chunk_count = total_segments / CHUNK_SEGMENTS_MAX;
    return (total_segments % CHUNK_SEGMENTS_MAX == 0) ? chunk_count : chunk_count + 1;
}

u32 board_chunk_points_count(u32 point_count, u32 chunk_index) {
    CHECK(point_count >= 1);
    u32 chunks = board_chunk_count(point_count);
    CHECK(chunk_index < chunks);
    u32 total_segments = (point_count == 1) ? 1 : (point_count - 1);
    u32 s0 = chunk_index * CHUNK_SEGMENTS_MAX;
    u32 seg_count = total_segments - s0;
    if (seg_count > CHUNK_SEGMENTS_MAX) seg_count = CHUNK_SEGMENTS_MAX;
    return seg_count + 3;
}

static u32 board_chunk_slice(const sprawl_point *points, u32 point_count, u32 chunk_index, sprawl_point *out_points) {
    CHECK(point_count >= 1);
    memset(out_points, 0, CHUNK_SIZE_BYTES);

    if (point_count == 1) {
        for (u32 i = 0; i < 4; i++) {
            out_points[i].x = points[0].x;
            out_points[i].y = points[0].y;
            out_points[i].p = points[0].p;
        }
        return 4;
    }

    u32 chunk_count = board_chunk_count(point_count);
    u32 stored_count = board_chunk_points_count(point_count, chunk_index);
    u32 seg_count = stored_count - 3;
    u32 s0 = chunk_index * CHUNK_SEGMENTS_MAX;

    u32 ghost_start = 0;
    if (chunk_index > 0) {
        ghost_start = s0 - 1;
    }
    out_points[0].x = points[ghost_start].x;
    out_points[0].y = points[ghost_start].y;
    out_points[0].p = points[ghost_start].p;

    u32 out_idx = 1;
    for (u32 i = 0; i <= seg_count; i++) {
        out_points[out_idx].x = points[s0 + i].x;
        out_points[out_idx].y = points[s0 + i].y;
        out_points[out_idx].p = points[s0 + i].p;

        out_idx++;
    }

    u32 ghost_end = s0 + seg_count;
    if (chunk_index < chunk_count - 1) {
        ghost_end++;
    }
    out_points[out_idx].x = points[ghost_end].x;
    out_points[out_idx].y = points[ghost_end].y;
    out_points[out_idx].p = points[ghost_end].p;
    out_idx++;

    CHECK(out_idx == stored_count);
    return stored_count;
}

static inline vec2f v2_add(vec2f a, vec2f b) {
    vec2f out;
    out.x = a.x + b.x; 
    out.y = a.y + b.y;
    return out;
}

static inline vec2f v2_sub(vec2f a, vec2f b) {
    vec2f out;
    out.x = a.x - b.x; 
    out.y = a.y - b.y;
    return out;
}

static inline vec2f v2_mul(vec2f a, f32 b) {
    vec2f out;
    out.x = a.x * b; 
    out.y = a.y * b;
    return out;
}

static inline vec2f v2_div(vec2f a, f32 b) {
    vec2f out;
    out.x = a.x / b; 
    out.y = a.y / b;
    return out;
}

static inline f32 v2_length(vec2f a) {
    return __builtin_sqrtf(a.x * a.x + a.y * a.y);
}

static f32 knot(vec2f a, vec2f b, f32 fallback) {
    f32 d = __builtin_sqrtf(v2_length(v2_sub(b, a)));
    if (d < 1e-4f) {
        return fallback;
    }
    return d;
}

static bool view_bounds_validate(const sprawl_view_bounds bounds) {
    if (!__builtin_isfinite(bounds.min_x) || !__builtin_isfinite(bounds.max_x) || bounds.max_x < bounds.min_x) return false;
    if (!__builtin_isfinite(bounds.min_y) || !__builtin_isfinite(bounds.max_y) || bounds.max_y < bounds.min_y) return false;
    return true;
}

static bool bounds_validate(const sprawl_bounds bounds) {
    if (!__builtin_isfinite(bounds.min_x) || !__builtin_isfinite(bounds.max_x) || bounds.max_x < bounds.min_x) return false;
    if (!__builtin_isfinite(bounds.min_y) || !__builtin_isfinite(bounds.max_y) || bounds.max_y < bounds.min_y) return false;
    return true;
}

static bool board_chunk_bounds(const sprawl_point *chunk_points, u32 stored_count, f32 radius, sprawl_bounds *bounds_out) {
    CHECK(__builtin_isfinite(radius) && radius >= 0.0f);
    CHECK(stored_count >= 4);
    f32 min_x = FLT_MAX;
    f32 min_y = FLT_MAX;
    f32 max_x = -FLT_MAX;
    f32 max_y = -FLT_MAX;

    for (u32 i = 0; i < stored_count - 3; i++) {
        vec2f p0 = {chunk_points[i].x, chunk_points[i].y};
        vec2f p1 = {chunk_points[i+1].x, chunk_points[i+1].y};
        vec2f p2 = {chunk_points[i+2].x, chunk_points[i+2].y};
        vec2f p3 = {chunk_points[i+3].x, chunk_points[i+3].y};
        f32 d1 = knot(p1, p2, 1.0f);
        f32 d0 = knot(p0, p1, d1);
        f32 d2 = knot(p2, p3, d1);

        // ((p1 - p0) / d0 - (p2 - p0) / (d0 + d1) + (p2 - p1) / d1) * d1;
        vec2f m1 = v2_mul(v2_add(v2_sub(v2_div(v2_sub(p1, p0), d0), v2_div(v2_sub(p2, p0), d0+d1)), v2_div(v2_sub(p2, p1), d1)), d1);
        // ((p2 - p1) / d1 - (p3 - p1) / (d1 + d2) + (p3 - p2) / d2) * d1;
        vec2f m2 = v2_mul(v2_add(v2_sub(v2_div(v2_sub(p2, p1), d1), v2_div(v2_sub(p3, p1), d1+d2)), v2_div(v2_sub(p3, p2), d2)), d1);

        vec2f tan1 = v2_add(p1, v2_div(m1, 3));
        vec2f tan2 = v2_sub(p2, v2_div(m2, 3));

        if (!__builtin_isfinite(tan1.x) || !__builtin_isfinite(tan1.y) ||
            !__builtin_isfinite(tan2.x) || !__builtin_isfinite(tan2.y)) return false;
        if (p1.x < min_x) min_x = p1.x;
        if (p1.x > max_x) max_x = p1.x;
        if (p1.y < min_y) min_y = p1.y;
        if (p1.y > max_y) max_y = p1.y;

        if (tan1.x < min_x) min_x = tan1.x;
        if (tan1.x > max_x) max_x = tan1.x;
        if (tan1.y < min_y) min_y = tan1.y;
        if (tan1.y > max_y) max_y = tan1.y;

        if (tan2.x < min_x) min_x = tan2.x;
        if (tan2.x > max_x) max_x = tan2.x;
        if (tan2.y < min_y) min_y = tan2.y;
        if (tan2.y > max_y) max_y = tan2.y;

        if (p2.x < min_x) min_x = p2.x;
        if (p2.x > max_x) max_x = p2.x;
        if (p2.y < min_y) min_y = p2.y;
        if (p2.y > max_y) max_y = p2.y;
    }

    bounds_out->min_x = min_x - radius;
    bounds_out->max_x = max_x + radius;
    bounds_out->min_y = min_y - radius;
    bounds_out->max_y = max_y + radius;

    if (!bounds_validate(*bounds_out)) return false;

    return true;
}

static bool stroke_record_validate(const sprawl_stroke_record *rec) {
    if (rec->anchor.scale_l < -64 || rec->anchor.scale_l > 64) return false;
    if (!__builtin_isfinite(rec->radius) || rec->radius < 0.0f) return false;
    if (!bounds_validate(rec->bounds)) return false;
    if (rec->point_count < 1) return false;
    return true;
}

static bool point_validate(const sprawl_point p) {
    if (!__builtin_isfinite(p.x)) return false;
    if (!__builtin_isfinite(p.y)) return false;
    if (!__builtin_isfinite(p.p) || p.p < 0.0f || p.p > 1.0f) return false;
    return true;
}

static bool chunk_validate(u32 point_count, u32 chunk_index, const sprawl_point *chunk_points, u32 stored_count) {
    for (u32 i = 0; i < stored_count; i++) {
        if (!point_validate(chunk_points[i])) return false;
    }

    if (chunk_index == 0) {
        sprawl_point p0 = chunk_points[0];
        sprawl_point p1 = chunk_points[1];
        if (p0.x != p1.x || p0.y != p1.y || p0.p != p1.p) return false;
    } 
    if (chunk_index == board_chunk_count(point_count) - 1) {
        sprawl_point p0 = chunk_points[stored_count - 2];
        sprawl_point p1 = chunk_points[stored_count - 1];
        if (p0.x != p1.x || p0.y != p1.y || p0.p != p1.p) return false;
    }

    if (point_count == 1) {
        sprawl_point p0 = chunk_points[0];
        sprawl_point p1 = chunk_points[1];
        sprawl_point p2 = chunk_points[2];
        sprawl_point p3 = chunk_points[3];
        if (p0.x != p1.x || p0.y != p1.y || p0.p != p1.p) return false;
        if (p0.x != p2.x || p0.y != p2.y || p0.p != p2.p) return false;
        if (p0.x != p3.x || p0.y != p3.y || p0.p != p3.p) return false;
    }

    return true;
}

void board_spatial_value_put(u8 out[SPATIAL_VALUE_SIZE_BYTES], sprawl_bounds v) {
    put_f32le(out, v.min_x);
    put_f32le(out+4, v.max_x);
    put_f32le(out+8, v.min_y);
    put_f32le(out+12, v.max_y);
}

sprawl_bounds board_spatial_value_get(const u8 value_bytes[SPATIAL_VALUE_SIZE_BYTES]) {
    sprawl_bounds bounds;
    bounds.min_x = get_f32le(value_bytes);
    bounds.max_x = get_f32le(value_bytes+4);
    bounds.min_y = get_f32le(value_bytes+8);
    bounds.max_y = get_f32le(value_bytes+12);
    return bounds;
}

int chunk_ref_compare(sprawl_chunk_ref ref1, sprawl_chunk_ref ref2) {
    if (ref1.stroke_id.hlc < ref2.stroke_id.hlc) return -1;
    if (ref1.stroke_id.hlc > ref2.stroke_id.hlc) return 1;
    if (ref1.stroke_id.writer < ref2.stroke_id.writer) return -1;
    if (ref1.stroke_id.writer > ref2.stroke_id.writer) return 1;
    if (ref1.chunk_index < ref2.chunk_index) return -1;
    if (ref1.chunk_index > ref2.chunk_index) return 1;
    return 0;
}

SprawlResult board_stroke_begin(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec) {
    if (id.hlc == 0 || id.writer == 0) return SprawlResult_Invalid;

    bool valid = stroke_record_validate(rec);
    if (!valid) return SprawlResult_Invalid;

    uint8_t data[STROKE_RECORD_SIZE_BYTES];
    data[SR_OFFSET_SCALEL] = (u8)rec->anchor.scale_l;
    put_u64le(data + SR_OFFSET_TILEX, rec->anchor.tile_x.lo);
    put_u64le(data + SR_OFFSET_TILEX + 8, (u64)rec->anchor.tile_x.hi);
    put_u64le(data + SR_OFFSET_TILEY, rec->anchor.tile_y.lo);
    put_u64le(data + SR_OFFSET_TILEY + 8, (u64)rec->anchor.tile_y.hi);
    put_u32le(data + SR_OFFSET_COLOR, rec->color);
    put_f32le(data + SR_OFFSET_RADIUS, rec->radius);
    board_spatial_value_put(data + SR_OFFSET_BOUNDS, rec->bounds);
    put_u32le(data + SR_OFFSET_POINTCOUNT, rec->point_count);

    return doc_stroke_create(b->d, id, data);
}

// for a given chunk bounds, find the smallest k such that a tile of 
// size 2^k is at least as wide as the chunk's longer bounding box edge.
static u32 chunk_bounds_k(sprawl_bounds chunk_bounds) {
    f64 span_x = (f64)chunk_bounds.max_x - (f64)chunk_bounds.min_x;
    f64 span_y = (f64)chunk_bounds.max_y - (f64)chunk_bounds.min_y;
    f64 w = span_x > span_y ? span_x : span_y;

    // prevent k from being negative; a chunk's bounds should never shrink its 
    // tile size below the stroke's anchor level
    if (w <= 1.0) return 0;

    return (u32)f64_ceil_log2(w);
}

typedef struct {
    u32 cell_count;
    sprawl_tile cells[2];
    f32 rel_min[2];
    f32 rel_max[2];
} sprawl_spatial_axis;


// Computes the spatial axis of a tile-relative span v [min_v, max_v] for level k. 
// The spatial axis is the G-relative position of v: its origin cell index cells[0] and the 
// cell-relative position of the span [rel_min[0], rel_max[0]]. If the span overflows into 
// a second cell, the axis's cell_count will be 2 instead of 1, cells[1] will index the second 
// cell, and rel_min[1]/rel_max[1] will represent the span's position relative to cells[1].
// The spatial axis is written to axis_out.
// Returns false if the span is invalid (overflows 2^128), true otherwise.
static bool spatial_axis(sprawl_tile tile, f32 min_v, f32 max_v, u32 k, sprawl_spatial_axis *axis_out) {
    i192 tile192 = i192_from_tile(tile);
    f64 frac0, frac1;
    // extract (integer_floor, float_fraction) from min_v and max_v
    i192 i0 = i192_from_f64((f64)min_v, &frac0);
    i192 i1 = i192_from_f64((f64)max_v, &frac1);

    // anchor-relative cell = tile + floor(v)
    i192 s0 = i192_add(tile192, i0);
    i192 s1 = i192_add(tile192, i1);
   
    // G-relative cell = anchor_cell * 2^(-k)
    i192 c0_192 = i192_ashr(s0, k);
    i192 c1_192 = i192_ashr(s1, k);
  
    // if either axis overflows i128, we have an invalid span
    if (!i192_fits_i128(c0_192) || !i192_fits_i128(c1_192)) {
        return false;
    }

    axis_out->cells[0].lo = c0_192.w[0];
    axis_out->cells[0].hi = (i64)c0_192.w[1];
    axis_out->cells[1].lo = c1_192.w[0];
    axis_out->cells[1].hi = (i64)c1_192.w[1];
    u32 cell_span = (axis_out->cells[0].lo == axis_out->cells[1].lo && axis_out->cells[0].hi == axis_out->cells[1].hi) ? 0 : 1;

    // cell-local bounds for c0:
    f64 pos0 = i192_rem_div_2k(s0, k, frac0);
    f64 pos1 = i192_rem_div_2k(s1, k, frac1);

    axis_out->rel_min[0] = (f32)pos0;
    axis_out->rel_max[0] = (f32)(pos1 + (f64)cell_span);

    // local bounds for c1, if applicable (c0 - 1.0)
    if (cell_span == 1) {
        axis_out->rel_min[1] = (f32)(pos0 - 1.0);
        if (axis_out->rel_min[1] >= 0.0f) {
            // nudge to < 0 if our rounding hit 0 or +epsilon
            axis_out->rel_min[1] = -FLT_MIN; 
        }
        axis_out->rel_max[1] = (f32)pos1;
    }

    axis_out->cell_count = 1+ cell_span;

    return true;
}

void board_spatial_key_put(u8 out[SPATIAL_KEY_SIZE_BYTES], sprawl_spatial_key key) {
    put_u16be(out, (u16)key.level ^ 0x8000u);
    put_u64be(out + SPK_OFFSET_CELLY, (u64)key.cell_y.hi ^ U64_SIGNBIAS);
    put_u64be(out + SPK_OFFSET_CELLY + 8, key.cell_y.lo);
    put_u64be(out + SPK_OFFSET_CELLX, (u64)key.cell_x.hi ^ U64_SIGNBIAS);
    put_u64be(out + SPK_OFFSET_CELLX + 8, key.cell_x.lo);
    doc_id_key_put(out + SPK_OFFSET_STROKEID, key.stroke_id);
    put_u32be(out + SPK_OFFSET_CHUNKIDX, key.chunk_index);
}

sprawl_spatial_key board_spatial_key_get(const u8 key_bytes[SPATIAL_KEY_SIZE_BYTES]) {
    sprawl_spatial_key key;
    key.level = (i16)(get_u16be(key_bytes) ^ 0x8000u);
    key.cell_y.hi = (i64)(get_u64be(key_bytes + SPK_OFFSET_CELLY) ^ U64_SIGNBIAS);
    key.cell_y.lo = get_u64be(key_bytes + SPK_OFFSET_CELLY + 8);
    key.cell_x.hi = (i64)(get_u64be(key_bytes + SPK_OFFSET_CELLX) ^ U64_SIGNBIAS);
    key.cell_x.lo = get_u64be(key_bytes + SPK_OFFSET_CELLX + 8);
    key.stroke_id = doc_id_key_get(key_bytes + SPK_OFFSET_STROKEID);
    key.chunk_index = get_u32be(key_bytes + SPK_OFFSET_CHUNKIDX);
    return key;
}

SprawlResult board_stroke_chunk(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec, u32 chunk_index, const sprawl_point *chunk_points, u32 stored_count) {
    if (id.hlc == 0 || id.writer == 0) return SprawlResult_Invalid;
    if (!stroke_record_validate(rec)) return SprawlResult_Invalid;
    if (chunk_index >= board_chunk_count(rec->point_count)) return SprawlResult_Invalid;
    if (stored_count != board_chunk_points_count(rec->point_count, chunk_index)) return SprawlResult_Invalid;
    if (!chunk_validate(rec->point_count, chunk_index, chunk_points, stored_count)) return SprawlResult_Invalid;

    sprawl_bounds chunk_bounds; 
    if (!board_chunk_bounds(chunk_points, stored_count, rec->radius, &chunk_bounds)) return SprawlResult_Invalid;
    if (chunk_bounds.min_x < rec->bounds.min_x || chunk_bounds.max_x > rec->bounds.max_x || 
        chunk_bounds.min_y < rec->bounds.min_y || chunk_bounds.max_y > rec->bounds.max_y) return SprawlResult_Invalid;

    u32 k = chunk_bounds_k(chunk_bounds);

    // G = L - k
    i16 level = (i16)rec->anchor.scale_l - (i16)k;

    sprawl_spatial_axis spatial_x, spatial_y;
    if (!spatial_axis(rec->anchor.tile_x, chunk_bounds.min_x, chunk_bounds.max_x, k, &spatial_x)) return SprawlResult_Invalid;
    if (!spatial_axis(rec->anchor.tile_y, chunk_bounds.min_y, chunk_bounds.max_y, k, &spatial_y)) return SprawlResult_Invalid;

    u8 spatial_keys[4*SPATIAL_KEY_SIZE_BYTES] = {0};
    u8 spatial_values[4*SPATIAL_VALUE_SIZE_BYTES] = {0};
    u32 entry_count = 0;

    for (u32 iy = 0; iy < spatial_y.cell_count; iy++) {
        for (u32 ix = 0; ix < spatial_x.cell_count; ix++) {
            u8 *key = spatial_keys + (entry_count * SPATIAL_KEY_SIZE_BYTES);
            u8 *value = spatial_values + (entry_count * SPATIAL_VALUE_SIZE_BYTES);

            sprawl_spatial_key sk = {
                level, 
                spatial_y.cells[iy], 
                spatial_x.cells[ix], 
                id, 
                chunk_index,
            };
            board_spatial_key_put(key, sk);

            sprawl_bounds sb = {
                spatial_x.rel_min[ix], spatial_x.rel_max[ix],
                spatial_y.rel_min[iy], spatial_y.rel_max[iy],
            };
            board_spatial_value_put(value, sb);

            entry_count++;
        }
    }

    u8 data[CHUNK_SIZE_BYTES] = {0};
    for (u32 i = 0; i < stored_count; i++) {
        put_f32le(data + (i * sizeof(sprawl_point)), chunk_points[i].x);
        put_f32le(data + (i * sizeof(sprawl_point)) + 4, chunk_points[i].y);
        put_f32le(data + (i * sizeof(sprawl_point)) + 8, chunk_points[i].p);
    }

    sprawl_tree *spatial = &b->d->s->trees[BoardTable_Spatial];

    // reserve/prepare
    u32 total_reserve = RESERVE_STROKE_CHUNK;
    SprawlResult r = doc_op_begin(b->d, BoardStep_StrokeChunk, total_reserve);
    if (r == SprawlResult_OK) {
        r = result_fold(r, freelist_prepare(&b->d->s->f, total_reserve));
        r = result_fold(r, btree_insert_batch_prepare(b->d->s->c, spatial, spatial_keys, entry_count));
        r = result_fold(r, doc_points_put_prepare(b->d, id, chunk_index));
    }
    if (r != SprawlResult_OK) return doc_op_end(b->d, r);

    // apply
    sprawl_alloc alloc = store_alloc(b->d->s);
    for (u32 i = 0; i < entry_count; i++) {
        btree_insert_apply(b->d->s->c, &alloc, spatial, 
                           spatial_keys + (i * SPATIAL_KEY_SIZE_BYTES), 
                           spatial_values + (i * SPATIAL_VALUE_SIZE_BYTES));
    }

    doc_points_put_apply(b->d, id, chunk_index, data);

    return doc_op_end(b->d, r);
}

SprawlResult board_stroke_finish(sprawl_board *b, sprawl_id id, sprawl_dot *dot_out) {
    CHECK(id.hlc != 0 && id.writer != 0);
    return doc_stroke_add_dot(b->d, id, dot_out);
}

SprawlResult board_stroke_get(sprawl_board *b, sprawl_id id, sprawl_stroke_record *rec_out, bool *found_out) {
    u8 data[STROKE_RECORD_SIZE_BYTES];
    SprawlResult r = doc_stroke_get(b->d, id, data, found_out);
    if (r != SprawlResult_OK) return r;

    if (*found_out) {
        rec_out->anchor.scale_l = (i8)data[SR_OFFSET_SCALEL]; 
        rec_out->anchor.tile_x.lo = get_u64le(data + SR_OFFSET_TILEX);
        rec_out->anchor.tile_x.hi = (i64)get_u64le(data + SR_OFFSET_TILEX + 8);
        rec_out->anchor.tile_y.lo = get_u64le(data + SR_OFFSET_TILEY);
        rec_out->anchor.tile_y.hi = (i64)get_u64le(data + SR_OFFSET_TILEY + 8);
        rec_out->color = get_u32le(data + SR_OFFSET_COLOR);
        rec_out->radius = get_f32le(data + SR_OFFSET_RADIUS);
        rec_out->bounds = board_spatial_value_get(data + SR_OFFSET_BOUNDS);
        rec_out->point_count = get_u32le(data + SR_OFFSET_POINTCOUNT);

        if (!stroke_record_validate(rec_out)) return SprawlResult_Corrupt;
    }

    return SprawlResult_OK;
}

SprawlResult board_chunk_get(sprawl_board *b, sprawl_id id, u32 point_count, u32 chunk_index, sprawl_point *points_out, u32 *stored_count_out, bool *found_out) {
    CHECK(point_count >= 1 && chunk_index < board_chunk_count(point_count));
    u8 data[CHUNK_SIZE_BYTES];
    SprawlResult r = doc_points_get(b->d, id, chunk_index, data, found_out);
    if (r != SprawlResult_OK) return r;

    if (*found_out) {
        *stored_count_out = board_chunk_points_count(point_count, chunk_index);
        u32 chunk_tail = *stored_count_out * (u32)sizeof(sprawl_point);
        for (u32 i = chunk_tail; i < CHUNK_SIZE_BYTES; i++) {
            if (data[i] != 0) return SprawlResult_Corrupt;
        }

        for (u32 i = 0; i < *stored_count_out; i++) {
            u8 *p = data + (i * sizeof(sprawl_point));
            points_out[i].x = get_f32le(p);
            points_out[i].y = get_f32le(p + 4);
            points_out[i].p = get_f32le(p + 8);
        }

        if (!chunk_validate(point_count, chunk_index, points_out, *stored_count_out)) return SprawlResult_Corrupt;
    }

    return SprawlResult_OK;
}

static sprawl_bounds bounds_merge(sprawl_bounds a, sprawl_bounds b) {
    return (sprawl_bounds){
        .min_x = (a.min_x > b.min_x) ? b.min_x : a.min_x,
        .max_x = (a.max_x < b.max_x) ? b.max_x : a.max_x,
        .min_y = (a.min_y > b.min_y) ? b.min_y : a.min_y,
        .max_y = (a.max_y < b.max_y) ? b.max_y : a.max_y,
    };
}

SprawlResult board_draw_init(sprawl_board *b, sprawl_draw_op *op, u64 now_ms, sprawl_anchor anchor, u32 color, f32 radius, const sprawl_point *points, u32 point_count) {
    if (anchor.scale_l < -64 || anchor.scale_l > 64) return SprawlResult_Invalid;
    if (!__builtin_isfinite(radius) || radius < 0.0f) return SprawlResult_Invalid;
    if (point_count < 1) return SprawlResult_Invalid;
    if (points == NULL) return SprawlResult_Invalid;
    for (u32 i = 0; i < point_count; i++) {
        if (!point_validate(points[i])) return SprawlResult_Invalid;
    }

    sprawl_bounds rec_bounds = {
        .min_x = FLT_MAX,
        .max_x = -FLT_MAX,
        .min_y = FLT_MAX,
        .max_y = -FLT_MAX,
    };

    for (u32 i = 0; i < board_chunk_count(point_count); i++) {
        sprawl_point chunk_points[CHUNK_POINTS_MAX];
        u32 stored_count = board_chunk_slice(points, point_count, i, chunk_points);
        
        sprawl_bounds chunk_bounds;
        if (!board_chunk_bounds(chunk_points, stored_count, radius, &chunk_bounds)) return SprawlResult_Invalid;
        sprawl_spatial_axis axis;
        u32 k = chunk_bounds_k(chunk_bounds);
        if (!spatial_axis(anchor.tile_x, chunk_bounds.min_x, chunk_bounds.max_x, k, &axis)) return SprawlResult_Invalid;
        if (!spatial_axis(anchor.tile_y, chunk_bounds.min_y, chunk_bounds.max_y, k, &axis)) return SprawlResult_Invalid;
       
        rec_bounds = bounds_merge(rec_bounds, chunk_bounds);
    }

    if (!bounds_validate(rec_bounds)) return SprawlResult_Invalid;


    op->state = BoardDrawOpState_Ready;
    op->id = doc_id_issue(b->d, now_ms);
    op->rec = (sprawl_stroke_record){
        .anchor = anchor,
        .bounds = rec_bounds,
        .color = color,
        .point_count = point_count,
        .radius = radius,
    };
    op->points = points;
    op->state = BoardDrawOpState_Begin;
    op->next_chunk = 0;

    return SprawlResult_OK;
}

SprawlResult board_draw_step(sprawl_board *b, sprawl_draw_op *op) {
    CHECK(op->state >= BoardDrawOpState_Begin && op->state < BoardDrawOpState_Done);
    SprawlResult r = SprawlResult_OK;
    while (op->state != BoardDrawOpState_Done) {
        if (op->state == BoardDrawOpState_Begin) {
            r = board_stroke_begin(b, op->id, &op->rec);
            if (r != SprawlResult_OK) return r;
            op->state = BoardDrawOpState_Chunks;
        }
        if (op->state == BoardDrawOpState_Chunks) {
            sprawl_point chunk_points[CHUNK_POINTS_MAX];
            board_chunk_slice(op->points, op->rec.point_count, op->next_chunk, chunk_points);
            r = board_stroke_chunk(b, op->id, &op->rec, op->next_chunk, chunk_points, board_chunk_points_count(op->rec.point_count, op->next_chunk));
            if (r != SprawlResult_OK) return r;

            op->next_chunk++;
            if (op->next_chunk == board_chunk_count(op->rec.point_count)) op->state = BoardDrawOpState_Finish;
        }
        if (op->state == BoardDrawOpState_Finish) {
            r = board_stroke_finish(b, op->id, &op->dot);
            if (r != SprawlResult_OK) return r;
            op->state = BoardDrawOpState_Done;
        };
    }

    return r;
}

SprawlResult board_view_query_init(sprawl_view_query *q, sprawl_view_bounds view, sprawl_chunk_ref *out, u32 cap) {
    CHECK(out != NULL && cap > 0);
    memset(q, 0, sizeof(*q));
    if (!view_bounds_validate(view)) return SprawlResult_Invalid;

    q->view = view;
    q->out = out;
    q->cap = cap;
    
    return SprawlResult_OK;
}

#define HEAPSORT_CHILDLEFT(i) (2*(i)+1)
#define HEAPSORT_CHILDRIGHT(i) (2*(i)+2)
#define HEAPSORT_PARENT(i) (((i)-1)/2)

static void ref_sort_siftdown(sprawl_chunk_ref *arr, u32 root, u32 end) {
    while (HEAPSORT_CHILDLEFT(root) < end) {
        u32 child = HEAPSORT_CHILDLEFT(root);
        if (child + 1 < end && chunk_ref_compare(arr[child], arr[child+1]) < 0) {
            child = child + 1;
        }

        if (chunk_ref_compare(arr[root], arr[child]) < 0) {
            sprawl_chunk_ref tmp = arr[root];
            arr[root] = arr[child];
            arr[child] = tmp;
            root = child;
        } else {

            return;   
        }
    }
}

static void ref_sort(sprawl_chunk_ref *arr, u32 count) {
    if (count <= 1) return;
    // childLeft(i)  = 2i+1
    // childRight(i) = 2i+2
    // parent(i)     = floor((i-1)/2)

    // heapify
    u32 start = HEAPSORT_PARENT(count-1) + 1;

    while (start > 0) {
        start--;
        ref_sort_siftdown(arr, start, count);
    }

    // sort the heap 
    u32 end = count;
    while (end > 1) {
        end--;
        sprawl_chunk_ref tmp = arr[end];
        arr[end] = arr[0];
        arr[0] = tmp;
        ref_sort_siftdown(arr, 0, end);
    }
}

static bool key_increment(u8 *key, u32 size) {
    bool carry = false;
    for (u32 i = 0; i < size; i++) {
        u32 byte = size - 1 - i;
        carry = key[byte] == 0xFF;
        key[byte]++;
        if (!carry) return true;
    }

    return !carry;
}

static bool view_reproject(sprawl_view_query *q, sprawl_spatial_key found, sprawl_spatial_key *key_out, bool *seek_forward_out) {
    f64 scale = f64_exp2((i32)q->level);


    f64 s_min_x = q->view.min_x * scale;
    f64 s_max_x = q->view.max_x * scale;
    f64 s_min_y = q->view.min_y * scale;
    f64 s_max_y = q->view.max_y * scale;

    // if the scaled view lands outside of the new grid, skip to the next level
    if ((s_max_x < -0x1p127 || s_min_x >= 0x1p127) ||
        (s_max_y < -0x1p127 || s_min_y >= 0x1p127)) {
        if (found.level == 64) {
            return true;
        } 

        q->has_level = false;
        key_out->level = q->level + 1;
        key_out->cell_y = SPRAWL_TILE_MIN;
        key_out->cell_x = SPRAWL_TILE_MIN;
        *seek_forward_out = true;
        return false;
    } 

    if (s_min_x < -0x1p127) {
        q->qx0 = SPRAWL_TILE_MIN;
        q->q_frac_min_x = 0.0f;
    } else {
        f64 frac_min_x_f64;
        q->qx0 = tile_from_f64(s_min_x, &frac_min_x_f64);
        q->q_frac_min_x = (f32)frac_min_x_f64 - FLT_EPSILON;
    }

    if (s_max_x >= 0x1p127) {
        q->qx1 = SPRAWL_TILE_MAX;
        q->q_frac_max_x = 1.0f + FLT_EPSILON;
    } else {
        f64 frac_max_x_f64;
        q->qx1 = tile_from_f64(s_max_x, &frac_max_x_f64);
        q->q_frac_max_x = (f32)frac_max_x_f64 + FLT_EPSILON;
    }

    if (s_min_y < -0x1p127) {
        q->qy0 = SPRAWL_TILE_MIN;
        q->q_frac_min_y = 0.0f;
    } else {
        f64 frac_min_y_f64;
        q->qy0 = tile_from_f64(s_min_y, &frac_min_y_f64);
        q->q_frac_min_y = (f32)frac_min_y_f64 - FLT_EPSILON;
    }

    if (s_max_y >= 0x1p127) {
        q->qy1 = SPRAWL_TILE_MAX;
        q->q_frac_max_y = 1.0f + FLT_EPSILON;
    } else {
        f64 frac_max_y_f64;
        q->qy1 = tile_from_f64(s_max_y, &frac_max_y_f64);
        q->q_frac_max_y = (f32)frac_max_y_f64 + FLT_EPSILON;
    }
    

    return false;
}

SprawlResult board_view_query_step(sprawl_board *b, sprawl_view_query *q, u32 max_seeks, bool *done_out) {
    CHECK(max_seeks >= 1);
    CHECK(q->state == SprawlViewQueryState_Seek || q->state == SprawlViewQueryState_CheckVisible);
    sprawl_tree *spatial = &b->d->s->trees[BoardTable_Spatial];
    *done_out = false;
    bool found_out;
    u32 seeks = 0;
    while (seeks < max_seeks) {
        if (q->state == SprawlViewQueryState_Seek) {
            if (q->key_exhausted) {
                *done_out = true;
                break;
            }
            SprawlResult r = doc_op_read_begin(b->d, BoardStep_ViewSeek, RESERVE_SEEK);
            if (r != SprawlResult_OK) return r;

            // btree_seek
            u8 found_key[SPATIAL_KEY_SIZE_BYTES];
            u8 found_value[SPATIAL_VALUE_SIZE_BYTES];
            r = btree_seek(b->d->s->c, spatial, q->seek_key, found_key, found_value, &found_out); 
            r = doc_op_end(b->d, r);
            if (r != SprawlResult_OK) return r;
            seeks++;


            // if we found nothing else, we're done
            if (!found_out) {
                *done_out = true;
                q->key_exhausted = true;
                break;
            }

            // decode key and value
            sprawl_spatial_key found = board_spatial_key_get(found_key);
            sprawl_bounds found_bounds = board_spatial_value_get(found_value);
            if (found.level < -193 || found.level > 64) return SprawlResult_Corrupt;
            if (found.stroke_id.hlc == 0 || found.stroke_id.writer == 0) return SprawlResult_Corrupt;
            if (!bounds_validate(found_bounds) || 
                (found_bounds.min_x < -1.5f || found_bounds.min_x > 2.5f) ||
                (found_bounds.max_x < -1.5f || found_bounds.max_x > 2.5f) ||
                (found_bounds.min_y < -1.5f || found_bounds.min_y > 2.5f) ||
                (found_bounds.max_y < -1.5f || found_bounds.max_y > 2.5f)) return SprawlResult_Corrupt;
            if (memcmp(found_key, q->seek_key, SPATIAL_KEY_SIZE_BYTES) < 0) return SprawlResult_Corrupt;

            sprawl_spatial_key next_key = {0};
            bool seek_forward = false;
            if (!q->has_level || found.level != q->level) {
                // nothing to be found at the current level; seek to the first level with entries
                
                q->has_level = true;
                q->level = found.level;
                
                // re-project the view to the new level 
                if (view_reproject(q, found, &next_key, &seek_forward)) {
                    *done_out = true;
                    q->key_exhausted = true;
                    break;
                }
            }

            if (!seek_forward) {
                if (tile_compare(found.cell_y, q->qy0) < 0) {
                    // we are above the view; seek to the top edge

                    next_key.level = q->level;
                    next_key.cell_y = q->qy0;
                    next_key.cell_x = q->qx0;
                    seek_forward = true;
                } else if (tile_compare(found.cell_y, q->qy1) > 0) {
                    // we are below the view; seek to the next level (or return)

                    if (q->level == 64) {
                        *done_out = true;
                        q->key_exhausted = true;
                        break;
                    }
                    next_key.level = q->level + 1;
                    next_key.cell_y = SPRAWL_TILE_MIN;
                    next_key.cell_x = SPRAWL_TILE_MIN;
                    seek_forward = true;
                } else if (tile_compare(found.cell_x, q->qx0) < 0) {
                    // we are to the left of the view; seek to the left edge

                    next_key.level = q->level;
                    next_key.cell_y = found.cell_y;
                    next_key.cell_x = q->qx0;
                    seek_forward = true;
                } else if (tile_compare(found.cell_x, q->qx1) > 0) {
                    // we are to the right of the view; either seek to the next 
                    // level (if we're at the bottom edge), or seek to the left 
                    // edge of the next row

                    if (tile_eq(found.cell_y, q->qy1)) {
                        if (q->level == 64) {
                            *done_out = true;
                            q->key_exhausted = true;
                            break;
                        }
                        next_key.level = q->level + 1;
                    next_key.cell_y = SPRAWL_TILE_MIN;
                    next_key.cell_x = SPRAWL_TILE_MIN;
                        seek_forward = true;
                    } else {
                        next_key.level = q->level;

                        next_key.cell_y = tile_inc(found.cell_y);
                        next_key.cell_x = q->qx0;
                        seek_forward = true;
                    }
                }
            }

            if (seek_forward) {
                board_spatial_key_put(q->seek_key, next_key);
                continue;
            }

            // otherwise, we are inside the view. test dedup and AABB
            board_spatial_key_put(q->seek_key, found);
            q->key_exhausted = !key_increment(q->seek_key, SPATIAL_KEY_SIZE_BYTES);

            bool skip = false;
            // skip if this is not the top-left cell and the view extends backwards
            // (we've already scanned the primary cell and this is a duplicate)
            if ((found_bounds.min_x < 0.0f && tile_compare(found.cell_x, q->qx0) > 0) ||
                (found_bounds.min_y < 0.0f && tile_compare(found.cell_y, q->qy0) > 0)) {
                skip = true;
            } 

            if (!skip) {
                // AABB test (do the bounding boxes intersect)
                if ((tile_compare(found.cell_y, q->qy0) == 0 && found_bounds.max_y < q->q_frac_min_y) ||
                    (tile_compare(found.cell_y, q->qy1) == 0 && found_bounds.min_y > q->q_frac_max_y) ||
                    (tile_compare(found.cell_x, q->qx0) == 0 && found_bounds.max_x < q->q_frac_min_x) ||
                    (tile_compare(found.cell_x, q->qx1) == 0 && found_bounds.min_x > q->q_frac_max_x)) {
                    skip = true;
                }
            }

            if (skip) {
                if (q->key_exhausted) {
                    *done_out = true;
                    break;
                }
                continue;
            }

            q->cand_id = found.stroke_id;
            q->cand_chunk = found.chunk_index;
            q->state = SprawlViewQueryState_CheckVisible;
        } 
        if (q->state == SprawlViewQueryState_CheckVisible) {
            bool visible_out; 
            if (q->has_vis_cache && sprawl_id_compare(q->vis_id, q->cand_id) == 0) {
                visible_out = q->vis_val;
            } else {
                q->has_vis_cache = false;
                SprawlResult r = doc_stroke_visible(b->d, q->cand_id, &visible_out);
                if (r != SprawlResult_OK) return r;
                q->has_vis_cache = true;
                q->vis_id = q->cand_id;
                q->vis_val = visible_out;
            }

            if (visible_out) {
                if (q->count == q->cap) {
                    q->incomplete = true;
                    *done_out = true;
                    break;
                }

                q->out[q->count++] = (sprawl_chunk_ref){
                    .stroke_id = q->cand_id,
                    .chunk_index = q->cand_chunk,
                };
            }

            q->state = SprawlViewQueryState_Seek;
            if (q->key_exhausted) {
                *done_out = true;
                break;
            }
        }
    }

    if (*done_out) {
        q->state = SprawlViewQueryState_Done;
        ref_sort(q->out, q->count);
        return SprawlResult_OK;
    }
 
    return SprawlResult_OK;
}

bool camera_validate(const sprawl_camera camera) {
    if (!__builtin_isfinite(camera.center_x) || !__builtin_isfinite(camera.center_y)) return false;
    if (!__builtin_isfinite(camera.zoom) || camera.zoom < DBL_MIN) return false;
    i32 scale_l = f64_floor_log2(camera.zoom);
    if (scale_l < -64 || scale_l > 64) return false;
    if (!__builtin_isfinite(camera.width_px) || camera.width_px <= 0) return false;
    if (!__builtin_isfinite(camera.height_px) || camera.height_px <= 0) return false;
    f64 scaled_center_x = camera.center_x * f64_exp2(scale_l);
    f64 scaled_center_y = camera.center_y * f64_exp2(scale_l);
    if (scaled_center_x < -0x1p127 || scaled_center_x >= 0x1p127) return false;
    if (scaled_center_y < -0x1p127 || scaled_center_y >= 0x1p127) return false;
    return true;
}

SprawlResult board_draw_gesture_begin(sprawl_board *b, sprawl_draw_gesture *g, u64 now_ms, sprawl_camera camera, u32 color, f32 radius_px) {
    CHECK(b->sc != NULL);
    if (!camera_validate(camera)) return SprawlResult_Invalid;
    if (!__builtin_isfinite(radius_px) || radius_px < 0) return SprawlResult_Invalid;

    memset(g, 0, sizeof(*g));
    g->id = doc_id_issue(b->d, now_ms);

    g->anchor.scale_l = (i8)f64_floor_log2(camera.zoom);
    g->center_x = tile_from_f64(camera.center_x * f64_exp2(g->anchor.scale_l), &g->center_fx);
    g->center_y = tile_from_f64(camera.center_y * f64_exp2(g->anchor.scale_l), &g->center_fy);
    g->half_w_px = camera.width_px / 2;
    g->half_h_px = camera.height_px / 2;
    f64 q = camera.zoom * f64_exp2(-g->anchor.scale_l);
    g->inv_q = 1.0 / q;

    g->radius = radius_px / (f32)q;
    g->color = color;
    g->min_dist = 2.0f / (f32)q;
    g->bounds = (sprawl_bounds){ FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX };

    g->state = GestureState_Drawing;
    return SprawlResult_OK;
}

static void chunk_value_put(u8 out[CHUNK_SIZE_BYTES], const sprawl_point chunk[CHUNK_POINTS_MAX]) {
    for (u32 j = 0; j < CHUNK_POINTS_MAX; j++) {
        u8 *p = out + j * sizeof(sprawl_point);
        put_f32le(p, chunk[j].x);
        put_f32le(p + 4, chunk[j].y);
        put_f32le(p + 8, chunk[j].p);
    }
}

static void chunk_value_get(const u8 bytes[CHUNK_SIZE_BYTES], sprawl_point chunk_out[CHUNK_POINTS_MAX]) {
    for (u32 j = 0; j < CHUNK_POINTS_MAX; j++) {
        const u8 *p = bytes + j * sizeof(sprawl_point);
        chunk_out[j].x = get_f32le(p);
        chunk_out[j].y = get_f32le(p + 4);
        chunk_out[j].p = get_f32le(p + 8);
    }
}

static SprawlResult gesture_accept_point(sprawl_board *b, sprawl_draw_gesture *g, sprawl_point point) {
    if (g->point_count == 0) {
        // ghost point
        g->tail[0] = point;
        g->tail[1] = point;
        g->point_count++;
        g->tail_len = 2;
    } else if (g->tail_len + 1 < CHUNK_POINTS_MAX) {
        // regular point
        g->tail[g->tail_len++] = point;
        g->point_count++;
        g->has_pending = false;
    } else {
        // we've filled a chunk: push it into scratch and drain the tail buffer
        sprawl_point chunk[CHUNK_POINTS_MAX]; 
        memcpy(chunk, g->tail, g->tail_len * sizeof(sprawl_point));

        // write the last point
        chunk[g->tail_len] = point;

        sprawl_bounds chunk_bounds;
        if (!board_chunk_bounds(chunk, CHUNK_POINTS_MAX, g->radius, &chunk_bounds)) return SprawlResult_Invalid;
        u32 k = chunk_bounds_k(chunk_bounds);
        sprawl_spatial_axis spatial_x, spatial_y;
        if (!spatial_axis(g->anchor.tile_x, chunk_bounds.min_x, chunk_bounds.max_x, k, &spatial_x)) return SprawlResult_Invalid;
        if (!spatial_axis(g->anchor.tile_y, chunk_bounds.min_y, chunk_bounds.max_y, k, &spatial_y)) return SprawlResult_Invalid;

        u8 key[GESTURE_CHUNK_KEY_SIZE_BYTES];
        doc_id_key_put(key, g->id);
        put_u32be(key + DOC_ID_SIZE, g->sealed_chunks);
        u8 chunk_bytes[CHUNK_SIZE_BYTES] = {0};
        chunk_value_put(chunk_bytes, chunk);
        SprawlResult r = scratch_put(b->sc, ScratchTable_GestureChunks, key, chunk_bytes);
        if (r != SprawlResult_OK) return r;

        g->bounds = bounds_merge(g->bounds, chunk_bounds);

        // keep the previous chunk's control points to start the next chunk
        g->tail[0] = chunk[CHUNK_POINTS_MAX - 3];
        g->tail[1] = chunk[CHUNK_POINTS_MAX - 2];
        g->tail[2] = chunk[CHUNK_POINTS_MAX - 1];
        g->tail_len = 3;

        g->point_count++;
        g->sealed_chunks++;
        g->has_pending = false;
    }

    return SprawlResult_OK;
}

SprawlResult board_draw_gesture_append(sprawl_board *b, sprawl_draw_gesture *g, const sprawl_point *samples, u32 sample_count, u32 *consumed_out) {
    CHECK(b->sc != NULL && g->state == GestureState_Drawing);
    *consumed_out = 0;

    if (sample_count > 0 && samples == NULL) return SprawlResult_Invalid;

    for (u32 i = 0; i < sample_count; i++) {
        sprawl_point point;
        if (!__builtin_isfinite(samples[i].x) || !__builtin_isfinite(samples[i].y) || !__builtin_isfinite(samples[i].p)) return SprawlResult_Invalid;
        if (samples[i].p < 0.0 || samples[i].p > 1.0) return SprawlResult_Invalid;
        if (g->point_count == 0) {
            g->p0_px_x = (f64)samples[i].x;
            g->p0_px_y = (f64)samples[i].y;

            // compute the anchor and translate the first point into anchor-space
            f64 offset0_x = g->center_fx + (g->p0_px_x - g->half_w_px) * g->inv_q;
            f64 offset0_y = g->center_fy + (g->p0_px_y - g->half_h_px) * g->inv_q;

            if (!__builtin_isfinite(offset0_x) || !__builtin_isfinite(offset0_y)) return SprawlResult_Invalid;
            if (offset0_x < -0x1p127 || offset0_x >= 0x1p127) return SprawlResult_Invalid;
            if (offset0_y < -0x1p127 || offset0_y >= 0x1p127) return SprawlResult_Invalid;

            sprawl_tile offset0_tile_x = tile_from_f64(offset0_x, &g->p0_frac_x);
            sprawl_tile offset0_tile_y = tile_from_f64(offset0_y, &g->p0_frac_y);

            // promote to i192 so we can catch overflow errors
            i192 center_i192_x = i192_from_tile(g->center_x);
            i192 center_i192_y = i192_from_tile(g->center_y);
            i192 offset0_i192_y = i192_from_tile(offset0_tile_y);
            i192 offset0_i192_x = i192_from_tile(offset0_tile_x);

            i192 anchor_i192_x = i192_add(center_i192_x, offset0_i192_x);
            i192 anchor_i192_y = i192_add(center_i192_y, offset0_i192_y);

            if (!i192_fits_i128(anchor_i192_x) || !i192_fits_i128(anchor_i192_y)) return SprawlResult_Invalid;
            g->anchor.tile_x = tile_from_i192(anchor_i192_x);
            g->anchor.tile_y = tile_from_i192(anchor_i192_y);

            point.x = (f32)g->p0_frac_x;
            point.y = (f32)g->p0_frac_y;
            point.p = samples[i].p;
        } else {
            f32 p_x = (f32)(g->p0_frac_x + ((f64)samples[i].x - (f64)g->p0_px_x) * g->inv_q);
            f32 p_y = (f32)(g->p0_frac_y + ((f64)samples[i].y - (f64)g->p0_px_y) * g->inv_q);

            point.x = p_x;
            point.y = p_y;
            point.p = samples[i].p;

            if (!point_validate(point)) return SprawlResult_Invalid;
          
            // prevent small motions from flooding the buffer
            sprawl_point tail = g->tail[g->tail_len-1];
            f32 dist_to_tail_sq = (p_x-tail.x)*(p_x-tail.x) + (p_y-tail.y)*(p_y-tail.y);
            if (dist_to_tail_sq < g->min_dist*g->min_dist) {
                g->pending = point;
                g->has_pending = true;
                (*consumed_out)++;
                continue;
            }
        }

        SprawlResult r = gesture_accept_point(b, g, point);
        if (r != SprawlResult_OK) return r;
        (*consumed_out)++;
    }
    return SprawlResult_OK;
}

bool board_draw_gesture_visible(const sprawl_draw_gesture *g, u32 *point_count_out, u32 *chunk_count_out) {
    if (g->state < GestureState_Drawing || g->state > GestureState_Finish) return false;
    u32 preview_point_count =  g->point_count + (g->has_pending ? 1 : 0);
    if (preview_point_count == 0) return false;
    *point_count_out = preview_point_count;
    *chunk_count_out = board_chunk_count(preview_point_count);
    return true;
}

SprawlResult board_draw_gesture_chunk_get(sprawl_board *b, const sprawl_draw_gesture *g, u32 chunk_index, sprawl_point points_out[CHUNK_POINTS_MAX], u32 *stored_count_out) {
    CHECK(b->sc != NULL);
    u32 preview_points_count, chunk_count;
    CHECK(board_draw_gesture_visible(g, &preview_points_count, &chunk_count));
    CHECK(chunk_index < chunk_count);
    SprawlResult r = SprawlResult_OK;
    if (chunk_index < g->sealed_chunks) {
        u8 key[GESTURE_CHUNK_KEY_SIZE_BYTES];
        u8 value[CHUNK_SIZE_BYTES];
        doc_id_key_put(key, g->id);
        put_u32be(key + DOC_ID_SIZE, chunk_index);
        bool found;
        r = scratch_get(b->sc, ScratchTable_GestureChunks, key, value, &found);
        if (r != SprawlResult_OK) return r;
        if (!found) return SprawlResult_Corrupt;
        chunk_value_get(value, points_out);
        if (!chunk_validate(preview_points_count, chunk_index, points_out, CHUNK_POINTS_MAX)) return SprawlResult_Corrupt;
        *stored_count_out = CHUNK_POINTS_MAX;
    } else {
        if (preview_points_count == 1) {
            CHECK(!g->has_pending);
            *stored_count_out = 4;
            for (u32 i = 0; i < *stored_count_out; i++) {
                memcpy(&points_out[i], &g->tail[0], sizeof(sprawl_point));
            }
        } else if (chunk_index == g->sealed_chunks) {
            *stored_count_out = g->tail_len;
            memcpy(points_out, g->tail, g->tail_len * sizeof(sprawl_point));
            if (g->has_pending) {
                points_out[(*stored_count_out)++] = g->pending;
            }
            
            if (*stored_count_out < CHUNK_POINTS_MAX)  {
                points_out[*stored_count_out] = points_out[*stored_count_out-1];
                (*stored_count_out)++;
            }
        } else {
            CHECK(g->tail_len == CHUNK_POINTS_MAX - 1 && g->has_pending);
            *stored_count_out = 4;
            points_out[0] = g->tail[CHUNK_POINTS_MAX - 3];
            points_out[1] = g->tail[CHUNK_POINTS_MAX - 2];
            points_out[2] = g->pending;
            points_out[3] = g->pending;
        }
    }

    return r;
}

static SprawlResult gesture_cleanup(sprawl_board *b, sprawl_draw_gesture *g) {
    SprawlResult r = SprawlResult_OK;
    while (g->cleanup_chunk < g->sealed_chunks) {
        u8 key[GESTURE_CHUNK_KEY_SIZE_BYTES];
        doc_id_key_put(key, g->id);
        put_u32be(key + DOC_ID_SIZE, g->cleanup_chunk);
        bool found;
        r = scratch_delete(b->sc, ScratchTable_GestureChunks, key, &found);
        if (r != SprawlResult_OK) return r;
        CHECK(found);
        g->cleanup_chunk++;
    }

    return r;
}

SprawlResult board_draw_gesture_cancel(sprawl_board *b, sprawl_draw_gesture *g) {
    CHECK(b->sc != NULL);
    if (g->state == GestureState_Drawing || g->state == GestureState_FlushPending) {
        g->state = GestureState_Cancel;
        g->cleanup_chunk = 0;
        g->committed = false;
    }

    CHECK(g->state == GestureState_Cancel);
    SprawlResult r = gesture_cleanup(b, g); 
    if (r != SprawlResult_OK) return r;

    g->state = GestureState_Done;
    return SprawlResult_OK;
}

static u32 gesture_chunk_from_tail(const sprawl_draw_gesture *g, sprawl_point *chunk_points_out) {
    u32 stored_count;
    if (g->point_count == 1) {
        stored_count = 4;
        chunk_points_out[0] = g->tail[0];
        chunk_points_out[1] = g->tail[0];
        chunk_points_out[2] = g->tail[0];
        chunk_points_out[3] = g->tail[0];
    } else {
        stored_count = g->tail_len;
        for (u32 i = 0; i < g->tail_len; i++) {
            chunk_points_out[i] = g->tail[i];
        }

        if (g->tail_len < CHUNK_POINTS_MAX) {
            chunk_points_out[g->tail_len] = g->tail[g->tail_len - 1];
            stored_count++;
        }
    }
    return stored_count;
}

SprawlResult board_draw_gesture_commit(sprawl_board *b, sprawl_draw_gesture *g) {
    CHECK(b->sc != NULL);
    if (g->state == GestureState_Drawing) g->state = GestureState_FlushPending;
    CHECK(g->state >= GestureState_FlushPending && g->state <= GestureState_Cleanup);

    SprawlResult r;

    if (g->state == GestureState_FlushPending) {
        if (g->has_pending) {
            r = gesture_accept_point(b, g, g->pending);
            if (r != SprawlResult_OK) return r;
            g->has_pending = false;
        }

        if (g->point_count == 0) {
            g->state = GestureState_Done;
            g->committed = false;
            return SprawlResult_OK;
        }

        if (g->tail_len > 0) {
            sprawl_point chunk_points[CHUNK_POINTS_MAX];
            u32 stored_count = gesture_chunk_from_tail(g, chunk_points);

            sprawl_bounds bounds;
            if (!board_chunk_bounds(chunk_points, stored_count, g->radius, &bounds)) return SprawlResult_Invalid;
            u32 k = chunk_bounds_k(bounds);
            sprawl_spatial_axis spatial_x, spatial_y;
            if (!spatial_axis(g->anchor.tile_x, bounds.min_x, bounds.max_x, k, &spatial_x)) return SprawlResult_Invalid;
            if (!spatial_axis(g->anchor.tile_y, bounds.min_y, bounds.max_y, k, &spatial_y)) return SprawlResult_Invalid;

            g->bounds = bounds_merge(g->bounds, bounds);
        }

        g->rec.anchor = g->anchor;
        g->rec.color = g->color;
        g->rec.radius = g->radius;
        g->rec.bounds = g->bounds;
        g->rec.point_count = g->point_count;

        g->state = GestureState_Begin;
    }

    if (g->state == GestureState_Begin) {
        r = board_stroke_begin(b, g->id, &g->rec);
        if (r != SprawlResult_OK) return r;
        g->state = GestureState_Chunk;
    }

    if (g->state == GestureState_Chunk) {
        u32 total_chunks = board_chunk_count(g->point_count);
        while(g->commit_chunk < total_chunks) {
            if (!g->has_staged_chunk) {
                if (g->commit_chunk < g->sealed_chunks) {
                    u8 key[GESTURE_CHUNK_KEY_SIZE_BYTES];
                    doc_id_key_put(key, g->id);
                    put_u32be(key + DOC_ID_SIZE, g->commit_chunk);
                    u8 chunk_bytes[CHUNK_SIZE_BYTES];
                    bool found;
                    r = scratch_get(b->sc, ScratchTable_GestureChunks, key, chunk_bytes, &found);
                    if (r != SprawlResult_OK) return r;
                    if (!found) return SprawlResult_Corrupt;
                    chunk_value_get(chunk_bytes, g->staged_chunk);
                    if (!chunk_validate(g->point_count, g->commit_chunk, g->staged_chunk, board_chunk_points_count(g->point_count, g->commit_chunk))) return SprawlResult_Corrupt;
                } else {
                    gesture_chunk_from_tail(g, g->staged_chunk);
                }
                g->has_staged_chunk = true;
            }

            r = board_stroke_chunk(b, g->id, &g->rec, g->commit_chunk, g->staged_chunk, board_chunk_points_count(g->point_count, g->commit_chunk));
            if (r != SprawlResult_OK) return r;
            g->commit_chunk++;
            g->has_staged_chunk = false;
        }

        g->state = GestureState_Finish;
    }

    if (g->state == GestureState_Finish) {
        r = board_stroke_finish(b, g->id, &g->dot);
        if (r != SprawlResult_OK) return r;
        g->committed = true;
        g->cleanup_chunk = 0;
        g->state = GestureState_Cleanup;
    }

    if (g->state == GestureState_Cleanup) {
        r = gesture_cleanup(b, g);
        if (r != SprawlResult_OK) return r;
        g->state = GestureState_Done;
    }

    return SprawlResult_OK;
}
