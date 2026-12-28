#ifndef SPRAWL_TESTS_H_
#define SPRAWL_TESTS_H_

#include <stdint.h>
#include <stdio.h> // IWYU pragma: export
#include <time.h>
#include "sprawl_types.h"

void test_page(void);
void test_mem_io(u64 seed);
void test_cache(u64 seed);
void test_btree(u64 seed);
void test_crc32c(u64 seed);
void test_freelist(u64 seed);
void test_store(u64 seed);

void test_doc(u64 seed);
void test_board(u64 seed);
void test_scratch(u64 seed);
void test_render_cache(u64 seed);

static inline f64 now_s(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (f64)ts.tv_sec + (f64)ts.tv_nsec * 1e-9;
}

#define TIMED(call) do { f64 t0_ = now_s(); call; \
    printf("%-44s %8.1f ms\n", #call, (now_s() - t0_) * 1e3); } while (0)

#define RUN(cache, r, expr) \
    while (((r) = (expr)) == SprawlResult_Pending) { CHECK((cache)->in_flight > 0); cache_poll(cache); }
#define RUN2(c1, c2, r, expr) \
    while (((r) = (expr)) == SprawlResult_Pending) { CHECK((c1)->in_flight > 0 || (c2)->in_flight > 0); if ((c1)->in_flight > 0) { cache_poll(c1); } if ((c2)->in_flight > 0) {cache_poll(c2); } }


#define UNUSED(v) ((void)(v))

#endif // SPRAWL_TESTS_H_
