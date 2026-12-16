#ifndef SPRAWL_BOARD_H_
#define SPRAWL_BOARD_H_

#include "btree.h"
#include "doc.h"
#include "freelist.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"
#include "store.h"
#include "tile_math.h"

/**
* Stroke record (DocTable_Strokes)
*   
*   offset  bytes   field           type; validity 
*   0       1       anchor.scale_l  i8; [-64,64]
*   1       16      anchor.tile_x   i128
*   17      16      anchor.tile_y   i128 
*   33      4       color           u32
*   37      4       radius          f32; finite and >= 0.0
*   41      16      bounds          4xf32; finite, min_x <= max_x, min_y <= max_y 
*   57      4       point_count     u32; > 0
*/ 
#define STROKE_RECORD_SIZE_BYTES 61

#define SR_OFFSET_SCALEL 0
#define SR_OFFSET_TILEX 1
#define SR_OFFSET_TILEY 17
#define SR_OFFSET_COLOR 33 
#define SR_OFFSET_RADIUS 37
#define SR_OFFSET_BOUNDS 41
#define SR_OFFSET_POINTCOUNT 57

#define CHUNK_SEGMENTS_MAX (CHUNK_POINTS_MAX - 3)
_Static_assert(CHUNK_POINTS_MAX >= 4, "chunk must hold at least 1 segment and 2 extra curve control points");

#define BoardTable_Spatial DOC_TABLE_COUNT
#define BOARD_TABLE_COUNT (DOC_TABLE_COUNT + 1)
_Static_assert(BOARD_TABLE_COUNT <= STORE_TABLES_MAX, "store table count must hold all tables");

/**
* BoardTable_Spatial key layout
* 
*  offset   bytes   field       type    processing 
*  0        2       level       i16     sign-biased big-endian ((u16)level ^ 0x8000u)
*  2        16      cell_y      i128    (u64)hi ^ 0x8000000000000000ULL , lo
*  18       16      cell_x      i128    (u64)hi ^ 0x8000000000000000ULL , lo
*  34       16      stroke_id   u64,u64 
*  50       4       chunk_index u32     
*
* BoardTable_Spatial value layout 
*
*  offset   bytes   field   type
*  0        4       min_x   f32
*  4        4       max_x   f32
*  8        4       min_y   f32
*  12       4       max_y   f32
*/

#define SPATIAL_KEY_SIZE_BYTES 54 
#define SPATIAL_VALUE_SIZE_BYTES 16
#define RESERVE_STROKE_CHUNK (5 * RESERVE_PUT)
#define BOARD_OP_SLOTS_MAX (RESERVE_STROKE_CHUNK + FL_RESERVE(RESERVE_STROKE_CHUNK))
_Static_assert(BOARD_OP_SLOTS_MAX <= BOARD_CACHE_SLOTS, "cache must hold a worst-case spatial index insert (4 BoardTable_Spatial + 1 DocTable_Points)");

#define SPK_OFFSET_CELLY 2
#define SPK_OFFSET_CELLX 18
#define SPK_OFFSET_STROKEID 34
#define SPK_OFFSET_CHUNKIDX 50

enum {
    BoardStep_StrokeChunk = DocStep_Count,
    BoardStep_ViewSeek,
};

enum {
    SprawlViewQueryState_Seek = 0,
    SprawlViewQueryState_CheckVisible,
    SprawlViewQueryState_Done,
};

typedef struct {
    i8 scale_l;
    sprawl_tile tile_x;
    sprawl_tile tile_y;
} sprawl_anchor;

typedef struct {
    f32 min_x, max_x, min_y, max_y;
} sprawl_bounds;

typedef struct {
    f64 min_x, max_x, min_y, max_y;
} sprawl_view_bounds;

typedef struct {
    sprawl_id stroke_id;
    u32 chunk_index;
} sprawl_chunk_ref;

typedef struct {
    sprawl_view_bounds view;
    sprawl_chunk_ref *out;
    u32 count;
    u32 cap;
    bool incomplete; 

    u8 state;
    u8 seek_key[SPATIAL_KEY_SIZE_BYTES];
    bool key_exhausted;

    bool has_level; 
    i16 level;
    sprawl_tile qx0;
    sprawl_tile qx1;
    sprawl_tile qy0;
    sprawl_tile qy1;
    f32 q_frac_min_x;
    f32 q_frac_max_x;
    f32 q_frac_min_y;
    f32 q_frac_max_y;

    sprawl_id cand_id;
    u32 cand_chunk;
    bool has_vis_cache;
    sprawl_id vis_id;
    bool vis_val;
} sprawl_view_query;

typedef struct {
    sprawl_anchor anchor;
    u32 color;
    f32 radius;
    sprawl_bounds bounds;
    u32 point_count;
} sprawl_stroke_record;

typedef struct {
    i16 level; 
    sprawl_tile cell_y; 
    sprawl_tile cell_x; 
    sprawl_id stroke_id; 
    u32 chunk_index;
} sprawl_spatial_key;

typedef struct {
    sprawl_doc *d;
} sprawl_board;

typedef enum {
    BoardDrawOpState_Ready = 0,
    BoardDrawOpState_Begin,
    BoardDrawOpState_Chunks,
    BoardDrawOpState_Finish,
    BoardDrawOpState_Done,
} BoardDrawOpState;

typedef struct {
    BoardDrawOpState state;
    sprawl_id id;
    sprawl_dot dot;
    sprawl_stroke_record rec;
    const sprawl_point *points;

    u32 next_chunk;
} sprawl_draw_op;

void board_tables(sprawl_table tables[BOARD_TABLE_COUNT]);
void board_init(sprawl_board *b, sprawl_doc *doc);

u32 board_chunk_count(u32 point_count);
u32 board_chunk_points_count(u32 point_count, u32 chunk_index);

void board_spatial_key_put(u8 out[SPATIAL_KEY_SIZE_BYTES], sprawl_spatial_key key);
sprawl_spatial_key board_spatial_key_get(const u8 key_bytes[SPATIAL_KEY_SIZE_BYTES]);

void board_spatial_value_put(u8 out[SPATIAL_VALUE_SIZE_BYTES], sprawl_bounds v);
sprawl_bounds board_spatial_value_get(const u8 value_bytes[SPATIAL_VALUE_SIZE_BYTES]);

SprawlResult board_stroke_begin(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec);
SprawlResult board_stroke_chunk(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec, u32 chunk_index, const sprawl_point *chunk_points, u32 stored_count);
SprawlResult board_stroke_finish(sprawl_board *b, sprawl_id id, sprawl_dot *dot_out);

SprawlResult board_stroke_get(sprawl_board *b, sprawl_id id, sprawl_stroke_record *rec_out, bool *found_out);
SprawlResult board_chunk_get(sprawl_board *b, sprawl_id id, u32 point_count, u32 chunk_index, sprawl_point *points_out, u32 *stored_count_out, bool *found_out);

SprawlResult board_draw_init(sprawl_board *b, sprawl_draw_op *op, u64 now_ms, sprawl_anchor anchor, u32 color, f32 radius, const sprawl_point *points, u32 point_count);
SprawlResult board_draw_step(sprawl_board *b, sprawl_draw_op *op);

SprawlResult board_view_query_init(sprawl_view_query *q, sprawl_view_bounds view, sprawl_chunk_ref *out, u32 cap);
SprawlResult board_view_query_step(sprawl_board *b, sprawl_view_query *q, u32 max_seeks, bool *done_out);
#endif // SPRAWL_BOARD_H_
