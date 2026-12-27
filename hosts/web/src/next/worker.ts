declare const self: DedicatedWorkerGlobalScope;

import EngineModule from "./engine_next.js";
import { type WorkerMessage, type MainMessage, type IOHandshakeMessage, type TickMessage } from "./messages.ts";
export const engine = await EngineModule();

let tickCounter = 0;
let lastLogTime = 0;

function fillRandomBuffer() {
    const values = crypto.getRandomValues(new Uint8Array(24));
    const docIdBuffer = engine._engine_random_buffer();
    const heap = engine.HEAPU8;
    for (let i = 0; i < values.length; i++) {
        heap[docIdBuffer + i] = values[i]!;
    }
}

function post(msg: MainMessage) {
    self.postMessage(msg);
}

function init(canvas: OffscreenCanvas, width: number, height: number) {
    engine.specialHTMLTargets["#canvas"] = canvas;
    engine._engine_init(width, height);
}

function tick(msg: TickMessage) {
    const graphics = engine._engine_frame(
        msg.now,
        msg.width,
        msg.height,
        msg.cx,
        msg.cy,
        msg.zoom,
    );
    post({ type: "frame_ack", graphics });
    tickCounter++;

    if (msg.now - lastLogTime >= 1000) {
        if (lastLogTime > 0) {
            // console.log(
            //     `ticks: ${tickCounter} - frames: ${engine._engine_frames_presented()}`,
            // );
        }
        tickCounter = 0;
        lastLogTime = msg.now;
    }
}

function stepOpen() {
    const result = engine._engine_open_step();

    if (result === 1) { // Pending 
        return;
    } else if (result === 0) { // Ready
        const engineDocId = engine._engine_doc_id();
        const docId = engine.HEAPU8.subarray(engineDocId, engineDocId + 16).toHex();
        engine.onIoWakeup = () => engine._engine_step_persist();
        post({ type: "ready", docId });
    } else {
        console.error("stepOpen failed with result code", result);
        engine.onIoWakeup = null;
    }
}

self.onmessage = (e) => {
    const payload = e.data as WorkerMessage;
    switch (payload.type) {
        case "init": {
            return init(payload.canvas, payload.width, payload.height);
        }
        case "tick": {
            return tick(payload);
        }
        case "connect_io": {
            engine.ioPort = payload.ioPort;
            engine.ioPort.onmessage = (e: MessageEvent) => {
                const payload = e.data as IOHandshakeMessage;
                if (payload.type !== "io_ready") {
                    console.error("connect_io failed:", payload.type, payload.message);
                    return;
                }
                fillRandomBuffer();
                engine.onIoWakeup = stepOpen;
                engine._engine_open_begin(payload.fileIsNew);
                stepOpen();
            }
        } break;
        case 'stroke_begin': {
            engine._engine_stroke_begin(payload.now, payload.cx, payload.cy, payload.zoom, payload.color, payload.radiusPx);
        } break;
        case 'stroke_move': {
            let remaining = payload.points.length;
            while (remaining > 0) {
                const toCopy = Math.min(remaining, 256 * 3);
                const start = payload.points.length - remaining;
                engine.HEAPF32.set(payload.points.subarray(start, start + toCopy), engine._engine_sample_buffer() >>> 2);
                engine._engine_stroke_append(toCopy / 3);
                remaining -= toCopy;
            }
        } break;
        case 'stroke_end': {
            engine._engine_stroke_end();
        } break;
        case 'stroke_cancel': {
            engine._engine_stroke_cancel();
        } break;
        case 'persist_flush': {
            engine._engine_persist_flush();
        } break;
    }
};

navigator.locks.request(
    "sprawl_test_document",
    { ifAvailable: true },
    async (lock) => {
        if (lock === null) {
            post({ type: "lock_unavailable" });
        } else {
            post({ type: "lock_acquired" });
            return new Promise(() => { });
        }
    },
);
