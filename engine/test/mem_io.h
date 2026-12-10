#ifndef SPRAWL_TEST_MEM_IO_H_
#define SPRAWL_TEST_MEM_IO_H_

#include <stdbool.h>
#include <stdint.h>
#include "io.h"
#include "profile.h"

#define MEM_IO_PAGES_MAX 4096 
#define MEM_IO_QUEUE_MAX 256

typedef enum {
    MemIOMode_InOrder = 0,
    MemIOMode_Shuffled = 1,
} MemIOMode;

typedef struct {
    u8 pages[MEM_IO_PAGES_MAX][PAGE_SIZE_BYTES];
    u8 flushed[MEM_IO_PAGES_MAX][PAGE_SIZE_BYTES];
    bool unflushed[MEM_IO_PAGES_MAX];
    u32 pages_count;
    u64 calls;
    u64 fail_call;
    u64 fail_all_from_call;
    u64 reads, writes, flushes;
    u64 crash_kept, crash_dropped, crash_torn;
    
    sprawl_io_request request_queue[MEM_IO_QUEUE_MAX];
    u32 request_queue_size;

    u8 mode; // MemIOMode
    u64 seed;
} mem_io;

void mem_io_init(mem_io *m, u32 pages_count, u64 seed, u8 mode);
sprawl_io mem_io_adapter(mem_io *m);
void mem_io_crash(mem_io *m, u64 *rng);

#endif // SPRAWL_TEST_MEM_IO_H_
