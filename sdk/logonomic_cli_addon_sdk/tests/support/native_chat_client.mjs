// Test-only clients for the existing native bridge and actual package adapter.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { randomBytes } from "node:crypto";
import { EventEmitter, once } from "node:events";
import { readFile } from "node:fs/promises";
import { createConnection } from "node:net";

export const nonce = () => randomBytes(16).toString("hex");

export function lines(stream)
{
    const events = new EventEmitter();
    const values = [];
    let remaining = "";
    let closed = false;
    stream.setEncoding("utf8");
    stream.on("data", chunk => {
        remaining += chunk;
        let end;
        while ((end = remaining.indexOf("\n")) !== -1) {
            values.push(JSON.parse(remaining.slice(0, end)));
            remaining = remaining.slice(end + 1);
            events.emit("change");
        }
    });
    stream.on("end", () => { closed = true; events.emit("change"); });
    stream.on("error", error => { closed = true; events.emit("change", error); });
    return {
        values,
        next() {
            return new Promise((resolve, reject) => {
                const timer = setTimeout(() => finish(new Error("Native chat test reply timed out")), 10000);
                const finish = (error, value) => {
                    clearTimeout(timer);
                    events.off("change", inspect);
                    error ? reject(error) : resolve(value);
                };
                const inspect = error => {
                    if (error) finish(error);
                    else if (values.length) finish(undefined, values.shift());
                    else if (closed) finish(new Error("Native chat test stream closed"));
                };
                events.on("change", inspect);
                inspect();
            });
        },
    };
}

export async function connect_native(registration_file, operation, payload, authority = {})
{
    const credentials = JSON.parse(await readFile(registration_file, "utf8"));
    const socket = createConnection({ host: "127.0.0.1", port: credentials.port });
    const reader = lines(socket);
    await once(socket, "connect");
    socket.write(JSON.stringify({ version: 2, token: credentials.token, instance_id: credentials.instance_id,
        provider_session_id: "native-session", transition_nonce: "a".repeat(32), ...authority, operation, payload }) + "\n");
    return { socket, ...reader };
}

export async function native_call(registration_file, operation, payload, authority)
{
    const connection = await connect_native(registration_file, operation, payload, authority);
    try { return await connection.next(); }
    finally { connection.socket.destroy(); }
}

export async function package_host(driver, directory, platform)
{
    const child = spawn(driver, [directory, platform], { stdio: ["pipe", "pipe", "pipe"] });
    let stderr = "";
    child.stderr.on("data", chunk => { stderr += chunk; });
    const reader = lines(child.stdout);
    const exited = once(child, "close");
    assert.deepEqual(await reader.next(), { ready: true }, stderr);
    return {
        async invoke(capability_id, version, operation, payload) {
            child.stdin.write(JSON.stringify({ capability_id, version, operation, payload }) + "\n");
            const outcome = await reader.next();
            assert.equal(outcome.status, "success", JSON.stringify(outcome) + stderr);
            return outcome.payload;
        },
        async close() {
            child.stdin.end();
            const [code] = await exited;
            assert.equal(code, 0, stderr);
        },
        kill() { child.kill(); },
    };
}

export function chat_target(registration_file, platform, working_directory, launcher_argv = ["native-chat-fixture"])
{
    // Public targets require a nonempty launcher. This helper models a native
    // fixture; provider callers can supply its original launcher arguments.
    return { session: { provider_session_id: "native-session", working_directory, launcher_argv,
        launch_environment: { platform, effective_environment: {} } },
    correlation: { version: 1, transition_nonce: "a".repeat(32) }, binding: { registration_file } };
}

export function chat_view(host, stream_id)
{
    let cursor = "";
    const records = new Map();
    const requests = new Map();
    return {
        records, requests,
        async observe() {
            let batch;
            do {
                batch = await host.invoke("session-chat", 2, "observe", { stream_id, cursor, limit: 16, window_ms: 60000 });
                cursor = batch.cursor;
                for (const change of batch.changes) {
                    if (change.kind === "reset") { records.clear(); requests.clear(); }
                    else if (change.kind === "upsert") records.set(change.record.id, change.record);
                    else if (change.kind === "append_text") {
                        const record = records.get(change.id);
                        record.text += change.text;
                        record.revision = change.revision;
                    }
                    else if (change.kind === "remove") records.delete(change.id);
                    else if (change.kind === "request_upsert") requests.set(change.request.id, change.request);
                    else if (change.kind === "request_remove") requests.delete(change.id);
                }
            } while (batch.more);
            return batch;
        },
    };
}
