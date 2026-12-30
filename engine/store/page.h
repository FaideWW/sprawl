#ifndef SPRAWL_PAGE_H_
#define SPRAWL_PAGE_H_

#if (defined(__SSE4_2__) || defined(__ARM_FEATURE_CRC32)) && !defined(SPRAWL_CRC_SOFTWARE)
#define SPRAWL_CRC_HARDWARE
#endif

#include <stddef.h>
#include <stdint.h>
#include "bytes.h" 
#include "result.h"
#include "sprawl_types.h"

/**
*   PAGE HEADER FORMAT 
*   Offset   Size (bytes)   Field         Notes
*   0        4              checksum      CRC32C over bytes [4,PAGE_SIZE)
*   4        1              kind          superblock, freelist, branch, leaf
*   5        1              table         table id
*   6        1              level         0 = leaf 
*   7        1              reserved      
*   8        2              count         number of entries 
*   10       6              reserved 
*   16       8              page_num
*   24       8              generation    if generation == current_cycle, the page 
*/ 
#define PAGE_HEADER_SIZE_BYTES 32 

static inline u8 PAGE_LEVEL(const u8 *page)         { return (u8)(*(page+6)); }
static inline u16 PAGE_COUNT(const u8 *page)        { return get_u16le(page + 8); }
static inline u64 PAGE_PAGENUM(const u8 *page)      { return get_u64le(page + 16); }
static inline u64 PAGE_GENERATION(const u8 *page)   { return get_u64le(page + 24); }

typedef enum {
    PageKind_Invalid = 0,
    PageKind_Superblock = 1,
    PageKind_Freelist = 2,
    PageKind_Branch = 3,
    PageKind_Leaf = 4,
} PageKind;

typedef struct {
    u8 kind;
    u8 table;
    u8 level;
    u16 count;
    u64 page_num;
    u64 generation;
} sprawl_page_header;

void page_header_read(const u8 *page, sprawl_page_header *header);
void page_header_write(u8 *page, const sprawl_page_header *header);

void page_checksum_write(u8 *page);

SprawlResult page_checksum_verify(const u8 *page);
SprawlResult page_header_verify(const u8 *page, u64 page_num, PageKind kind,
                                u8 table, u64 generation_max);

u32 crc32c_sw(const u8 *data, size_t size);
#ifdef SPRAWL_CRC_HARDWARE
u32 crc32c_hw(const u8 *data, size_t size);
#endif // SPRAWL_CRC_HARDWARE

u32 crc32c(const u8 *data, size_t size);

#endif // SPRAWL_PAGE_H_
