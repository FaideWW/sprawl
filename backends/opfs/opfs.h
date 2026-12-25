#ifndef SPRAWL_OPFS_H_
#define SPRAWL_OPFS_H_

#include <stdint.h>
#include "io.h"
#include "sprawl_types.h"

typedef struct {
    sprawl_io_completion *cq;
    u8 file_id; // 0 = main store, 1 = scratch store
    u32 cq_capacity;
    u32 cq_head;
    u32 cq_count;
} opfs_io;

void opfs_init(opfs_io *f, u8 file_id, sprawl_io_completion *cq, u32 capacity);
void opfs_on_complete(u8 file_id, u32 tag, u8 result);
sprawl_io opfs_adapter(opfs_io *f);

#endif // SPRAWL_OPFS_H_
