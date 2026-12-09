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
};

typedef struct {
    sprawl_store *s;
    uint64_t writer;
    uint64_t hlc_last;
    uint32_t seq_last;      // C(writer)
    
    uint8_t step;           // DocStep
} sprawl_doc;

void doc_tables(sprawl_table *tables, uint16_t stroke_size_bytes, uint16_t points_size_bytes);

void doc_init(sprawl_doc *d, sprawl_store *s, uint64_t writer);

sprawl_id doc_id_issue(sprawl_doc *d, uint64_t now_ms);

void doc_id_key_put(uint8_t out[DOC_ID_SIZE], sprawl_id id);
sprawl_id doc_id_key_get(const uint8_t in[DOC_ID_SIZE]);
void doc_id_value_put(uint8_t out[DOC_ID_SIZE], sprawl_id id);
sprawl_id doc_id_value_get(const uint8_t in[DOC_ID_SIZE]);

SprawlResult doc_stroke_create(sprawl_doc *d, sprawl_id id, const uint8_t *record);
SprawlResult doc_points_put(sprawl_doc *d, sprawl_id id, uint32_t index, const uint8_t *chunk);

SprawlResult doc_stroke_add_dot(sprawl_doc *d, sprawl_id id, sprawl_dot *dot_out);

SprawlResult doc_stroke_get(sprawl_doc *d, sprawl_id id, uint8_t *stroke_out, bool *found);
SprawlResult doc_points_get(sprawl_doc *d, sprawl_id id, uint32_t index, uint8_t *chunk_out, bool *found);
SprawlResult doc_stroke_visible(sprawl_doc *d, sprawl_id id, bool *visible);
SprawlResult doc_context_get(sprawl_doc *d, uint64_t writer, uint32_t *max_seq_out);

#endif // SPRAWL_DOC_H_
