import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, readFile, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { connect_native, native_call, nonce } from "./support/native_chat_client.mjs";

// Protocol fixture only. Provider stock runtimes remain a separate oracle.
const module_url = pathToFileURL(resolve(process.argv[2])).href;
const { Native_chat_projection, native_error_sentence, start_native_chat_endpoint } = await import(module_url);
const directory = await mkdtemp(join(tmpdir(), "native-chat-endpoint-"));
const registration_file = join(directory, "native.json");
const stream_id = nonce();
let projection;
let dispatches = 0;
const interruptions = [];
let received;
let release;
let confirm_dispatch;
const dispatched = new Promise(resolve => { confirm_dispatch = resolve; });
const native_pending = new Promise(resolve => { release = resolve; });
let endpoint;
let watch;
const state = { features: [{ id: "text", available: true }], input_available: true,
    history_complete: true, history_coverage: "complete" };
const opened = ({ stream_id, conversation_id }) => ({
    available: true, stream_id, conversation_id, title: "Native", features: state.features, input_available: true,
});
const record = { id: "native-message:0", message_id: "native-message", turn_id: "", role: "assistant",
    phase: "unknown", revision: 1, state: "in_progress", kind: "markdown", label: "", text: "hello", tool_call_id: "", data: {} };

function ordered_record_updates()
{
    const events = [];
    const view = new Native_chat_projection(event => events.push(event));
    let presented = [];
    function publish(records)
    {
        const before = events.length;
        const source = structuredClone(records);
        view.publish(records, [], state);
        assert.deepEqual(records, source, "publishing does not mutate native records");
        const event = events.length === before ? undefined : events.at(-1);
        if (event?.reset) presented = [];
        for (const change of event?.changes ?? []) {
            if (change.kind === "append_text") {
                const held = presented.find(item => item.id === change.id);
                assert(held && change.revision > held.revision);
                assert(Buffer.byteLength(change.text) <= 16384);
                held.text += change.text;
                held.revision = change.revision;
            }
            else {
                const id = change.kind === "upsert" ? change.record.id : change.id;
                presented = presented.filter(item => item.id !== id);
                if (change.kind === "upsert") {
                    const after = change.after_id ? presented.findIndex(item => item.id === change.after_id) : -1;
                    assert(!change.after_id || after >= 0, "an upsert names an already presented predecessor");
                    presented.splice(after + 1, 0, structuredClone(change.record));
                }
            }
        }
        assert.deepEqual(presented.map(item => ({ ...item, revision: 0 })),
            source.map(item => ({ ...item, revision: 0 })), "wire changes reproduce the exact ordered native content");
        return event?.changes ?? [];
    }
    let a = { ...record, id: "a", text: "A" };
    const b = { ...record, id: "b", text: "B" }, c = { ...record, id: "c", text: "C" };
    assert.deepEqual(publish([a, b, c]).map(change => change.after_id), ["", "a", "b"]);
    assert.deepEqual(publish([a, b, c]), [], "unchanged content does not emit a frame");

    a = { ...a, text: a.text + " Δ🙂" };
    assert.deepEqual(publish([a, b, c]), [{ kind: "append_text", id: "a", revision: 2, text: " Δ🙂" }]);
    const boundary = "π".repeat(8192);
    a = { ...a, text: a.text + boundary };
    assert.equal(publish([a, b, c])[0].kind, "append_text", "a 16 KiB UTF-8 suffix fits one public chunk");
    a = { ...a, text: a.text + boundary + "x" };
    assert.equal(publish([a, b, c])[0].kind, "upsert", "a larger suffix remains a complete native record");
    a = { ...a, text: a.text + " tail", data: { count: 2, checked: false } };
    assert.equal(publish([a, b, c])[0].kind, "upsert", "changed typed metadata cannot be hidden behind a text delta");
    a = { ...a, text: "Native rewrite" };
    assert.equal(publish([a, b, c])[0].kind, "upsert", "a rewrite replaces the previous text");
    a = { ...a, text: a.text + " moved" };
    const moved = publish([c, a, b]);
    assert.deepEqual(moved.map(change => [change.kind, change.record?.id, change.after_id]),
        [["upsert", "c", ""], ["upsert", "a", "c"]], "movement preserves the explicit predecessor even with text growth");
    const d = { ...record, id: "d", text: "Inserted" };
    assert(publish([c, d, a]).some(change => change.kind === "remove" && change.id === "b"));
    assert.deepEqual(publish([c, d, a]), []);
    view.reset();
    publish([c, a]);
    assert(presented.every(item => item.revision === 1), "reset starts a fresh record projection");
    const conversation = Array.from({ length: 20000 }, (_, row) => ({ ...record, id: `row-${row}`, text: "A short sentence." }));
    conversation[0].text = "x".repeat(12 * 1024 * 1024);
    assert.equal(publish(conversation).filter(change => change.kind === "upsert").length, conversation.length,
        "a conversation has no length of our own");
    assert.deepEqual(publish(conversation), []);
    conversation[conversation.length - 1] = { ...conversation[conversation.length - 1], text: "A short sentence. And its end." };
    assert.deepEqual(publish(conversation), [{ kind: "append_text", id: "row-19999", revision: 2, text: " And its end." }]);
    view.close();

    const failed = [];
    const duplicate = new Native_chat_projection(event => failed.push(event));
    duplicate.publish([a, a], [], state);
    assert.equal(failed.length, 1);
    assert.equal(failed[0].unavailable, "native_chat_record_identity_conflict");
    assert.equal(duplicate.closed, true, "duplicate record identities still retire the stream");
}
function sentences_of_errors()
{
    const body = value => native_error_sentence([JSON.stringify(value), "Bad Request"]);
    assert.equal(body({ error: { message: "The model `small` does not exist.", code: "model_not_found" } }),
        "The model `small` does not exist.");
    assert.equal(body({ code: "invalid-argument", error: "Incorrect API key provided." }), "Incorrect API key provided.");
    assert.equal(body([{ error: { code: 429, message: "You exceeded your quota.\n* Limit: 0" } }]), "You exceeded your quota.");
    assert.equal(body({ detail: "Not found" }), "Not found");
    assert.equal(body({ request: { messages: ["A private question"] } }), "Bad Request");
    assert.equal(native_error_sentence(["<html><body>nginx</body></html>", undefined, "Bad Gateway"]), "Bad Gateway");
    assert.equal(native_error_sentence(['Upstream error: {"messages":["A private question"]}']), "Upstream error");
    assert.equal(native_error_sentence(["See https://user:secret@models.example/list?key=secret for the models."]),
        "See https://models.example/list for the models.");
    assert.equal(native_error_sentence([undefined, "", "{}"]), undefined);
}
try {
    ordered_record_updates();
    sentences_of_errors();
    endpoint = await start_native_chat_endpoint({ registration_file,
        list() { return { available: true, candidates: [{ id: "selected", title: "Native" }], cursor: "", more: false }; },
        open(payload, _authority, emit) {
            if (payload.conversation_id !== "selected") return { result: { available: false, reason: "selection_missing" } };
            let answering = false;
            projection = new Native_chat_projection(emit);
            projection.publish([record], [], state);
            return { result: opened(payload), close() { projection.close(); },
            read_resource: request => projection.read_resource(request),
            interrupt(payload, operation) {
                interruptions.push(payload);
                if (!answering) {
                    return { disposition: "unavailable", reason: "native_turn_idle" };
                }
                operation.dispatched();
                answering = false;
                return { disposition: "accepted", receipt: "answer-ended", data: {} };
            },
            async submit(payload, operation) {
                operation.dispatched();
                answering = true;
                ++dispatches;
                received = payload.inputs[0].text;
                if (payload.inputs[0].text === "hold") { confirm_dispatch(); await native_pending; }
                if (payload.inputs[0].text === "throw") throw new Error("native dispatch failure");
                return { disposition: "accepted", receipt: payload.operation_id, data: {} };
            } };
        },
    });
    const credentials = JSON.parse(await readFile(registration_file, "utf8"));
    assert.match(credentials.token, /^[a-f0-9]{64}$/);
    assert.equal((await native_call(registration_file, "chat-list", { cursor: "", limit: 64 })).result.candidates[0].id, "selected");
    await assert.rejects(start_native_chat_endpoint({ registration_file, list() {}, open() {} }), /inherited_launch/);
    const descendant = spawn(process.execPath, ["--input-type=module", "-e",
        `const {start_native_chat_endpoint}=await import(${JSON.stringify(module_url)});
        try {await start_native_chat_endpoint({registration_file:${JSON.stringify(registration_file)},list(){},open(){}});process.exit(2)}
        catch(error){process.exit(error.message==='native_chat_inherited_launch'?0:3)}`], { stdio: "ignore" });
    assert.equal((await once(descendant, "exit"))[0], 0, "an inherited child cannot replace the original endpoint");
    watch = await connect_native(registration_file, "chat-open", { stream_id, conversation_id: "selected" });
    assert.equal((await watch.next()).result.available, true);
    assert.equal((await watch.next()).changes[0].record.text, "hello", "pre-open event is delivered after open result");
    const operation_id = nonce();
    const payload = { stream_id, operation_id, inputs: [{ kind: "text", text: "hello" }] };
    assert.equal((await native_call(registration_file, "chat-submit", payload)).result.disposition, "accepted");
    assert.equal((await native_call(registration_file, "chat-submit", { inputs: payload.inputs, operation_id, stream_id })).result.disposition, "accepted");
    assert.equal(dispatches, 1, "canonical identical retry executes once");
    const interrupt = request => native_call(registration_file, "chat-interrupt", request);
    const ending = { stream_id, operation_id: nonce() };
    const ended = await interrupt(ending);
    assert.deepEqual(ended.result, { disposition: "accepted", receipt: "answer-ended", data: {} });
    assert.deepEqual(await interrupt(ending), ended, "an identical interruption replays its receipt");
    assert.equal((await interrupt({ stream_id, operation_id })).result.disposition, "rejected",
        "interrupt and submit share one operation ledger");
    const idle = { stream_id, operation_id: nonce() };
    assert.deepEqual((await interrupt(idle)).result, { disposition: "unavailable", reason: "native_turn_idle" });
    assert.deepEqual(interruptions, [ending, idle], "only fresh operations reach the selected view");
    const lengthy = "x".repeat(20 * 1024 * 1024);
    assert.equal((await native_call(registration_file, "chat-submit", { ...payload, operation_id: nonce(),
        inputs: [{ kind: "text", text: lengthy }] })).result.disposition, "accepted", "a message has no length of our own");
    assert(received === lengthy, "a long message arrives whole");
    assert.equal((await native_call(registration_file, "chat-submit", { ...payload, inputs: [{ kind: "text", text: "different" }] })).result.disposition, "rejected");
    assert.equal((await native_call(registration_file, "chat-submit", { ...payload, operation_id: nonce() },
        { provider_session_id: "other" })).result.disposition, "unavailable", "a different captured target cannot mutate this view");
    const bytes = Buffer.from([0, 255, 17, 0, 128]);
    const resource = projection.resource(bytes, "image/png");
    projection.publish([{ ...record, kind: "image", resource, text: "" }], [], state);
    await watch.next();
    const read = { stream_id, resource_id: resource.id, version: resource.version, offset: 2, max_bytes: 32768 };
    const part = (await native_call(registration_file, "chat-resource", read)).result;
    assert.deepEqual(Buffer.from(part.bytes_base64, "base64"), bytes.subarray(2));
    assert.equal(part.eof, true);
    assert.equal((await native_call(registration_file, "chat-resource", { ...read, offset: 6 })).result.available, false);
    projection.reset();
    const replacement = projection.resource(bytes, "image/png");
    assert.notEqual(replacement.id, resource.id, "reset never resurrects resource authority");
    projection.publish([{ ...record, kind: "image", resource: replacement, text: "" }], [], state);
    assert.equal((await watch.next()).reset, true);
    assert.equal((await native_call(registration_file, "chat-resource", read)).result.available, false);
    const album = new Native_chat_projection(() => {}), picture = Buffer.alloc(64 * 1024 * 1024 + 1);
    assert.throws(() => album.resource(picture, "image/png"), /native_chat_resource_capacity/, "the contract describes no larger one");
    for (let number = 0; number < 3; ++number) {
        picture.writeUInt32BE(number);
        album.resource(picture.subarray(1), "image/png");
    }
    projection.publish([{ ...record, text: lengthy }], [], state);
    assert((await watch.next()).changes.some(change => change.record?.text === lengthy), "a long answer arrives whole");
    const uncertain = { ...payload, operation_id: nonce(), inputs: [{ kind: "text", text: "throw" }] };
    assert.equal((await native_call(registration_file, "chat-submit", uncertain)).result.disposition, "uncertain");
    const pending = { ...payload, operation_id: nonce(), inputs: [{ kind: "text", text: "hold" }] };
    const original = native_call(registration_file, "chat-submit", pending);
    await dispatched;
    const admitted = await native_call(registration_file, "chat-submit", pending);
    assert.equal(admitted.result.reason, "native_chat_operation_in_flight");
    watch.socket.destroy();
    release();
    assert.equal((await original).result.disposition, "accepted", "known native acceptance survives observer close");
    assert.equal((await native_call(registration_file, "chat-submit", pending)).result.disposition, "accepted");
    assert.equal((await native_call(registration_file, "chat-list", { cursor: "", limit: 64 })).result.available, true,
        "observer close leaves the native endpoint usable");
    await endpoint.close();
    endpoint = await start_native_chat_endpoint({ registration_file,
        list() { return { available: false, reason: "reloaded" }; },
        open(payload) { return { result: opened(payload), close() {} }; },
    });
    const replacement_credentials = JSON.parse(await readFile(registration_file, "utf8"));
    assert.notEqual(replacement_credentials.instance_id, credentials.instance_id, "native reload creates fresh authority");
    const reloaded = nonce();
    watch = await connect_native(registration_file, "chat-open", { stream_id: reloaded, conversation_id: "selected" });
    assert.equal((await watch.next()).result.available, true);
    assert.deepEqual((await interrupt({ stream_id: reloaded, operation_id: nonce() })).result,
        { disposition: "unavailable", reason: "native_chat_operation_unavailable" },
        "a view without an interrupt callback gives an explicit refusal");
    console.log("PASS shared native endpoint protocol fixture");
}
finally {
    release();
    watch?.socket.destroy();
    await endpoint?.close();
    await rm(directory, { recursive: true, force: true });
}
