#ifndef SPRAWL_OPFS_H_
#define SPRAWL_OPFS_H_

#include <stdint.h>
#include "io.h"
#include "sprawl_types.h"

typedef struct {
    sprawl_io_completion *cq;
    u32 cq_capacity;
    u32 cq_head;
    u32 cq_count;
} opfs_io;

void opfs_init(opfs_io *f, sprawl_io_completion *cq, u32 capacity);
sprawl_io opfs_adapter(opfs_io *f);

#endif // SPRAWL_OPFS_H_
