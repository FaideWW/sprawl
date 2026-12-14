#ifndef SPRAWL_DOC_H_
#define SPRAWL_DOC_H_

#include "btree.h"
#include "freelist.h"
#include "sprawl_types.h"
#include "store.h"
#include <stdint.h>

#define RESERVE_ADD ((2*TREE_HEIGHT_MAX)+1)
#define RESERVE_SEEK (2*TREE_HEIGHT_MAX)
#define RESERVE_GET TREE_HEIGHT_MAX
#define RESERVE_DELETE TREE_HEIGHT_MAX

#define RESERVE_STROKE_ADD_DOT (RESERVE_DELETE + 3 * RESERVE_ADD)

#define DOC_OP_SLOTS_MAX (RESERVE_STROKE_ADD_DOT + FL_RESERVE(RESERVE_STROKE_ADD_DOT)) 
_Static_assert(DOC_OP_SLOTS_MAX <= DOC_CACHE_SLOTS,
               "cache must fit the largest single doc operation");

#define DOC_ID_SIZE 16 
#define DOC_DOT_SIZE 12

_Static_assert(CHUNK_SIZE_BYTES <= VALUE_SIZE_MAX, "values must fit in a chunk");

typedef sprawl_ts sprawl_id;

enum {
    DocTable_Strokes = 0,   // id -> stroke record
    DocTable_Points,        // id, chunk_index -> chunk
    DocTable_Stroke_Dots,   // id, dot -> (nothing)
    DocTable_Dot_Strokes,   // dot -> id
    DocTable_Context,       // writer -> max_seq
    DocTable_Dead,          // id -> (nothing)
    DOC_TABLE_COUNT
};

enum {
    DocStep_None = 0,
    DocStep_StrokeCreate,
    DocStep_PointsPut,
    DocStep_StrokeAddDot,
    DocStep_StrokeGet,
    DocStep_PointsGet,
    DocStep_StrokeVisible,
    DocStep_ContextGet,
    DocStep_Count,
};

typedef struct {
    sprawl_store *s;
    u64 writer;
    u64 hlc_last;
    u32 seq_last;      // C(writer)
    
    u8 step;           // DocStep
} sprawl_doc;

void doc_tables(sprawl_table *tables, u16 stroke_size_bytes, u16 points_size_bytes);

void doc_init(sprawl_doc *d, sprawl_store *s, u64 writer);

sprawl_id doc_id_issue(sprawl_doc *d, u64 now_ms);

void doc_id_key_put(u8 out[DOC_ID_SIZE], sprawl_id id);
sprawl_id doc_id_key_get(const u8 in[DOC_ID_SIZE]);
void doc_id_value_put(u8 out[DOC_ID_SIZE], sprawl_id id);
sprawl_id doc_id_value_get(const u8 in[DOC_ID_SIZE]);

SprawlResult doc_stroke_create(sprawl_doc *d, sprawl_id id, const u8 *record);
SprawlResult doc_points_put(sprawl_doc *d, sprawl_id id, u32 index, const u8 *chunk);
SprawlResult doc_points_put_prepare(sprawl_doc *d, sprawl_id id, u32 index);
void doc_points_put_apply(sprawl_doc *d, sprawl_id id, u32 index, const u8 *chunk);

SprawlResult doc_stroke_add_dot(sprawl_doc *d, sprawl_id id, sprawl_dot *dot_out);

SprawlResult doc_stroke_get(sprawl_doc *d, sprawl_id id, u8 *stroke_out, bool *found);
SprawlResult doc_points_get(sprawl_doc *d, sprawl_id id, u32 index, u8 *chunk_out, bool *found);
SprawlResult doc_stroke_visible(sprawl_doc *d, sprawl_id id, bool *visible);
SprawlResult doc_context_get(sprawl_doc *d, u64 writer, u32 *max_seq_out);

SprawlResult doc_op_begin(sprawl_doc *d, u8 step, u32 n);
SprawlResult doc_op_read_begin(sprawl_doc *d, u8 step, u32 n);
SprawlResult doc_op_end(sprawl_doc *d, SprawlResult r);

#endif // SPRAWL_DOC_H_
