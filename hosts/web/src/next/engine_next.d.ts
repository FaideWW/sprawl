export interface EngineModule {
    _engine_init(w: number, h: number): void;
    _engine_frame(now: number, w: number, h: number, cx: number, cy: number, zoom: number): number;
    _engine_frames_presented(): number;
    _engine_open_begin(isNewFile: boolean): void;
    _engine_open_step(): number;
    _engine_random_buffer(): number;
    _engine_doc_id(): number;
    _engine_sample_buffer(): number;
    _engine_stroke_begin(nowMs: number, cx: number, cy: number, zoom: number, color: number, radiusPx: number): void;
    _engine_stroke_append(count: number): void;
    _engine_stroke_end(): void;
    _engine_stroke_cancel(): void;
    _engine_persist_flush(): void;
    _engine_step_persist(): void;
    ioPort: MessagePort;
    onIoWakeup: (() => void) | null;
    HEAPU8: Uint8Array;
    HEAPF32: Float32Array;
    specialHTMLTargets: Record<string, OffscreenCanvas>;
}

export default function Module(opts?: object): Promise<EngineModule>;
