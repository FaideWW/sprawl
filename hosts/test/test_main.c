#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "tests.h"

_Noreturn void sprawl_panic(const char *file, int line, const char *cond) {
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, cond);
    _Exit(1);
}

static void run_all(u64 seed) {
    TIMED(test_mem_io(seed));
    TIMED(test_page());
    TIMED(test_cache(seed));
    TIMED(test_btree(seed));
    TIMED(test_crc32c(seed));
    TIMED(test_freelist(seed));
    TIMED(test_store(seed));

    TIMED(test_doc(seed));
    TIMED(test_board(seed));
    TIMED(test_scratch(seed));
    TIMED(test_render_cache(seed));
}


int main(int argc, char **argv) {
    u64 seed = argc > 1 ? strtoull(argv[1], NULL, 10) : (u64)time(NULL);
    printf("seed %" PRIu64 "\n" , seed);
    TIMED(run_all(seed));
    printf("ok\n");
    return 0;
}
