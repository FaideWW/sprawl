#ifndef SPRAWL_IO_H_
#define SPRAWL_IO_H_

#include <stdint.h>
#include "sprawl_types.h"

typedef enum {
    IoOp_Read = 0,
    IoOp_Write = 1,
    IoOp_Flush = 2,
    IoOp_Max = 3,
} IoOp;

typedef struct {
    u8 *page;
    u64 page_num;
    u32 tag;
    u8 op;         // IoOp
} sprawl_io_request;

typedef struct {
    u32 tag;
    u8 result;     // SprawlResult
} sprawl_io_completion;

typedef struct {
    void *ctx;
    u32 capacity; // maximum requests in-flight at once
    void (*submit)(void *ctx, sprawl_io_request *req);
    u32 (*complete)(void *ctx, sprawl_io_completion *out, u32 max);
} sprawl_io;

#endif // SPRAWL_IO_H_

