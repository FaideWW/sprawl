#include "page_cache.h"
#include "io.h"
#include "page.h"
#include "profile.h"
#include "result.h"
#include "sprawl_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define CACHE_COMPLETION_BUFFER_SIZE 256

static void request_io(sprawl_cache *c, sprawl_io_request *r) {
    c->io.submit(c->io.ctx, r);
    c->in_flight++;
}

static void slot_set_state(sprawl_cache *c, u32 idx, u8 new_state) {
    CHECK(idx < c->slot_count);
    CHECK(c->state_count[c->slots[idx].state] > 0);
    c->state_count[c->slots[idx].state]--;
    c->state_count[new_state]++;
    c->slots[idx].state = new_state;
}

// writes a dirty slot to the io adapter. the slot 
// must be unpinned, since a pinned slot can still change
static void write_slot(sprawl_cache *c, u32 idx) {
    CHECK(idx < c->slot_count);
    CHECK(!c->slots[idx].pinned);
    CHECK(c->slots[idx].state == SlotState_Dirty);
    CHECK(c->slots[idx].error == SprawlResult_OK);
    u64 page_num = c->slots[idx].page_num;
    u8 *page = c->pages[idx];

    sprawl_page_header h;
    page_header_read(page, &h);
    CHECK(h.page_num == page_num);
    CHECK(h.generation == c->generation);

    page_checksum_write(page);

    sprawl_io_request r = {
        .op = IoOp_Write,
        .tag = idx, 
        .page_num = page_num,
        .page = c->pages[idx],
    };

    request_io(c, &r);
    slot_set_state(c, idx, SlotState_Writing);
}

static u32 victim(sprawl_cache *c) {
    for (u32 i = 0; i < c->slot_count * 2; i++) {
        u32 idx = c->hand;
        sprawl_cache_slot *s = &c->slots[idx];
        c->hand = (idx + 1) % c->slot_count;

        if (s->state == SlotState_Free) return idx;
        if (s->state == SlotState_Clean && !s->pinned) {
            if (!s->referenced) return idx;
            s->referenced = false;
        }
    }

    CHECK(false);
    return 0;
}

// splitmix64
static u32 pagenum_hash(u64 page_num) {
    u64 h = page_num;
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return (u32)h;
}

static u32 bucket_find_slot(sprawl_cache *c, u64 page_num) {
    u32 hash = pagenum_hash(page_num);
    u32 home = hash & (c->bucket_count-1);
    for (u32 i = 0; i < c->bucket_count; i++) {
        u32 index = (home + i) & (c->bucket_count-1);
        sprawl_cache_bucket entry = c->buckets[index];

        if (entry.slot == CACHE_SLOT_NONE || entry.page_num == page_num) return index;
    }
    CHECK(false);
}

static u32 bucket_lookup(sprawl_cache *c, u64 page_num) {
    u32 index = bucket_find_slot(c, page_num);
    return c->buckets[index].slot;
}

static void bucket_set(sprawl_cache *c, u64 page_num, u32 slot_idx) {
    u32 index = bucket_find_slot(c, page_num);
    CHECK(c->buckets[index].slot == CACHE_SLOT_NONE);
    c->buckets[index].page_num = page_num;
    c->buckets[index].slot = slot_idx;
}

static void bucket_delete(sprawl_cache *c, u64 page_num) {
    u32 index = bucket_find_slot(c, page_num);
    CHECK(c->buckets[index].slot != CACHE_SLOT_NONE);
    c->buckets[index].slot = CACHE_SLOT_NONE;
  
    u32 mask = c->bucket_count - 1;
    u32 hole = index;
    for (u32 step = 1; step < c->bucket_count; step++) {
        u32 current = (index + step) & mask;
        if (c->buckets[current].slot == CACHE_SLOT_NONE) return;

        u32 nat = pagenum_hash(c->buckets[current].page_num) & mask;

        // if the entry belongs in this cluster, shift it
        if (((hole - nat) & mask) <= ((current - nat) & mask)) {
            c->buckets[hole] = c->buckets[current];
            hole = current;
            c->buckets[hole].slot = CACHE_SLOT_NONE;
        }
    }

    CHECK(false);
}

static void slot_free(sprawl_cache *c, u32 idx) {
    CHECK(idx < c->slot_count);
    if (c->slots[idx].state != SlotState_Free) {
        bucket_delete(c, c->slots[idx].page_num);
        c->slots[idx].error = SprawlResult_OK;
        slot_set_state(c, idx, SlotState_Free);
        c->slots[idx].validated = false;
    }
}

static void slot_pin(sprawl_cache *c, u32 idx) {
    CHECK(idx < c->slot_count);
    CHECK(!c->slots[idx].pinned);
    c->slots[idx].pinned = true;
    c->slots[idx].pin_next = c->pin_head; 
    c->pin_head = idx;
}

static void slot_unpin_one(sprawl_cache *c, u32 idx) {
    CHECK(idx < c->slot_count);
    CHECK(c->slots[idx].pinned);
    u32 *link = &c->pin_head;
    while (*link != idx) {
        CHECK(*link != CACHE_SLOT_NONE);
        link = &c->slots[*link].pin_next;
    }

    *link = c->slots[idx].pin_next;

    c->slots[idx].pinned = false;
    c->slots[idx].pin_next = CACHE_SLOT_NONE;
}

void cache_init(sprawl_cache *c, u8 (*pages)[PAGE_SIZE_BYTES], 
                sprawl_cache_slot *slots, u32 slot_count, 
                sprawl_cache_bucket *buckets, u32 bucket_count,
                sprawl_io io) {
    CHECK(pages != NULL);
    CHECK(slots != NULL);
    CHECK(slot_count > 0);
    CHECK(slot_count <= UINT32_MAX / 2);
    CHECK(buckets != NULL);
    CHECK(bucket_count >= slot_count * 2);
    CHECK(is_power_of_two(bucket_count));
    // at most one request per slot, plus superblock and flush
    CHECK(io.capacity >= slot_count + 2); 
    c->pages = pages;
    c->slots = slots;
    c->slot_count = slot_count;
    c->buckets = buckets;
    c->bucket_count = bucket_count;
    c->hand = 0;
    c->write_hand = 0;
    c->reserved = 0;
    c->pin_head = CACHE_SLOT_NONE;
    c->write_errors = 0;
    c->generation = 0;
    c->in_flight = 0;
    c->raw_state = RawState_Idle;
    c->io = io;

    for (u32 i = 0; i < c->slot_count; i++) {
        c->slots[i].page_num = 0;
        c->slots[i].state = SlotState_Free;
        c->slots[i].pinned = false;
        c->slots[i].referenced = false;
        c->slots[i].validated = false;
        c->slots[i].error = SprawlResult_OK;
        c->slots[i].pin_next = CACHE_SLOT_NONE;
    }

    for (u32 i = 0; i < c->bucket_count; i++) {
        c->buckets[i].slot = CACHE_SLOT_NONE;
    }
    
    memset(c->state_count, 0, sizeof(c->state_count));
    c->state_count[SlotState_Free] = slot_count;
}

SprawlResult cache_reserve(sprawl_cache *c, u32 n) {
    CHECK(c->reserved == 0);
    CHECK(n <= c->slot_count);
    CHECK(c->pin_head == CACHE_SLOT_NONE);
    CHECK(c->state_count[SlotState_Failed] == 0);

    SprawlResult r_error = SprawlResult_OK;

    // collect and drain write errors
    if (c->write_errors > 0) {
        for (u32 i = 0; i < c->slot_count; i++) {
            if (c->slots[i].state == SlotState_Dirty) { 
                r_error = result_fold(r_error, c->slots[i].error); 
                c->slots[i].error = SprawlResult_OK;
            }
        }

        c->write_errors = 0;
        if (r_error != SprawlResult_OK) return r_error;
    }

    if (c->state_count[SlotState_Writing] > 0) return SprawlResult_Pending;

    u32 ready = c->state_count[SlotState_Free] + c->state_count[SlotState_Clean];
    u32 in_progress = c->state_count[SlotState_Reading] + c->state_count[SlotState_Writing];
    if (ready >= n) { 
        c->reserved = n;
        return SprawlResult_OK; 
    }

    if (ready + in_progress >= n) return SprawlResult_Pending;

    // write dirty slots early to make room
    u32 goal = (n > c->slot_count / 16) ? n : (c->slot_count / 16);
    for (u32 i = 0; i < c->slot_count * 2; i++) {
        u32 idx = c->write_hand;
        sprawl_cache_slot *s = &c->slots[idx];
        c->write_hand = (idx + 1) % c->slot_count;

        if (s->state != SlotState_Dirty) continue;
        if (s->referenced == true) { 
            s->referenced = false; 
        } else {
            write_slot(c, idx);
            in_progress++;
        }

        if (ready + in_progress >= goal) break;
    }

    CHECK(ready + in_progress >= n);
    return SprawlResult_Pending;
}

static u32 cache_find(sprawl_cache *c, u64 page_num) {
    u32 idx = bucket_lookup(c, page_num);
    return (idx == CACHE_SLOT_NONE) ? c->slot_count : idx;
}

SprawlResult cache_pin(sprawl_cache *c, u64 page_num, PageKind kind, u8 table, u8 **page_out) {
    CHECK(page_out != NULL);
    u32 idx = cache_find(c, page_num);
    if (idx < c->slot_count) {
        // cache hit; re-verify the cached page is what the caller requested
        if (c->slots[idx].state == SlotState_Reading || c->slots[idx].state == SlotState_Writing) {
            // fall through
        } else if (c->slots[idx].state == SlotState_Failed) {
            return c->slots[idx].error;
        } else if (c->slots[idx].state == SlotState_Clean || c->slots[idx].state == SlotState_Dirty) {
            SprawlResult r = page_header_verify(c->pages[idx], page_num, kind, table, c->generation);
            if (r != SprawlResult_OK) return r;
        } else {
            CHECK(false);
        }
    } else {
        // cache miss; fetch the page 
        idx = victim(c);
        slot_free(c, idx);
        c->slots[idx].error = SprawlResult_OK;
        c->slots[idx].page_num = page_num;
        c->slots[idx].validated = false;
        slot_set_state(c, idx, SlotState_Reading);
        bucket_set(c, page_num, idx);
        sprawl_io_request r = {
            .op = IoOp_Read,
            .page_num = page_num,
            .page = c->pages[idx],
            .tag = idx,
        };
        request_io(c, &r);
    }

    sprawl_cache_slot *slot = &c->slots[idx];
    if (!slot->pinned) {
        // if this is a new pin, consume a reserved slot
        CHECK(c->reserved > 0);
        c->reserved--;
        slot_pin(c, idx);
    }

    slot->referenced = true;

    if (slot->state == SlotState_Reading || slot->state == SlotState_Writing) return SprawlResult_Pending;
    *page_out = c->pages[idx];
    return SprawlResult_OK;
}

u8 *cache_pin_new(sprawl_cache *c, u64 page_num) {
    u32 existing = cache_find(c, page_num);
    CHECK(existing == c->slot_count);
    CHECK(c->reserved > 0);

    u32 idx = victim(c);
    slot_free(c, idx);
    slot_set_state(c, idx, SlotState_Dirty);
    bucket_set(c, page_num, idx);
    slot_pin(c, idx);

    sprawl_cache_slot *slot = &c->slots[idx];
    slot->page_num = page_num;
    slot->referenced = true;
    slot->validated = true;

    u8 *page = c->pages[idx];
    memset(page, 0, PAGE_SIZE_BYTES);

    c->reserved -= 1;
    return page;
}

u8 *cache_pinned(sprawl_cache *c, u64 page_num) {
    u32 existing = cache_find(c, page_num);
    CHECK(existing < c->slot_count);
    CHECK(c->slots[existing].pinned == true);
    return c->pages[existing];
}

void cache_poll(sprawl_cache *c) {
    sprawl_io_completion completions[CACHE_COMPLETION_BUFFER_SIZE]; 
    u32 completed = c->io.complete(c->io.ctx, completions, CACHE_COMPLETION_BUFFER_SIZE);
   
    CHECK(completed <= c->in_flight);
    c->in_flight -= completed;
    for (u32 i = 0; i < completed; i++) {
        sprawl_io_completion *comp = &completions[i];
        if (comp->tag == CACHE_TAG_RAW) {
            CHECK(c->raw_state == RawState_InFlight);
            c->raw_state = RawState_Done;
            c->raw_result = comp->result;
            continue;
        }
        CHECK(comp->tag < c->slot_count);
        sprawl_cache_slot *s = &c->slots[comp->tag];
        if (s->state == SlotState_Reading) {
            SprawlResult r = comp->result;
            if (r == SprawlResult_OK) r = page_checksum_verify(c->pages[comp->tag]);
            if (r != SprawlResult_OK) { 
                if (s->pinned) {
                    slot_set_state(c, comp->tag, SlotState_Failed);
                    s->error = r;
                } else {
                    slot_free(c, comp->tag);
                }
            } else {
                slot_set_state(c, comp->tag, SlotState_Clean);
            }
        } else if (s->state == SlotState_Writing) {
            if (comp->result == SprawlResult_OK) {
                slot_set_state(c, comp->tag, SlotState_Clean);
            } else {
                slot_set_state(c, comp->tag, SlotState_Dirty);
                s->error = comp->result;
                c->write_errors++;
            }
        } else {
            CHECK(false);
        }
    }
}

static u32 slot_of(sprawl_cache *c, const u8 *page) {
    ptrdiff_t offset = (page - c->pages[0]);
    CHECK(offset >= 0);
    CHECK(offset < (ptrdiff_t)c->slot_count * PAGE_SIZE_BYTES);
    CHECK(offset % PAGE_SIZE_BYTES == 0);
    return (u32)(offset / PAGE_SIZE_BYTES);
}

void cache_mark_dirty(sprawl_cache *c, u8 *page) {
    u32 idx = slot_of(c, page);
    
    sprawl_cache_slot *slot = &c->slots[idx];
    CHECK(slot->pinned);
    CHECK(slot->state == SlotState_Clean || slot->state == SlotState_Dirty);

    sprawl_page_header h;
    page_header_read(page, &h);
    CHECK(h.generation == c->generation);

    slot_set_state(c, idx, SlotState_Dirty);
}

void cache_cow(sprawl_cache *c, u8 *page, u64 page_num_new) {
    u32 exist = cache_find(c, page_num_new);
    CHECK(exist == c->slot_count);
    u32 idx = slot_of(c, page);

    sprawl_cache_slot *slot = &c->slots[idx];
    CHECK(slot->pinned);
    CHECK(slot->state == SlotState_Clean || slot->state == SlotState_Dirty);
    
    bucket_delete(c, slot->page_num);
    slot->page_num = page_num_new;
    bucket_set(c, page_num_new, idx);

    sprawl_page_header h;
    page_header_read(page, &h);
    CHECK(h.generation < c->generation);
    h.page_num = page_num_new;
    h.generation = c->generation;
    page_header_write(page, &h);

    slot_set_state(c, idx, SlotState_Dirty);
}

void cache_drop(sprawl_cache *c, const u8 *page) {
    u32 idx = slot_of(c, page);
    sprawl_cache_slot *slot = &c->slots[idx];
    CHECK(slot->state == SlotState_Clean || slot->state == SlotState_Dirty);

    if (slot->pinned) slot_unpin_one(c, idx);
    slot_free(c, idx);
    slot->referenced = false;
}

void cache_unpin_all(sprawl_cache *c) {
    u32 current = c->pin_head;
    while (current != CACHE_SLOT_NONE) {
        sprawl_cache_slot *slot = &c->slots[current];
        if (slot->state == SlotState_Failed) slot_free(c, current);
        slot->pinned = false;
        current = slot->pin_next;
        slot->pin_next = CACHE_SLOT_NONE;
    }

    c->pin_head = CACHE_SLOT_NONE;
    c->reserved = 0;
}

SprawlResult cache_write_dirty(sprawl_cache *c) {
    bool pending = false;
    SprawlResult error_r = SprawlResult_OK;
    for (u32 i = 0; i < c->slot_count; i++) {
        sprawl_cache_slot *s = &c->slots[i];
        if (s->state == SlotState_Dirty && s->error != SprawlResult_OK) { 
            error_r = result_fold(error_r, s->error);
            s->error = SprawlResult_OK;
        }
    }

    c->write_errors = 0;
    if (error_r != SprawlResult_OK) return error_r;

    for (u32 i = 0; i < c->slot_count; i++) {
        sprawl_cache_slot *s = &c->slots[i];
        if (s->state == SlotState_Dirty) {
            pending = true;
            write_slot(c, i);
        } else if (s->state == SlotState_Writing) {
            pending = true;
        }
    }

    return pending ? SprawlResult_Pending : SprawlResult_OK;
}

SprawlResult cache_raw(sprawl_cache *c, IoOp op, u64 page_num, u8 *buf) {
    if (c->raw_state == RawState_Idle) {
        CHECK(c->state_count[SlotState_Writing] == 0);
        sprawl_io_request r = {
            .op = (u8)op,
            .page = buf,
            .page_num = page_num,
            .tag = CACHE_TAG_RAW,
        };
        request_io(c, &r);
        c->raw_state = RawState_InFlight;
        return SprawlResult_Pending;
    }
    if (c->raw_state == RawState_InFlight) return SprawlResult_Pending;
    c->raw_state = RawState_Idle;
    return c->raw_result;
}

SprawlResult cache_flush(sprawl_cache *c) {
    return cache_raw(c, IoOp_Flush, 0, NULL);
}

bool cache_validated(sprawl_cache *c, const u8 *page) {
    u32 idx = slot_of(c, page);
    CHECK(c->slots[idx].pinned);
    CHECK(c->slots[idx].state == SlotState_Clean || c->slots[idx].state == SlotState_Dirty);
    return c->slots[idx].validated;
}

void cache_set_validated(sprawl_cache *c, const u8 *page) {
    u32 idx = slot_of(c, page);
    CHECK(c->slots[idx].pinned);
    CHECK(c->slots[idx].state == SlotState_Clean || c->slots[idx].state == SlotState_Dirty);
    c->slots[idx].validated = true;
}

u64 cache_generation_of(sprawl_cache *c, u64 page_num) {
    u32 idx = bucket_lookup(c, page_num);
    if (idx == CACHE_SLOT_NONE) return 0;
    CHECK(c->slots[idx].pinned);
    CHECK(c->slots[idx].state == SlotState_Clean || c->slots[idx].state == SlotState_Dirty);
    u8 *page = c->pages[idx];
    return PAGE_GENERATION(page);
}

void cache_drop_all(sprawl_cache *c) {
    CHECK(c->in_flight == 0);
    for (u32 i = 0; i < c->slot_count; i++) {
        c->slots[i].state = SlotState_Free;
        c->slots[i].pinned = false;
        c->slots[i].pin_next = CACHE_SLOT_NONE;
        c->slots[i].referenced = false;
        c->slots[i].validated = false;
        c->slots[i].error = SprawlResult_OK;
    }

    for (u32 i = 0; i < c->bucket_count; i++) {
        c->buckets[i].slot = CACHE_SLOT_NONE;
    }

    c->pin_head = CACHE_SLOT_NONE;
    c->reserved = 0;
    c->write_errors = 0;
    memset(c->state_count, 0, sizeof(c->state_count));
    c->state_count[SlotState_Free] = c->slot_count;
}
