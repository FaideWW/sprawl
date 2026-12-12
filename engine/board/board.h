#ifndef SPRAWL_BOARD_H_
#define SPRAWL_BOARD_H_

#include "btree.h"
#include "doc.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"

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

typedef struct {
    u64 lo;
    i64 hi;
} sprawl_tile;

typedef struct {
    i8 scale_l;
    sprawl_tile tile_x;
    sprawl_tile tile_y;
} sprawl_anchor;

typedef struct {
    f32 min_x, min_y, max_x, max_y;
} sprawl_bounds;

typedef struct {
    sprawl_anchor anchor;
    u32 color;
    f32 radius;
    sprawl_bounds bounds;
    u32 point_count;
} sprawl_stroke_record;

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

void board_tables(sprawl_table *tables);
void board_init(sprawl_board *b, sprawl_doc *doc);

u32 board_chunk_count(u32 point_count);
u32 board_chunk_points_count(u32 point_count, u32 chunk_index);

SprawlResult board_stroke_begin(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec);
SprawlResult board_stroke_chunk(sprawl_board *b, sprawl_id id, const sprawl_stroke_record *rec, u32 chunk_index, const sprawl_point *chunk_points, u32 stored_count);
SprawlResult board_stroke_finish(sprawl_board *b, sprawl_id id, sprawl_dot *dot_out);

SprawlResult board_draw_init(sprawl_board *b, sprawl_draw_op *op, u64 now_ms, sprawl_anchor anchor, u32 color, f32 radius, const sprawl_point *points, u32 point_count);
SprawlResult board_draw_step(sprawl_board *b, sprawl_draw_op *op);

SprawlResult board_stroke_get(sprawl_board *b, sprawl_id id, sprawl_stroke_record *rec_out, bool *found_out);
SprawlResult board_chunk_get(sprawl_board *b, sprawl_id id, u32 point_count, u32 chunk_index, sprawl_point *points_out, u32 *stored_count_out, bool *found_out);

#endif // SPRAWL_BOARD_H_
