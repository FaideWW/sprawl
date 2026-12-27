export const GRAPHICS_OK = 0;
export const GRAPHICS_RETRYING = 1;
export const GRAPHICS_FAILED = 2;

export interface InitMessage {
    type: "init";
    canvas: OffscreenCanvas;
    width: number;
    height: number;
}

export interface TickMessage {
    type: "tick";
    now: number;
    width: number;
    height: number;
    cx: number;
    cy: number;
    zoom: number;
}

export interface ConnectIOMessage {
    type: "connect_io";
    ioPort: MessagePort;
}

export interface StrokeBeginMessage {
    type: "stroke_begin";
    now: number;
    cx: number;
    cy: number;
    zoom: number;
    color: number;
    radiusPx: number;
}

export interface StrokeMoveMessage {
    type: "stroke_move";
    points: Float32Array;
}

export interface StrokeEndMessage {
    type: "stroke_end";
}

export interface StrokeCancelMessage {
    type: "stroke_cancel";
}

export interface PersistFlushMessage {
    type: "persist_flush";
}

export type WorkerMessage =
    | InitMessage
    | ConnectIOMessage
    | TickMessage
    | StrokeBeginMessage
    | StrokeMoveMessage
    | StrokeEndMessage
    | StrokeCancelMessage
    | PersistFlushMessage;

export interface LockAcquiredMessage {
    type: "lock_acquired";
}

export interface ReadyMessage {
    type: "ready";
    docId: string;
}

export interface FrameAckMessage {
    type: "frame_ack";
    graphics: number;
}

export interface LockUnavailableMessage {
    type: "lock_unavailable";
}

export interface IOReadyMessage {
    type: "io_ready";
    fileIsNew: boolean;
}

export interface IOOpenErrorMessage {
    type: "io_open_error";
    message: string;
}

export type IOHandshakeMessage =
    | IOReadyMessage
    | IOOpenErrorMessage;

export type MainMessage =
    | ReadyMessage
    | FrameAckMessage
    | LockAcquiredMessage
    | LockUnavailableMessage;

