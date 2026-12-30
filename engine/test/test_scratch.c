#include "btree.h"
#include "bytes.h"
#include "mem_io.h"
#include "page.h"
#include "page_cache.h"
#include "profile.h"
#include "result.h"
#include "rng.h"
#include "scratch.h"
#include "sprawl_types.h"
#include "tests.h"
#include <string.h>

#define TABLE_COUNT 3
#define MODEL_ROWS_MAX 512

static sprawl_table tables[TABLE_COUNT];

static sprawl_cache_slot slots[SCRATCH_CACHE_SLOTS];
static sprawl_cache_bucket buckets[CACHE_BUCKETS(SCRATCH_CACHE_SLOTS)];
static u8 pages[SCRATCH_CACHE_SLOTS][PAGE_SIZE_BYTES];
static sprawl_cache c;
static mem_io m;

static sprawl_scratch s;

// model 
static struct {
    u8 table_idx;
    u8 key[KEY_SIZE_MAX];
    u8 value[VALUE_SIZE_MAX];
    bool deleted;
} model[MODEL_ROWS_MAX];
static u32 model_count;

static void fresh(u64 *rng) {
    tables[0].id = 1;
    tables[0].key_size = (u16)(rng_next(rng) % (KEY_SIZE_MAX-8))+8;
    tables[0].value_size = 0;
    tables[1].id = 2;
    tables[1].key_size = (u16)(rng_next(rng) % (KEY_SIZE_MAX-8))+8;
    tables[1].value_size = (u16)(rng_next(rng) % VALUE_SIZE_MAX);
    tables[2].id = 3;
    tables[2].key_size = (u16)(rng_next(rng) % (KEY_SIZE_MAX-8))+8;
    tables[2].value_size = (u16)(rng_next(rng) % VALUE_SIZE_MAX);

    mem_io_init(&m, MEM_IO_PAGES_MAX, *rng, MemIOMode_Shuffled);
    cache_init(&c, pages, slots, SCRATCH_CACHE_SLOTS, buckets, CACHE_BUCKETS(SCRATCH_CACHE_SLOTS), mem_io_adapter(&m));
    scratch_init(&s, &c, tables, TABLE_COUNT);

    memset(model, 0, sizeof(model));
    model_count = 0;
}

static bool key_increment(u8 *key, u32 size) {
    bool carry = false;
    for (u32 i = 0; i < size; i++) {
        u32 byte = size - 1 - i;
        carry = key[byte] == 0xFF;
        key[byte]++;
        if (!carry) return true;
    }

    return !carry;
}

static void test_scratch_crud(u64 *rng) {
    fresh(rng);
    // 3 keys per table
    u8 keys[TABLE_COUNT * 3][KEY_SIZE_MAX] = {0};
    u8 values[TABLE_COUNT * 3][VALUE_SIZE_MAX] = {0};

    u8 key_fake[KEY_SIZE_MAX];
    u8 key_past[KEY_SIZE_MAX];

    u8 key_out[KEY_SIZE_MAX];
    u8 value_out[VALUE_SIZE_MAX];
    bool found_out;
    SprawlResult r;

    for (u32 i = 0; i < TABLE_COUNT; i++) { 
        for (u32 j = 0; j < tables[i].key_size; j++) {
            // ensure the keys are in order
            keys[i * 3][j] = (u8)rng_next(rng) % 0x44;
            keys[i * 3+1][j] = (u8)(rng_next(rng) % 0x44) + 0x44;
            keys[i * 3+2][j] = (u8)(rng_next(rng) % 0x44) + 0x88;
        }

        for (u32 j = 0; j < tables[i].value_size; j++) {
            values[i * 3][j] = (u8)rng_next(rng);
            values[i * 3+1][j] = (u8)rng_next(rng);
            values[i * 3+2][j] = (u8)rng_next(rng);
        }
    }

    // PUT (new)
    for (u8 i = 0; i < TABLE_COUNT; i++) {
        RUN(&c, r, scratch_put(&s, i, keys[i * 3], values[i * 3 + 1]));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, scratch_put(&s, i, keys[i * 3 + 1], values[i * 3 + 2]));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, scratch_put(&s, i, keys[i * 3 + 2], values[i * 3]));
        CHECK(r == SprawlResult_OK);
    }

    // PUT (overwrite)
    for (u8 i = 0; i < TABLE_COUNT; i++) {
        RUN(&c, r, scratch_put(&s, i, keys[i * 3], values[i * 3]));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, scratch_put(&s, i, keys[i * 3 + 1], values[i * 3 + 1]));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, scratch_put(&s, i, keys[i * 3 + 2], values[i * 3 + 2]));
        CHECK(r == SprawlResult_OK);
    }

    // GET (hit)
    RUN(&c, r, scratch_get(&s, 0, keys[0], value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    CHECK(memcmp(value_out, values[0], tables[0].value_size) == 0);

    // GET (miss)
    for (u32 i = 0; i < tables[1].key_size; i++) {
        key_fake[i] = 0xCC;
    }
    RUN(&c, r, scratch_get(&s, 1, key_fake, value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    // GET (miss across tables)
    RUN(&c, r, scratch_get(&s, 1, keys[0], value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    // SEEK (exact)
    RUN(&c, r, scratch_seek(&s, 2, keys[6], key_out, value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    CHECK(memcmp(key_out, keys[6], tables[2].key_size) == 0);
    CHECK(memcmp(value_out, values[6], tables[2].value_size) == 0);

    // SEEK (between keys)
    memcpy(key_past, keys[6], tables[2].key_size);
    CHECK(key_increment(key_past, tables[2].key_size));
    RUN(&c, r, scratch_seek(&s, 2, key_past, key_out, value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    CHECK(memcmp(key_out, keys[7], tables[2].key_size) == 0);
    CHECK(memcmp(value_out, values[7], tables[2].value_size) == 0);

    // SEEK (past end)
    memcpy(key_past, keys[8], tables[2].key_size);
    CHECK(key_increment(key_past, tables[2].key_size));
    RUN(&c, r, scratch_seek(&s, 2, key_past, key_out, value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    // DELETE (found)
    RUN(&c, r, scratch_delete(&s, 0, keys[2], &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(found_out);
    RUN(&c, r, scratch_get(&s, 0, keys[2], value_out, &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);

    // DELETE (not found)
    RUN(&c, r, scratch_delete(&s, 0, keys[2], &found_out));
    CHECK(r == SprawlResult_OK);
    CHECK(!found_out);
}

static void test_scratch_page_reuse(u64 *rng) {
    fresh(rng);
    tables[0].id = 1;
    tables[0].key_size = KEY_SIZE_MAX;
    tables[0].value_size = 0;
    scratch_init(&s, &c, tables, TABLE_COUNT);
    
    u8 keys[400][KEY_SIZE_MAX] = {0};
    u8 value[VALUE_SIZE_MAX] = {0};
    SprawlResult r;

    for (u32 i = 0; i < 400; i++) {
        put_u32be(keys[i], i);
        for (u32 j = 4; j < tables[0].key_size; j++) {
            keys[i][j] = (u8)rng_next(rng);
        }
        RUN(&c, r, scratch_put(&s, 0, keys[i], value));
        CHECK(r == SprawlResult_OK);
    }

    for (u32 i = 0; i < 400; i++) {
        bool found;
        RUN(&c, r, scratch_delete(&s, 0, keys[i], &found));
        CHECK(r == SprawlResult_OK);
        CHECK(found);
    }

    u64 watermark = s.next_page;
    CHECK(watermark > SCRATCH_FL_CAP + 2);

    for (u32 i = 0; i < 400; i++) {
        RUN(&c, r, scratch_put(&s, 0, keys[i], value));
        CHECK(r == SprawlResult_OK);
    }

    // pages should come from freelist instead of new allocations
    CHECK(s.next_page == watermark);
}

static void insert_ok(u64 *rng, u8 table_idx) {
    u8 key[KEY_SIZE_MAX];
    u8 value[VALUE_SIZE_MAX];

    for (u32 j = 0; j < tables[table_idx].key_size; j++) {
        key[j] = (u8)rng_next(rng);
    }
    for (u32 j = 0; j < tables[table_idx].value_size; j++) {
        value[j] = (u8)rng_next(rng);
    }

    u32 model_idx = model_count;

    for (u32 i = 0; i < model_count; i++) {
        if (model[i].table_idx == table_idx && memcmp(model[i].key, key, tables[table_idx].key_size) == 0) {
            // overwrite in place (or un-delete)
            model_idx = i;
            break;
        }
    }

    CHECK(model_idx < MODEL_ROWS_MAX);
    memcpy(model[model_idx].key, key, tables[table_idx].key_size);
    memcpy(model[model_idx].value, value, tables[table_idx].value_size);
    model[model_idx].table_idx = table_idx;
    model[model_idx].deleted = false;

    SprawlResult r;
    RUN(&c, r, scratch_put(&s, model[model_idx].table_idx, model[model_idx].key, model[model_idx].value));
    CHECK(r == SprawlResult_OK);
    if (model_idx == model_count) model_count++;
}

static void u8_fill(u64 *rng, u8 *out, u32 size) {
    for (u32 j = 0; j < size; j++) {
        out[j] = (u8)rng_next(rng);
    }
}

static bool find_active_row(u64 *rng, u8 table_idx, u32 *known) {
    bool found = false;
    u32 start = (u32)rng_next(rng);
    for (u32 step = 0; step < model_count; step++) {
        u32 idx = (start + step) % model_count;
        if (!model[idx].deleted && model[idx].table_idx == table_idx) {
            found = true;
            *known = idx;
            break;
        }
    }
    return found;
}

static void test_scratch_random(u64 *rng) {
    fresh(rng);
    SprawlResult r;
    for (u32 i = 0; i < 128; i++) {
        u8 table_idx = (u8)rng_next(rng) % TABLE_COUNT;
        insert_ok(rng, table_idx);
    }

    for (u32 i = 0; i < 1000; i++) {
        u8 op = (u8)rng_next(rng) % 5;
        u8 table_idx = (u8)rng_next(rng) % TABLE_COUNT;
        u32 key_size = tables[table_idx].key_size;
        u32 value_size = tables[table_idx].value_size;

        switch (op) {
            case 0: {
                // put
                insert_ok(rng, table_idx);
            } break;
            case 1: {
                // overwrite
                u32 known;
                if (!find_active_row(rng, table_idx, &known)) continue;

                u8_fill(rng, model[known].value, value_size);
                RUN(&c, r, scratch_put(&s, table_idx, model[known].key, model[known].value));
                CHECK(r == SprawlResult_OK);
            } break;
            case 2: {
                // get 
                u8 key[KEY_SIZE_MAX];
                u8 value[VALUE_SIZE_MAX];
                bool found = false;

                if (rng_next(rng) % 100 < 10) {
                    u8_fill(rng, key, key_size);
                } else {
                    u32 known;
                    found = find_active_row(rng, table_idx, &known);
                    if (found) {
                        memcpy(key, model[known].key, key_size);
                        memcpy(value, model[known].value, value_size);
                    } else {
                        continue;
                    }
                }

                u8 value_out[VALUE_SIZE_MAX];
                bool found_out;
                RUN(&c, r, scratch_get(&s, table_idx, key, value_out, &found_out));
                CHECK(r == SprawlResult_OK);
                CHECK(found == found_out);
                if (found) {
                    CHECK(memcmp(value_out, value, value_size) == 0);
                }
            } break;
            case 3: {
                // seek
                u8 key_seek[KEY_SIZE_MAX] = {0};
                if (rng_next(rng) % 2 == 0) {
                    u8_fill(rng, key_seek, key_size);                                  
                } else {
                    u32 known;
                    if (find_active_row(rng, table_idx, &known)) {
                        memcpy(key_seek, model[known].key, key_size);
                    }
                    if (rng_next(rng) % 2 == 0) {
                        key_increment(key_seek, key_size);
                    }
                }

                u32 model_next = 0;
                bool has_next = false;
                for (u32 j = 0; j < model_count; j++) {
                    if (!model[j].deleted && model[j].table_idx == table_idx && memcmp(model[j].key, key_seek, key_size) >= 0) {
                        if (!has_next || memcmp(model[j].key, model[model_next].key, key_size) < 0) {
                            has_next = true;
                            model_next = j;
                        }
                    }
                }

                u8 key_out[KEY_SIZE_MAX];
                u8 value_out[VALUE_SIZE_MAX];
                bool found;
                RUN(&c, r, scratch_seek(&s, table_idx, key_seek, key_out, value_out, &found));
                CHECK(r == SprawlResult_OK);
                CHECK(has_next == found);
                if (found) {
                    CHECK(memcmp(model[model_next].key, key_out, key_size) == 0);
                    CHECK(memcmp(model[model_next].value, value_out, value_size) == 0);
                }
            } break;
            case 4: {
                // delete
                u8 key[KEY_SIZE_MAX];
                u32 known;
                bool found = false;
                if (rng_next(rng) % 100 < 10) {
                    u8_fill(rng, key, key_size);
                } else {
                    found = find_active_row(rng, table_idx, &known);
                    if (found) {
                        memcpy(key, model[known].key, key_size);
                    } else {
                        continue;
                    }
                }

                bool found_out;
                RUN(&c, r, scratch_delete(&s, table_idx, key, &found_out));
                CHECK(r == SprawlResult_OK);
                CHECK(found_out == found);
                if (found) model[known].deleted = true;
            } break;
        }
    }
}

static void test_scratch_corrupt(u64 *rng) {
    fresh(rng);

    u8 key[KEY_SIZE_MAX] = {0};
    u8 key_out[KEY_SIZE_MAX];
    u8 value_out[VALUE_SIZE_MAX];
    bool found;
    SprawlResult r;

    for (u32 i = 0; i < 400; i++) {
        insert_ok(rng, (u8)rng_next(rng) % TABLE_COUNT);
    }
    
    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    CHECK(s.trees[0].root != 0);
    u8 *page = m.pages[s.trees[0].root];
    page[7] = 0xFF; // reserved byte
    
    RUN(&c, r, scratch_get(&s, 0, key, value_out, &found));
    CHECK(r == SprawlResult_Corrupt);

    page[7] = 0;

    for (u32 i = 0; i < model_count; i++) {
        RUN(&c, r, scratch_delete(&s, model[i].table_idx, model[i].key, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(found);
        model[i].deleted = true;
    }

    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    // bad checksum
    CHECK(s.free_head != 0);
    page = m.pages[s.free_head];
    put_u64le(page + SCRATCH_FL_OFFSET_PREV, UINT64_MAX);

    RUN(&c, r, scratch_put(&s, 0, key, key_out));
    CHECK(r == SprawlResult_Corrupt);

    // prev_head > next_page
    page_checksum_write(page);
    RUN(&c, r, scratch_put(&s, 0, key, key_out));
    CHECK(r == SprawlResult_Corrupt);
}

static void test_scratch_io_error(u64 *rng) {
    fresh(rng);
    tables[0].key_size = KEY_SIZE_MAX;
    tables[0].value_size = VALUE_SIZE_MAX;
    scratch_init(&s, &c, tables, TABLE_COUNT);

    m.fail_call = 1;
    SprawlResult r = SprawlResult_OK;
    u8 key[KEY_SIZE_MAX];
    u8 value[VALUE_SIZE_MAX];
    while (r == SprawlResult_OK) {
        for (u32 j = 0; j < tables[0].key_size; j++) {
            key[j] = (u8)rng_next(rng);
        }
        for (u32 j = 0; j < tables[0].value_size; j++) {
            value[j] = (u8)rng_next(rng);
        }

        bool found = false;
        for (u32 i = 0; i < model_count; i++) {
            if (model[i].table_idx == 0 && memcmp(model[i].key, key, tables[0].key_size) == 0) {
                found = true;
                break;
            }
        }
        if (found) continue;

        u32 model_idx = model_count;
        CHECK(model_idx < MODEL_ROWS_MAX);
        memcpy(model[model_idx].key, key, tables[0].key_size);
        memcpy(model[model_idx].value, value, tables[0].value_size);
        model[model_idx].table_idx = 0;
        model[model_idx].deleted = false;

        RUN(&c, r, scratch_put(&s, model[model_idx].table_idx, model[model_idx].key, model[model_idx].value));
        if (r == SprawlResult_OK) model_count++;
    }
    CHECK(r == SprawlResult_IOError);
    CHECK(s.step == ScratchStep_None);
    m.fail_call = 0;
    RUN(&c, r, scratch_put(&s, model[model_count].table_idx, model[model_count].key, model[model_count].value));
    CHECK(r == SprawlResult_OK);
    model_count++;

    bool found;
    u8 value_out[VALUE_SIZE_MAX];
    for (u32 i = 0; i < model_count; i++) {
        RUN(&c, r, scratch_get(&s, 0, model[i].key, value_out, &found));
        CHECK(r == SprawlResult_OK);
        CHECK(found);
        CHECK(memcmp(value_out, model[i].value, tables[0].value_size) == 0);
    }
    RUN(&c, r, scratch_get(&s, 0, key, value_out, &found));
    CHECK(r == SprawlResult_OK);
    CHECK(found);
    CHECK(memcmp(value_out, value, tables[0].value_size) == 0);


    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    for (u64 k = 1;; k++) {
        cache_drop_all(&c);
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        RUN(&c, r, scratch_get(&s, 0, key, value_out, &found));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(m.calls < fail_at);
            CHECK(k > 1);
            break;
        }

        CHECK(r == SprawlResult_IOError);
        RUN(&c, r, scratch_get(&s, 0, key, value_out, &found));
        CHECK(r == SprawlResult_OK);
    }

    RUN(&c, r, cache_write_dirty(&c));
    CHECK(r == SprawlResult_OK);
    cache_drop_all(&c);

    u32 model_idx;
    CHECK(find_active_row(rng, 0, &model_idx));
    u8_fill(rng, value, tables[0].value_size);

    for (u64 k = 1;; k++) {
        u64 fail_at = m.calls + k;
        m.fail_call = fail_at;
        RUN(&c, r, scratch_put(&s, 0, model[model_idx].key, value));
        m.fail_call = 0;
        if (r == SprawlResult_OK) {
            CHECK(m.calls < fail_at);
            CHECK(k > 1);
            break;
        }

        CHECK(r == SprawlResult_IOError);
        RUN(&c, r, scratch_put(&s, 0, model[model_idx].key, value));
        CHECK(r == SprawlResult_OK);
        RUN(&c, r, cache_write_dirty(&c));
        CHECK(r == SprawlResult_OK);
        cache_drop_all(&c);
    }
}

void test_scratch(u64 seed) {
    TIMED(test_scratch_crud(&seed));
    TIMED(test_scratch_page_reuse(&seed));
    TIMED(test_scratch_random(&seed));
    TIMED(test_scratch_corrupt(&seed));
    TIMED(test_scratch_io_error(&seed));
}
