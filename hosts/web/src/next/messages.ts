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
    size: {
        width: number;
        height: number;
    } | null;
}

export interface ConnectIOMessage {
    type: "connect_io";
    ioPort: MessagePort;
}

export type WorkerMessage =
    | InitMessage
    | ConnectIOMessage
    | TickMessage;

export interface LockAcquiredMessage {
    type: "lock_acquired";
}

export interface ReadyMessage {
    type: "ready";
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

