#ifndef SPRAWL_FREELIST_H_
#define SPRAWL_FREELIST_H_

#include <stdint.h>
#include "alloc.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"

/**
*   LIST PAGE FORMAT 
*   Offset   Size (bytes)   Field           Notes
*   0        32             header          see page.h for header fields
*   32       8              next_pagenum    the next page in the linked list
*   40       4              next_remaining  entries still active on the next page
*   44       4              reserved        
*   48       n              entries      
*/ 

#define FL_LINK_OFFSET    32 
#define FL_ENTRIES_OFFSET 48
#define FL_CAP ((PAGE_SIZE_BYTES - FL_ENTRIES_OFFSET) / 8)
_Static_assert(FL_CAP >= 2, "list page must hold at least 2 entries");

// ceil((3T) / (FL_CAP - 1))
// the upper bound of overflow pages needed (number of pages retired / worst-case capacity per overflow page)
//  - up to 2*T B+tree frees
//  - up to T allocations which exhaust a freelist src page 
// (an overflow page's capacity may be immediately reduced by 1 if creating it exhausts the src page it came from)
#define FL_OVERFLOW(T) ((3 * (T) + FL_CAP - 2) / (FL_CAP - 1)) 

// the upper bound of cache slots the freelist must pin
// - up to 3 slots for the freelist mutable pages (copy, overflow_tail, overflow_head)
// - 1 if fl_start allocates a new list head
// - up to T + FL_OVERFLOW(T) for the src chain (T b+tree allocations and OVERFLOW(T) overflow page allocations)
// - up to FL_OVERFLOW(T) for the overflow pages themselves
#define FL_RESERVE(T) ((T) + 2 * FL_OVERFLOW(T) + 4)

typedef struct {
    u64 page;      // 0 = none (end of chain)
    u32 remaining;
} fl_cursor;
    
typedef struct {
    sprawl_cache *c;
    fl_cursor    src;           // list suffix as of the last advancement
    fl_cursor    copy;          // COW'd head of `src`; pages freed in this advancement are written here (or to overflow if full)
    u32     usable;        // [0, usable) entries in `copy` that can be re-allocated this advancement

    // the overflow list holds any frees that `copy` can't accommodate. this list is 
    // allocated on-demand, and is empty otherwise. at the end of an advancement, if this 
    // list is non-empty, its head becomes the new `src`.
    u64     overflow_tail; // this page's link points to `copy`, so we need to hold a reference to keep it updated
    fl_cursor    overflow_head; 

    u64     page_count;    // total logical file size (maximum valid page number + 1)
} sprawl_freelist;

typedef struct {
    fl_cursor current;
    u32 hops;
    u64 entries;
    bool started;
    bool waiting;
} freelist_check_state;

// validates the freelist cursor is either empty, or valid
bool fl_cursor_verify(fl_cursor c, u64 page_count);

// computes the number of freelist pages needed to support the given tree reservation count,
// then pins and validates those pages in the cache. the tree reservation count represents the 
// number of pages the btree may visit during the upcoming operation. the freelist must pin 
// enough list pages to supply every allocation an operation might need (recall that the first 
// update to a page requires a copy-on-write allocation)
//
// note that allocations may also free pages: if the last entry in a list page is allocated, 
// that list page can also be freed.
//
// returns the underlying error if pinning fails, or OK if successful.
SprawlResult freelist_prepare(sprawl_freelist *f, u32 tree_reservations);

SprawlResult freelist_init(sprawl_freelist *f, sprawl_cache *c, fl_cursor head, u64 page_count);

// returns the current head of the freelist (src, copy, or overflow_head)
fl_cursor freelist_head(const sprawl_freelist *f);

// advances the freelist head, making any pages freed since the last advance available for 
// reclamation and clearing any intermediate state
void freelist_advance(sprawl_freelist *f);

// consistency check on the freelist. calls `visit` once per page, and writes `entries_out` 
// with the total number of free page numbers. The caller must provide a zeroed 
// `freelist_check_state`. Returns Pending if the check is waiting for an IO operation (the 
// caller must retry after polling the cache), OK if the freelist is consistent, Corrupt if 
// not, or the underlying error if reservation or pinning fails. The caller must not modify 
// the freelist until check returns a value that is not Pending.
// must not be called mid-step; check manages its own reservations, pinning, and unpinning
SprawlResult freelist_check(sprawl_freelist *f, freelist_check_state *s, 
                            void (*visit)(void *ctx, u64 page_num), 
                            void *ctx, u64 *entries_out);

sprawl_alloc freelist_alloc(sprawl_freelist *f);

#endif // SPRAWL_FREELIST_H_
