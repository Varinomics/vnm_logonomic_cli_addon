#include "session_chat_native_fixture.h"

#include "logonomic_cli_addon/package_source.h"
#include "logonomic_cli_addon/session_chat_channel.h"

#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace native_chat_fixture;
using Record = addon::Session_chat_record;
using Request = addon::Session_chat_pending_request;
using Resource = addon::Session_chat_resource;
using Disposition = addon::Session_chat_disposition;
using Change_kind = addon::Session_chat_change_kind;
const std::string stream_id(32, 'a');

addon::Session_chat_target target()
{
    addon::Session_chat_target result;
    result.provider_session_id = "launch-session-hint";
    result.working_directory = "/fixture/project";
    result.launcher_argv = {"native-provider", "--interactive"};
    result.launch_environment.platform_id = "linux-x86_64";
    result.correlation.transition_nonce = std::string(32, 'd');
    result.binding = json(R"({"registration":"provider-owned"})");
    return result;
}

void registration_bindings()
{
    const auto directory = std::filesystem::temp_directory_path() / addon::path_from_utf8("native chat-μ");
    const auto file = directory / "native-chat.json";
    const std::pair<const char*, addon::Session_chat_native_bridge::Registration> readers[]{
        {"registration_file", addon::session_chat_registration_file},
        {"directory",         addon::session_chat_registration_directory},
    };
    for (const auto& [member, reader] : readers) {
        Context context("open", Json::object());
        auto selected = target();
        const bool from_directory = std::string_view(member) == "directory";
        auto binding = Json::object();
        binding.set(member, Json(addon::path_to_utf8(from_directory ? directory : file)));
        selected.binding = binding;
        require(reader(selected, context) == file,
            "native registration readers must preserve absolute UTF-8 paths and the directory filename");

        for (const auto& invalid : {Json(), Json::array(), Json::object()}) {
            selected.binding = invalid;
            require(!reader(selected, context), "native registration requires exactly one binding member");
        }
        for (const auto& invalid : {Json(3), Json(""), Json("relative/registration.json"),
                 Json(std::string("/native/chat\0.json", 18))})
        {
            selected.binding = Json::object();
            selected.binding.set(member, invalid);
            require(!reader(selected, context), "native registration requires an absolute path without NUL");
        }
        selected.binding = binding;
        selected.binding.set("extra", Json(true));
        require(!reader(selected, context), "native registration must reject additional binding members");
        selected.binding = Json::object();
        selected.binding.set(from_directory ? "registration_file" : "directory", Json(addon::path_to_utf8(file)));
        require(!reader(selected, context), "native registration must retain the provider's selected binding shape");
        selected.binding = binding;
        context.cancelled = true;
        require(!reader(selected, context), "cancelled native registration must not acquire a path");
    }
}

Json features()
{
    return json(R"([
      {"id":"text","available":true},{"id":"markdown","available":true},
      {"id":"reasoning","available":true},{"id":"tools","available":true},
      {"id":"image","available":true},{"id":"audio","available":true},
      {"id":"video","available":true},{"id":"file","available":true},
      {"id":"input_text","available":true},{"id":"input_image","available":true},
      {"id":"input_audio","available":true},
      {"id":"input_file","available":false,"reason":"native_file_input_unavailable"},
      {"id":"approval","available":true},{"id":"form","available":true},
      {"id":"choice","available":true},
      {"id":"url","available":false,"reason":"native_url_response_unavailable"},
      {"id":"resources","available":true},{"id":"widgets","available":true}
    ])");
}

Json state(bool complete = true, bool busy = false)
{
    auto result = json(R"({"input_available":true,"history_complete":false,"history_coverage":"retained_window"})");
    result.set("features", features());
    result.set("history_complete", Json(complete));
    if (busy) {
        result.set("input_available", Json(false));
        result.set("input_reason", Json("native_turn_busy"));
    }
    return result;
}

Json reference(const Resource& resource)
{
    auto result = Json::object();
    result.set("id", Json(resource.id));
    result.set("version", Json(resource.version));
    result.set("mime_type", Json(resource.mime_type));
    result.set("byte_length", Json(resource.byte_length));
    return result;
}

Json result_frame(Json result)
{
    auto frame = Json::object();
    frame.set("result", std::move(result));
    return frame;
}

void authority(const Json& request, const char* operation)
{
    require(member(request, "version") == Json(2) &&
        member(request, "token") == Json(std::string(64, 'b')) &&
        member(request, "instance_id") == Json(std::string(32, 'c')) &&
        member(request, "provider_session_id") == Json("launch-session-hint") &&
        member(request, "transition_nonce") == Json(std::string(32, 'd')) &&
        member(request, "operation") == Json(operation),
        "every native operation must retain the captured authenticated launch authority");
}

struct Projection
{
    std::string cursor;
    std::vector<Record> records;
    std::map<std::string, Request> requests;
    addon::Session_chat_batch state;

    void apply(const addon::Session_chat_batch& batch)
    {
        // This consumer applies the public operation meanings, not the native
        // bridge's retained projection. Expected native objects are separate.
        for (const auto& change : batch.changes) {
            if (change.kind == Change_kind::RESET) { records.clear(); requests.clear(); continue; }
            if (change.kind == Change_kind::REQUEST_UPSERT) { requests[change.request.id] = change.request; continue; }
            if (change.kind == Change_kind::REQUEST_REMOVE) { requests.erase(change.id); continue; }
            const auto id = change.kind == Change_kind::UPSERT ? change.record.id : change.id;
            auto found = std::find_if(records.begin(), records.end(), [&](const Record& item) { return item.id == id; });
            if (change.kind == Change_kind::APPEND_TEXT) {
                require(found != records.end(), "public append has no preceding block");
                found->text += change.text;
                found->revision = change.revision;
                continue;
            }
            if (found != records.end()) records.erase(found);
            if (change.kind == Change_kind::REMOVE) continue;
            auto insertion = records.begin();
            if (!change.after_id.empty()) {
                insertion = std::find_if(records.begin(), records.end(),
                    [&](const Record& item) { return item.id == change.after_id; });
                require(insertion != records.end(), "public block predecessor is missing");
                ++insertion;
            }
            records.insert(insertion, change.record);
        }
        cursor = batch.cursor;
        state = batch;
    }
};

struct Harness
{
    Directory directory;
    Peer peer;
    const std::filesystem::path file = directory.path / "registration.json";
    std::atomic_uint resolutions = 0;
    addon::Session_chat_native_bridge bridge{[this](const auto&, auto&) {
        ++resolutions;
        return std::optional(file);
    }};
    Socket watch;
    Projection projection;
    std::uint64_t sequence = 0;

    Harness() { registration(file, peer); }

    void open()
    {
        Call invocation(bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "selected-live"}));
        watch = peer.accept();
        const auto request = watch.request();
        authority(request, "chat-open");
        require(member(member(request, "payload"), "conversation_id") == Json("selected-live") &&
            member(member(request, "payload"), "stream_id") == Json(stream_id),
            "native selection must use the explicitly requested live conversation and subscription");
        auto hello = json(R"({"available":true,"conversation_id":"selected-live","title":"Native conversation π","input_available":true})");
        hello.set("stream_id", Json(stream_id));
        hello.set("features", features());
        watch.send(result_frame(hello), 7);
        const auto opened = addon::decode_session_chat_open_result(succeeded(invocation.finish()), nullptr);
        require(opened && opened->available && opened->stream_id == stream_id &&
            opened->conversation_id == "selected-live" && opened->title == "Native conversation π",
            "native open must preserve selection, title and subscription identities");
    }

    void emit(Json changes = Json::array(), Json resources = Json::array(), bool reset = false, bool complete = true,
        bool busy = false)
    {
        auto frame = Json::object();
        frame.set("sequence", Json(++sequence));
        frame.set("changes", std::move(changes));
        frame.set("resources", std::move(resources));
        frame.set("reset", Json(reset));
        frame.set("state", state(complete, busy));
        watch.send(frame, 31);
    }

    Outcome observe(bool replay = false)
    {
        const auto request = addon::encode_session_chat_observe_request({stream_id, projection.cursor, 3});
        Call invocation(bridge, "observe", request);
        const auto outcome = invocation.finish();
        if (outcome.status != addon::Result_status::SUCCESS) return outcome;
        const auto batch = addon::decode_session_chat_batch(outcome.payload, nullptr);
        require(batch.has_value(), "utility emitted an invalid public v2 page");
        require(addon::serialize_json(outcome.payload).size() <= addon::k_max_session_chat_batch_bytes &&
            batch->changes.size() <= 3, "native ingress must retain the public bounded-page contract");
        if (replay && !batch->changes.empty()) {
            require(call(bridge, "observe", request) == outcome.payload,
                "the native decoder cannot rewrite an outstanding public page");
        }
        projection.apply(*batch);
        return outcome;
    }

    template <class Predicate>
    void until(Predicate predicate, bool replay = false)
    {
        for (unsigned page = 0; page != 128; ++page) {
            succeeded(observe(replay));
            if (predicate()) return;
        }
        throw std::runtime_error("bounded native fixture never reached its expected public state");
    }
    void ready()
    {
        emit();
        until([&] { return projection.state.history_complete && !projection.state.more; });
    }
    void failure(const std::string& reason)
    {
        for (unsigned page = 0; page != 128; ++page) {
            const auto outcome = observe();
            if (outcome.status != addon::Result_status::SUCCESS) {
                require(outcome.reason == reason, "unexpected native authority failure: " + outcome.reason);
                return;
            }
        }
        throw std::runtime_error("native source loss did not invalidate observation");
    }
    void close()
    {
        call(bridge, "close", addon::encode_session_chat_close_request({stream_id}));
        watch.require_eof();
    }
};

addon::Session_chat_submit_request submission(char id = '1')
{
    return {stream_id, std::string(32, id), {{addon::Session_chat_input_kind::TEXT, "Continue π", {}, {}}}};
}

addon::Session_chat_mutation_result mutation(const Json& payload)
{
    const auto decoded = addon::decode_session_chat_mutation_result(payload, nullptr);
    require(decoded.has_value(), "utility emitted an invalid mutation result");
    return *decoded;
}

Json receipt()
{
    return json(R"({"disposition":"accepted","receipt":"native-receipt-7","data":{"structuredContent":{"ok":true,"count":7,"value":null},"content":[{"type":"text","text":"Native result"}]}})");
}

void captured_selection_and_endpoint()
{
    Harness h;
    Call listing(h.bridge, "list", addon::encode_session_chat_list_request({target(), "native-page", 2}));
    auto query = h.peer.accept();
    const auto request = query.request();
    authority(request, "chat-list");
    require(member(member(request, "payload"), "cursor") == Json("native-page") &&
        member(member(request, "payload"), "limit") == Json(2), "native list lost its bounded cursor/limit");
    query.send(result_frame(json(R"({"available":true,"candidates":[{"id":"selected-live","title":"Live π"}],"cursor":"next-page","more":true})")));
    const auto listed = addon::decode_session_chat_list_result(succeeded(listing.finish()), nullptr);
    require(listed && listed->available && listed->candidates.size() == 1 &&
        listed->candidates.front().id == "selected-live" && listed->candidates.front().title == "Live π" &&
        listed->more && listed->cursor == "next-page", "native list was not preserved");
    h.open();
    h.ready();
    Peer replacement;
    registration(h.file, replacement, std::string(64, 'e'), std::string(32, 'f'));
    auto repeated = call(h.bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "selected-live"}));
    require(member(repeated, "available") == Json(true) && h.resolutions == 2,
        "idempotent open must not reacquire mutable endpoint registration");
    auto changed = target();
    changed.provider_session_id = "terminal-now-points-elsewhere";
    Call conflict(h.bridge, "open", addon::encode_session_chat_open_request({changed, stream_id, "selected-live"}));
    require(conflict.finish().reason == "session_chat_open_conflict", "terminal identity change retargeted the held stream");
    Call selection(h.bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "other-live"}));
    require(selection.finish().reason == "session_chat_open_conflict", "reused subscription selected another conversation");
    Call submitted(h.bridge, "submit", addon::encode_session_chat_submit_request(submission()));
    auto operation = h.peer.accept();
    authority(operation.request(), "chat-submit");
    operation.send(result_frame(receipt()));
    require(succeeded(submitted.finish()) == receipt(), "captured endpoint result changed");
    replacement.require_no_exchange();
    require(h.resolutions == 2, "operations must use the captured endpoint, not re-resolve launch state");
    h.close();
    Call retired(h.bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "selected-live"}));
    require(retired.finish().reason == "session_chat_stream_unavailable", "closed subscription identity was revived");
}

struct Snapshot
{
    std::vector<Record> records;
    std::map<std::string, Request> requests;
    std::vector<Resource> resources;
    std::map<std::string, std::string> bytes;
    Json changes = Json::array();
    Json resource_frame = Json::array();
};

Json wire_block(const Record& expected, const char* kind)
{
    auto block = json(R"({"role":"assistant","phase":"final","state":"completed","revision":1,"data":{}})");
    block.set("id", Json(expected.id));
    block.set("message_id", Json(expected.message_id));
    block.set("turn_id", Json(expected.turn_id));
    block.set("kind", Json(kind));
    switch (expected.phase) {
    case addon::Session_chat_phase::UNKNOWN: block.set("phase", Json("unknown")); break;
    case addon::Session_chat_phase::FINAL: block.set("phase", Json("final")); break;
    case addon::Session_chat_phase::COMMENTARY: block.set("phase", Json("commentary")); break;
    }
    switch (expected.state) {
    case addon::Session_chat_record_state::IN_PROGRESS: block.set("state", Json("in_progress")); break;
    case addon::Session_chat_record_state::COMPLETED: block.set("state", Json("completed")); break;
    case addon::Session_chat_record_state::FAILED: block.set("state", Json("failed")); break;
    case addon::Session_chat_record_state::CANCELLED: block.set("state", Json("cancelled")); break;
    }
    block.set("label", Json(expected.label));
    block.set("text", Json(expected.text));
    block.set("tool_call_id", Json(expected.tool_call_id));
    block.set("data", expected.data);
    if (expected.resource) block.set("resource", reference(*expected.resource));
    if (expected.data_resource) block.set("data_resource", reference(*expected.data_resource));
    if (expected.widget) {
        auto widget = json(R"({"id":"native-widget","tool_call_id":"native-tool-call"})");
        widget.set("resource", reference(expected.widget->resource));
        widget.set("data", expected.widget->data);
        block.set("widget", std::move(widget));
    }
    return block;
}

Json upsert(Json block, std::string after = {})
{
    auto change = json(R"({"kind":"upsert"})");
    change.set("record", std::move(block));
    change.set("after_id", Json(std::move(after)));
    return change;
}

Snapshot snapshot()
{
    Snapshot result;
    result.bytes["media"] = std::string(35000, 'a') + std::string(1, '\0') + std::string(35000, 'b');
    result.bytes["schema"] = R"({"schema":{"type":"object","properties":{"count":{"type":"integer"}}},"initial_value":{"count":7}})";
    result.bytes["widget"] = "<html><body>Native widget</body></html>";
    result.resources = {{"media", "version-1", "application/octet-stream", result.bytes["media"].size()},
        {"schema", "version-2", "application/json", result.bytes["schema"].size()},
        {"widget", "version-3", "text/html", result.bytes["widget"].size()}};
    for (const auto& resource : result.resources) result.resource_frame.push_back(reference(resource));
    const std::vector<std::pair<const char*, addon::Session_chat_record_kind>> kinds{
        {"text", addon::Session_chat_record_kind::TEXT}, {"markdown", addon::Session_chat_record_kind::MARKDOWN},
        {"reasoning", addon::Session_chat_record_kind::REASONING}, {"tool_call", addon::Session_chat_record_kind::TOOL_CALL},
        {"tool_result", addon::Session_chat_record_kind::TOOL_RESULT}, {"image", addon::Session_chat_record_kind::IMAGE},
        {"audio", addon::Session_chat_record_kind::AUDIO}, {"video", addon::Session_chat_record_kind::VIDEO},
        {"file", addon::Session_chat_record_kind::FILE}, {"widget", addon::Session_chat_record_kind::WIDGET}};
    for (const auto& [name, kind] : kinds) {
        Record block;
        block.id = name;
        block.message_id = "message-one";
        block.turn_id = "turn-one";
        block.role = "assistant";
        block.phase = addon::Session_chat_phase::FINAL;
        block.kind = kind;
        block.label = std::string("Native ") + name;
        block.text = "Native π";
        if (kind == addon::Session_chat_record_kind::TEXT) block.state = addon::Session_chat_record_state::IN_PROGRESS;
        if (kind == addon::Session_chat_record_kind::REASONING) block.state = addon::Session_chat_record_state::CANCELLED;
        if (kind == addon::Session_chat_record_kind::TOOL_RESULT) block.state = addon::Session_chat_record_state::FAILED;
        if (kind == addon::Session_chat_record_kind::TOOL_CALL) block.phase = addon::Session_chat_phase::COMMENTARY;
        if (kind == addon::Session_chat_record_kind::VIDEO) block.phase = addon::Session_chat_phase::UNKNOWN;
        if (kind == addon::Session_chat_record_kind::MARKDOWN) {
            block.text.clear();
            for (unsigned n = 0; n != 9000; ++n) block.text += "π\"\n";
        }
        if (kind == addon::Session_chat_record_kind::TOOL_CALL || kind == addon::Session_chat_record_kind::TOOL_RESULT) {
            block.tool_call_id = "native-tool-call";
            block.data = json(R"({"arguments":{"count":7,"enabled":true,"optional":null},"structuredContent":{"items":[1,"two",false]},"_meta":{"native":"retained"}})");
        }
        if (kind == addon::Session_chat_record_kind::IMAGE || kind == addon::Session_chat_record_kind::AUDIO ||
            kind == addon::Session_chat_record_kind::VIDEO || kind == addon::Session_chat_record_kind::FILE)
            block.resource = result.resources[0];
        if (kind == addon::Session_chat_record_kind::REASONING) block.data_resource = result.resources[1];
        if (kind == addon::Session_chat_record_kind::WIDGET) {
            block.tool_call_id = "native-tool-call";
            block.widget = addon::Session_chat_widget{"native-widget", "native-tool-call", result.resources[2],
                json(R"({"tool_input":{"count":7},"tool_result":{"ok":true},"metadata":{"origin":"native"},"action_names":["tools/call"],"capabilities":{"tools":{"call":true}}})")};
        }
        result.changes.push_back(upsert(wire_block(block, name), result.records.empty() ? "" : result.records.back().id));
        result.records.push_back(std::move(block));
    }
    const std::vector<std::pair<const char*, addon::Session_chat_request_kind>> requests{
        {"approval", addon::Session_chat_request_kind::APPROVAL}, {"form", addon::Session_chat_request_kind::FORM},
        {"choice", addon::Session_chat_request_kind::CHOICE}, {"url", addon::Session_chat_request_kind::URL}};
    for (const auto& [name, kind] : requests) {
        Request pending;
        pending.id = name;
        pending.revision = 4;
        pending.kind = kind;
        pending.message_id = "message-one";
        pending.record_id = "tool_call";
        pending.title = std::string("Native ") + name;
        pending.prompt = "Choose π";
        pending.response_available = kind != addon::Session_chat_request_kind::URL;
        if (!pending.response_available) pending.response_reason = "native_url_response_unavailable";
        if (kind == addon::Session_chat_request_kind::FORM) pending.data_resource = result.resources[1];
        if (kind == addon::Session_chat_request_kind::APPROVAL)
            pending.data = json(R"({"decisions":[{"id":"allow","label":"Allow once","value":{"allow":true,"scope":"once"}}]})");
        if (kind == addon::Session_chat_request_kind::CHOICE)
            pending.data = json(R"({"questions":[{"id":"mode","label":"Mode","prompt":"Pick one","multiple":false,"options":[{"label":"Fast","value":7,"description":"Native option"}]}]})");
        if (kind == addon::Session_chat_request_kind::URL) pending.data = json(R"({"url":"https://example.invalid/consent"})");
        auto wire = json(R"({"revision":4,"message_id":"message-one","record_id":"tool_call","prompt":"Choose π"})");
        wire.set("id", Json(name)); wire.set("kind", Json(name)); wire.set("title", Json(pending.title));
        wire.set("data", pending.data); wire.set("response_available", Json(pending.response_available));
        if (!pending.response_available) wire.set("response_reason", Json(pending.response_reason));
        if (pending.data_resource) wire.set("data_resource", reference(*pending.data_resource));
        auto change = json(R"({"kind":"request_upsert"})");
        change.set("request", std::move(wire));
        result.changes.push_back(std::move(change));
        result.requests.emplace(pending.id, std::move(pending));
    }
    return result;
}

void load(Harness& h, const Snapshot& native)
{
    h.open();
    h.emit(native.changes, native.resource_frame, false, false);
    h.until([&] { return h.projection.records == native.records && h.projection.requests == native.requests &&
        !h.projection.state.more; }, true);
}

void resource_reply(const Socket& exchange, const Resource& resource, std::uint64_t offset,
    std::uint32_t maximum, const std::string& bytes)
{
    const auto length = std::min<std::uint64_t>(maximum, bytes.size() - offset);
    addon::Session_chat_read_resource_result result;
    result.available = true;
    result.resource = resource;
    result.offset = offset;
    result.bytes = bytes.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(length));
    result.eof = offset + length == bytes.size();
    exchange.send(result_frame(addon::encode_session_chat_read_resource_result(result)), 31);
}

void ordered_full_v2_and_bounded_resources()
{
    Harness h;
    auto native = snapshot();
    load(h, native);
    require(!h.projection.state.history_complete &&
        h.projection.state.history_coverage == addon::Session_chat_history_coverage::RETAINED_WINDOW,
        "native initial-history coverage cannot be inferred from the current delta backlog");
    require(h.projection.state.features.size() == features().as_array().size() &&
        h.projection.state.input_available, "native feature/readiness state was lost");
    const auto input_file = std::find_if(h.projection.state.features.begin(), h.projection.state.features.end(),
        [](const auto& feature) { return feature.id == "input_file"; });
    require(input_file != h.projection.state.features.end() && !input_file->available &&
        input_file->reason == "native_file_input_unavailable", "unavailable native input reason was lost");
    h.emit();
    h.until([&] { return h.projection.state.history_complete; });
    for (const auto& resource : native.resources) {
        std::string restored;
        while (restored.size() < resource.byte_length) {
            const auto offset = restored.size();
            const std::uint32_t maximum = addon::k_max_session_chat_resource_chunk_bytes;
            const auto payload = addon::encode_session_chat_read_resource_request({stream_id, resource.id, resource.version,
                offset, maximum});
            Call reading(h.bridge, "read_resource", payload);
            auto exchange = h.peer.accept();
            const auto request = exchange.request();
            authority(request, "chat-resource");
            require(member(request, "payload") == payload, "native resource request changed its exact bounded extent");
            resource_reply(exchange, resource, offset, maximum, native.bytes.at(resource.id));
            const auto chunk = addon::decode_session_chat_read_resource_result(succeeded(reading.finish()), nullptr);
            require(chunk && chunk->available && chunk->resource == resource && chunk->offset == offset &&
                chunk->bytes.size() <= maximum && chunk->eof == (offset + chunk->bytes.size() == resource.byte_length),
                "native chunk metadata or extent was not preserved");
            restored += chunk->bytes;
        }
        require(restored == native.bytes.at(resource.id), "resource bytes, including NUL, did not reconstruct exactly");
    }
    const auto& media = native.resources.front();
    const auto stale = addon::decode_session_chat_read_resource_result(call(h.bridge, "read_resource",
        addon::encode_session_chat_read_resource_request({stream_id, media.id, "stale-version", 0, 1})), nullptr);
    require(stale && !stale->available, "resource version is missing from native read authority");
    auto oversized = addon::encode_session_chat_read_resource_request({stream_id, media.id, media.version, 0, 32769});
    Call invalid(h.bridge, "read_resource", oversized);
    require(invalid.finish().status != addon::Result_status::SUCCESS, "oversize resource input was dispatched");
    h.peer.require_no_exchange();
    for (const bool wrong_version : {false, true}) {
        Call reading(h.bridge, "read_resource",
            addon::encode_session_chat_read_resource_request({stream_id, media.id, media.version, 0, 1}));
        auto exchange = h.peer.accept();
        authority(exchange.request(), "chat-resource");
        auto claimed = media;
        if (wrong_version) claimed.version = "native-rebound-version";
        resource_reply(exchange, claimed, 0, wrong_version ? 1 : 2, native.bytes.at(media.id));
        const auto result = addon::decode_session_chat_read_resource_result(succeeded(reading.finish()), nullptr);
        require(result && !result->available, "native resource reply bypassed captured identity or requested byte bound");
    }
    auto delta = json(R"([{"kind":"append_text","id":"markdown","revision":2,"text":" final π"},{"kind":"remove","id":"file"}])");
    auto moved = native.records.front();
    delta.push_back(upsert(wire_block(moved, "text"), "widget"));
    native.records.erase(native.records.begin());
    std::erase_if(native.records, [](const auto& item) { return item.id == "file"; });
    native.records.push_back(moved);
    native.records.front().text += " final π";
    native.records.front().revision = 2;
    h.emit(delta);
    h.until([&] { return h.projection.records == native.records && !h.projection.state.more; });
}

addon::Session_chat_respond_request response(char operation = '2')
{
    addon::Session_chat_respond_request result;
    result.stream_id = stream_id;
    result.operation_id = std::string(32, operation);
    result.request_id = "form";
    result.revision = 4;
    result.response = json(R"({"count":7,"enabled":true,"optional":null})");
    return result;
}

addon::Session_chat_app_action_request action(char operation = '3')
{
    return {stream_id, std::string(32, operation), "message-one", "widget", "native-widget", "native-tool-call",
        "widget", "version-3", "tools/call", json(R"({"name":"native-tool","arguments":{"count":7,"enabled":true}})")};
}

void no_resource(Harness& h, const Resource& resource)
{
    const auto result = addon::decode_session_chat_read_resource_result(call(h.bridge, "read_resource",
        addon::encode_session_chat_read_resource_request({stream_id, resource.id, resource.version, 0, 1})), nullptr);
    require(result && !result->available, "retired native resource authority was revived");
    h.peer.require_no_exchange();
}

void reset(Harness& h)
{
    Record marker;
    marker.id = "replacement";
    marker.message_id = "new-message";
    marker.turn_id = "new-turn";
    marker.role = "assistant";
    marker.phase = addon::Session_chat_phase::FINAL;
    marker.text = "New native branch";
    auto changes = Json::array();
    changes.push_back(upsert(wire_block(marker, "text")));
    h.emit(changes, Json::array(), true);
    h.until([&] { return h.projection.records == std::vector<Record>{marker} &&
        h.projection.requests.empty() && !h.projection.state.more; });
}

// A message that waits for the end of an answer is submitted once input is
// available. What became of that answer has to be known by then.
void the_outcome_of_an_answer_comes_before_its_end()
{
    Harness h;
    h.open();
    auto answer = snapshot().records.front();
    std::string previous;
    for (unsigned turn = 0; turn != 32; ++turn) {
        h.emit(Json::array(), Json::array(), false, true, true);
        while (h.projection.state.input_available || h.projection.cursor.empty()) succeeded(h.observe());
        answer.id = "answer-" + std::to_string(turn);
        auto changes = Json::array();
        changes.push_back(upsert(wire_block(answer, "text"), previous));
        previous = answer.id;
        Call observing(h.bridge, "observe",
            addon::encode_session_chat_observe_request({stream_id, h.projection.cursor, 3}));
        h.emit(changes);
        const auto batch = addon::decode_session_chat_batch(succeeded(observing.finish()), nullptr);
        require(batch.has_value(), "utility emitted an invalid public v2 page");
        h.projection.apply(*batch);
        const auto& records = h.projection.records;
        require(!h.projection.state.input_available || (!records.empty() && records.back().id == answer.id),
            "input was available before the end of the answer was told");
        while (!h.projection.state.input_available) succeeded(h.observe());
    }
}

// The refusal of a sign-in can take the place of a failure in one frame, and a
// finished step can come with the word that the program goes on. The step that is
// last then must not look like the end of an answer.
void a_refusal_comes_before_the_rows_that_come_with_it()
{
    Harness h;
    h.open();
    const auto native = snapshot();
    auto step         = native.records.front();
    auto failure      = step;
    auto request      = native.requests.at("approval");
    step.id           = "step";
    step.state        = addon::Session_chat_record_state::COMPLETED;
    failure.id        = "failure";
    failure.state     = addon::Session_chat_record_state::FAILED;
    for (unsigned turn = 0; turn != 4; ++turn) {
        auto shown = Json::array();
        shown.push_back(upsert(wire_block(step, "text")));
        shown.push_back(upsert(wire_block(failure, "text"), step.id));
        h.emit(shown, Json::array(), true);
        h.until([&] { return h.projection.records.size() == 2 && h.projection.state.history_complete; });
        require(h.projection.state.input_available, "input must be available after a failure");

        // Each request is published on its own. An observer that wakes at the
        // rows is therefore back before the end of the frame.
        auto refused = Json::array();
        refused.push_back(json(R"({"kind":"remove","id":"failure"})"));
        for (unsigned count = 0; count != 256; ++count) {
            ++request.revision;
            auto change = json(R"({"kind":"request_upsert"})");
            change.set("request", addon::encode_session_chat_pending_request(request));
            refused.push_back(std::move(change));
        }
        h.emit(refused, Json::array(), false, true, true);
        h.until([&] { return h.projection.records.size() == 1; });
        require(!h.projection.state.input_available, "the failure went before the refusal was told");
    }
}

void a_history_is_whole_only_with_everything_in_it()
{
    Harness h;
    h.open();
    h.ready();
    auto message = snapshot().records.front();
    for (unsigned turn = 0; turn != 32; ++turn) {
        h.emit(Json::array(), Json::array(), true, false);
        h.until([&] { return !h.projection.state.history_complete && h.projection.records.empty(); });
        message.id = "message-" + std::to_string(turn);
        auto changes = Json::array();
        changes.push_back(upsert(wire_block(message, "text"), {}));
        Call observing(h.bridge, "observe",
            addon::encode_session_chat_observe_request({stream_id, h.projection.cursor, 3}));
        h.emit(changes);
        const auto batch = addon::decode_session_chat_batch(succeeded(observing.finish()), nullptr);
        require(batch.has_value(), "utility emitted an invalid public v2 page");
        h.projection.apply(*batch);
        const auto& records = h.projection.records;
        require(!h.projection.state.history_complete || (!records.empty() && records.back().id == message.id),
            "the history was whole before its message was told");
        while (!h.projection.state.history_complete) succeeded(h.observe());
    }
}

void withdrawal_reset_and_outstanding_read()
{
    Harness h;
    const auto native = snapshot();
    load(h, native);
    h.emit(json(R"([{"kind":"request_remove","id":"form"}])"));
    h.until([&] { return !h.projection.requests.contains("form") && !h.projection.state.more; });
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(response()))).disposition ==
        Disposition::UNAVAILABLE, "terminal withdrawal left rich-response authority alive");
    h.peer.require_no_exchange();
    const auto& resource = native.resources.front();
    Call reading(h.bridge, "read_resource",
        addon::encode_session_chat_read_resource_request({stream_id, resource.id, resource.version, 3, 10}));
    auto exchange = h.peer.accept();
    authority(exchange.request(), "chat-resource");
    reset(h);
    resource_reply(exchange, resource, 3, 10, native.bytes.at(resource.id));
    const auto late = addon::decode_session_chat_read_resource_result(succeeded(reading.finish()), nullptr);
    require(late && !late->available, "an already acquired resource read crossed native reset authority");
    for (const auto& reference : native.resources) no_resource(h, reference);
    require(mutation(call(h.bridge, "app_action", addon::encode_session_chat_app_action_request(action()))).disposition ==
        Disposition::UNAVAILABLE, "native reset left old widget action authority alive");
    auto approval = response('4');
    approval.request_id = "approval";
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(approval))).disposition ==
        Disposition::UNAVAILABLE, "native reset left an old pending request actionable");
    h.peer.require_no_exchange();
    h.emit(Json::array(), native.resource_frame);
    h.failure("native_chat_source_lost");
    require(mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(submission('5')))).disposition ==
        Disposition::UNAVAILABLE, "reset resource identity reuse must invalidate the native source");
    h.peer.require_no_exchange();
}

void ordered_request_withdrawal_in_one_frame()
{
    for (const std::string kind : {"old", "equal", "new_then_withdrawn", "newer"}) {
        Harness h;
        const auto native = snapshot();
        load(h, native);
        auto changes = Json::array();
        auto request = native.requests.at("form");
        const auto add = [&] {
            auto change = json(R"({"kind":"request_upsert"})");
            change.set("request", addon::encode_session_chat_pending_request(request));
            changes.push_back(std::move(change));
        };
        if (kind == "new_then_withdrawn") { request.revision = 5; add(); }
        changes.push_back(json(R"({"kind":"request_remove","id":"form"})"));
        request.revision = kind == "old" ? 3 : kind == "equal" ? 4 : 5;
        add();
        h.emit(changes);
        if (kind != "newer") {
            // EOF is also a barrier after the invalid native frame retires its
            // source, rather than a race with the channel's first refusal.
            h.watch.require_eof();
            h.failure("native_chat_source_lost");
            require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(response()))).disposition ==
                Disposition::UNAVAILABLE, "same-frame withdrawal revived an old native form revision: " + kind);
            h.peer.require_no_exchange();
            continue;
        }
        h.until([&] { return h.projection.requests.contains("form") &&
            h.projection.requests.at("form").revision == 5 && !h.projection.state.more; });
        require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(response()))).disposition ==
            Disposition::UNAVAILABLE, "withdrawal followed by a newer request admitted the old answer");
        h.peer.require_no_exchange();
        auto fresh = response('6');
        fresh.revision = 5;
        Call responding(h.bridge, "respond", addon::encode_session_chat_respond_request(fresh));
        auto exchange = h.peer.accept();
        const auto actual = exchange.request();
        authority(actual, "chat-respond");
        require(member(member(actual, "payload"), "revision") == Json(5),
            "genuinely newer native request revision did not reach dispatch");
        exchange.send(result_frame(receipt()));
        require(mutation(succeeded(responding.finish())).disposition == Disposition::ACCEPTED,
            "ordered withdrawal must still allow the genuinely newer native request");
    }
}

void strict_native_watch_failure()
{
    for (const std::string kind : {"gap", "duplicate", "eof", "partial_eof", "invalid_change"}) {
        Harness h;
        const auto native = snapshot();
        load(h, native);
        if (kind == "eof") h.watch.close();
        else if (kind == "partial_eof") {
            h.watch.send_bytes("{\"sequence\":2,\"changes\":[");
            h.watch.close();
        }
        else {
            auto frame = json(R"({"sequence":2,"changes":[]})");
            if (kind == "gap") frame.set("sequence", Json(3));
            if (kind == "duplicate") frame.set("sequence", Json(1));
            if (kind == "invalid_change") frame.set("changes", json(R"([{"kind":"unrecognized_native_event"}])"));
            h.watch.send(frame);
        }
        h.failure("native_chat_source_lost");
        if (kind != "eof" && kind != "partial_eof") h.watch.require_eof();
        no_resource(h, native.resources.front());
        const auto result = mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(submission())));
        require(result.disposition == Disposition::UNAVAILABLE && result.reason == "native_chat_source_lost",
            "lost/gapped/malformed native source must block a later mutation before dispatch: " + kind);
        h.peer.require_no_exchange();
    }
}

void fail_native_publication(Harness& h, const Snapshot& native, const std::string& kind)
{
    auto changes = Json::array();
    if (kind == "failed_records") {
        const auto found = std::find_if(native.records.begin(), native.records.end(),
            [](const Record& record) { return record.id == "image"; });
        require(found != native.records.end() && found->resource, "fixture image resource is missing");
        auto invalid = *found;
        invalid.resource->version = "not-the-registered-version";
        changes.push_back(upsert(wire_block(invalid, "image"), "tool_result"));
    }
    else {
        require(kind == "failed_requests", "unknown fixture publication failure");
        changes.push_back(json(R"({"kind":"request_remove","id":"form"})"));
        auto restored = json(R"({"kind":"request_upsert"})");
        restored.set("request", addon::encode_session_chat_pending_request(native.requests.at("form")));
        changes.push_back(std::move(restored));
    }
    // Both frames decode successfully. Their resource/revision relationship
    // fails inside the real public channel during native publication.
    h.emit(changes);
    for (unsigned page = 0; page != 128; ++page) {
        const auto observed = h.observe();
        if (observed.status == addon::Result_status::SUCCESS) continue;
        require(observed.reason == "session_chat_resync_required" || observed.reason == "native_chat_source_lost",
            "native publication did not retire public authority: " + observed.reason);
        return;
    }
    throw std::runtime_error("invalid native publication did not retire public authority");
}

void fail_native_observation(Harness& h)
{
    // The question alone is as large as a page, which has to name the stream
    // and its features too. That shows only when a page is made.
    addon::Session_chat_change change;
    change.kind                       = addon::Session_chat_change_kind::REQUEST_UPSERT;
    change.request.id                 = "question";
    change.request.response_available = true;
    const auto bytes = addon::serialize_json(addon::encode_session_chat_change(change)).size();
    change.request.prompt.assign((addon::k_max_session_chat_batch_bytes - bytes) / 6, '\x01');
    auto changes = Json::array();
    changes.push_back(addon::encode_session_chat_change(change));
    auto frame = Json::object();
    frame.set("sequence", Json(++h.sequence));
    frame.set("changes", std::move(changes));
    h.watch.send(frame);
    h.failure("session_chat_resync_required");
}

void a_long_conversation_arrives_whole()
{
    Harness h;
    h.open();
    std::vector<Record> native;
    auto changes = Json::array();
    for (unsigned row = 0; row != 20; ++row) {
        Record record;
        record.id         = "row-" + std::to_string(row);
        record.message_id = record.id;
        record.role       = "assistant";
        record.text.assign(1024 * 1024, static_cast<char>('a' + row));
        changes.push_back(upsert(wire_block(record, "text"), native.empty() ? "" : native.back().id));
        native.push_back(std::move(record));
    }
    auto frame = Json::object();
    frame.set("sequence", Json(++h.sequence));
    frame.set("changes", std::move(changes));
    frame.set("state", state());
    h.watch.send(frame);
    do {
        succeeded(h.observe());
    }
    while (!h.projection.state.history_complete);
    const auto same = [](const Record& a, const Record& b) { return a.id == b.id && a.text == b.text; };
    require(std::equal(native.begin(), native.end(), h.projection.records.begin(), h.projection.records.end(), same),
        "a long conversation lost something on its way");
}

void nonterminal_observation_failure_preserves_view()
{
    for (const bool cancel : {false, true}) {
        Harness h;
        h.open();
        h.ready();
        const auto cursor = cancel ? h.projection.cursor : stream_id + ":700";
        Call observing(h.bridge, "observe", addon::encode_session_chat_observe_request({stream_id, cursor}));
        if (cancel) {
            observing.cancel();
        }
        const auto observed = observing.finish();
        require(observed.status != addon::Result_status::SUCCESS &&
            observed.reason == (cancel ? "session_chat_cancelled" : "session_chat_cursor_invalid"),
            "nonterminal observe failure must preserve its own reason");
        require(!h.watch.ready(false, 0ms), "one failed observe retired the native view");

        Call submitting(h.bridge, "submit", addon::encode_session_chat_submit_request(submission()));
        auto exchange = h.peer.accept();
        authority(exchange.request(), "chat-submit");
        exchange.send(result_frame(receipt()));
        require(mutation(succeeded(submitting.finish())).disposition == Disposition::ACCEPTED,
            "observe cancellation or cursor error must leave the selected conversation usable");
        h.close();
    }
}

void retirement_before_first_native_write()
{
    for (const std::string retirement : {
        "close", "reset", "invalidate", "failed_records", "failed_requests", "failed_observation"})
    {
        Harness h;
        const auto native = snapshot();
        load(h, native);
        const bool submitting = retirement == "close" || retirement == "failed_observation";
        const auto operation = submitting ? "submit" : retirement == "reset" ? "respond" : "app_action";
        const auto payload =
            submitting            ? addon::encode_session_chat_submit_request(submission()) :
            retirement == "reset" ? addon::encode_session_chat_respond_request(response())  :
                                    addon::encode_session_chat_app_action_request(action());
        std::promise<void> entered, release;
        auto entered_future = entered.get_future();
        const auto released = release.get_future().share();
        std::atomic_bool paused = false;
        Call invoking(h.bridge, operation, payload, [&](const std::atomic_bool& cancelled) {
            // The channel's initial probe has no pending TCP connection. A
            // pending native connection proves admission reached transport;
            // hold its cancellation probe before the first request byte. This
            // uses the real utility and public context, with no product hook or
            // dependence on a particular count of internal cancellation polls.
            if (!h.peer.has_exchange() || paused.exchange(true)) return;
            entered.set_value();
            const auto deadline = Clock::now() + 5s;
            while (!cancelled && released.wait_for(10ms) != std::future_status::ready)
                require(Clock::now() < deadline, "pre-write fixture barrier was not released");
        });
        require(entered_future.wait_for(5s) == std::future_status::ready,
            "admitted mutation did not reach the pre-write native boundary");
        auto attempted = h.peer.accept();
        require(!attempted.ready(false, 0ms), "mutation wrote bytes before the held native boundary");
        if (retirement == "close") {
            h.close();
        }
        else
        if (retirement == "reset") {
            reset(h);
        }
        else
        if (retirement == "failed_observation") {
            fail_native_observation(h);
        }
        else
        if (retirement == "failed_records" || retirement == "failed_requests") {
            fail_native_publication(h, native, retirement);
        }
        else {
            auto frame = json(R"({"changes":[],"unavailable":"native_fixture_retired"})");
            frame.set("sequence", Json(++h.sequence));
            h.watch.send(frame);
            h.failure("native_fixture_retired");
            h.watch.require_eof();
        }
        // For channel validation failures, release from the public failure
        // observation itself. Waiting for native watch EOF here would conceal
        // the former gap between publication failure and reader cleanup.
        release.set_value();
        attempted.require_eof();
        const auto result = succeeded(invoking.finish());
        require(mutation(result).disposition == Disposition::UNAVAILABLE,
            "retirement before any native byte did not prevent mutation dispatch: " + retirement);
        if (retirement == "failed_records" || retirement == "failed_requests" ||
            retirement == "failed_observation")
        {
            h.watch.require_eof();
        }
        h.peer.require_no_exchange();
        if (retirement != "close") {
            require(call(h.bridge, operation, payload) == result,
                "an undispatched retired mutation did not retain its exact ledger result");
            h.peer.require_no_exchange();
        }
        if (retirement == "reset") {
            Call fresh(h.bridge, "submit", addon::encode_session_chat_submit_request(submission('7')));
            auto exchange = h.peer.accept();
            authority(exchange.request(), "chat-submit");
            exchange.send(result_frame(receipt()));
            require(mutation(succeeded(fresh.finish())).disposition == Disposition::ACCEPTED,
                "the retired operation must not disable fresh work in the new native generation");
        }
    }
}

void native_results_and_ledger()
{
    Harness h;
    const auto native = snapshot();
    load(h, native);
    auto input = submission();
    input.inputs.push_back({addon::Session_chat_input_kind::IMAGE, {}, "/selected/image.png", "image/png"});
    input.inputs.push_back({addon::Session_chat_input_kind::AUDIO, {}, "/selected/audio.wav", "audio/wav"});
    const auto request = addon::encode_session_chat_submit_request(input);
    Call submitting(h.bridge, "submit", request);
    auto exchange = h.peer.accept();
    const auto sent = exchange.request();
    authority(sent, "chat-submit");
    require(member(sent, "payload") == request, "ordered text/native attachment inputs were flattened or changed");
    const auto in_flight = mutation(call(h.bridge, "submit", request));
    require(in_flight.disposition == Disposition::UNCERTAIN && in_flight.reason == "operation_in_progress",
        "identical in-flight operation must not redispatch");
    auto conflict = input;
    conflict.inputs.front().text = "Changed after dispatch";
    const auto conflicting = mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(conflict)));
    require(conflicting.disposition == Disposition::REJECTED && conflicting.reason == "operation_id_conflict",
        "changed payload reused an in-flight operation identity");
    h.peer.require_no_exchange();
    exchange.send(result_frame(receipt()));
    require(succeeded(submitting.finish()) == receipt() && call(h.bridge, "submit", request) == receipt(),
        "accepted typed native receipt must settle and replay exactly");
    auto same_id = response('1');
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(same_id))).reason ==
        "operation_id_conflict", "the shared ledger must reject identity reuse across operation kinds");
    auto unsupported = submission('4');
    unsupported.inputs = {{addon::Session_chat_input_kind::FILE, {}, "/selected/file.pdf", "application/pdf"}};
    require(mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(unsupported))).disposition ==
        Disposition::UNAVAILABLE, "rendered files must not imply native file input capability");
    h.peer.require_no_exchange();
    for (const auto& [id, result] : std::vector<std::pair<char, Json>>{
            {'5', json(R"({"disposition":"rejected","reason":"native_permission_denied"})")},
            {'6', json(R"({"disposition":"uncertain","reason":"native_execution_unconfirmed"})")},
            {'7', json(R"({"disposition":"unavailable","reason":"native_input_paused"})")}}) {
        const auto payload = addon::encode_session_chat_submit_request(submission(id));
        Call invocation(h.bridge, "submit", payload);
        auto operation = h.peer.accept();
        authority(operation.request(), "chat-submit");
        operation.send(result_frame(result));
        require(succeeded(invocation.finish()) == result && call(h.bridge, "submit", payload) == result,
            "native rejected/uncertain/unavailable disposition was relabelled or retried");
        h.peer.require_no_exchange();
    }
}

void a_long_message_reaches_the_endpoint_whole()
{
    Harness h;
    h.open();
    h.ready();
    auto input = submission();
    input.inputs.front().text.assign(20 * 1024 * 1024, 'x');
    const auto request = addon::encode_session_chat_submit_request(input);
    Call submitting(h.bridge, "submit", request);
    auto exchange = h.peer.accept();
    require(member(exchange.request(), "payload") == request, "a long message was refused or changed on its way");
    exchange.send(result_frame(receipt()));
    require(succeeded(submitting.finish()) == receipt(), "a long message lost its receipt");
}

void response_claims_and_widget_results()
{
    Harness h;
    const auto native = snapshot();
    load(h, native);
    const auto original = response();
    const auto original_payload = addon::encode_session_chat_respond_request(original);
    Call answering(h.bridge, "respond", original_payload);
    auto exchange = h.peer.accept();
    const auto request = exchange.request();
    authority(request, "chat-respond");
    require(member(request, "payload") == original_payload, "native request answer lost structured JSON types or revision");
    auto changed = original;
    changed.response.set("count", Json(8));
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(changed))).disposition ==
        Disposition::REJECTED, "changed in-flight answer reused its operation identity");
    const auto fresh = response('4');
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(fresh))).disposition ==
        Disposition::UNCERTAIN, "conflicting retry released the original native request claim");
    require(mutation(call(h.bridge, "respond", original_payload)).disposition == Disposition::UNCERTAIN,
        "in-flight native answer replay must not dispatch");
    h.peer.require_no_exchange();
    const auto rejected = json(R"({"disposition":"rejected","reason":"native_validation_failed"})");
    exchange.send(result_frame(rejected));
    require(succeeded(answering.finish()) == rejected && call(h.bridge, "respond", original_payload) == rejected,
        "native response rejection or its exact replay was lost");
    Call retry(h.bridge, "respond", addon::encode_session_chat_respond_request(fresh));
    auto retried = h.peer.accept();
    authority(retried.request(), "chat-respond");
    retried.send(result_frame(receipt()));
    require(succeeded(retry.finish()) == receipt(), "native rejection did not release a still-pending answer for deliberate retry");
    require(mutation(call(h.bridge, "respond", addon::encode_session_chat_respond_request(response('5')))).disposition ==
        Disposition::UNAVAILABLE, "accepted native answer left the pending request actionable");
    auto cancelling = response('6');
    cancelling.request_id = "approval";
    cancelling.kind = addon::Session_chat_response_kind::CANCEL;
    cancelling.response = Json::object();
    const auto cancel_payload = addon::encode_session_chat_respond_request(cancelling);
    Call cancellation(h.bridge, "respond", cancel_payload);
    auto cancelled = h.peer.accept();
    const auto cancel_request = cancelled.request();
    authority(cancel_request, "chat-respond");
    require(member(cancel_request, "payload") == cancel_payload, "native request cancellation became prompt text or an answer");
    cancelled.send(result_frame(receipt()));
    require(succeeded(cancellation.finish()) == receipt(), "native pending-request cancellation lost its receipt");
    auto wrong = action();
    wrong.tool_call_id = "another-tool";
    require(mutation(call(h.bridge, "app_action", addon::encode_session_chat_app_action_request(wrong))).disposition ==
        Disposition::UNAVAILABLE, "widget caller changed its captured native origin");
    h.peer.require_no_exchange();
    const auto payload = addon::encode_session_chat_app_action_request(action());
    Call invoking(h.bridge, "app_action", payload);
    auto widget = h.peer.accept();
    const auto widget_request = widget.request();
    authority(widget_request, "chat-app-action");
    require(member(widget_request, "payload") == payload, "widget native origin, resource version or arguments changed");
    const std::string bytes = R"({"structuredContent":{"ok":true,"count":7},"content":[]})";
    const Resource resource{"action-result", "immutable-result", "application/json", bytes.size()};
    auto result = receipt();
    result.set("data", Json::object());
    result.set("data_resource", reference(resource));
    auto frame = result_frame(result);
    frame.set("resources", Json(Json::Array{reference(resource)}));
    widget.send(frame);
    require(succeeded(invoking.finish()) == result && call(h.bridge, "app_action", payload) == result,
        "native resource-backed app result must retain its exact accepted receipt");
    h.peer.require_no_exchange();
    Call reading(h.bridge, "read_resource",
        addon::encode_session_chat_read_resource_request({stream_id, resource.id, resource.version, 0, 32768}));
    auto result_read = h.peer.accept();
    authority(result_read.request(), "chat-resource");
    resource_reply(result_read, resource, 0, 32768, bytes);
    const auto decoded = addon::decode_session_chat_read_resource_result(succeeded(reading.finish()), nullptr);
    require(decoded && decoded->available && decoded->bytes == bytes, "accepted action did not register its immutable output resource");
}

void an_interruption_reaches_the_endpoint()
{
    Harness h;
    load(h, snapshot());
    const auto payload = addon::encode_session_chat_interrupt_request({stream_id, std::string(32, '7')});
    Call ending(h.bridge, "interrupt", payload);
    auto exchange = h.peer.accept();
    const auto request = exchange.request();
    authority(request, "chat-interrupt");
    require(member(request, "payload") == payload, "an interruption lost its stream or operation identity");
    exchange.send(result_frame(receipt()));
    require(succeeded(ending.finish()) == receipt() && call(h.bridge, "interrupt", payload) == receipt(),
        "a repeated interruption keeps its receipt");
    h.peer.require_no_exchange();
}

void accepted_receipt_survives_retirement()
{
    for (const std::string retirement : {
        "reset", "close", "failed_watch", "failed_records", "failed_observation"})
    {
        Harness h;
        const auto native = snapshot();
        if (retirement == "failed_records") {
            load(h, native);
        }
        else {
            h.open();
            h.ready();
        }
        const auto payload = addon::encode_session_chat_submit_request(submission());
        Call submitting(h.bridge, "submit", payload);
        auto exchange = h.peer.accept();
        authority(exchange.request(), "chat-submit");
        const bool closed = retirement == "close";
        if (closed) {
            h.close();
        }
        else
        if (retirement == "reset") {
            reset(h);
        }
        else
        if (retirement == "failed_observation") {
            fail_native_observation(h);
            h.watch.require_eof();
        }
        else
        if (retirement == "failed_records") {
            fail_native_publication(h, native, retirement);
            h.watch.require_eof();
        }
        else {
            h.watch.send(json(R"({"sequence":3,"changes":[]})"));
            h.failure("native_chat_source_lost");
            h.watch.require_eof();
        }
        const Resource old_result{"old-result", "old-generation", "application/json", 2};
        auto accepted = receipt();
        accepted.set("data", Json::object());
        accepted.set("data_resource", reference(old_result));
        auto frame = result_frame(accepted);
        frame.set("resources", Json(Json::Array{reference(old_result)}));
        exchange.send(frame);
        require(succeeded(submitting.finish()) == accepted,
            "known native acceptance was relabelled because its watch retired");
        no_resource(h, old_result);
        if (!closed) {
            require(call(h.bridge, "submit", payload) == accepted,
                "watch retirement must retain the old native result for its exact operation identity");
            h.peer.require_no_exchange();
        }
        else {
            require(mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(submission('2')))).disposition ==
                Disposition::UNAVAILABLE, "closed selection accepted a new operation after old completion");
        }
    }
}

void invalid_result_resource_preserves_known_acceptance()
{
    Harness h;
    h.open();
    h.ready();
    const auto payload = addon::encode_session_chat_submit_request(submission());
    Call submitting(h.bridge, "submit", payload);
    auto exchange = h.peer.accept();
    authority(exchange.request(), "chat-submit");
    auto accepted = receipt();
    const Resource absent{"missing-native-result", "version-1", "application/json", 2};
    accepted.set("data_resource", reference(absent));
    exchange.send(result_frame(accepted));
    require(succeeded(submitting.finish()) == accepted && call(h.bridge, "submit", payload) == accepted,
        "a known native receipt cannot become uncertain solely because its output resource is invalid");
    h.failure("native_chat_resource_unavailable");
    h.watch.require_eof();
    no_resource(h, absent);
    require(mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(submission('2')))).disposition ==
        Disposition::UNAVAILABLE, "invalid result resources must retire subsequent view authority");
    h.peer.require_no_exchange();
}

void transport_loss_and_cancellation()
{
    {
        Harness h;
        h.open();
        h.ready();
        // Keep the accepted watch connection alive while removing its listener:
        // no new connection, and consequently no mutation byte, can be accepted.
        h.peer.stop_listening();
        const auto result = mutation(call(h.bridge, "submit", addon::encode_session_chat_submit_request(submission())));
        require(result.disposition == Disposition::UNAVAILABLE && result.reason == "native_chat_transport_unavailable",
            "connect failure before dispatch must remain unavailable");
    }
    for (const bool cancel : {false, true}) {
        Harness h;
        h.open();
        h.ready();
        const auto payload = addon::encode_session_chat_submit_request(submission());
        Call submitting(h.bridge, "submit", payload);
        auto exchange = h.peer.accept();
        authority(exchange.request(), "chat-submit");
        if (cancel) submitting.cancel(); else exchange.close();
        const auto result = mutation(succeeded(submitting.finish(2s)));
        require(result.disposition == Disposition::UNCERTAIN && result.reason == "native_chat_dispatch_uncertain",
            "post-write EOF/cancellation cannot claim a mutation was undispatched");
        if (cancel) exchange.require_eof();
        const auto replay = mutation(call(h.bridge, "submit", payload));
        require(replay.disposition == result.disposition && replay.reason == result.reason,
            "uncertain dispatch outcome must replay without another native write");
        h.peer.require_no_exchange();
        h.close();
    }
    for (const bool close : {false, true}) {
        Harness h;
        Call opening(h.bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "selected-live"}));
        auto held = h.peer.accept();
        authority(held.request(), "chat-open");
        if (close) call(h.bridge, "close", addon::encode_session_chat_close_request({stream_id}));
        else opening.cancel();
        const auto result = addon::decode_session_chat_open_result(succeeded(opening.finish(2s)), nullptr);
        require(result && !result->available, "cancelled/overtaken native open acquired live authority");
        held.require_eof();
        Call retired(h.bridge, "open", addon::encode_session_chat_open_request({target(), stream_id, "selected-live"}));
        require(retired.finish().reason == "session_chat_stream_unavailable",
            "cancelled native open left reusable subscription authority");
        h.peer.require_no_exchange();
    }
}

} // namespace

int main()
{
    try {
        Network network;
        registration_bindings();
        captured_selection_and_endpoint();
        ordered_full_v2_and_bounded_resources();
        the_outcome_of_an_answer_comes_before_its_end();
        a_refusal_comes_before_the_rows_that_come_with_it();
        a_history_is_whole_only_with_everything_in_it();
        withdrawal_reset_and_outstanding_read();
        ordered_request_withdrawal_in_one_frame();
        strict_native_watch_failure();
        a_long_conversation_arrives_whole();
        nonterminal_observation_failure_preserves_view();
        retirement_before_first_native_write();
        native_results_and_ledger();
        a_long_message_reaches_the_endpoint_whole();
        response_claims_and_widget_results();
        an_interruption_reaches_the_endpoint();
        accepted_receipt_survives_retirement();
        invalid_result_resource_preserves_known_acceptance();
        transport_loss_and_cancellation();
        std::cout << "PASS session-chat native bridge deterministic endpoint" << std::endl;
        return 0;
    }
    catch (const std::exception& error) {
        std::cerr << "FAIL session-chat native bridge: " << error.what() << std::endl;
        return 1;
    }
}
