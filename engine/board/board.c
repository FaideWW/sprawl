#include "board.h"
#include "bytes.h"
#include "doc.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"
#include <float.h>
#include <string.h>

typedef struct {
    f32 x;
    f32 y;
} vec2f;

void board_tables(sprawl_table *tables) {
    doc_tables(tables, STROKE_RECORD_SIZE_BYTES, CHUNK_SIZE_BYTES);
}

void board_init(sprawl_board *b, sprawl_doc *doc) {
    b->d = doc;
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

    if (!__builtin_isfinite(bounds_out->min_x) || 
        !__builtin_isfinite(bounds_out->max_x) ||
        !__builtin_isfinite(bounds_out->min_y) || 
        !__builtin_isfinite(bounds_out->max_y)) return false;

    return true;
}

static bool stroke_record_validate(const sprawl_stroke_record *rec) {
    if (rec->anchor.scale_l < -64 || rec->anchor.scale_l > 64) return false;
    if (!__builtin_isfinite(rec->radius) || rec->radius < 0.0f) return false;
    if (!__builtin_isfinite(rec->bounds.min_x) || !__builtin_isfinite(rec->bounds.max_x) || rec->bounds.max_x < rec->bounds.min_x) return false;
    if (!__builtin_isfinite(rec->bounds.min_y) || !__builtin_isfinite(rec->bounds.max_y) || rec->bounds.max_y < rec->bounds.min_y) return false;
    if (rec->point_count < 1) return false;
    return true;
}

static bool point_validate(const sprawl_point p) {
    if (!__builtin_isfinite(p.x)) return false;
    if (!__builtin_isfinite(p.y)) return false;
    if (!__builtin_isfinite(p.p) || p.p < 0.0f || p.p > 1.0f) return false;
    return true;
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
    put_f32le(data + SR_OFFSET_BOUNDS, rec->bounds.min_x);
    put_f32le(data + SR_OFFSET_BOUNDS + 4, rec->bounds.max_x);
    put_f32le(data + SR_OFFSET_BOUNDS + 8, rec->bounds.min_y);
    put_f32le(data + SR_OFFSET_BOUNDS + 12, rec->bounds.max_y);
    put_u32le(data + SR_OFFSET_POINTCOUNT, rec->point_count);

    return doc_stroke_create(b->d, id, data);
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

SprawlResult board_stroke_chunk(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec, u32 chunk_index, const sprawl_point *chunk_points, u32 stored_count) {
    if (id.hlc == 0 || id.writer == 0) return SprawlResult_Invalid;
    if (!stroke_record_validate(rec)) return SprawlResult_Invalid;
    if (chunk_index >= board_chunk_count(rec->point_count)) return SprawlResult_Invalid;
    if (stored_count != board_chunk_points_count(rec->point_count, chunk_index)) return SprawlResult_Invalid;
    if (!chunk_validate(rec->point_count, chunk_index, chunk_points, stored_count)) return SprawlResult_Invalid;

    sprawl_bounds chunk_bounds; 
    if (!board_chunk_bounds(chunk_points, stored_count, rec->radius, &chunk_bounds)) return SprawlResult_Invalid;
    if (chunk_bounds.min_x < rec->bounds.min_x || 
        chunk_bounds.max_x > rec->bounds.max_x || 
        chunk_bounds.min_y < rec->bounds.min_y || 
        chunk_bounds.max_y > rec->bounds.max_y) return SprawlResult_Invalid;

    u8 data[CHUNK_SIZE_BYTES] = {0};
    for (u32 i = 0; i < stored_count; i++) {
        put_f32le(data + (i * sizeof(sprawl_point)), chunk_points[i].x);
        put_f32le(data + (i * sizeof(sprawl_point)) + 4, chunk_points[i].y);
        put_f32le(data + (i * sizeof(sprawl_point)) + 8, chunk_points[i].p);
    }
    return doc_points_put(b->d, id, chunk_index, data);
}

SprawlResult board_stroke_finish(sprawl_board *b, sprawl_id id, sprawl_dot *dot_out) {
    CHECK(id.hlc != 0 && id.writer != 0);
    return doc_stroke_add_dot(b->d, id, dot_out);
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
        
        if (chunk_bounds.min_x < rec_bounds.min_x) rec_bounds.min_x = chunk_bounds.min_x;
        if (chunk_bounds.max_x > rec_bounds.max_x) rec_bounds.max_x = chunk_bounds.max_x;
        if (chunk_bounds.min_y < rec_bounds.min_y) rec_bounds.min_y = chunk_bounds.min_y;
        if (chunk_bounds.max_y > rec_bounds.max_y) rec_bounds.max_y = chunk_bounds.max_y;
    }

    if (!__builtin_isfinite(rec_bounds.min_x) || 
        !__builtin_isfinite(rec_bounds.max_x) || 
        !__builtin_isfinite(rec_bounds.min_y) || 
        !__builtin_isfinite(rec_bounds.max_y)) return SprawlResult_Invalid;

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
        rec_out->bounds.min_x = get_f32le(data + SR_OFFSET_BOUNDS);
        rec_out->bounds.max_x = get_f32le(data + SR_OFFSET_BOUNDS + 4);
        rec_out->bounds.min_y = get_f32le(data + SR_OFFSET_BOUNDS + 8);
        rec_out->bounds.max_y = get_f32le(data + SR_OFFSET_BOUNDS + 12);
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
