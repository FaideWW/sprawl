#ifndef RENDERER_H_
#define RENDERER_H_
#include <stdbool.h>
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

void renderer_init(const void *target, u32 width, u32 height);

void renderer_resize(u32 w, u32 h);

/*
* points: the points to upload, beginning with the first point not yet uploaded
* first: the offset into the GPU's point buffer to upload to
* count: the number of points to upload (starting at first)
*
* returns: 0 on success, nonzero otherwise (caller should retry)
* 
*/
int renderer_upload_points(const sprawl_point *points, u32 first, u32 count);

/*
*   returns true if the renderer is ready, visible, and can accept work
*/
bool renderer_can_frame(void);
/*
* returns: 0 if a frame was presented (and thus the dirty flag should be cleared), non-zero otherwise
*/
int renderer_frame(const sprawl_rendered_stroke *strokes, u32 count, const f32 clear_rgba[4]);

/*
*   returns: 0 if a valid timestamp was written to ns, 1 if not
*/
int renderer_gpu_time_ns(u64 *ns);

void renderer_reinit(void);
RendererStatus renderer_status(void);

#endif
