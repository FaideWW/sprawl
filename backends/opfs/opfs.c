#include <stdint.h>
#include <emscripten.h>
#include <stddef.h>
#include <string.h>
#include "io.h"
#include "opfs.h"
#include "profile.h"
#include "sprawl_types.h"

static opfs_io *files[2];

EM_JS(void, opfs_js_init, (void), {
    if (Module.opfsPool) return;
    Module.ioPort.onmessage = (e) => {
        const payload = e.data;
        switch (payload.op) {
        case 'read': {
            if (payload.result === 0) HEAPU8.set(new Uint8Array(payload.buf), payload.dstPtr);
            if (Module.opfsPool.length < 64) Module.opfsPool.push(payload.buf);
        } break;
        case 'write': {
            if (Module.opfsPool.length < 64) Module.opfsPool.push(payload.buf);
        } break;
        case 'flush': {} break;
        }
        _opfs_on_complete(payload.fileId, payload.tag, payload.result);
        if (Module.onIoWakeup) Module.onIoWakeup();
    };
    Module.opfsPool = [];
})

EM_JS(void, opfs_js_read, (u8 file_id, u32 tag, u8 *dst_ptr, u32 buf_cap, f64 file_offset_bytes), {
    const buf = Module.opfsPool.pop() ?? new ArrayBuffer(buf_cap); 
    Module.ioPort.postMessage({
        fileId: file_id,
        op: 'read',
        tag: tag,
        offset: file_offset_bytes, 
        dstPtr: dst_ptr, 
        buf: buf,
    }, [buf]);
})

EM_JS(void, opfs_js_write, (u8 file_id, u32 tag, u8 *src_ptr, u32 buf_cap, f64 file_offset_bytes), {
    const buf = Module.opfsPool.pop() ?? new ArrayBuffer(buf_cap); 
    new Uint8Array(buf).set(HEAPU8.subarray(src_ptr, src_ptr + buf_cap));
    Module.ioPort.postMessage({
        fileId: file_id,
        op: 'write',
        tag: tag,
        offset: file_offset_bytes, 
        srcPtr: src_ptr, 
        buf: buf,
    }, [buf]);
})

EM_JS(void, opfs_js_flush, (u8 file_id, u32 tag), {
    Module.ioPort.postMessage({ fileId: file_id, op: 'flush', tag: tag });
})

void opfs_init(opfs_io *f, u8 file_id, sprawl_io_completion *cq, u32 capacity) {
    CHECK(cq != NULL);
    CHECK(capacity > 0);
    CHECK(file_id < 2);
    opfs_js_init();
    f->file_id = file_id;
    f->cq = cq;
    f->cq_capacity = capacity;
    f->cq_head = 0;
    f->cq_count = 0;
    files[file_id] = f;
}

static void opfs_io_submit(void *ctx, sprawl_io_request *req) {
    opfs_io *f = (opfs_io *)ctx;
    CHECK(req->page_num <= 9007199254740991 / PAGE_SIZE_BYTES); // max double precision
    CHECK(f->cq_count < f->cq_capacity);
    switch (req->op) {
        case IoOp_Read: opfs_js_read(f->file_id, req->tag, req->page, PAGE_SIZE_BYTES, (f64)(PAGE_SIZE_BYTES * req->page_num)); break;
        case IoOp_Write: opfs_js_write(f->file_id, req->tag, req->page, PAGE_SIZE_BYTES, (f64)(PAGE_SIZE_BYTES * req->page_num)); break;
        case IoOp_Flush: opfs_js_flush(f->file_id, req->tag); break;
        default: CHECK(false);
    }
}

EMSCRIPTEN_KEEPALIVE void opfs_on_complete(u8 file_id, u32 tag, u8 result) {
    CHECK(file_id < 2);
    opfs_io *f = files[file_id];
    CHECK(files[file_id] != NULL && f->cq_count < f->cq_capacity);
    u32 cq_idx = (f->cq_head + f->cq_count) % f->cq_capacity;
    f->cq[cq_idx].tag = tag;
    f->cq[cq_idx].result = result;
    f->cq_count++;
}

static u32 opfs_io_complete(void *ctx, sprawl_io_completion *out, u32 max) {
    opfs_io *f = (opfs_io *)ctx;
    u32 out_size = (f->cq_count < max) ? f->cq_count : max;
    for (u32 i = 0; i < out_size; i++) {
        u32 idx = (f->cq_head + i) % f->cq_capacity;
        memcpy(&out[i], &f->cq[idx], sizeof(sprawl_io_completion));
    }

    f->cq_head = (f->cq_head + out_size) % f->cq_capacity;
    f->cq_count -= out_size;
    return out_size;
} 

sprawl_io opfs_adapter(opfs_io *f) {
    return (sprawl_io){
        .ctx = f,
        .submit = opfs_io_submit,
        .complete = opfs_io_complete,
        .capacity = f->cq_capacity,
    };
}
