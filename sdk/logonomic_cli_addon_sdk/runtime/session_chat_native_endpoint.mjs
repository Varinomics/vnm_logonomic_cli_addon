import { constants } from "node:buffer";
import { createHash, randomBytes, timingSafeEqual } from "node:crypto";
import { readFile, rename, unlink, writeFile } from "node:fs/promises";
import { createServer } from "node:net";
import { isAbsolute } from "node:path";

const max_resource = 64 * 1024 * 1024; // The contract describes no larger one.
const object = value => value !== null && typeof value === "object" && !Array.isArray(value);
const nonce = value => typeof value === "string" && /^[a-f0-9]{32}$/.test(value);
const copy = value => JSON.parse(JSON.stringify(value));
const unavailable = reason => ({ disposition: "unavailable", reason });
const active_registrations = new Set();

function canonical(value)
{
    if (Array.isArray(value)) {
        return value.map(canonical);
    }
    if (object(value)) {
        return Object.fromEntries(Object.keys(value).sort().map(key => [key, canonical(value[key])]));
    }
    return value;
}

/** Whether two values are the same as JSON, where a member that is undefined
 * does not exist. */
function same(a, b)
{
    if (a === b) {
        return true;
    }
    if (Array.isArray(a) && Array.isArray(b)) {
        return a.length === b.length && a.every((value, index) => same(value, b[index]));
    }
    if (!object(a) || !object(b)) {
        return false;
    }
    const names = value => Object.keys(value).filter(name => value[name] !== undefined);
    const own = names(a);
    return own.length === names(b).length && own.every(name => same(a[name], b[name]));
}

/** Native providers supply content and authority; this endpoint owns only the
 * private bridge protocol, finite custody and replay. Closing a view never
 * stops a provider's native conversation. */
export async function start_native_chat_endpoint({ registration_file, list, open })
{
    if (!isAbsolute(registration_file) || typeof list !== "function" || typeof open !== "function") {
        throw new Error("native_chat_endpoint_configuration");
    }
    // Descendant CLI launches inherit the original launch binding. Mark that
    // inheritance in memory/environment, not a persistent lock that survives a
    // native extension kill and prevents its legitimate replacement starting.
    const marker = `LOGONOMIC_CHAT_OWNER_${createHash("sha256").update(registration_file).digest("hex").slice(0, 24)}`;
    if ((process.env[marker] && process.env[marker] !== String(process.pid)) || active_registrations.has(registration_file)) {
        throw new Error("native_chat_inherited_launch");
    }
    process.env[marker] = String(process.pid);
    active_registrations.add(registration_file);
    const token = randomBytes(32).toString("hex");
    const instance_id = randomBytes(16).toString("hex");
    const sockets = new Set();
    const views = new Map();
    const temporary = `${registration_file}.${instance_id}.tmp`;
    let closed = false;
    let registered = false;

    function retire(held)
    {
        if (held.closed) {
            return;
        }
        held.closed = true;
        held.controller.abort();
        held.view?.close?.();
        held.view = undefined;
        held.frames = [];
    }

    function send(socket, value)
    {
        if (socket.destroyed) {
            return false;
        }
        socket.write(`${JSON.stringify(value)}\n`);
        return true;
    }

    async function dispatch(socket, request)
    {
        if (!object(request) || request.version !== 2 || request.instance_id !== instance_id ||
            typeof request.token !== "string" || !/^[a-f0-9]{64}$/.test(request.token) ||
            !timingSafeEqual(Buffer.from(request.token), Buffer.from(token)) || !object(request.payload) ||
            typeof request.provider_session_id !== "string" || typeof request.transition_nonce !== "string")
        {
            socket.destroy();
            return;
        }
        const authority = { provider_session_id: request.provider_session_id, transition_nonce: request.transition_nonce };
        const payload = request.payload;
        if (request.operation === "chat-list") {
            const result = await list(payload, authority);
            if (send(socket, { result })) {
                socket.end();
            }
            return;
        }
        if (request.operation === "chat-open") {
            if (!nonce(payload.stream_id) || typeof payload.conversation_id !== "string" ||
                views.has(payload.stream_id) || views.size >= 4096 ||
                [...views.values()].filter(item => !item.closed).length >= 128)
            {
                send(socket, { result: { available: false, reason: "native_chat_stream_capacity" } });
                socket.end();
                return;
            }
            const held = { authority, controller: new AbortController(), closed: false, view: undefined,
                receipts: new Map(), pending: 0, ready: false, frames: [], sequence: 0 };
            views.set(payload.stream_id, held);
            socket.once("close", () => retire(held));
            const emit = frame => {
                if (held.closed) {
                    return;
                }
                if (!object(frame) || frame.sequence !== held.sequence + 1 || !Array.isArray(frame.changes)) {
                    socket.destroy();
                    return;
                }
                held.sequence = frame.sequence;
                if (held.ready) {
                    send(socket, frame);
                    if (frame.unavailable) {
                        socket.end();
                    }
                }
                else {
                    held.frames.push(copy(frame));
                }
            };
            try {
                held.view = await open(payload, authority, emit, held.controller.signal);
                if (held.closed) {
                    held.view?.close?.();
                    held.view = undefined;
                    return;
                }
                const result = held.view?.result;
                if (!result?.available || result.stream_id !== payload.stream_id ||
                    result.conversation_id !== payload.conversation_id)
                {
                    send(socket, { result: result?.available === false ? result :
                        { available: false, reason: "native_chat_open_invalid" } });
                    socket.end();
                    return;
                }
                send(socket, { result });
                held.ready = true;
                for (const frame of held.frames) {
                    if (!send(socket, frame)) {
                        break;
                    }
                    if (frame.unavailable) {
                        socket.end();
                        break;
                    }
                }
                held.frames = [];
            }
            catch {
                socket.destroy();
            }
            return;
        }
        const held = views.get(payload.stream_id);
        if (!held || JSON.stringify(authority) !== JSON.stringify(held.authority)) {
            send(socket, { result: request.operation === "chat-resource" ?
                { available: false, reason: "native_chat_closed" } : unavailable("native_chat_closed") });
            socket.end();
            return;
        }
        if (request.operation === "chat-resource") {
            const result = !held.closed && typeof held.view?.read_resource === "function" ?
                await held.view.read_resource(payload) : { available: false, reason: "native_chat_resource_unavailable" };
            send(socket, { result: held.closed ? { available: false, reason: "native_chat_closed" } : result });
            socket.end();
            return;
        }
        const method = {
            "chat-submit":     "submit",
            "chat-respond":    "respond",
            "chat-app-action": "app_action",
            "chat-interrupt":  "interrupt",
        }[request.operation];
        if (!method || !nonce(payload.operation_id)) {
            socket.destroy();
            return;
        }
        const digest = createHash("sha256").update(JSON.stringify(canonical([request.operation, payload]))).digest("hex");
        const prior = held.receipts.get(payload.operation_id);
        if (prior) {
            send(socket, prior.digest === digest ? prior.reply :
                { result: { disposition: "rejected", reason: "native_chat_operation_conflict" } });
            socket.end();
            return;
        }
        if (held.closed || !held.ready || typeof held.view?.[method] !== "function") {
            send(socket, { result: unavailable("native_chat_operation_unavailable") });
            socket.end();
            return;
        }
        if (held.receipts.size >= 1024 || held.pending >= 32) {
            send(socket, { result: unavailable("native_chat_operation_capacity") });
            socket.end();
            return;
        }
        const entry = { digest, reply: { result: { disposition: "uncertain", reason: "native_chat_operation_in_flight" } } };
        held.receipts.set(payload.operation_id, entry);
        ++held.pending;
        const controller = new AbortController();
        let dispatched = false;
        let timer;
        const timeout = new Promise(resolve => {
            timer = setTimeout(() => {
                controller.abort();
                resolve({ result: dispatched ? { disposition: "uncertain", reason: "native_chat_dispatch_uncertain" } :
                    unavailable("native_chat_operation_timeout") });
            }, 60_000);
            timer.unref();
        });
        try {
            const operation = Promise.resolve().then(() => held.view[method](payload, {
                signal: controller.signal,
                dispatched() {
                    if (closed || held.closed || controller.signal.aborted) {
                        throw new Error("native_chat_closed");
                    }
                    dispatched = true;
                },
            })).then(value => {
                const reply = object(value) && object(value.result) ? value : { result: value };
                // A late explicit native receipt remains usable after a
                // transport timeout or observer close. Never dispatch again.
                entry.reply = reply;
                return reply;
            }).finally(() => { --held.pending; });
            entry.reply = await Promise.race([operation, timeout]);
        }
        catch {
            entry.reply = { result: dispatched ? { disposition: "uncertain", reason: "native_chat_dispatch_uncertain" } :
                unavailable("native_chat_operation_unavailable") };
        }
        finally {
            clearTimeout(timer);
        }
        send(socket, entry.reply);
        socket.end();
    }

    const server = createServer(socket => {
        if (closed || sockets.size >= 256 || socket.remoteAddress !== "127.0.0.1") {
            socket.destroy();
            return;
        }
        sockets.add(socket);
        socket.unref();
        socket.on("error", () => {});
        socket.once("close", () => sockets.delete(socket));
        const deadline = setTimeout(() => socket.destroy(), 5000);
        deadline.unref();
        // A request is as long as what a person sends. Node holds no longer text
        // than MAX_STRING_LENGTH, so nothing beyond it is kept.
        const parts = [];
        let size = 0;
        let received = false;
        socket.on("data", chunk => {
            const end = chunk.indexOf(10);
            size += chunk.length;
            if (received || size > constants.MAX_STRING_LENGTH || (end >= 0 && end !== chunk.length - 1)) {
                socket.destroy();
                return;
            }
            parts.push(chunk);
            if (end < 0) {
                deadline.refresh();
                return;
            }
            received = true;
            clearTimeout(deadline);
            try {
                const request = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(Buffer.concat(parts, size - 1)));
                parts.length = 0;
                void dispatch(socket, request).catch(() => socket.destroy());
            }
            catch {
                socket.destroy();
            }
        });
        socket.once("close", () => clearTimeout(deadline));
    });
    server.unref();

    async function close()
    {
        if (closed) {
            return;
        }
        closed = true;
        for (const held of views.values()) {
            retire(held);
        }
        for (const socket of sockets) {
            socket.destroy();
        }
        server.close();
        if (registered) {
            try {
                const current = JSON.parse(await readFile(registration_file, "utf8"));
                if (current.instance_id === instance_id) {
                    await unlink(registration_file);
                }
            }
            catch { /* Runtime loss may have already retired its registration. */ }
        }
        await unlink(temporary).catch(() => {});
        active_registrations.delete(registration_file);
    }

    try {
        await new Promise((resolve, reject) => {
            server.once("error", reject);
            server.listen({ host: "127.0.0.1", port: 0, exclusive: true }, resolve);
        });
        server.on("error", () => { void close(); });
        await writeFile(temporary, JSON.stringify({ version: 1, port: server.address().port, token, instance_id }),
            { flag: "wx", mode: 0o600 });
        await rename(temporary, registration_file);
        registered = true;
        return { close };
    }
    catch (error) {
        await close();
        throw error;
    }
}

/** What a person needs to know of an error: the sentence in the first of these
 * texts that has one. A text can be the body of a provider's answer, which has the
 * sentence at one of a few places in its JSON, and can hold a dump of data or an
 * address with the key. */
export function native_error_sentence(texts)
{
    for (const text of texts) {
        let answer;
        try {
            answer = [JSON.parse(text)].flat()[0];
        }
        catch {
            answer = text;
        }
        for (const value of [answer?.error?.message, answer?.error, answer?.message, answer?.detail, answer]) {
            if (typeof value !== "string") {
                continue;
            }
            const sentence = value.split(/\{\s*["']|<[!/a-z]/i)[0].trim().split("\n")[0]
                .replace(/(https?:\/\/)(?:[^\s/@]*@)?([^\s?#"'<>]*)[^\s"'<>]*/g, "$1$2")
                .replace(/[\s:([-]+$/, "");
            if (sentence) {
                return sentence;
            }
        }
    }
}

/** Diff admitted ordered records without taking ownership of native requests,
 * resource lifetimes or stream state. Text-only growth uses bounded deltas. What
 * has not changed is neither copied nor written again. */
export function native_chat_record_changes(records, previous_records, previous_order)
{
    const next_records = new Map();
    const changes = [];
    const predecessors = new Map(previous_order.map((id, index) => [id, index ? previous_order[index - 1] : ""]));
    for (let index = 0; index < records.length; ++index) {
        const record = records[index];
        const previous = previous_records.get(record.id);
        const after_id = index ? records[index - 1].id : "";
        const moved = predecessors.get(record.id) !== after_id;
        let item = previous;
        if (!previous || moved || !same({ ...record, revision: previous.revision }, previous)) {
            item = { ...copy(record), revision: previous ? previous.revision + 1 : 1 };
            const delta = previous && typeof item.text === "string" && typeof previous.text === "string" &&
                item.text.startsWith(previous.text) ? item.text.slice(previous.text.length) : "";
            if (!moved && delta && Buffer.byteLength(delta) <= 16384 &&
                same({ ...previous, text: "", revision: 0 }, { ...item, text: "", revision: 0 }))
            {
                changes.push({ kind: "append_text", id: item.id, revision: item.revision, text: delta });
            }
            else {
                changes.push({ kind: "upsert", record: item, after_id });
            }
        }
        next_records.set(item.id, item);
    }
    return { records: next_records, order: records.map(item => item.id), changes };
}

/** A native projection. Providers map their own native identities and
 * operations; this class compares ordered records and owns opaque bytes. */
export class Native_chat_projection
{
    constructor(emit)
    {
        this.emit = emit;
        this.records = new Map();
        this.order = [];
        this.requests = new Map();
        this.resources = new Map();
        this.resource_keys = new Map();
        this.added_resources = [];
        this.request_revision = 0;
        this.sequence = 0;
        this.closed = false;
        this.state = undefined;
        this.needs_reset = false;
    }

    resource(value, mime_type)
    {
        const content = Buffer.from(value);
        const digest = createHash("sha256").update(mime_type).update(content).digest("hex");
        if (this.resource_keys.has(digest)) {
            return this.resource_keys.get(digest);
        }
        if (this.closed || content.length > max_resource) {
            throw new Error("native_chat_resource_capacity");
        }
        const reference = { id: randomBytes(16).toString("hex"), version: digest, mime_type, byte_length: content.length };
        this.resources.set(reference.id, { reference, content });
        this.resource_keys.set(digest, reference);
        this.added_resources.push(reference);
        return reference;
    }

    data(record, value)
    {
        const encoded = JSON.stringify(value);
        if (Buffer.byteLength(encoded) > 16384) {
            record.data = {};
            record.data_resource = this.resource(Buffer.from(encoded), "application/json");
        }
        else {
            record.data = copy(value);
        }
        return record;
    }

    reset()
    {
        this.records.clear();
        this.requests.clear();
        this.order = [];
        this.resources.clear();
        this.resource_keys.clear();
        this.added_resources = [];
        this.needs_reset = true;
    }

    publish(records, requests, state)
    {
        if (this.closed) {
            return;
        }
        const reset = this.needs_reset;
        const { changes, records: next_records, order } = native_chat_record_changes(records, this.records, this.order);
        if (next_records.size !== records.length) {
            this.fail("native_chat_record_identity_conflict");
            return;
        }
        const next_requests = new Map();
        for (const request of requests) {
            const item = copy(request);
            if (next_requests.has(item.id)) {
                this.fail("native_chat_request_identity_conflict");
                return;
            }
            const previous = this.requests.get(item.id);
            item.revision = previous?.revision ?? ++this.request_revision;
            if (!previous || JSON.stringify(item) !== JSON.stringify(previous)) {
                if (previous) {
                    item.revision = ++this.request_revision;
                }
                changes.push({ kind: "request_upsert", request: item });
            }
            next_requests.set(item.id, item);
        }
        for (const id of this.records.keys()) {
            if (!next_records.has(id)) {
                changes.push({ kind: "remove", id });
            }
        }
        for (const id of this.requests.keys()) {
            if (!next_requests.has(id)) {
                changes.push({ kind: "request_remove", id });
            }
        }
        this.records = next_records;
        this.requests = next_requests;
        this.order = order;
        const changed_state = JSON.stringify(state) !== JSON.stringify(this.state);
        this.state = copy(state);
        if (reset || changes.length || this.added_resources.length || changed_state) {
            this.emit({ sequence: ++this.sequence, changes, state: this.state, reset,
                resources: this.added_resources.splice(0) });
            this.needs_reset = false;
        }
    }

    read_resource(request)
    {
        const held = this.resources.get(request.resource_id);
        const offset = request.offset;
        const limit = request.max_bytes;
        if (this.closed || !held || request.version !== held.reference.version ||
            !Number.isSafeInteger(offset) || offset < 0 || offset > held.content.length ||
            !Number.isSafeInteger(limit) || limit < 1 || limit > 32768)
        {
            return { available: false, reason: "native_chat_resource_unavailable" };
        }
        const content = held.content.subarray(offset, Math.min(held.content.length, offset + limit));
        return { available: true, resource: held.reference, offset, eof: offset + content.length === held.content.length,
            bytes_base64: content.toString("base64") };
    }

    fail(reason)
    {
        if (!this.closed) {
            this.emit({ sequence: ++this.sequence, changes: [], unavailable: reason });
            this.close();
        }
    }

    close()
    {
        this.closed = true;
        this.records.clear();
        this.requests.clear();
        this.resources.clear();
        this.resource_keys.clear();
        this.added_resources = [];
        this.order = [];
        this.state = undefined;
    }
}
