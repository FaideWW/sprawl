import {
    GRAPHICS_FAILED,
    GRAPHICS_OK,
    GRAPHICS_RETRYING,
    type InitMessage,
    type WorkerMessage,
    type MainMessage,
} from "./messages.ts";

interface Point {
    x: number;
    y: number;
}

interface Camera {
    x: number;
    y: number;
    zoom: number;
}

const app = document.querySelector<HTMLDivElement>("#app")!;
const canvas = app.querySelector<HTMLCanvasElement>("#canvas")!;
const renderRetryMessage = app.querySelector<HTMLDivElement>(
    "#render-retry-message",
)!;
const renderFailedMessage = app.querySelector<HTMLDivElement>(
    "#render-failed-message",
)!;
const fileLockedMessage = app.querySelector<HTMLDivElement>(
    "#file-locked-message",
)!;
const strokeColorInput = app.querySelector<HTMLInputElement>("#stroke-color")!;

const offscreen = canvas.transferControlToOffscreen();
let activeDocId: string;

const worker = new Worker(new URL("./worker.js", import.meta.url), {
    type: "module",
});
let ioWorker: Worker;

let camera: Camera = { x: 0, y: 0, zoom: 1 };
let fbWidth: number = 0, fbHeight: number = 0;
let lastClientPt: Point = { x: 0, y: 0 };
let strokeColor: number = colorHexToU32("#dddddd");
let strokeRadiusPx: number = 2.5;

function send(msg: WorkerMessage, transfer: Transferable[] = []) {
    worker.postMessage(msg, transfer);
}

let tickInFlight = false;
let graphicsStatus = GRAPHICS_OK;

let spaceHeld = false;
let activePointerId = -1;
let nextCameraPersist = -1;

function updateGraphicsStatus(status: number) {
    switch (status) {
        case GRAPHICS_OK:
            {
                renderRetryMessage.hidden = true;
                renderFailedMessage.hidden = true;
            }
            break;
        case GRAPHICS_RETRYING:
            {
                renderRetryMessage.hidden = false;
                renderFailedMessage.hidden = true;
            }
            break;
        case GRAPHICS_FAILED:
            {
                renderRetryMessage.hidden = true;
                renderFailedMessage.hidden = false;
            }
            break;
    }
    graphicsStatus = status;
}

worker.onmessage = (e) => {
    const payload = e.data as MainMessage;
    switch (payload.type) {
        case "ready": {
            return startup(payload.docId);
        }
        case "frame_ack": {
            if (payload.graphics != graphicsStatus) {
                updateGraphicsStatus(payload.graphics);
            }
            tickInFlight = false;
            return;
        }
        case "lock_unavailable": {
            fileLockedMessage.hidden = false;
        } break;
        case "lock_acquired": {
            const channel = new MessageChannel();
            ioWorker = new Worker(new URL("./io-worker.js", import.meta.url), {
                type: 'module',
            });
            send({ type: "connect_io", ioPort: channel.port1 }, [channel.port1]);
            ioWorker.postMessage({ type: "connect_io", ioPort: channel.port2 }, [channel.port2])
        }
    }
};

let lastFrameTime = 0;
let callbacks = 0;

function tick(now: number) {
    if (!tickInFlight) {
        send({
            type: "tick",
            now,
            width: fbWidth,
            height: fbHeight,
            cx: camera.x,
            cy: camera.y,
            zoom: camera.zoom,
        });
        tickInFlight = true;
    }

    callbacks++;

    if (now - lastFrameTime > 1000) {
        if (lastFrameTime > 0) {
            // console.log(`cbs: ${callbacks}`);
        }
        callbacks = 0;
        lastFrameTime = now;
    }

    if (nextCameraPersist >= 0 && now >= nextCameraPersist) {
        cameraPersist(activeDocId, camera);
        nextCameraPersist = -1;
    }

    window.requestAnimationFrame(tick);
}

function cameraValidate(camera: Camera): boolean {
    if (!isFinite(camera.x) || !isFinite(camera.y) || !isFinite(camera.zoom)) return false;
    if (camera.zoom < 1e-10 || camera.zoom > 1e10) return false;
    return true;
}

function cameraPersist(docId: string, cam: Camera) {
    localStorage.setItem("sprawl:view:" + docId, JSON.stringify(cam));
}

function pointClientToFrame(client: Point): Point {
    const rect = canvas.getBoundingClientRect();
    if (rect.width === 0 || rect.height === 0) throw new Error("canvas has zero dimensions");
    const sx = fbWidth / rect.width;
    const sy = fbHeight / rect.height;

    return {
        x: (client.x - rect.left) * sx,
        y: (client.y - rect.top) * sy,
    };
}

// hex: #rrggbb
function colorHexToU32(hex: string) {
    return ((parseInt(hex.slice(1), 16) << 8) | 0xff) >>> 0;
}

function handlePan(e: MouseEvent) {
    if ((e.buttons & 4) !== 0 || (spaceHeld && (e.buttons & 1) !== 0)) {
        const rect = canvas.getBoundingClientRect();
        if (rect.width === 0 || rect.height === 0) throw new Error("canvas has zero dimensions");
        const fbDeltaX = (e.clientX - lastClientPt.x) * (fbWidth / rect.width);
        const fbDeltaY = (e.clientY - lastClientPt.y) * (fbHeight / rect.height);
        camera.x -= (fbDeltaX / camera.zoom);
        camera.y -= (fbDeltaY / camera.zoom);
        nextCameraPersist = performance.now() + 250;
    }
    lastClientPt.x = e.clientX;
    lastClientPt.y = e.clientY;
}

function handleZoom(e: WheelEvent) {
    e.preventDefault();

    if (activePointerId !== -1) return;

    let dy = e.deltaY;
    if (e.deltaMode === 1) dy *= 16;

    let nextZoom = camera.zoom * Math.pow(2, -dy * 0.002);
    if (nextZoom < 1e-10) nextZoom = 1e-10;
    if (nextZoom > 1e10) nextZoom = 1e10;

    const fbPt = pointClientToFrame({ x: e.clientX, y: e.clientY });

    camera.x += (fbPt.x - fbWidth * 0.5) * (1 / camera.zoom - 1 / nextZoom);
    camera.y += (fbPt.y - fbHeight * 0.5) * (1 / camera.zoom - 1 / nextZoom);
    camera.zoom = nextZoom;
    nextCameraPersist = performance.now() + 250;
}

function handlePointerDown(e: PointerEvent) {
    if (e.button === 0 && !spaceHeld) {
        canvas.setPointerCapture(e.pointerId)
        activePointerId = e.pointerId;
        send({
            type: "stroke_begin",
            now: performance.timeOrigin + e.timeStamp,
            cx: camera.x,
            cy: camera.y,
            zoom: camera.zoom,
            color: strokeColor,
            radiusPx: strokeRadiusPx,
        });
        handlePointerMove(e);
    }
}

function handlePointerMove(e: PointerEvent) {
    if (e.pointerId !== activePointerId) return;

    const events = e.getCoalescedEvents?.() ?? [e];
    const f32Points = new Float32Array(events.length * 3);

    for (let i = 0; i < events.length; i++) {
        const ev = events[i]!;
        const fbPt = pointClientToFrame({ x: ev.clientX, y: ev.clientY });
        let pressure = ev.pointerType === "pen" ? ev.pressure : 0.5;
        if (pressure < 0) pressure = 0;
        if (pressure > 1) pressure = 1;

        f32Points[i * 3] = fbPt.x;
        f32Points[i * 3 + 1] = fbPt.y;
        f32Points[i * 3 + 2] = pressure;
    }

    send({ type: "stroke_move", points: f32Points }, [f32Points.buffer]);

    lastClientPt.x = e.clientX;
    lastClientPt.y = e.clientY;
}

function handlePointerUp(e: PointerEvent) {
    if (e.pointerId !== activePointerId) return;
    handlePointerMove(e);
    activePointerId = -1;
    send({ type: "stroke_end" });
}

function strokeCancel() {
    activePointerId = -1;
    send({ type: "stroke_cancel" });
}

function handlePointerCancel(e: PointerEvent) {
    if (e.pointerId !== activePointerId) return;
    strokeCancel();
}

function handleKeyDown(e: KeyboardEvent) {
    if (activePointerId !== -1 && e.key === 'Escape') strokeCancel();
    if (e.code === 'Space' && !(e.target instanceof HTMLInputElement)) spaceHeld = true;
}

function handleKeyUp(e: KeyboardEvent) {
    if (e.code === 'Space') spaceHeld = false;
}

function handleBlur() {
    spaceHeld = false;
}

function handleVisibilityChange() {
    if (document.hidden === true) {
        cameraPersist(activeDocId, camera);
        nextCameraPersist = -1;
        send({ type: "persist_flush" });
    }
}

function handleStrokeColorChange() {
    strokeColor = colorHexToU32(strokeColorInput.value);
}

const resizeObserver = new ResizeObserver((entries) => {
    if (entries.length !== 1 || entries[0] === undefined) return;

    if (entries[0].devicePixelContentBoxSize && entries[0].devicePixelContentBoxSize.length > 0) {
        const size = entries[0].devicePixelContentBoxSize[0]!;
        fbWidth = size.inlineSize;
        fbHeight = size.blockSize;
    } else {
        fbWidth = Math.max(1, Math.round(entries[0].contentRect.width * window.devicePixelRatio));
        fbHeight = Math.max(1, Math.round(entries[0].contentRect.height * window.devicePixelRatio));
    }
});

function startup(docId: string) {
    activeDocId = docId;
    camera.x = 0;
    camera.y = 0;
    camera.zoom = 1;
    try {
        const cameraStr = localStorage.getItem("sprawl:view:" + docId);
        if (cameraStr !== null) {
            const candidateCamera = JSON.parse(cameraStr);
            if (cameraValidate(candidateCamera)) {
                camera = candidateCamera;
            }
        }
    } catch (e) {
        console.error(e);
    }

    const rect = canvas.getBoundingClientRect();
    fbWidth = Math.max(1, Math.round(rect.width * window.devicePixelRatio));
    fbHeight = Math.max(1, Math.round(rect.height * window.devicePixelRatio));

    const msg: InitMessage = {
        type: "init",
        canvas: offscreen,
        width: fbWidth,
        height: fbHeight,
    };
    send(msg, [offscreen]);

    canvas.addEventListener('mousemove', handlePan);
    canvas.addEventListener('wheel', handleZoom, { passive: false });
    canvas.addEventListener('pointerdown', handlePointerDown);
    canvas.addEventListener('pointermove', handlePointerMove);
    canvas.addEventListener('pointerup', handlePointerUp);
    canvas.addEventListener('pointercancel', handlePointerCancel);
    canvas.addEventListener('lostpointercapture', handlePointerCancel);
    window.addEventListener('keydown', handleKeyDown);
    window.addEventListener('keyup', handleKeyUp);
    window.addEventListener('blur', handleBlur);
    document.addEventListener("visibilitychange", handleVisibilityChange)

    strokeColorInput.addEventListener("input", handleStrokeColorChange);

    window.requestAnimationFrame(tick);
    resizeObserver.observe(canvas);
}
