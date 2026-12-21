#ifndef SPRAWL_TEST_RNG_H_
#define SPRAWL_TEST_RNG_H_


#include <float.h>
#include <stdint.h>
#include "sprawl_types.h"

/**
* splitmix64
*/ 

#define GOLDEN_GAMMA UINT64_C(0x9E3779B97F4A7C15)
static inline u64 rng_next(u64 *state) {
    u64 z = (*state += GOLDEN_GAMMA);
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
  return z ^ (z >> 31);
}

static inline f64 rng_next_f64(u64 *state) {
    return (f64)rng_next(state) / DBL_MAX;
}

#endif
