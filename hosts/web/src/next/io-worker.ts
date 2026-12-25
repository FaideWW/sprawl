import type { WorkerMessage } from "./messages.ts";

export interface IOReadRequest {
    fileId: number;
    op: "read";
    tag: number;
    offset: number;
    dstPtr: number;
    buf: ArrayBuffer;
}

export interface IOReadResponse {
    fileId: number;
    op: "read";
    tag: number;
    offset: number;
    dstPtr: number;
    buf: ArrayBuffer;
    result: number;
}

export interface IOWriteRequest {
    fileId: number;
    op: "write"
    tag: number;
    offset: number;
    srcPtr: number;
    buf: ArrayBuffer;
}

export interface IOWriteResponse {
    fileId: number;
    op: "write"
    tag: number;
    offset: number;
    srcPtr: number;
    buf: ArrayBuffer;
    result: number;
}

export interface IOFlushRequest {
    fileId: number;
    op: "flush";
    tag: number;
}

export interface IOFlushResponse {
    fileId: number;
    op: "flush";
    tag: number;
    result: number;
}

export type IORequest = IOReadRequest | IOWriteRequest | IOFlushRequest;
export type IOResponse = IOReadResponse | IOWriteResponse | IOFlushResponse;

export interface IOCompletion {
    fileId: number;
    op: "read" | "write" | "flush";
    tag: number;
    result: number;
    dstPtr: number;
    buf?: ArrayBuffer;
}

declare const self: DedicatedWorkerGlobalScope;
let ioPort: MessagePort;

let docHandle: FileSystemSyncAccessHandle;
let scratchHandle: FileSystemSyncAccessHandle;

async function openDocument() {
    const dir = await navigator.storage.getDirectory();
    const filename = "document0.sprl";
    const file = await dir.getFileHandle(filename, {
        create: true,
    });
    docHandle = await file.createSyncAccessHandle();

    const scratchFilename = "scratch0.sprl";
    const scratchFile = await dir.getFileHandle(scratchFilename, {
        create: true,
    });
    scratchHandle = await scratchFile.createSyncAccessHandle();
    scratchHandle.truncate(0);

    return docHandle.getSize() === 0;
}


function onPortMessage(e: MessageEvent) {
    const payload = e.data as IORequest;
    switch (payload.op) {
        case "read": {
            let result = 0;
            try {
                const handle = payload.fileId === 0 ? docHandle : scratchHandle;
                const view = new Uint8Array(payload.buf);
                let bytesRead = 0;
                while (bytesRead < payload.buf.byteLength) {
                    const read = handle.read(view.subarray(bytesRead), { at: payload.offset + bytesRead });
                    if (read === 0) {
                        if (payload.offset + bytesRead < handle.getSize()) {
                            // read error, not EOF
                            result = 2;
                            break;
                        } else {
                            // EOF, zero the rest of the buf 
                            view.fill(0, bytesRead);
                            result = 0;
                            break;
                        }

                    }
                    bytesRead += read;
                }
            } catch (e) {
                console.error(e);
                result = 2;
            }

            ioPort.postMessage({
                fileId: payload.fileId,
                op: 'read',
                tag: payload.tag,
                dstPtr: payload.dstPtr,
                offset: payload.offset,
                buf: payload.buf,
                result
            } satisfies IOReadResponse, [payload.buf]);

        } break;
        case "write": {
            let result = 0;
            try {
                const handle = payload.fileId === 0 ? docHandle : scratchHandle;
                const view = new Uint8Array(payload.buf);
                let bytesWritten = 0;
                while (bytesWritten < payload.buf.byteLength) {
                    const written = handle.write(view.subarray(bytesWritten), { at: payload.offset + bytesWritten });
                    if (written <= 0) {
                        result = 2;
                        break;
                    }
                    bytesWritten += written;
                }
            } catch (e) {
                console.error(e);
                result = ((e as Error).name === "QuotaExceededError") ? 3 : 2; // DiskFull : IOError
            }

            ioPort.postMessage({
                fileId: payload.fileId,
                op: 'write',
                tag: payload.tag,
                srcPtr: payload.srcPtr,
                offset: payload.offset,
                buf: payload.buf,
                result,
            } satisfies IOWriteResponse, [payload.buf]);
        } break;
        case "flush": {
            let result = 0;
            try {
                const handle = payload.fileId === 0 ? docHandle : scratchHandle;
                handle.flush();
            } catch (e) {
                console.error(e);
                result = 2;
            }
            ioPort.postMessage({
                fileId: payload.fileId,
                op: 'flush',
                tag: payload.tag,
                result,
            } satisfies IOFlushResponse);

        } break;
    }
}

self.onmessage = async (e) => {
    const payload = e.data as WorkerMessage;
    switch (payload.type) {
        case "connect_io": {
            payload.ioPort.onmessage = onPortMessage;
            ioPort = payload.ioPort;
            try {
                const fileIsNew = await openDocument();
                ioPort.postMessage({ type: "io_ready", fileIsNew });
            } catch (e) {
                ioPort.postMessage({ type: "io_open_error", message: String(e) });
            }
        }
    }
};
