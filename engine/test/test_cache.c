#include <stdint.h>
#include <string.h>

#include "mem_io.h"
#include "page.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "store.h"
#include "tests.h"

#define INITIAL_PAGES 32
#define PINS_MAX 8
#define NEWS_MAX 4

_Static_assert(INITIAL_PAGES >= STORE_CACHE_SLOTS_MIN, "must initialize enough pages to fill the whole cache");

static u8 model[MEM_IO_PAGES_MAX][PAGE_SIZE_BYTES]; // expected bytes table
static u64 live[MEM_IO_PAGES_MAX];                  // page numbers
static u32 live_count;
static u64 next_page;

static sprawl_cache_slot slots[STORE_CACHE_SLOTS_MIN];
static u8 pages[STORE_CACHE_SLOTS_MIN][PAGE_SIZE_BYTES]; 
static sprawl_cache_bucket buckets[CACHE_BUCKETS(STORE_CACHE_SLOTS_MIN)];
static sprawl_cache c;
static mem_io m;

static void test_cache_init(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    for (u32 i = 0; i < INITIAL_PAGES; i++) {
        sprawl_page_header h = {
            .kind = PageKind_Leaf,
            .table = 1,
            .level = 0,
            .count = 50,
            .page_num = (u64)i,
            .generation = 1,
        };
        page_header_write(m.pages[i], &h);

        for (u32 j = PAGE_HEADER_SIZE_BYTES; j < PAGE_SIZE_BYTES; j++) {
            m.pages[i][j] = (u8)rng_next(rng);
        }

        page_checksum_write(m.pages[i]);

        memcpy(model[i], m.pages[i], PAGE_SIZE_BYTES);
        memcpy(m.flushed[i], m.pages[i], PAGE_SIZE_BYTES);
    }

    for (u32 i = 0; i < INITIAL_PAGES; i++) {
        live[i] = i;
    }

    live_count = INITIAL_PAGES;
    next_page = INITIAL_PAGES;
    
    sprawl_io io = mem_io_adapter(&m);
    cache_init(&c, pages, slots, STORE_CACHE_SLOTS_MIN, buckets, CACHE_BUCKETS(STORE_CACHE_SLOTS_MIN), io);
    c.generation = 2;
}

static void modify(u8 *page, u64 *rng) {
    sprawl_page_header h;
    page_header_read(page, &h);
    if (h.generation < c.generation) {
        cache_cow(&c, page, next_page);
        live[live_count++] = next_page++;
        CHECK(next_page < MEM_IO_PAGES_MAX);
        page_header_read(page, &h);
    } else {
        cache_mark_dirty(&c, page);
    }

    page[PAGE_HEADER_SIZE_BYTES + rng_next(rng) % (PAGE_SIZE_BYTES - PAGE_HEADER_SIZE_BYTES)] = (u8)rng_next(rng);
    memcpy(model[h.page_num], page, PAGE_SIZE_BYTES);
}

static u8 *page_create(u64 *rng) {
    u8 *page = cache_pin_new(&c, next_page);
    for (u32 j = 0; j < PAGE_SIZE_BYTES; j++) {
        CHECK(page[j] == 0x00);
    }

    sprawl_page_header h = {
        .kind = PageKind_Leaf,
        .table = 1,
        .level = 0,
        .count = 50,
        .page_num = next_page,
        .generation = c.generation,
    };

    page_header_write(page, &h);

    for (u32 j = PAGE_HEADER_SIZE_BYTES; j < PAGE_SIZE_BYTES; j++) {
        page[j] = (u8)rng_next(rng);
    }

    memcpy(model[next_page], page, PAGE_SIZE_BYTES);
    live[live_count++] = next_page++;

    return page;
}

static void test_cache_random(u64 *rng) {
    _Static_assert(PINS_MAX + NEWS_MAX <= STORE_CACHE_SLOTS_MIN, "step must fit in the cache");
    test_cache_init(rng);

    for (u32 step = 0; step < 700; step++) {
        u64 picked[PINS_MAX];
        u32 picked_count = (rng_next(rng) % PINS_MAX) + 1;

        for (u32 i = 0; i < picked_count; i++) {
            picked[i] = live[rng_next(rng) % live_count];
        }

        u32 distinct = 0;
        for (u32 i = 0; i < picked_count; i++) {
            bool seen = false;
            for (u32 j = 0; j < i; j++) {
                if (picked[j] == picked[i]) seen = true;
            }
            if (!seen) distinct++;
        }
        
        SprawlResult r;
        u32 new_count = (u32)(rng_next(rng) % (NEWS_MAX + 1));
        RUN(&c, r, cache_reserve(&c, distinct + new_count));
        CHECK(r == SprawlResult_OK);

        // prepare
        u8 *pinned[PINS_MAX];
        for (u32 i = 0; i < picked_count; i++) {
            sprawl_page_header h;
            page_header_read(model[picked[i]], &h);
            RUN(&c, r, cache_pin(&c, picked[i], h.kind, h.table, &pinned[i]));
            CHECK(r == SprawlResult_OK);

            CHECK(memcmp(pinned[i] + 4, model[picked[i]] + 4, PAGE_SIZE_BYTES - 4) == 0);

        }

        // apply
        for (u32 i = 0; i < picked_count; i++) {
            if (rng_next(rng) % 10 < 5) {
                modify(pinned[i], rng);
            }
        }

        for (u32 i = 0; i < new_count; i++) {
            page_create(rng);
        }

        CHECK(c.reserved == 0);
        cache_unpin_all(&c);

        // persist (25% chance)
        if (rng_next(rng) % 4 == 0) {
            RUN(&c, r, cache_write_dirty(&c));
            CHECK(r == SprawlResult_OK);
            RUN(&c, r, cache_flush(&c));
            CHECK(r == SprawlResult_OK);
            c.generation++;
        }
    }
}

static void test_cache_all_dirty(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_OK);
    for (u32 i = 0; i < STORE_CACHE_SLOTS_MIN; i++) {
        page_create(rng);
    }

    cache_unpin_all(&c);

    u32 expected_writes = rng_next(rng) % STORE_CACHE_SLOTS_MIN + 1;
    
    RUN(&c, r, cache_reserve(&c, expected_writes));
    CHECK(r == SprawlResult_OK);
}

static void test_cache_reserve_write_fail(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_OK);
    for (u32 i = 0; i < STORE_CACHE_SLOTS_MIN; i++) {
        page_create(rng);
    }

    cache_unpin_all(&c);

    m.fail_call = m.calls + 1 + rng_next(rng) % STORE_CACHE_SLOTS_MIN;
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_IOError);
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_OK);

    for (u64 n = INITIAL_PAGES; n < next_page; n++) {
        CHECK(memcmp(m.pages[n] + 4, model[n] + 4, PAGE_SIZE_BYTES - 4) == 0);
    }
}

static void test_cache_pin_read_fail(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);

    m.fail_call = m.calls + 1;

    sprawl_page_header h;
    page_header_read(model[0], &h);

    u8 *page;
    RUN(&c, r, cache_pin(&c, 0, h.kind, h.table, &page));
    CHECK(r == SprawlResult_IOError);

    // attempting pin on a failed page should not 
    // trigger another read
    u64 reads = m.reads;
    RUN(&c, r, cache_pin(&c, 0, h.kind, h.table, &page));
    CHECK(r == SprawlResult_IOError);
    CHECK(m.reads == reads);

    // starting a new step resets failed state, allowing the read to succeed
    cache_unpin_all(&c);
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);
    reads = m.reads;
    RUN(&c, r, cache_pin(&c, 0, h.kind, h.table, &page));
    CHECK(r == SprawlResult_OK);
    CHECK(m.reads - reads == 1);


    CHECK(memcmp(page, model[0], PAGE_SIZE_BYTES) == 0);
}

static void test_cache_corrupted_read(u64 *rng) {
    test_cache_init(rng);

    u32 corrupt_page = rng_next(rng) % INITIAL_PAGES;

    u8 *b = &m.pages[corrupt_page][rng_next(rng) % PAGE_SIZE_BYTES];
    *b ^= (u8)(0x01 << (rng_next(rng) % 8));
 
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);
    sprawl_page_header h;
    page_header_read(model[corrupt_page], &h);
    u8 *page;
    RUN(&c, r, cache_pin(&c, corrupt_page, h.kind, h.table, &page));
    CHECK(r == SprawlResult_Corrupt);

    cache_unpin_all(&c);
    cache_drop_all(&c);
    // reset corrupt page
    memcpy(m.pages[corrupt_page], model[corrupt_page], PAGE_SIZE_BYTES);

    RUN(&c, r, cache_reserve(&c, 2));
    CHECK(r == SprawlResult_OK);
    page_header_read(model[corrupt_page], &h);
    RUN(&c, r, cache_pin(&c, corrupt_page, PageKind_Leaf, h.table, &page));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, cache_pin(&c, corrupt_page, PageKind_Branch, h.table, &page));
    CHECK(r == SprawlResult_Corrupt);
}

static void test_cache_drop(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, 2));
    CHECK(r == SprawlResult_OK);

    u32 page_num = rng_next(rng) % INITIAL_PAGES;
    sprawl_page_header h;
    page_header_read(model[page_num], &h);
    u8 *page;
    RUN(&c, r, cache_pin(&c, page_num, h.kind, h.table, &page));
    CHECK(r == SprawlResult_OK);

    cache_drop(&c, page);

    u8 *empty_page = cache_pin_new(&c, page_num);
    
    for (u32 i = 0; i < PAGE_SIZE_BYTES; i++) {
        CHECK(empty_page[i] == 0x00);
    }
}

static void test_cache_drop_all(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_OK);
    for (u32 i = 0; i < STORE_CACHE_SLOTS_MIN; i++) {
        sprawl_page_header h;
        page_header_read(model[i], &h);
        u8 *page;
        RUN(&c, r, cache_pin(&c, i, h.kind, h.table, &page));
        CHECK(r == SprawlResult_OK);
    }

    cache_unpin_all(&c);
    cache_drop_all(&c);

    u64 reads = m.reads;
    u32 read_count = rng_next(rng) % STORE_CACHE_SLOTS_MIN + 1;

    RUN(&c, r, cache_reserve(&c, read_count));
    CHECK(r == SprawlResult_OK);
    for (u32 i = 0; i < read_count; i++) {
        sprawl_page_header h;
        page_header_read(model[i], &h);
        u8 *page;
        RUN(&c, r, cache_pin(&c, i, h.kind, h.table, &page));
        CHECK(r == SprawlResult_OK);
    }

    CHECK(m.reads - reads == read_count);
}

static void test_cache_dropped_step(u64 *rng) {
    test_cache_init(rng);

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);

    u8 *page;
    r = cache_pin(&c, 0, PageKind_Leaf, 1, &page);
    CHECK(r == SprawlResult_Pending);
    cache_unpin_all(&c);
    while (c.in_flight > 0) cache_poll(&c);
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);
    r = cache_pin(&c, 0, PageKind_Leaf, 1, &page);
    CHECK(r == SprawlResult_OK);
}

static void test_cache_reserve_idempotency(u64 *rng) {
    test_cache_init(rng);

    // force all slots to be dirty
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, STORE_CACHE_SLOTS_MIN));
    CHECK(r == SprawlResult_OK);
    for (u32 i = 0; i < STORE_CACHE_SLOTS_MIN; i++) {
        page_create(rng);
    }
    cache_unpin_all(&c);

    u32 to_reserve = (u32)(1 + rng_next(rng) % STORE_CACHE_SLOTS_MIN);

    CHECK(cache_reserve(&c, to_reserve) == SprawlResult_Pending);
    u32 queue_len = c.in_flight;

    CHECK(cache_reserve(&c, to_reserve) == SprawlResult_Pending);
    CHECK(c.in_flight == queue_len);
    
    u64 writes = m.writes;
    while (c.in_flight > 0) cache_poll(&c);
    CHECK(m.writes - writes >= to_reserve);
    CHECK(cache_reserve(&c, to_reserve) == SprawlResult_OK);
}

static void test_cache_persist_then_crash(u64 *rng) {
    test_cache_init(rng);
    
    u32 n = (u32)(1 + rng_next(rng) % STORE_CACHE_SLOTS_MIN);
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, n));
    CHECK(r == SprawlResult_OK);

    u64 page_nums[STORE_CACHE_SLOTS_MIN];
    for (u32 i = 0; i < n; i++) {
        u8 *page = page_create(rng);
        page_nums[i] = PAGE_PAGENUM(page);
    }

    cache_unpin_all(&c);
    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, cache_flush(&c));
    CHECK(r == SprawlResult_OK);

    c.generation++;
    u32 k = (u32)(1 + rng_next(rng) % STORE_CACHE_SLOTS_MIN);
    RUN(&c, r, cache_reserve(&c, k));
    CHECK(r == SprawlResult_OK);

    for (u32 i = 0; i < k; i++) {
        page_create(rng);
    }
    cache_unpin_all(&c);

    CHECK(cache_write_dirty(&c) == SprawlResult_Pending);
    mem_io_crash(&m, rng);
    cache_init(&c, pages, slots, STORE_CACHE_SLOTS_MIN, buckets, CACHE_BUCKETS(STORE_CACHE_SLOTS_MIN), mem_io_adapter(&m));
    c.generation = 100;
    for (u32 i = 0; i < n; i++) {
        RUN(&c, r, cache_reserve(&c, 1));
        CHECK(r == SprawlResult_OK);
        u8 *page;
        RUN(&c, r, cache_pin(&c, page_nums[i], PageKind_Leaf, 1, &page));
        CHECK(r == SprawlResult_OK);
        CHECK(memcmp(page + 4, model[page_nums[i]] + 4, PAGE_SIZE_BYTES - 4) == 0);
        cache_unpin_all(&c);
    }
}

static void test_cache_mid_write(u64 *rng) {
    test_cache_init(rng);
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);

    u8 *page = page_create(rng);
    u64 page_num = PAGE_PAGENUM(page);

    cache_unpin_all(&c);

    CHECK(cache_write_dirty(&c) == SprawlResult_Pending);
    CHECK(c.in_flight == 1);
    CHECK(cache_reserve(&c, 1) == SprawlResult_Pending);
    CHECK(c.in_flight == 1);

    RUN(&c, r, cache_reserve(&c, 1));
    CHECK(r == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(cache_pin(&c, page_num, PageKind_Leaf, 1, &page) == SprawlResult_OK);
    modify(page, rng);
    cache_unpin_all(&c);

    CHECK(cache_reserve(&c, 1) == SprawlResult_OK);
    CHECK(cache_write_dirty(&c) == SprawlResult_Pending);
    CHECK(c.in_flight == 1);
    u64 reads_before = m.reads;
    u8 *page2 = NULL;
    CHECK(cache_pin(&c, page_num, PageKind_Leaf, 1, &page2) == SprawlResult_Pending);
    CHECK(page2 == NULL);
    CHECK(c.reserved == 0);
    CHECK(c.in_flight == 1);

    RUN(&c, r, cache_pin(&c, page_num, PageKind_Leaf, 1, &page2));
    CHECK(r == SprawlResult_OK);
    CHECK(c.in_flight == 0);
    CHECK(m.reads == reads_before);
    CHECK(memcmp(page2 + 4, model[page_num] + 4, PAGE_SIZE_BYTES - 4) == 0);
    cache_unpin_all(&c);

}

void test_cache(u64 seed) {
    TIMED(test_cache_random(&seed));
    TIMED(test_cache_all_dirty(&seed));
    TIMED(test_cache_reserve_write_fail(&seed));
    TIMED(test_cache_pin_read_fail(&seed));
    TIMED(test_cache_corrupted_read(&seed));
    TIMED(test_cache_drop(&seed));
    TIMED(test_cache_drop_all(&seed));
    TIMED(test_cache_dropped_step(&seed));
    TIMED(test_cache_reserve_idempotency(&seed));
    TIMED(test_cache_persist_then_crash(&seed));
    TIMED(test_cache_mid_write(&seed));
}
