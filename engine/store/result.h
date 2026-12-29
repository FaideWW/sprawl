#ifndef SPRAWL_RESULT_H_
#define SPRAWL_RESULT_H_

#include "sprawl_types.h"

typedef enum {
    SprawlResult_OK         = 0,    // host-invariant (do not change)
    SprawlResult_Pending    = 1,    // host-invariant (do not change)
    SprawlResult_IOError    = 2,    // host-invariant (do not change)
    SprawlResult_NoSpace    = 3,    // host-invariant (do not change)
    SprawlResult_Corrupt    = 4,
    SprawlResult_TableFull  = 5,
    SprawlResult_Invalid    = 6,
    SprawlResult_Continue   = 7,
} SprawlResult;

// higher -> more severe
static inline u32 result_severity(SprawlResult r) {
    switch (r) {
        case SprawlResult_OK: return 0;
        case SprawlResult_Invalid: return 1;
        case SprawlResult_NoSpace: return 2;
        case SprawlResult_IOError: return 3;
        default: return 4;
    }
}

static inline SprawlResult result_fold(SprawlResult a, SprawlResult b) {
    if (a == SprawlResult_Pending || b == SprawlResult_Pending) return SprawlResult_Pending;
    if (a == b) return a;
    return (result_severity(a) > result_severity(b)) ? a : b;
}

#endif // SPRAWL_RESULT_H_
