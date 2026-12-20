#ifndef RENDERER_H_
#define RENDERER_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sprawl_types.h"

typedef enum RendererStatus {
    RendererStatus_Uninitialized = 0,
    RendererStatus_Ready = 1,
    RendererStatus_Error = 2
} RendererStatus;


typedef struct {
    f32 color[4];
    f32 offset[2];
    f32 k;
    f32 radius;
    u32 first_point;
    u32 points_count;
    u32 subdivisions;
    u32 _pad;
} sprawl_rendered_stroke;

_Static_assert(sizeof(sprawl_point) == 12, "sprawl_point must be 12 bytes");
_Static_assert(offsetof(sprawl_point, x) == 0, "sprawl_point.x must be at offset 0");
_Static_assert(offsetof(sprawl_point, y) == 4, "sprawl_point.y must be at offset 4");
_Static_assert(offsetof(sprawl_point, p) == 8, "sprawl_point.p must be at offset 8");

_Static_assert(sizeof(sprawl_rendered_stroke) == 48, "sprawl_rendered_stroke must be 48 bytes");
_Static_assert(offsetof(sprawl_rendered_stroke, color) == 0, "sprawl_rendered_stroke.color must be at offset 0");
_Static_assert(offsetof(sprawl_rendered_stroke, offset) == 16, "sprawl_rendered_stroke.offset must be at offset 16");
_Static_assert(offsetof(sprawl_rendered_stroke, k) == 24, "sprawl_rendered_stroke.k must be at offset 24");
_Static_assert(offsetof(sprawl_rendered_stroke, radius) == 28, "sprawl_rendered_stroke.radius must be at offset 28");
_Static_assert(offsetof(sprawl_rendered_stroke, first_point) == 32, "sprawl_rendered_stroke.first_point must be at offset 32");
_Static_assert(offsetof(sprawl_rendered_stroke, points_count) == 36, "sprawl_rendered_stroke.points_count must be at offset 36");
_Static_assert(offsetof(sprawl_rendered_stroke, subdivisions) == 40, "sprawl_rendered_stroke.subdivisions must be at offset 40");
_Static_assert(offsetof(sprawl_rendered_stroke, _pad) == 44, "sprawl_rendered_stroke._pad must be at offset 44");

void renderer_init(const void *target, u32 width, u32 height, u32 point_cap, u32 stroke_cap);

void renderer_resize(u32 w, u32 h);

// points: the points to upload, beginning with the first point not yet uploaded
// first: the offset into the GPU's point buffer to upload to
// count: the number of points to upload (starting at first)
// returns: 0 on success, nonzero otherwise (caller should retry)
int renderer_upload_points(const sprawl_point *points, u32 first, u32 count);

// returns true if the renderer is ready, visible, and can accept work
bool renderer_can_frame(void);

// returns: 0 if a frame was presented (and thus the dirty flag should be cleared), 
// non-zero otherwise
int renderer_frame(const sprawl_rendered_stroke *strokes, u32 count, const f32 clear_rgba[4]);

// returns: 0 if a valid timestamp was written to ns, 1 if not
int renderer_gpu_time_ns(u64 *ns);

// returns the current renderer generation
u32 renderer_generation(void);

void renderer_reinit(void);
RendererStatus renderer_status(void);

#endif
