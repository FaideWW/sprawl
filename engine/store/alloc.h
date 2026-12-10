#ifndef SPRAWL_ALLOC_H_
#define SPRAWL_ALLOC_H_

#include "sprawl_types.h"
#include <stdint.h>

typedef struct {
    void *ctx;
    u64 (*alloc_page)(void *ctx);
    void (*free_page)(void *ctx, u64 page_num);
} sprawl_alloc;

#endif // SPRAWL_ALLOC_H_
