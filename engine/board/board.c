#include "board.h"
#include "btree.h"
#include "bytes.h"
#include "doc.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"
#include "store.h"
#include <float.h>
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

// for a given chunk bounds, find the smallest k such that a tile of 
// size 2^k is at least as wide as the chunk's longer bounding box edge.
static u32 chunk_bounds_k(sprawl_bounds chunk_bounds) {
    f64 span_x = (f64)chunk_bounds.max_x - (f64)chunk_bounds.min_x;
    f64 span_y = (f64)chunk_bounds.max_y - (f64)chunk_bounds.min_y;
    f64 w = span_x > span_y ? span_x : span_y;

    // prevent k from being negative; a chunk's bounds should never shrink its 
    // tile size below the stroke's anchor level
    if (w <= 1.0) return 0;

    // decompose the f64 w into its mantissa and signed exponent with a bitcast
    u64 bits;
    memcpy(&bits, &w, sizeof(u64));
    u64 exp = ((bits >> 52) & 0x7FF) - 1023;
    u64 mant = bits & ((1ULL << 52) - 1);

    // either use the exponent directly if the float is 1.0 * 2^exp, or promote to 2^(exp+1)
    return (mant == 0) ? (u32)exp : (u32)exp + 1;
}

typedef struct {
    u32 cell_count;
    sprawl_tile cells[2];
    f32 rel_min[2];
    f32 rel_max[2];
} sprawl_spatial_axis;

typedef struct {
    u64 w[3];
} i192;

static i192 i192_add(i192 a, i192 b) {
    u64 carry = 0;
    i192 out;
    for (u32 i = 0; i < 3; i++) {
        u64 sum1 = a.w[i] + b.w[i];
        u64 c1 = (sum1 < a.w[i]) ? 1 : 0; // did a + b wrap
        u64 sum2 = sum1 + carry;
        u64 c2 = (sum2 < sum1) ? 1 : 0; // did adding the carry wrap
        out.w[i] = sum2;
        carry = c1 + c2;
    }
    return out;
}

static i192 i192_floor_f32(f32 v, f64 *frac_out) {
    i192 w = {0};
    *frac_out = 0.0f;
    if (__builtin_fabsf(v) < 8388608.f) {
        f32 v_floor = __builtin_floorf(v);
        i64 floor_i64 = (i64)v_floor;
        u64 sign = floor_i64 < 0 ? UINT64_MAX : 0;
        w.w[0] = (u64)floor_i64;
        w.w[1] = sign;
        w.w[2] = sign;
        *frac_out = (f64)(v - v_floor);
    } else {
        u32 bits;
        memcpy(&bits, &v, sizeof(u32));
        bool neg = (bits >> 31) != 0;
        u32 exp = ((bits >> 23) & 0xFF) - 127;
        u32 mant = (bits & 0x7FFFFF) | 0x800000;
        u32 shift = exp - 23;
        u32 word = shift / 64;
        u32 bit = shift % 64;
        if (bit > 40) {
            w.w[word+1] = (u64)mant >> (64 - bit);
        }

        w.w[word] = (u64)mant << bit;

        if (neg) {
            w.w[0] = ~w.w[0];
            w.w[1] = ~w.w[1];
            w.w[2] = ~w.w[2];
            i192 one = { .w= {1, 0, 0} };
            w = i192_add(w, one);
        }
    }
    return w;
}

// arithmetic right-shift: shift right by K bits, and sign-extend from the left.
static i192 i192_ashr(i192 w, u32 k) {
    i192 out = {0};
    if (k == 0) return w;
    u64 word_shift = k / 64;
    u64 bit_shift = k % 64;
    u64 sign_fill = ((i64)w.w[2] < 0) ? UINT64_MAX : 0;

    for (u64 i = 0; i < 3; i++) {
        u64 lo = (i + word_shift < 3) ? w.w[i + word_shift] : sign_fill;
        u64 hi = (i + word_shift + 1 < 3) ? w.w[i + word_shift + 1] : sign_fill;

        if (bit_shift == 0) { 
            out.w[i] = lo; 
        } else {
            out.w[i] = (hi << (64 - bit_shift)) | (lo >> bit_shift);
        }
    }

    return out;
}

static bool i192_fits_i128(i192 w) {
    u64 sign_extension = 0;
    if ((i64)w.w[1] < 0) {
        sign_extension = UINT64_MAX;
    }

    return w.w[2] == sign_extension;
}

// i192 s   - a tile index in L-space (defined by anchor.scale_l)
// u32 k    - a mapping to G-space (1 G-space cell = 2^k L-space cells)
// f64 frac - an offset into s (in L-space)
//
// 1) Map `s` into G-space. `m = s - floor(s/2^k) * 2^k = s mod 2^k` - a value from [0, 2^k) representing the index of s into its G-cell 
// 2) Add frac and normalize into G-cell local space: `(m + frac) / 2^k` - a value from [0, 1) inside a G-cell.
// 
static f64 rem_div_2k(i192 s, u32 k, f64 frac) {
    // m <- s - cell * 2^k ; low k bits of s 
    u64 m[3];
    for (u32 i = 0; i < 3; i++) {
        if (k >= (i + 1) * 64) {
            m[i] = s.w[i];
        } else if (k > i * 64) {
            u32 keep = k - i * 64;
            m[i] = s.w[i] & ((1ULL << keep) - 1ULL); 
        } else {
            m[i] = 0;
        }
    } 

    // convert m into an f64, add frac, and * 2^(-k)
    f64 p2_64 = 0x1p64;
    f64 p2_128 = 0x1p128;

    f64 num = (f64)m[2] * p2_128 + (f64)m[1] * p2_64 + (f64)m[0] + frac;

    // build an IEEE-754 f64 of 2^(-k)
    u64 scale_bits = (u64)(1023 - (i32)k) << 52;
    f64 scale;
    memcpy(&scale, &scale_bits, sizeof(f64));
    
    return num * scale;
}

// Computes the spatial axis of a tile-relative span v [min_v, max_v] for level k. 
// The spatial axis is the G-relative position of v: its origin cell index cells[0] and the 
// cell-relative position of the span [rel_min[0], rel_max[0]]. If the span overflows into 
// a second cell, the axis's cell_count will be 2 instead of 1, cells[1] will index the second 
// cell, and rel_min[1]/rel_max[1] will represent the span's position relative to cells[1].
// The spatial axis is written to axis_out.
// Returns false if the span is invalid (overflows 2^128), true otherwise.
static bool spatial_axis(sprawl_tile tile, f32 min_v, f32 max_v, u32 k, sprawl_spatial_axis *axis_out) {
    i192 tile192 = {
        .w = {
            tile.lo,
            (u64)tile.hi,
            (tile.hi < 0) ? ~0ULL : 0,
        },
    };

    f64 frac0, frac1;
    // extract (integer_floor, float_fraction) from min_v and max_v
    i192 i0 = i192_floor_f32(min_v, &frac0);
    i192 i1 = i192_floor_f32(max_v, &frac1);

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
    f64 pos0 = rem_div_2k(s0, k, frac0);
    f64 pos1 = rem_div_2k(s1, k, frac1);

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

            put_u16be(key, (u16)level ^ 0x8000u);
            put_u64be(key + SPK_OFFSET_CELLY, (u64)spatial_y.cells[iy].hi ^ U64_SIGNBIAS);
            put_u64be(key + SPK_OFFSET_CELLY + 8, spatial_y.cells[iy].lo);
            put_u64be(key + SPK_OFFSET_CELLX, (u64)spatial_x.cells[ix].hi ^ U64_SIGNBIAS);
            put_u64be(key + SPK_OFFSET_CELLX + 8, spatial_x.cells[ix].lo);
            doc_id_key_put(key + SPK_OFFSET_STROKEID, id);
            put_u32be(key + SPK_OFFSET_CHUNKIDX, chunk_index);

            put_f32le(value, spatial_x.rel_min[ix]);
            put_f32le(value+4, spatial_x.rel_max[ix]);
            put_f32le(value+8, spatial_y.rel_min[iy]);
            put_f32le(value+12, spatial_y.rel_max[iy]);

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
