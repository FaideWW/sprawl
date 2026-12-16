#ifndef SPRAWL_SCRATCH_H_
#define SPRAWL_SCRATCH_H_

#include "btree.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"

#define SCRATCH_TABLES_MAX 8

// the fl_head, and potentially fl_prev
#define SCRATCH_FL_RESERVE 2
#define SCRATCH_FL_CAP ((PAGE_SIZE_BYTES - 40) / 8) 
#define SCRATCH_CACHE_SLOTS_MIN (RESERVE_PUT + SCRATCH_FL_RESERVE)

_Static_assert(SCRATCH_FL_CAP >= 2 * TREE_HEIGHT_MAX, "scratch freelist page must fit 2*TREE_HEIGHT_MAX frees");

/**
* The scratch freelist differs from the store freelist in that pages 
* freed in scratch may be reused immediately. Since the scratch store is 
* only used for ephemeral data, there is no durable persistence behind it, 
* and therefore we don't need to wait for the new data to be written to disk 
* before reclaiming the freed pages. 
*
* Furthermore, the scratch store's lifecycle is tied to the client session;
* once a session ends (including if the process crashes), there is no expectation 
* that data in the scratch store be available on restart.
*
* The scratch freelist uses a simple LIFO stack - freed pages are pushed into the 
* head of the linked list, and allocations are popped from the top. If the head of 
* the freelist is empty during an allocation, that page will be popped off the list
* and returned.
* 
* Scratch freelist page layout
*   
*   Offset   Size (bytes)   Field           Notes
*   0        32             header          see page.h for header fields. 
*   32       8              u64 prev_head   0 = bottom of the stack
*   40       n              entries      
*/ 

#define SCRATCH_FL_OFFSET_PREV 32 
#define SCRATCH_FL_OFFSET_ENTRIES 40 

enum {
    ScratchStep_None = 0,
    ScratchStep_Put,
    ScratchStep_Get,
    ScratchStep_Seek,
    ScratchStep_Delete,
    ScratchStep_Count,
};

typedef struct {
    sprawl_cache *c;
    sprawl_tree trees[SCRATCH_TABLES_MAX];
    u8 table_count;
    u64 next_page;
    u64 free_head;
    u8 step;
} sprawl_scratch;

void scratch_init(sprawl_scratch *s, sprawl_cache *c, const sprawl_table *tables, u8 table_count);

SprawlResult scratch_put(sprawl_scratch *s, u8 table_index, const u8 *key, const u8 *value);
SprawlResult scratch_get(sprawl_scratch *s, u8 table_index, const u8 *key, u8 *value_out, bool *found_out);
SprawlResult scratch_seek(sprawl_scratch *s, u8 table_index, const u8 *key, u8 *key_out, u8 *value_out, bool *found_out);
SprawlResult scratch_delete(sprawl_scratch *s, u8 table_index, const u8 *key, bool *found_out);

#endif // SPRAWL_SCRATCH_H_
