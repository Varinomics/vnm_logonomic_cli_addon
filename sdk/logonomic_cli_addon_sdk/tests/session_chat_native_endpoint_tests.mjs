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
const { Native_chat_projection, start_native_chat_endpoint } = await import(module_url);
const directory = await mkdtemp(join(tmpdir(), "native-chat-endpoint-"));
const registration_file = join(directory, "native.json");
const stream_id = nonce();
let projection;
let dispatches = 0;
let release;
let confirm_dispatch;
const dispatched = new Promise(resolve => { confirm_dispatch = resolve; });
const native_pending = new Promise(resolve => { release = resolve; });
let endpoint;
let watch;
const state = { features: [{ id: "text", available: true }], input_available: true,
    history_complete: true, history_coverage: "complete" };
const record = { id: "native-message:0", message_id: "native-message", turn_id: "", role: "assistant",
    phase: "unknown", revision: 1, state: "in_progress", kind: "markdown", label: "", text: "hello", tool_call_id: "", data: {} };
try {
    endpoint = await start_native_chat_endpoint({ registration_file,
        list() { return { available: true, candidates: [{ id: "selected", title: "Native" }], cursor: "", more: false }; },
        open(payload, _authority, emit) {
            if (payload.conversation_id !== "selected") return { result: { available: false, reason: "selection_missing" } };
            projection = new Native_chat_projection(emit);
            projection.publish([record], [], state);
            return { result: { available: true, stream_id: payload.stream_id, conversation_id: "selected", title: "Native",
                features: state.features, input_available: true }, close() { projection.close(); },
            read_resource: request => projection.read_resource(request),
            async submit(payload, operation) {
                operation.dispatched();
                ++dispatches;
                if (payload.inputs[0].text === "hold") { confirm_dispatch(); await native_pending; }
                if (payload.inputs[0].text === "throw") throw new Error("native dispatch failure");
                return { disposition: "accepted", receipt: payload.operation_id };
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
    endpoint = await start_native_chat_endpoint({ registration_file, list() { return { available: false, reason: "reloaded" }; }, open() {} });
    const replacement_credentials = JSON.parse(await readFile(registration_file, "utf8"));
    assert.notEqual(replacement_credentials.instance_id, credentials.instance_id, "native reload creates fresh authority");
    console.log("PASS shared native endpoint protocol fixture");
}
finally {
    release();
    watch?.socket.destroy();
    await endpoint?.close();
    await rm(directory, { recursive: true, force: true });
}
