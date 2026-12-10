#ifndef SPRAWL_POSIX_FILE_IO_H_
#define SPRAWL_POSIX_FILE_IO_H_

#include "io.h"

typedef struct {
    int fd;
    sprawl_io_completion *cq;
    u32 cq_capacity;
    u32 cq_head;
    u32 cq_count;
} posix_file_io;

void posix_file_io_init(posix_file_io *f, int fd, sprawl_io_completion *cq, u32 capacity);
sprawl_io posix_file_io_adapter(posix_file_io *f);

#endif // SPRAWL_POSIX_FILE_IO_H_
