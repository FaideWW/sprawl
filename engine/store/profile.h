#ifndef SPRAWL_PROFILE_H_
#define SPRAWL_PROFILE_H_

#define KB(x) ((x) * 1024)

#if defined(SPRAWL_PROFILE_TEST)
// core budgets
#   define PAGE_SIZE_BYTES 512
#   define DOC_CACHE_SLOTS 100
#   define BOARD_CACHE_SLOTS 142
#   define CHUNK_POINTS_MAX 14
#   define CHUNK_SIZE_BYTES (CHUNK_POINTS_MAX * 12)
#   define SCRATCH_CACHE_SLOTS 32

// renderer budgets
#   define RENDER_CACHE_SLOTS 8
#   define RENDER_PREVIEW_SLOTS 4
#   define VIEW_CHUNKS_MAX 12
#   define RENDER_UPLOAD_BUDGET_BYTES (2 * CHUNK_SIZE_BYTES)
#elif defined(SPRAWL_PROFILE_BROWSER)
// core budgets
#   define PAGE_SIZE_BYTES KB(16)
#   define DOC_CACHE_SLOTS 4096         // 64MB
#   define BOARD_CACHE_SLOTS 4096
#   define CHUNK_POINTS_MAX 64
#   define CHUNK_SIZE_BYTES (CHUNK_POINTS_MAX * 12)
#   define SCRATCH_CACHE_SLOTS 256

// renderer budgets
#   define RENDER_CACHE_SLOTS 16384
#   define RENDER_PREVIEW_SLOTS 256
#   define VIEW_CHUNKS_MAX 16384
#   define RENDER_UPLOAD_BUDGET_BYTES KB(256)
#else 
#   error "SPRAWL_PROFILE_ not defined"
#endif

#define RENDER_STROKES_MAX (VIEW_CHUNKS_MAX + RENDER_PREVIEW_SLOTS)
#define RENDER_POINTS_MAX ((RENDER_CACHE_SLOTS + RENDER_PREVIEW_SLOTS) * CHUNK_POINTS_MAX)

_Static_assert((RENDER_CACHE_SLOTS & (RENDER_CACHE_SLOTS - 1)) == 0, "RENDER_CACHE_SLOTS must be a power of two");
_Static_assert((PAGE_SIZE_BYTES & (PAGE_SIZE_BYTES - 1)) == 0, "PAGE_SIZE_BYTES must be a power of two");

#endif
