#include "logonomic_cli_addon/session_chat_channel.h"
#include "logonomic_cli_addon/launch_preparation.h"
#include "logonomic_cli_addon/session_contracts.h"
#include "logonomic_cli_addon/transcript.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

namespace {
namespace addon = logonomic::cli_addon;
using namespace std::chrono_literals;
using Record = addon::Session_chat_record;
using Change = addon::Session_chat_change;
using Kind = addon::Session_chat_change_kind;
const std::string stream(32, 'a');

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}
class Context final : public addon::Invocation_context
{
public:
    const addon::Invoke_request& request() const override { return invocation; }
    bool cancel_requested() const override { return cancelled.load(); }
    bool wait_for_cancel(int milliseconds) override
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
        return cancel_requested();
    }
    void report_progress(std::uint64_t, std::optional<std::uint64_t>, std::string) override {}
    void succeed(addon::Json_value) override {}
    void fail(addon::Result_status, std::string, std::string) override {}
    bool finished() const override { return false; }
    addon::Invoke_request invocation;
    std::atomic<bool> cancelled = false;
};

Record record(std::string id, std::string text)
{
    Record result;
    result.id = std::move(id);
    result.message_id = result.id;
    result.turn_id = "turn-one";
    result.role = "assistant";
    result.phase = addon::Session_chat_phase::FINAL;
    result.text = std::move(text);
    return result;
}

addon::Session_chat_submit_request text_request(std::string id, std::string text)
{
    addon::Session_chat_submit_request result;
    result.stream_id = stream;
    result.operation_id = std::move(id);
    result.inputs.push_back({addon::Session_chat_input_kind::TEXT, std::move(text), {}, {}});
    return result;
}

void apply(std::vector<Record>& records, const Change& change)
{
    // Consumer oracle follows the public wire contract, independently from the
    // channel's internal reconciliation state.
    if (change.kind == Kind::RESET) { records.clear(); return; }
    const auto id = change.kind == Kind::UPSERT ? change.record.id : change.id;
    auto found = std::find_if(records.begin(), records.end(), [&](const Record& item) { return item.id == id; });
    if (change.kind == Kind::APPEND_TEXT) {
        require(found != records.end(), "append must name a previously upserted record");
        found->text += change.text;
        found->revision = change.revision;
        return;
    }
    require(found == records.end() || change.kind == Kind::REMOVE || change.record.revision >= found->revision,
        "a revision never falls while the record is there");
    if (found != records.end()) records.erase(found);
    if (change.kind == Kind::REMOVE) return;
    auto position = records.begin();
    if (!change.after_id.empty()) {
        position = std::find_if(records.begin(), records.end(), [&](const Record& item) { return item.id == change.after_id; });
        require(position != records.end(), "upsert ordering must name an existing predecessor");
        ++position;
    }
    records.insert(position, change.record);
}

std::string drain(addon::Session_chat_channel& channel, Context& context,
    std::vector<Record>& observed, std::string cursor = {})
{
    addon::Contract_failure failure;
    for (;;) {
        addon::Session_chat_observe_request request{stream, cursor};
        auto batch = channel.observe(context, request, &failure);
        require(batch.has_value(), "valid observe must succeed");
        const auto encoded = addon::encode_session_chat_batch(*batch);
        require(addon::serialize_json(encoded).size() <= addon::k_max_session_chat_batch_bytes,
            "escaped JSON batch must fit the documented 96KiB bound");
        require(addon::decode_session_chat_batch(encoded, &failure).has_value(), "every emitted batch must satisfy the strict codec");
        require(batch->changes.size() <= addon::k_max_session_chat_changes, "each page must respect the change limit");
        require(!batch->changes.empty(), "drain is called only with pending native transcript changes");
        auto replay = channel.observe(context, request, &failure);
        require(replay && addon::serialize_json(addon::encode_session_chat_batch(*replay)) == addon::serialize_json(encoded),
            "retrying the same input cursor must reproduce the exact unacknowledged page");
        for (const auto& change : batch->changes) apply(observed, change);
        cursor = batch->cursor;
        if (!batch->more) return cursor;
    }
    throw std::runtime_error("pagination did not reach the native state");
}

addon::Session_chat_target target()
{
    addon::Session_chat_target result;
    result.provider_session_id = "native-thread";
    result.working_directory = "/project";
    result.launcher_argv = {"provider", "--interactive"};
    result.launch_environment.platform_id = "linux-x86_64";
    result.correlation.transition_nonce = std::string(32, 'c');
    result.binding.set("secret", addon::Json_value("launch-authority"));
    return result;
}

void contracts()
{
    addon::Contract_failure failure;
    addon::Prepare_request launch;
    launch.launcher = {"provider", addon::k_runner_direct, ""};
    launch.launcher_argv = target().launcher_argv;
    launch.working_directory = "/project";
    launch.launch_environment = target().launch_environment;
    launch.session_chat.emplace();
    addon::Launch_patch patch;
    patch.disposition.emplace();
    patch.session_chat = addon::Session_chat_preparation{true, target().binding, {}};
    auto input = addon::encode_prepare_request(launch);
    auto output = addon::encode_launch_patch(patch);
    auto decoded_input = addon::decode_prepare_request(input, &failure);
    auto decoded_output = addon::decode_launch_patch(output, &failure);
    require(decoded_input && decoded_input->session_chat && !decoded_input->session_wake &&
        decoded_output && decoded_output->session_chat && !decoded_output->session_wake,
        "chat preparation is independent from wake and export");
    auto future_offer = addon::encode_session_chat_offer();
    future_offer.set("version", addon::Json_value(3));
    input.set("session_chat", future_offer);
    output.set("session_chat", future_offer);
    decoded_input = addon::decode_prepare_request(input, &failure);
    decoded_output = addon::decode_launch_patch(output, &failure);
    require(decoded_input && !decoded_input->session_chat && decoded_output && !decoded_output->session_chat,
        "unknown optional chat versions cannot disable ordinary launch");
    addon::Resume_prepare_request resume;
    resume.context.launcher = launch.launcher;
    resume.context.launcher_argv = launch.launcher_argv;
    resume.context.working_directory = launch.working_directory;
    resume.context.launch_environment = launch.launch_environment;
    resume.context.session_chat.emplace();
    resume.resume_record.set("provider_session_id", addon::Json_value("native-thread"));
    require(addon::decode_resume_prepare_request(addon::encode_resume_prepare_request(resume), &failure)->context.session_chat.has_value(),
        "resume must explicitly offer a fresh chat binding");
    addon::Resume_prepare_result resumed;
    resumed.process.executable = "helpers/bridge";
    resumed.process.argv = launch.launcher_argv;
    resumed.process.stdin_behavior = addon::Stdin_behavior::INHERIT;
    resumed.patch.session_chat = patch.session_chat;
    resumed.acknowledgment.record_digest_hex = addon::resume_record_digest_hex(resume.resume_record);
    auto decoded_resume = addon::decode_resume_prepare_result(addon::encode_resume_prepare_result(resumed), &failure);
    require(decoded_resume && decoded_resume->patch.session_chat, "resume preserves independent chat preparation");
    auto open = addon::encode_session_chat_open_request({target(), stream, "native-thread"});
    require(addon::decode_session_chat_open_request(open, &failure).has_value(), "complete exact target must decode");
    open.find("correlation")->set("transition_nonce", addon::Json_value("native-thread"));
    require(!addon::decode_session_chat_open_request(open, &failure), "native id is not a transition nonce");
    require(!open.find("activity"), "a package without activity receives the open request it knows");
    const auto active = addon::decode_session_chat_open_request(
        addon::encode_session_chat_open_request({target(), stream, "native-thread", true}), &failure);
    require(active && active->activity, "the host asks for the program's activity when it opens a conversation");
    auto observe = addon::encode_session_chat_observe_request({stream, {}});
    observe.set("limit", addon::Json_value(17));
    require(!addon::decode_session_chat_observe_request(observe, &failure), "wire pages are bounded to sixteen changes");
    observe = addon::encode_session_chat_observe_request({stream, {}});
    observe.set("window_ms", addon::Json_value(100));
    require(!addon::decode_session_chat_observe_request(observe, &failure), "the live contract cannot be converted into short polling windows");
    auto lengthy = text_request(std::string(32, 'b'), std::string(200000, 'x'));
    lengthy.inputs.resize(100, {addon::Session_chat_input_kind::TEXT, "One more.", {}, {}});
    auto submit = addon::encode_session_chat_submit_request(lengthy);
    const auto whole = addon::decode_session_chat_submit_request(submit, &failure);
    require(whole && whole->inputs.size() == 100 && whole->inputs.front().text == lengthy.inputs.front().text,
        "what a person sends arrives whole, however long it is");
    auto answer = addon::Json_value::object();
    answer.set("answers", addon::Json_value(std::string(200000, 'x')));
    addon::Session_chat_respond_request reply;
    reply.stream_id    = stream;
    reply.operation_id = std::string(32, 'b');
    reply.request_id   = "native-request";
    reply.revision     = 1;
    reply.response     = answer;
    const auto answered = addon::decode_session_chat_respond_request(
        addon::encode_session_chat_respond_request(reply), &failure);
    require(answered && answered->response == answer, "a long answer to a request arrives whole");
    addon::Session_chat_app_action_request action;
    action.stream_id        = stream;
    action.operation_id     = std::string(32, 'b');
    action.message_id       = "message";
    action.record_id        = "record";
    action.widget_id        = "widget";
    action.tool_call_id     = "call";
    action.resource_id      = "resource";
    action.resource_version = "1";
    action.name             = "save";
    action.arguments        = answer;
    const auto acted = addon::decode_session_chat_app_action_request(
        addon::encode_session_chat_app_action_request(action), &failure);
    require(acted && acted->arguments == answer, "long arguments of an app action arrive whole");
    submit = addon::encode_session_chat_submit_request(text_request(std::string(32, 'b'), std::string("a\0b", 3)));
    require(!addon::decode_session_chat_submit_request(submit, &failure), "human input cannot contain NUL");
    auto noted = text_request(std::string(32, 'b'), "Continue.");
    require(!addon::encode_session_chat_submit_request(noted).find("note"),
        "a package without notes receives the submit request it knows");
    noted.note = "Order 3 was confirmed.";
    const auto carried = addon::decode_session_chat_submit_request(
        addon::encode_session_chat_submit_request(noted), &failure);
    require(carried && carried->note == noted.note && carried->inputs.size() == 1 &&
        carried->inputs[0].text == "Continue.", "the host's note stays apart from what the person wrote");
    noted.note.assign(16385, 'x');
    const auto longer = addon::decode_session_chat_submit_request(
        addon::encode_session_chat_submit_request(noted), &failure);
    require(longer && longer->note == noted.note && longer->inputs.front().text == "Continue.",
        "a note beyond 16 KiB arrives whole with the original input");
    noted.note = std::string("a\0b", 3);
    require(!addon::decode_session_chat_submit_request(addon::encode_session_chat_submit_request(noted), &failure),
        "a note cannot contain NUL");
    for (auto disposition : {addon::Session_chat_disposition::ACCEPTED, addon::Session_chat_disposition::REJECTED,
            addon::Session_chat_disposition::UNAVAILABLE, addon::Session_chat_disposition::UNCERTAIN})
    {
        addon::Session_chat_mutation_result result{disposition, disposition == addon::Session_chat_disposition::ACCEPTED ? "" : "native_state_changed", {}};
        require(addon::decode_session_chat_mutation_result(addon::encode_session_chat_mutation_result(result), &failure).has_value(),
            "all human submit outcomes retain their distinct meanings");
    }
}

void private_authority_is_redacted()
{
    addon::Transcript_recorder transcript;
    auto bound = target();
    bound.launch_environment.effective_environment.set("NATIVE_TOKEN", addon::Json_value("private-environment-token"));
    auto invocation = addon::Json_value::object();
    invocation.set("capability_id", addon::Json_value("session-chat"));
    invocation.set("payload", addon::encode_session_chat_open_request({bound, stream, "native-thread"}));
    transcript.record_host_frame(invocation);
    addon::Launch_patch patch;
    patch.disposition.emplace();
    patch.session_chat = addon::Session_chat_preparation{true, bound.binding, {}};
    patch.set.emplace_back("PRIVATE_BINDING", "launch-authority");
    transcript.record_adapter_frame(addon::encode_launch_patch(patch));
    auto diagnostic = addon::Json_value::object();
    diagnostic.set("status", addon::Json_value("success"));
    diagnostic.set("payload", addon::Json_value::object());
    diagnostic.find("payload")->set("copied_token", addon::Json_value("private-environment-token"));
    transcript.record_adapter_frame(diagnostic);
    const auto text = transcript.text();
    require(text.find("launch-authority") == std::string::npos &&
        text.find("private-environment-token") == std::string::npos &&
        text.find("<session-chat-private>") != std::string::npos && text.find("success") != std::string::npos,
        "broker diagnostics must retain protocol structure without private chat launch authority");
}

void pagination_and_reconciliation()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    channel.set_features({{"input_text", true, {}}});
    channel.set_input_available(true);
    std::string body;
    for (unsigned i = 0; i != 20000; ++i) body += "\xE2\x82\xAC\"\n\x01";
    std::vector<Record> native{record("one", body), record("two", "second"), record("three", "third")};
    require(channel.replace_records(native), "valid UTF8 native body may be larger than one wire chunk");
    std::vector<Record> seen;
    auto cursor = drain(channel, context, seen);
    require(seen == native, "paged long Unicode and escaped Markdown must reconstruct byte for byte");
    native = {record("three", "replacement"), record("one", body + " appended"), record("four", "new")};
    require(channel.replace_records(native), "native reorder, removal and append are valid");
    cursor = drain(channel, context, seen, cursor);
    require(seen == native, "order, metadata and removal must reconcile without native-text inference");
    channel.reset();
    require(channel.replace_records({}), "empty native branch replacement is valid");
    cursor = drain(channel, context, seen, cursor);
    require(seen.empty(), "explicit native reset clears all previous rows");
    channel.set_input_available(false, "approval_pending");
    addon::Contract_failure failure;
    auto readiness = channel.observe(context, {stream, cursor}, &failure);
    require(readiness && readiness->changes.empty() && readiness->cursor == cursor && !readiness->input_available,
        "readiness-only event changes no transcript cursor or record");
    require(!addon::encode_session_chat_batch(*readiness).find("working"),
        "a host that did not ask for the program's activity receives the batch it knows");
    for (const bool working : {true, false}) {
        channel.set_working(working);
        const auto activity = channel.observe(context, {stream, cursor}, &failure);
        const auto carried  = activity
            ? addon::decode_session_chat_batch(addon::encode_session_chat_batch(*activity), &failure) : std::nullopt;
        require(carried && carried->working == working && carried->changes.empty() && carried->cursor == cursor &&
            !carried->input_available, "the program's activity arrives without a record and says nothing about input");
    }
    channel.set_features({{"input_text", true, {}}});
    channel.set_input_available(true);
    auto next = channel.observe(context, {stream, cursor}, &failure);
    require(next && next->changes.empty() && next->input_available,
        "empty response cannot become a replay page that hides later readiness");
    channel.replace_records({record("new", "event after empty page")});
    cursor = drain(channel, context, seen, cursor);
    require(seen.size() == 1, "same cursor after an empty response observes subsequent transcript data");
    auto wrong = channel.observe(context, {std::string(32, 'd'), cursor}, &failure);
    require(!wrong, "a different stream cannot use this channel's cursor");
}

void coalescing_preserves_unacknowledged_page()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    channel.set_features({{"input_text", true, {}}});
    channel.set_input_available(true);
    std::vector<Record> native{record("streaming", std::string(100000, 'a')), record("unseen", "superseded")};
    require(channel.replace_records(native), "initial native state is valid");
    addon::Contract_failure failure;
    addon::Session_chat_observe_request request{stream, {}, 2};
    const auto first = channel.observe(context, request, &failure);
    require(first && first->more && first->changes.size() == 2, "initial page leaves a bounded unacknowledged boundary");
    const auto encoded = addon::serialize_json(addon::encode_session_chat_batch(*first));
    native = {record("streaming", std::string(100000, 'a') + " final"), record("new", "latest native message")};
    require(channel.replace_records(native), "unseen updates coalesce while a page remains unacknowledged");
    channel.set_input_available(false, "approval_pending");
    const auto replay = channel.observe(context, request, &failure);
    require(replay && addon::serialize_json(addon::encode_session_chat_batch(*replay)) == encoded,
        "new native records or readiness cannot rewrite the already exposed page");
    std::vector<Record> seen;
    for (const auto& change : first->changes) apply(seen, change);
    drain(channel, context, seen, first->cursor);
    require(seen == native, "acknowledging the retained page must converge to the latest canonical native state without lost text");
}

// A program can remove a block and use its ID again, with revisions from the start.
void a_block_that_returned_between_two_pages_arrives()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    auto streamed = record("block", "The first tex");
    streamed.revision = 20;
    require(channel.replace_records({streamed}), "a streamed block is valid");
    std::vector<Record> seen;
    auto cursor = drain(channel, context, seen);
    for (const auto* text : {"", "The first text and another"}) {
        require(channel.replace_records({record("message", "The first text")}), "the finished message replaces the streamed block");
        const std::vector<Record> native{record("message", "The first text"), record("block", text)};
        require(channel.replace_records(native), "the next block may have the ID of the last one");
        cursor = drain(channel, context, seen, cursor);
        require(seen == native, "both changes arrive, however late they are observed");
        streamed.text = "The first tex";
        require(channel.replace_records({record("message", "The first text"), streamed}), "the block streams again");
        cursor = drain(channel, context, seen, cursor);
    }
}

// Whether a source tells its whole conversation or what has changed in it, the reader gets the same, wherever it stands
// when a change comes.
void a_reader_follows_every_kind_of_change()
{
    Context context;
    addon::Session_chat_channel whole(stream);
    addon::Session_chat_channel changes(stream);
    std::vector<Record> native;
    std::vector<Record> seen_whole;
    std::vector<Record> seen_changes;
    std::string cursor_whole;
    std::string cursor_changes;
    std::mt19937 generator; // Every run does the same steps.
    const auto draw = [&](std::size_t count) { return static_cast<std::size_t>(generator()) % count; };
    const auto page = [&](addon::Session_chat_channel& channel, std::vector<Record>& seen, std::string& cursor) {
        if (seen == native) {
            return; // Without anything new, a page is waited for.
        }
        addon::Contract_failure failure;
        const auto batch = channel.observe(context, {stream, cursor, static_cast<std::uint32_t>(1 + draw(3))}, &failure);
        require(batch.has_value(), "a page arrives between two changes");
        for (const auto& change : batch->changes) {
            apply(seen, change);
        }
        cursor = batch->cursor;
    };
    for (unsigned step = 0; step != 4000; ++step) {
        Change change;
        change.kind     = Kind::UPSERT;
        const auto at   = native.empty() ? 0 : draw(native.size());
        const auto kind = native.size() < 3 ? 0 : draw(5);
        if (kind == 0) {
            // An ID that was there before begins again with its first revision.
            const std::string text(draw(40000), static_cast<char>('a' + draw(26)));
            change.record    = record("row-" + std::to_string(draw(40)), text);
            const auto known = std::find_if(native.begin(), native.end(),
                [&](const Record& item) { return item.id == change.record.id; });
            if (known != native.end()) {
                change.record.revision = known->revision + 1;
                native.erase(known);
            }
        }
        else
        if (kind == 1) {
            change.record       = native[at];
            change.record.label = "step " + std::to_string(step);
            ++change.record.revision;
            native.erase(native.begin() + at);
        }
        else
        if (kind == 2) {
            change.kind = Kind::REMOVE;
            change.id   = native[at].id;
            native.erase(native.begin() + at);
        }
        else {
            auto& grown     = native[at];
            change.kind     = Kind::APPEND_TEXT;
            change.id       = grown.id;
            change.revision = ++grown.revision;
            change.text     = std::string(1 + draw(9000), 'z');
            grown.text += change.text;
        }
        if (change.kind == Kind::UPSERT) {
            const auto place = draw(native.size() + 1);
            change.after_id  = place ? native[place - 1].id : "";
            native.insert(native.begin() + place, change.record);
        }
        require(changes.change_records({change}), "a change of the source is valid");
        require(whole.replace_records(native), "the conversation after it is valid");
        if (!draw(3)) {
            page(changes, seen_changes, cursor_changes);
            page(whole, seen_whole, cursor_whole);
        }
    }
    while (seen_changes != native || seen_whole != native) {
        page(changes, seen_changes, cursor_changes);
        page(whole, seen_whole, cursor_whole);
    }
}

void a_conversation_of_any_length_arrives()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    std::vector<Record> native{record("long", std::string(12 * 1024 * 1024, 'x'))};
    for (unsigned row = 0; row != 20000; ++row) {
        native.push_back(record("row-" + std::to_string(row), "A short sentence."));
    }
    require(channel.replace_records(native), "a long conversation is valid");
    std::vector<Record> seen;
    const auto cursor = drain(channel, context, seen);
    require(seen == native, "a long conversation arrives whole");
    native.back().text += " And its end.";
    ++native.back().revision;
    require(channel.replace_records(native), "a long conversation goes on");
    drain(channel, context, seen, cursor);
    require(seen == native, "what comes after a long conversation arrives");
}

void native_events_and_cancellation()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    std::atomic<unsigned> reads = 0;
    channel.set_refresh_handler([&] {
        const auto capture = ++reads;
        channel.replace_records({record("event", std::to_string(capture))});
        if (capture == 1) channel.notify_source_changed();
    });
    channel.notify_source_changed();
    std::vector<Record> seen;
    auto cursor = drain(channel, context, seen);
    require(reads == 2 && seen.front().text == "2", "native event during capture cannot disappear into the initial snapshot");
    addon::Contract_failure failure;
    auto waiting = std::async(std::launch::async, [&] { return channel.observe(context, {stream, cursor}, &failure); });
    require(waiting.wait_for(150ms) == std::future_status::timeout && reads == 2,
        "idle observation blocks without touching native storage");
    addon::Contract_failure overlap_failure;
    require(!channel.observe(context, {stream, cursor}, &overlap_failure) &&
        overlap_failure.reason_code == "session_chat_observe_active", "a stream permits only one active observe");
    channel.notify_source_changed();
    require(waiting.wait_for(1s) == std::future_status::ready, "native event wakes the blocked observe");
    const auto update = waiting.get();
    require(update && reads == 3, "native event causes exactly the required acquisition");
    cursor = update->cursor;
    auto cancelled = std::async(std::launch::async, [&] { return channel.observe(context, {stream, cursor}, &failure); });
    require(cancelled.wait_for(100ms) == std::future_status::timeout, "observe remains blocked before cancellation");
    context.cancelled = true;
    require(cancelled.wait_for(1s) == std::future_status::ready && !cancelled.get() && !channel.closed(),
        "cancellation ends one window without destroying its native stream");
    context.cancelled = false;
    auto closing = std::async(std::launch::async, [&] { return channel.observe(context, {stream, cursor}, &failure); });
    require(closing.wait_for(100ms) == std::future_status::timeout, "stream remains usable after observe cancellation");
    channel.close();
    require(closing.wait_for(1s) == std::future_status::ready && !closing.get(), "close releases a waiting observer");
    require(reads == 3, "cancellation and close cannot trigger a native read");
}

void submission_admission()
{
    Context context;
    unsigned dispatched = 0;
    addon::Session_chat_channel channel(stream, {[&](addon::Invocation_context&, const addon::Session_chat_submit_request& request) {
        ++dispatched;
        return addon::Session_chat_mutation_result{request.inputs.front().text == "uncertain" ? addon::Session_chat_disposition::UNCERTAIN :
            addon::Session_chat_disposition::ACCEPTED, request.inputs.front().text == "uncertain" ? "native_receipt_lost" : "", {}};
    }});
    channel.set_features({{"input_text", true, {}}});
    channel.set_input_available(true);
    auto request = text_request(std::string(32, 'b'), "accepted");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED, "native acceptance must reach the caller");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED && dispatched == 1,
        "accepted request id must never cause a second native dispatch");
    request.inputs.front().text = "different";
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::REJECTED && dispatched == 1,
        "conflicting reuse of a message id is rejected before native dispatch");
    request = text_request(std::string(32, 'c'), "uncertain");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNCERTAIN, "lost native receipt must remain uncertain");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNCERTAIN && dispatched == 2,
        "uncertain input must never be automatically or implicitly resubmitted");
    for (unsigned i = 2; i != addon::k_max_session_chat_mutations; ++i) {
        request = text_request(addon::random_nonce_hex(), "accepted");
        require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED, "finite ledger admits its documented number of ids");
    }
    request = text_request(addon::random_nonce_hex(), "accepted");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNAVAILABLE &&
        dispatched == addon::k_max_session_chat_mutations, "ledger exhaustion refuses new input before native dispatch");
    channel.close();
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNAVAILABLE,
        "a closed stream cannot regain submission authority");

    std::promise<void> started;
    std::promise<void> finish;
    auto finished = finish.get_future();
    addon::Session_chat_channel inflight(stream, {[&](addon::Invocation_context&, const addon::Session_chat_submit_request&) {
        started.set_value();
        finished.wait();
        return addon::Session_chat_mutation_result{addon::Session_chat_disposition::ACCEPTED, "", {}};
    }});
    inflight.set_features({{"input_text", true, {}}});
    inflight.set_input_available(true);
    auto send = std::async(std::launch::async, [&] { return inflight.submit(context, request); });
    require(started.get_future().wait_for(1s) == std::future_status::ready, "native dispatch started");
    inflight.close();
    finish.set_value();
    require(send.get().disposition == addon::Session_chat_disposition::ACCEPTED,
        "closing observation cannot revoke or rewrite an already dispatched input outcome");
}

void conflicting_response_retry_preserves_original_claim()
{
    using Disposition = addon::Session_chat_disposition;
    for (const auto disposition : {Disposition::ACCEPTED, Disposition::UNCERTAIN, Disposition::REJECTED}) {
        Context context;
        std::atomic<unsigned> dispatches = 0;
        std::promise<std::string> entered;
        auto entered_future = entered.get_future();
        std::promise<void> finish;
        auto finished = finish.get_future();
        addon::Session_chat_mutation_result native_result;
        native_result.disposition = disposition;
        if (disposition == Disposition::ACCEPTED) {
            native_result.receipt = "first-native-receipt";
        }
        else {
            native_result.reason = disposition == Disposition::UNCERTAIN
                ? "native_receipt_lost" : "native_response_rejected";
        }
        addon::Session_chat_channel::Handlers handlers;
        handlers.respond = [&](addon::Invocation_context&, const addon::Session_chat_respond_request& request) {
            if (++dispatches == 1) {
                entered.set_value(request.operation_id);
                finished.wait();
                return native_result;
            }
            addon::Session_chat_mutation_result result;
            result.disposition = Disposition::ACCEPTED;
            result.receipt = request.operation_id;
            return result;
        };
        addon::Session_chat_channel channel(stream, std::move(handlers));
        channel.set_features({{"form", true, {}}});
        addon::Session_chat_pending_request pending;
        pending.id = "native-form";
        pending.revision = 4;
        pending.response_available = true;
        require(channel.replace_requests({pending}), "native request is ready for response arbitration");
        addon::Session_chat_respond_request original;
        original.stream_id = stream;
        original.operation_id = std::string(32, 'b');
        original.request_id = pending.id;
        original.revision = pending.revision;
        original.response.set("count", addon::Json_value(1));
        auto response = std::async(std::launch::async, [&] { return channel.respond(context, original); });
        if (entered_future.wait_for(1s) != std::future_status::ready) {
            finish.set_value();
            response.wait();
            require(false, "the original native response must enter before the retry interleaving");
        }
        const auto admitted_id = entered_future.get();
        auto conflict = original;
        conflict.response.set("count", addon::Json_value(2));
        const auto conflicting_result = channel.respond(context, conflict);
        auto fresh = original;
        fresh.operation_id = std::string(32, 'c');
        const auto fresh_result = channel.respond(context, fresh);
        const auto duplicate_result = channel.respond(context, original);
        const auto before_settlement = dispatches.load();

        // Settle the held native call before assertions so a regression reports
        // the failed contract instead of leaving the future blocked in teardown.
        finish.set_value();
        const auto original_result = response.get();
        const auto replay = channel.respond(context, original);
        const auto after_settlement = channel.respond(context, fresh);

        require(admitted_id == original.operation_id, "native dispatch retains the original operation identity");
        require(conflicting_result.disposition == Disposition::REJECTED &&
            conflicting_result.reason == "operation_id_conflict",
            "changed-payload reuse of an in-flight operation ID is rejected");
        require(fresh_result.disposition == Disposition::UNCERTAIN && before_settlement == 1,
            "a conflicting retry cannot release the original claim for a fresh operation ID");
        require(duplicate_result.disposition == Disposition::UNCERTAIN,
            "identical in-flight replay cannot dispatch another native response");
        require(original_result.disposition == native_result.disposition &&
            original_result.reason == native_result.reason && original_result.receipt == native_result.receipt &&
            replay.disposition == native_result.disposition && replay.reason == native_result.reason &&
            replay.receipt == native_result.receipt,
            "conflicting retries cannot replace the original native outcome or its replayed receipt");
        if (disposition == Disposition::ACCEPTED) {
            require(after_settlement.disposition == Disposition::UNAVAILABLE && dispatches == 1,
                "accepted original response retires the pending request without a second dispatch");
        }
        else
        if (disposition == Disposition::UNCERTAIN) {
            require(after_settlement.disposition == Disposition::UNCERTAIN && dispatches == 1,
                "uncertain original response keeps its claim against a fresh operation ID");
        }
        else {
            require(after_settlement.disposition == Disposition::ACCEPTED && dispatches == 2,
                "the original native rejection can legitimately release the still-pending request");
        }
    }
}

void rich_requests_resources_and_actions()
{
    Context context;
    unsigned submissions = 0;
    unsigned responses = 0;
    unsigned actions = 0;
    addon::Session_chat_channel::Handlers handlers;
    handlers.submit = [&](addon::Invocation_context&, const addon::Session_chat_submit_request&) {
        ++submissions;
        return addon::Session_chat_mutation_result{addon::Session_chat_disposition::ACCEPTED, {}, {}};
    };
    handlers.respond = [&](addon::Invocation_context&, const addon::Session_chat_respond_request& request) {
        ++responses;
        require(request.response.find("count")->is_integer(), "typed form answers preserve JSON types");
        return addon::Session_chat_mutation_result{addon::Session_chat_disposition::ACCEPTED, {}, {}};
    };
    handlers.app_action = [&](addon::Invocation_context&, const addon::Session_chat_app_action_request&) {
        ++actions;
        addon::Session_chat_mutation_result result;
        result.disposition = addon::Session_chat_disposition::ACCEPTED;
        result.data.set("structuredContent", addon::Json_value::object());
        result.data.find("structuredContent")->set("ok", addon::Json_value(true));
        return result;
    };
    addon::Session_chat_channel channel(stream, std::move(handlers));
    channel.set_features({{"input_text", true, {}}, {"resources", true, {}},
        {"form", true, {}}, {"widgets", true, {}}});
    channel.set_input_available(true);
    const std::string bytes = std::string(35000, 'a') + std::string(1, '\0') + std::string(35000, 'b');
    addon::Session_chat_resource resource{"resource-one", "revision-one", "application/octet-stream", bytes.size()};
    require(channel.add_resource(resource, bytes), "immutable binary resource is admitted once");
    require(!channel.add_resource(resource, bytes), "resource identity cannot be rebound inside a stream");
    std::string reconstructed;
    while (reconstructed.size() < bytes.size()) {
        const auto chunk = channel.read_resource(context,
            {stream, resource.id, resource.version, reconstructed.size(), 32768});
        require(chunk.available && chunk.offset == reconstructed.size() && chunk.bytes.size() <= 32768,
            "resource reads retain exact bounded offset extents");
        const auto encoded = addon::encode_session_chat_read_resource_result(chunk);
        require(addon::serialize_json(encoded).size() <= addon::k_max_session_chat_batch_bytes &&
            addon::decode_session_chat_read_resource_result(encoded, nullptr).has_value(),
            "binary chunk is a valid bounded wire result");
        reconstructed += chunk.bytes;
    }
    require(reconstructed == bytes, "binary resource chunks reconstruct exact bytes including NUL");
    require(!channel.read_resource(context, {stream, resource.id, "other", 0, 1}).available,
        "resource version is part of read authority");
    require(!channel.read_resource(context, {stream, resource.id, resource.version, bytes.size() + 1, 1}).available,
        "offset cannot exceed immutable resource extent");

    auto widget = record("widget-block", {});
    widget.kind = addon::Session_chat_record_kind::WIDGET;
    widget.tool_call_id = "native-tool-call";
    widget.widget = addon::Session_chat_widget{"widget-one", widget.tool_call_id, resource, addon::Json_value::object()};
    require(channel.replace_records({widget}), "widget origin refers to a registered immutable resource");
    addon::Session_chat_pending_request pending;
    pending.id = "native-request";
    pending.revision = 4;
    pending.kind = addon::Session_chat_request_kind::FORM;
    pending.title = "Native input";
    pending.response_available = true;
    pending.data.set("type", addon::Json_value("object"));
    require(channel.replace_requests({pending}), "native request is independently published");
    addon::Session_chat_respond_request response;
    response.stream_id = stream;
    response.operation_id = std::string(32, 'b');
    response.request_id = pending.id;
    response.revision = 3;
    response.response.set("count", addon::Json_value(7));
    require(channel.respond(context, response).disposition == addon::Session_chat_disposition::UNAVAILABLE && responses == 0,
        "stale request revision cannot dispatch a native answer");
    response.revision = pending.revision;
    require(channel.respond(context, response).disposition == addon::Session_chat_disposition::ACCEPTED && responses == 1,
        "native response is accepted exactly once");
    require(channel.respond(context, response).disposition == addon::Session_chat_disposition::ACCEPTED && responses == 1,
        "resolved request can replay its own retained receipt");
    require(channel.submit(context, text_request(response.operation_id, "different operation")).disposition ==
        addon::Session_chat_disposition::REJECTED && submissions == 0,
        "shared mutation identity cannot be reused across operation kinds");
    response.operation_id = std::string(32, 'c');
    require(channel.respond(context, response).disposition == addon::Session_chat_disposition::UNAVAILABLE && responses == 1,
        "accepted response retires native request authority");
    pending.id = "answered-in-terminal";
    require(channel.replace_requests({pending}) && channel.replace_requests({}), "native terminal resolution removes the request");
    response.request_id = pending.id;
    require(channel.respond(context, response).disposition == addon::Session_chat_disposition::UNAVAILABLE && responses == 1,
        "rich response cannot revive a request already resolved by the native terminal");

    addon::Session_chat_app_action_request action;
    action.stream_id = stream;
    action.operation_id = std::string(32, 'd');
    action.message_id = widget.message_id;
    action.record_id = widget.id;
    action.widget_id = widget.widget->id;
    action.tool_call_id = "different-origin";
    action.resource_id = resource.id;
    action.resource_version = resource.version;
    action.name = "native-tool";
    require(channel.app_action(context, action).disposition == addon::Session_chat_disposition::UNAVAILABLE && actions == 0,
        "caller cannot change the widget's originating native tool context");
    action.tool_call_id = widget.tool_call_id;
    action.resource_version = "retired-version";
    require(channel.app_action(context, action).disposition == addon::Session_chat_disposition::UNAVAILABLE && actions == 0,
        "old widget resource revision cannot acquire replacement widget authority");
    action.resource_version = resource.version;
    const auto result = channel.app_action(context, action);
    require(result.disposition == addon::Session_chat_disposition::ACCEPTED &&
        result.data.find("structuredContent") && actions == 1, "native app structured output is preserved");
    require(channel.app_action(context, action).disposition == addon::Session_chat_disposition::ACCEPTED && actions == 1,
        "widget action receipt replay never redispatches");
    channel.reset();
    require(!channel.read_resource(context, {stream, resource.id, resource.version, 0, 1}).available,
        "reset retires resource authority even before the next page is acknowledged");
    require(!channel.add_resource(resource, bytes), "reset cannot revive an old resource identity");
    action.operation_id = std::string(32, 'e');
    require(channel.app_action(context, action).disposition == addon::Session_chat_disposition::UNAVAILABLE && actions == 1,
        "reset retires new widget action authority");
    require(channel.app_action(context, addon::Session_chat_app_action_request{
        stream, std::string(32, 'd'), widget.message_id, widget.id, widget.widget->id,
        widget.tool_call_id, resource.id, resource.version, "native-tool", addon::Json_value::object()}).disposition == addon::Session_chat_disposition::ACCEPTED,
        "reset preserves the old action's exact retained outcome");
}

void an_answer_can_be_ended()
{
    Context context;
    unsigned ended = 0;
    addon::Session_chat_channel::Handlers handlers;
    handlers.interrupt = [&](addon::Invocation_context&, const addon::Session_chat_interrupt_request&) {
        ++ended;
        return addon::Session_chat_mutation_result{addon::Session_chat_disposition::ACCEPTED, {}, {}};
    };
    addon::Session_chat_channel channel(stream, std::move(handlers));
    channel.set_input_available(false, "native_turn_busy");
    const addon::Session_chat_interrupt_request request{stream, std::string(32, 'b')};
    const auto carried = addon::decode_session_chat_interrupt_request(
        addon::encode_session_chat_interrupt_request(request), nullptr);
    require(carried && carried->stream_id == request.stream_id && carried->operation_id == request.operation_id,
        "an interruption names its stream and its operation");
    for (unsigned times = 0; times < 2; ++times) {
        require(channel.interrupt(context, request).disposition == addon::Session_chat_disposition::ACCEPTED && ended == 1,
            "an answer can be ended while the program takes no message, and a repeated request does not end the next one");
    }
    addon::Session_chat_channel without(stream);
    require(without.interrupt(context, request).disposition == addon::Session_chat_disposition::UNAVAILABLE,
        "a program without a way to end an answer goes on");
}

void history_completion_and_resource_lifetime()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    channel.set_features({{"resources", true, {}}});
    addon::Contract_failure failure;
    const auto first = channel.observe(context, {stream, {}}, &failure);
    require(first && !first->more && !first->history_complete,
        "empty current delta backlog is not native initial history completion");
    channel.set_history_state(true, addon::Session_chat_history_coverage::RETAINED_WINDOW);
    const auto completed = channel.observe(context, {stream, first->cursor}, &failure);
    require(completed && completed->changes.empty() && completed->history_complete &&
        completed->history_coverage == addon::Session_chat_history_coverage::RETAINED_WINDOW,
        "native truncated-history completion is distinct from full-history coverage");
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future();
    addon::Session_chat_resource resource{"lazy", "immutable", "text/plain", 1};
    require(channel.add_resource(resource, [&](addon::Invocation_context&, std::uint64_t, std::uint32_t) {
        entered.set_value();
        released.wait();
        return std::optional<std::string>("x");
    }), "bounded immutable resource reader is admitted");
    auto reading = std::async(std::launch::async, [&] {
        return channel.read_resource(context, {stream, resource.id, resource.version, 0, 1});
    });
    require(entered.get_future().wait_for(1s) == std::future_status::ready, "native resource acquisition started");
    channel.reset();
    release.set_value();
    require(!reading.get().available, "resource reply cannot outlive the authority that admitted its read");
}

// A long conversation can have many screenshots.
void a_conversation_has_any_number_of_attachments()
{
    addon::Session_chat_channel channel(stream);
    const auto reader = [](addon::Invocation_context&, std::uint64_t, std::uint32_t) { return std::optional<std::string>(); };
    for (unsigned number = 0; number != 1000; ++number) {
        require(channel.add_resource({"picture-" + std::to_string(number), "one", "image/png",
            addon::k_max_session_chat_resource_bytes}, reader), "earlier attachments ended a view");
    }
}

void idle_window()
{
    Context context;
    addon::Session_chat_channel channel(stream);
    unsigned native_reads = 0;
    channel.set_refresh_handler([&] { ++native_reads; });
    std::vector<Record> seen;
    const auto cursor = drain(channel, context, seen);
    addon::Contract_failure failure;
    const auto begin = std::chrono::steady_clock::now();
    const auto result = channel.observe(context, {stream, cursor}, &failure);
    require(result && result->changes.empty() && result->cursor == cursor && !result->more,
        "an idle watch expiry must return an empty batch with the same cursor");
    require(native_reads == 0 && std::chrono::steady_clock::now() - begin >= 59s,
        "the full native event window must expire without any native acquisition");
    channel.replace_records({record("after-timeout", "new event")});
    drain(channel, context, seen, cursor);
    require(seen.size() == 1, "empty expiry is not replay state and cannot hide later events");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc == 2 && std::string(argv[1]) == "--idle-window") idle_window();
        else {
            contracts();
            private_authority_is_redacted();
            pagination_and_reconciliation();
            coalescing_preserves_unacknowledged_page();
            a_block_that_returned_between_two_pages_arrives();
            a_reader_follows_every_kind_of_change();
            a_conversation_of_any_length_arrives();
            native_events_and_cancellation();
            submission_admission();
            conflicting_response_retry_preserves_original_claim();
            rich_requests_resources_and_actions();
            an_answer_can_be_ended();
            history_completion_and_resource_lifetime();
            a_conversation_has_any_number_of_attachments();
        }
        std::cout << "PASS session-chat contract/channel" << std::endl;
        return 0;
    }
    catch (const std::exception& error) {
        std::cerr << "FAIL session-chat: " << error.what() << std::endl;
        return 1;
    }
}
