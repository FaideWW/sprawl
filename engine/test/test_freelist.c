#include "alloc.h"
#include "bytes.h"
#include "freelist.h"
#include "io.h"
#include "mem_io.h"
#include "page.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "store.h"
#include "tests.h"
#include <string.h>

#define TEST_CACHE_SLOTS_MAX 64
_Static_assert(TEST_CACHE_SLOTS_MAX >= STORE_CACHE_SLOTS_MIN, "arrays too small for cache");
#define TEST_TABLE 1
#define STEP_ALLOCS_MAX 6   // allocs + frees + FL_RESERVE(t) must fit in STORE_CACHE_SLOTS_MIN
#define STEP_FREES_MAX (2 * STEP_ALLOCS_MAX)
#define CHAIN_STEPS (4 * FL_CAP / (STEP_ALLOCS_MAX + STEP_FREES_MAX) + 1)

static u8 pages[TEST_CACHE_SLOTS_MAX][PAGE_SIZE_BYTES];
static sprawl_cache_slot slots[TEST_CACHE_SLOTS_MAX];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(TEST_CACHE_SLOTS_MAX)];
static sprawl_freelist f;
static sprawl_cache c;
static mem_io m;
static sprawl_alloc a;

static bool allocated[MEM_IO_PAGES_MAX];
static bool freed_in_advancement[MEM_IO_PAGES_MAX];
static u64 in_use[MEM_IO_PAGES_MAX];
static u32 in_use_count;
static bool seen[MEM_IO_PAGES_MAX];

static void advance(void) {
    SprawlResult r;
    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, cache_flush(&c));
    CHECK(r == SprawlResult_OK);
    c.generation++;
    freelist_advance(&f);
    memset(freed_in_advancement, 0, sizeof(freed_in_advancement));
}

static u8 *page_new(u64 page_num) {
    u8 *page = cache_pin_new(&c, page_num);
    sprawl_page_header h = {
        .kind = PageKind_Leaf,
        .table = TEST_TABLE,
        .level = 0,
        .count = 0,
        .page_num = page_num,
        .generation = c.generation,
    };
    page_header_write(page, &h);
    allocated[page_num] = true;
    in_use[in_use_count++] = page_num;
    return page;
}

// randomly frees and allocates pages
static void step(u64 *rng, u32 allocs, u32 frees) {
    CHECK(allocs <= STEP_ALLOCS_MAX);
    CHECK(frees <= STEP_FREES_MAX && frees <= in_use_count);
    u32 t = (allocs > (frees + 1) / 2) ? allocs : (frees + 1) / 2;

    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, FL_RESERVE(t) + allocs + frees));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, freelist_prepare(&f, t));
    CHECK(r == SprawlResult_OK);

    u8 *to_free[STEP_FREES_MAX];
    for (u32 i = 0; i < frees; i++) {
        u32 idx = (u32)(rng_next(rng) % in_use_count);
        u64 page_num = in_use[idx];
        in_use[idx] = in_use[--in_use_count];
        RUN(&c, r, cache_pin(&c, page_num, PageKind_Leaf, TEST_TABLE, &to_free[i]));
        CHECK(r == SprawlResult_OK);
    }

    u32 step_allocs = 0;
    u32 step_frees = 0;

    while (step_allocs < allocs || step_frees < frees) {
        u32 op = rng_next(rng) % 2;
        if (step_allocs == allocs) op = 1;
        if (step_frees == frees) op = 0;

        switch (op) {
            case 0: {
                // alloc
                u64 new_page_num = a.alloc_page(a.ctx);
                CHECK(new_page_num >= 2 && new_page_num < f.page_count);
                CHECK(!allocated[new_page_num]);
                CHECK(!freed_in_advancement[new_page_num]);
                page_new(new_page_num);
                step_allocs++;
            } break;
            case 1: {
                // free
                u8 *page = to_free[step_frees++];
                u64 page_num = PAGE_PAGENUM(page);
                bool durable = PAGE_GENERATION(page) < c.generation;
                a.free_page(a.ctx, page_num);
                cache_drop(&c, page);
                if (durable) freed_in_advancement[page_num] = true;
                allocated[page_num] = false;
            } break;
        }
    }

    cache_unpin_all(&c);
}

static void test_fl_init(u64 *rng) {
    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    sprawl_io io = mem_io_adapter(&m);
    cache_init(&c, pages, slots, STORE_CACHE_SLOTS_MIN, buckets, CACHE_BUCKETS(STORE_CACHE_SLOTS_MIN), io);
    c.generation = 2;
    CHECK(freelist_init(&f, &c, (fl_cursor){0,0}, 2) == SprawlResult_OK);
    a = freelist_alloc(&f);
    memset(allocated, 0, sizeof(allocated));
    memset(freed_in_advancement, 0, sizeof(freed_in_advancement));
    in_use_count = 0;
}

static void visit(void *ctx, u64 page_num) {
    u64 *visits = ctx;
    CHECK(page_num < MEM_IO_PAGES_MAX);
    CHECK(!seen[page_num]);
    seen[page_num] = true;
    if (visits) (*visits)++;
}

static void check_freelist(void) {
    u64 entries;
    memset(seen, 0, sizeof(seen));
    SprawlResult r;
    freelist_check_state s = {0};
    RUN(f.c, r, freelist_check(&f, &s, visit, NULL, &entries));
    CHECK(r == SprawlResult_OK);

    for (u32 j = 2; j < f.page_count; j++) {
        CHECK(seen[j] != allocated[j]);
    }
}

static void test_freelist_random(u64 *rng) {
    test_fl_init(rng);
    for (u32 i = 0; i < 20000; i++) {
        bool growing = (i / 1000) % 2 == 0;
        u32 frees_max = growing ? STEP_ALLOCS_MAX / 2 : STEP_FREES_MAX;

        u32 allocs = (u32)(rng_next(rng) % (STEP_ALLOCS_MAX + 1));
        u32 frees = (u32)(rng_next(rng) % (frees_max + 1));
        if (frees > in_use_count) frees = in_use_count;
        step(rng, allocs, frees);
        
        if (i % 16 == 0) {
            advance();
            check_freelist();
        }

        if (i % 50 == 0) {
            check_freelist();
        }
    }
    check_freelist();
}

// checks the partition and returns the length of the freelist (number of list pages)
static u64 check_partition(void) {
    u64 entries;
    u64 visits = 0;
    memset(seen, 0, sizeof(seen));
    SprawlResult r;
    freelist_check_state s = {0};
    RUN(f.c, r, freelist_check(&f, &s, visit, &visits, &entries));
    CHECK(r == SprawlResult_OK);
    for (u64 n = 2; n < f.page_count; n++) CHECK(seen[n] != allocated[n]);
    // every list page and every entry is visited, so subtracting entries from 
    // total visits gives you the number of list pages
    return visits - entries; 
}

static void alloc_n(u64 *rng, u32 n) {
    while (n > 0) {
        u32 k = n < STEP_ALLOCS_MAX ? n : STEP_ALLOCS_MAX;
        step(rng, k, 0);
        n -= k;
    }
}

static void free_n(u64 *rng, u32 n) {
    while (n > 0) {
        u32 k = n < STEP_FREES_MAX ? n : STEP_FREES_MAX;
        step(rng, 0, k);
        n -= k;
    }
}

static void test_freelist_empty_chain(u64 *rng) {
    test_fl_init(rng);
    step(rng, 1, 0);
    step(rng, 0, 1); // free into an empty list 
    check_partition();
   
    step(rng, 1, 0); // allocate on the same advancement
    check_partition();
    advance();

    u64 page_count = f.page_count;
    step(rng, 1, 0);
    CHECK(in_use[in_use_count - 1] < page_count);
    check_partition();
}

static void test_freelist_full_head(u64 *rng) {
    test_fl_init(rng);
    alloc_n(rng, FL_CAP + 1);
    free_n(rng, FL_CAP - 1);
    advance();

    u64 page_count = f.page_count;
    step(rng, 0, 1); 
    u64 list_pages = check_partition();
    CHECK(list_pages == 1);
    CHECK(freelist_head(&f).remaining == FL_CAP); // the list head is full
    list_pages = check_partition();
    step(rng, 0, 1); 
    CHECK(check_partition() == list_pages + 1); // the list grew by one to accommodate the free
    CHECK(f.page_count == page_count);          // ...and reused a freed page
    step(rng, 1, 0); 
    CHECK(f.page_count == page_count);          // allocing here reclaims from the full head 
    check_partition();
}

static void one_entry_head(u64 *rng) {
    test_fl_init(rng);
    alloc_n(rng, 3);
    advance();
    step(rng, 0, 1); 
    advance();
}

static void test_freelist_one_entry_head(u64 *rng) {
    one_entry_head(rng);
    step(rng, 0, 1);
    step(rng, 1, 0);

    // the previous free forced the list to use its only usable page for COWing the 
    // list head, leaving no usable pages left for this advancement. 
    check_partition();
    advance();

    u64 page_count = f.page_count;
    step(rng, 1, 0);
    // after the advancement, the two freed pages are now usable, so allocing reclaims one 
    // of them.
    CHECK(f.page_count == page_count);
    check_partition();

    one_entry_head(rng);
    page_count = f.page_count;
    step(rng, 1, 0);
    // there is one available page in the list head. allocing reclaims this page,
    // which exhausts the remaining free pages from the head. since the head is 
    // now empty it is also freed
    CHECK(in_use[in_use_count - 1] < page_count);
    step(rng, 0, 1);
    check_partition();
}

static void disk_write(u8 *page) {
    page_checksum_write(page);
    u64 page_num = PAGE_PAGENUM(page);
    memcpy(m.pages[page_num], page, PAGE_SIZE_BYTES);
    memcpy(m.flushed[page_num], m.pages[page_num], PAGE_SIZE_BYTES);
}

// writes a list of `length` one-entry pages, and `leaves` in-use pages.
static void chain_build(u64 *rng, u32 length, u32 leaves) {
    CHECK(length > 0);
    test_fl_init(rng);
    u64 list = 2;
    u64 entries = list + length;
    u64 leaf = entries + length;
    u64 page_count = leaf + leaves;
    CHECK(page_count <= MEM_IO_PAGES_MAX);

    u8 page[PAGE_SIZE_BYTES];
    for (u32 i = 0; i < length; i++) {
        memset(page, 0, sizeof(page));
        sprawl_page_header h = {
            .kind = PageKind_Freelist,
            .table = 0,
            .level = 0,
            .count = 1,
            .page_num = list + i,
            .generation = c.generation - 1,
        };
        page_header_write(page, &h);
        if (i + 1 < length) {
            put_u64le(page + FL_LINK_OFFSET, list + i + 1);
            put_u32le(page + FL_LINK_OFFSET + 8, 1);
        }

        put_u64le(page + FL_ENTRIES_OFFSET, entries + i);
        disk_write(page);
    }

    for (u32 i = 0; i < leaves; i++) {
        memset(page, 0, sizeof(page));
        sprawl_page_header h = {
            .kind = PageKind_Leaf,
            .table = TEST_TABLE,
            .level = 0,
            .count = 0,
            .page_num = leaf + i,
            .generation = c.generation - 1,
        };
        page_header_write(page, &h);
        disk_write(page);
        allocated[leaf + i] = true;
        in_use[in_use_count++] = leaf + i;
    }

    CHECK(freelist_init(&f, &c, (fl_cursor){ list, 1 }, page_count) == SprawlResult_OK);
}

static void test_freelist_worstcase_prepare(u64 *rng) {
    u32 length = CHAIN_STEPS * (STEP_ALLOCS_MAX + 1) + FL_RESERVE(STEP_ALLOCS_MAX);
    u32 leaves = CHAIN_STEPS * (STEP_FREES_MAX - STEP_ALLOCS_MAX) + STEP_ALLOCS_MAX;
    chain_build(rng, length, leaves);
    CHECK(check_partition() == length);
    check_partition();

    for (u32 i = 0; i < CHAIN_STEPS; i++) {
        step(rng, STEP_ALLOCS_MAX, STEP_FREES_MAX);
        check_partition();
    }
    advance();
    check_partition();
}

static SprawlResult prepare_one(void) {
    SprawlResult r;
    RUN(&c, r, cache_reserve(&c, FL_RESERVE(1)));
    CHECK(r == SprawlResult_OK);
    RUN(&c, r, freelist_prepare(&f, 1));
    cache_unpin_all(&c);
    return r;
}

// no-op visit callback
static void visit_any(void *ctx, u64 page_num) {
    (void)ctx;
    (void)page_num;
}

static SprawlResult check_list(void) {
    u64 entries;
    freelist_check_state s = {0};
    SprawlResult r;
    RUN(f.c, r, freelist_check(&f, &s, visit_any, NULL, &entries));
    return r;
}

static u8 corrupt_page[PAGE_SIZE_BYTES];

static u8 *chain_copy(u64 *rng, u64 page_num) {
    chain_build(rng, 3, 0);
    memcpy(corrupt_page, m.pages[page_num], PAGE_SIZE_BYTES);
    return corrupt_page;
}

// corrupted list pages with valid checksums are rejected
static void test_freelist_corrupt(u64 *rng) {
    u8 *page;
    sprawl_page_header h;

    // case 1: entry below the first usable page
    page = chain_copy(rng, 2);
    put_u64le(page + FL_ENTRIES_OFFSET, 1);
    disk_write(page);
    CHECK(prepare_one() == SprawlResult_Corrupt);

    // case 2: entry past the page count
    page = chain_copy(rng, 2);
    put_u64le(page + FL_ENTRIES_OFFSET, f.page_count);
    disk_write(page);
    CHECK(prepare_one() == SprawlResult_Corrupt);

    // case 3: nonzero reserved bytes
    page = chain_copy(rng, 2);
    put_u64le(page + FL_LINK_OFFSET + 12, 1);
    disk_write(page);
    CHECK(prepare_one() == SprawlResult_Corrupt);

    // case 4: list page isn't older than the current position
    page = chain_copy(rng, 2);
    page_header_read(page, &h);
    h.generation = c.generation;
    page_header_write(page, &h);
    disk_write(page);
    CHECK(prepare_one() == SprawlResult_Corrupt);

    // case 5: cursor has too many entries (prepare)
    page = chain_copy(rng, 2);
    page_header_read(page, &h);
    h.count = 0;
    page_header_write(page, &h);
    disk_write(page);
    CHECK(prepare_one() == SprawlResult_Corrupt);

    // case 6: cursor has too many entries (check)
    page = chain_copy(rng, 2);
    page_header_read(page, &h);
    h.count = 0;
    page_header_write(page, &h);
    disk_write(page);
    CHECK(check_list() == SprawlResult_Corrupt);

    // case 7: circular chain
    page = chain_copy(rng, 4);
    put_u64le(page + FL_LINK_OFFSET, 2);
    put_u32le(page + FL_LINK_OFFSET + 8, 1);
    disk_write(page);
    CHECK(check_list() == SprawlResult_Corrupt);

}

void test_freelist(u64 seed) {
    TIMED(test_freelist_random(&seed));
    TIMED(test_freelist_empty_chain(&seed));
    TIMED(test_freelist_full_head(&seed));
    TIMED(test_freelist_one_entry_head(&seed));
    TIMED(test_freelist_worstcase_prepare(&seed));
    TIMED(test_freelist_corrupt(&seed));
}
