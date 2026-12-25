declare const self: DedicatedWorkerGlobalScope;

import EngineModule from "./engine_next.js";
import { type WorkerMessage, type MainMessage, type IOHandshakeMessage } from "./messages.ts";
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

function resize(width: number, height: number) {
    engine._engine_resize(width, height);
}

function tick(now: number, size: { width: number; height: number } | null) {
    if (size !== null) resize(size.width, size.height);
    const graphics = engine._engine_frame(now);
    post({ type: "frame_ack", graphics });
    tickCounter++;

    if (now - lastLogTime >= 1000) {
        if (lastLogTime > 0) {
            // console.log(
            //     `ticks: ${tickCounter} - frames: ${engine._engine_frames_presented()}`,
            // );
        }
        tickCounter = 0;
        lastLogTime = now;
    }
}

function stepOpen() {
    const result = engine._engine_open_step();

    if (result === 1) { // Pending 
        return;
    } else if (result === 0) { // Ready
        engine.onIoWakeup = null;
        post({ type: "ready" });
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
            return tick(payload.now, payload.size);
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
        }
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
