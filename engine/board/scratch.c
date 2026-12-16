#include <string.h>
#include "scratch.h"
#include "btree.h"
#include "bytes.h"
#include "page.h"
#include "page_cache.h"
#include "result.h"
#include "sprawl_types.h"

void scratch_init(sprawl_scratch *s, sprawl_cache *c, const sprawl_table *tables, u8 table_count) {
    CHECK(table_count > 0 && table_count <= SCRATCH_TABLES_MAX);
    CHECK(c->slot_count >= SCRATCH_CACHE_SLOTS_MIN);
    CHECK(c->in_flight == 0);
    for (u32 i = 0; i < table_count; i++) {
        CHECK(tables[i].id != 0);
        CHECK(tables[i].key_size > 0 && tables[i].key_size <= KEY_SIZE_MAX);
        CHECK(tables[i].value_size <= VALUE_SIZE_MAX);

        for (u32 j = i+1; j < table_count; j++) {
            CHECK(tables[i].id != tables[j].id);
        }
    }

    s->c = c;
    s->c->generation = 1;
    s->table_count = table_count;
    memset(s->trees, 0, sizeof(s->trees));  
    for (u32 i = 0; i < table_count; i++) {
        s->trees[i].table = &tables[i];
    }
    s->next_page = 1;
    s->free_head = 0;
    s->step = 0;
}

static SprawlResult op_begin(sprawl_scratch *s, u8 step, u32 reserve_n) {
    CHECK(s->step == ScratchStep_None || s->step == step);
    if (s->step == ScratchStep_None) {
        SprawlResult r = cache_reserve(s->c, reserve_n + SCRATCH_FL_RESERVE);
        if (r != SprawlResult_OK) return r;
        s->step = step;
    }
    return SprawlResult_OK;
}

static SprawlResult op_read_begin(sprawl_scratch *s, u8 step, u32 reserve_n) {
    CHECK(s->step == ScratchStep_None || s->step == step);
    if (s->step == ScratchStep_None) {
        SprawlResult r = cache_reserve(s->c, reserve_n);
        if (r != SprawlResult_OK) return r;
        s->step = step;
    }
    return SprawlResult_OK;
}

static SprawlResult op_end(sprawl_scratch *s, SprawlResult r) {
    if (r == SprawlResult_Pending) return r;
    cache_unpin_all(s->c);
    s->step = ScratchStep_None;
    return r;
}

static u8 *scratch_fl_page_new(sprawl_scratch *s, u64 page_num) {
    u8 *page = cache_pin_new(s->c, page_num);
    sprawl_page_header h = {
        .kind = PageKind_Freelist,
        .table = 0,
        .level = 0,
        .count = 0,
        .page_num = page_num,
        .generation = s->c->generation,
    };
    page_header_write(page, &h);
    return page;
}

static u64 scratch_alloc_page(void *ctx) {
    sprawl_scratch *s = (sprawl_scratch *)ctx;
    if (s->free_head == 0) return s->next_page++;

    u64 page_num;
    u8 *fl_head = cache_pinned(s->c, s->free_head);
    if (PAGE_COUNT(fl_head) == 0) {
        // recycle the fl_head 
        u64 prev_page_num = get_u64le(fl_head + SCRATCH_FL_OFFSET_PREV);
        cache_drop(s->c, fl_head);

        page_num = s->free_head;
        s->free_head = prev_page_num;
    } else {
        u16 page_count = PAGE_COUNT(fl_head);
        page_count--;
        page_num = get_u64le(fl_head + SCRATCH_FL_OFFSET_ENTRIES + page_count * sizeof(u64));
        put_u16le(fl_head + 8, (u16)page_count);
        cache_mark_dirty(s->c, fl_head);
    }

    return page_num;
}

static void scratch_free_page(void *ctx, u64 page_num) {
    sprawl_scratch *s = (sprawl_scratch *)ctx;
    CHECK(page_num > 0 && page_num < s->next_page);
    u8 *fl_head;
    if (s->free_head == 0) {
        // create a new page for the fl_head. since the freed page is still pinned and may 
        // be dropped, we can't immediately use it as the new list page. so freeing 
        // a page into an empty freelist actually creates two allocatable pages.
        fl_head = scratch_fl_page_new(s, s->next_page++);
        s->free_head = PAGE_PAGENUM(fl_head);
    } else {
        fl_head = cache_pinned(s->c, s->free_head);
        if (PAGE_COUNT(fl_head) >= SCRATCH_FL_CAP) {
            // push a new fl page
            u8* new_head = scratch_fl_page_new(s, s->next_page++);
            put_u64le(new_head + SCRATCH_FL_OFFSET_PREV, PAGE_PAGENUM(fl_head));
            fl_head = new_head;
            s->free_head = PAGE_PAGENUM(fl_head);
        }
    }
    u16 page_count = PAGE_COUNT(fl_head);
    put_u64le(fl_head + SCRATCH_FL_OFFSET_ENTRIES + (page_count * sizeof(u64)), page_num);
    put_u16le(fl_head + 8, page_count + 1);
    cache_mark_dirty(s->c, fl_head);
}

static sprawl_alloc scratch_alloc(sprawl_scratch *s) {
    return (sprawl_alloc){
        (void *)s, scratch_alloc_page, scratch_free_page,
    };
}

static bool scratch_fl_verify(sprawl_scratch *s, const u8 *page, bool is_head) {
    if (PAGE_COUNT(page) > SCRATCH_FL_CAP) return false;
    u64 prev_page_num = get_u64le(page + SCRATCH_FL_OFFSET_PREV);
    if (prev_page_num >= s->next_page || prev_page_num == PAGE_PAGENUM(page)) return false;
    for (u32 i = 0; i < PAGE_COUNT(page); i++) {
        u64 page_num = get_u64le(page + SCRATCH_FL_OFFSET_ENTRIES + i*sizeof(u64));
        if (page_num == 0 || page_num >= s->next_page) return false;
    }

    // all non-head pages must be full
    if (!is_head && PAGE_COUNT(page) != SCRATCH_FL_CAP) return false;

    return true;
}

static SprawlResult scratch_fl_prepare(sprawl_scratch *s) {
    if (s->free_head == 0) return SprawlResult_OK;
    
    u8 *fl_head;
    SprawlResult r = cache_pin(s->c, s->free_head, PageKind_Freelist, 0, &fl_head);
    if (r != SprawlResult_OK) return r;
    if (!scratch_fl_verify(s, fl_head, true)) return SprawlResult_Corrupt;

    if (PAGE_COUNT(fl_head) + 1 < TREE_HEIGHT_MAX) {
        u64 prev_page_num = get_u64le(fl_head + SCRATCH_FL_OFFSET_PREV);
        if (prev_page_num != 0) {
            u8 *fl_prev;
            r = cache_pin(s->c, prev_page_num, PageKind_Freelist, 0, &fl_prev);
            if (r != SprawlResult_OK) return r;
            if (!scratch_fl_verify(s, fl_prev, false)) return SprawlResult_Corrupt;
        }
    }
    return r;
}

SprawlResult scratch_put(sprawl_scratch *s, u8 table_index, const u8 *key, const u8 *value) {
    CHECK(table_index < s->table_count);
    sprawl_tree *tree = &s->trees[table_index];
    SprawlResult r = op_begin(s, ScratchStep_Put, RESERVE_PUT);
    if (r == SprawlResult_OK) {
        r = result_fold(r, scratch_fl_prepare(s));
        r = result_fold(r, btree_insert_prepare(s->c, tree, key));
    }
    if (r != SprawlResult_OK) return op_end(s, r);

    sprawl_alloc alloc = scratch_alloc(s);
    btree_insert_apply(s->c, &alloc, tree, key, value);

    return op_end(s, SprawlResult_OK);
}

SprawlResult scratch_get(sprawl_scratch *s, u8 table_index, const u8 *key, u8 *value_out, bool *found_out) {
    CHECK(table_index < s->table_count);
    sprawl_tree *tree = &s->trees[table_index];
    SprawlResult r = op_read_begin(s, ScratchStep_Get, RESERVE_GET);
    if (r == SprawlResult_OK) r = btree_get(s->c, tree, key, value_out, found_out);
    return op_end(s, r);
}
SprawlResult scratch_seek(sprawl_scratch *s, u8 table_index, const u8 *key, u8 *key_out, u8 *value_out, bool *found_out) {
    CHECK(table_index < s->table_count);
    sprawl_tree *tree = &s->trees[table_index];
    SprawlResult r = op_read_begin(s, ScratchStep_Seek, RESERVE_SEEK);
    if (r == SprawlResult_OK) r = btree_seek(s->c, tree, key, key_out, value_out, found_out);
    return op_end(s, r);
}
SprawlResult scratch_delete(sprawl_scratch *s, u8 table_index, const u8 *key, bool *found_out) {
    CHECK(table_index < s->table_count);
    sprawl_tree *tree = &s->trees[table_index];
    SprawlResult r = op_begin(s, ScratchStep_Delete, RESERVE_DELETE);
    if (r == SprawlResult_OK) {
        r = result_fold(r, scratch_fl_prepare(s));
        r = result_fold(r, btree_delete_prepare(s->c, tree, key, found_out));
    }
    if (r != SprawlResult_OK) return op_end(s, r);

    if (*found_out) {
        sprawl_alloc alloc = scratch_alloc(s);
        btree_delete_apply(s->c, &alloc, tree, key);
    }

    return op_end(s, SprawlResult_OK);
}
