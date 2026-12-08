#include "logonomic_cli_addon/session_chat_channel.h"
#include "logonomic_cli_addon/launch_preparation.h"
#include "logonomic_cli_addon/session_contracts.h"
#include "logonomic_cli_addon/transcript.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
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
    result.role = "assistant";
    result.phase = addon::Session_chat_phase::FINAL;
    result.text = std::move(text);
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
        return;
    }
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
    for (unsigned page = 0; page != 2048; ++page) {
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
    future_offer.set("version", addon::Json_value(2));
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
    auto open = addon::encode_session_chat_open_request({target(), stream});
    require(addon::decode_session_chat_open_request(open, &failure).has_value(), "complete exact target must decode");
    open.find("correlation")->set("transition_nonce", addon::Json_value("native-thread"));
    require(!addon::decode_session_chat_open_request(open, &failure), "native id is not a transition nonce");
    auto observe = addon::encode_session_chat_observe_request({stream, {}});
    observe.set("limit", addon::Json_value(17));
    require(!addon::decode_session_chat_observe_request(observe, &failure), "wire pages are bounded to sixteen changes");
    observe = addon::encode_session_chat_observe_request({stream, {}});
    observe.set("window_ms", addon::Json_value(100));
    require(!addon::decode_session_chat_observe_request(observe, &failure), "the live contract cannot be converted into short polling windows");
    auto submit = addon::encode_session_chat_submit_request({stream, std::string(32, 'b'), std::string(49153, 'x')});
    require(!addon::decode_session_chat_submit_request(submit, &failure), "human input has its independent 48KiB limit");
    submit = addon::encode_session_chat_submit_request({stream, std::string(32, 'b'), std::string("a\0b", 3)});
    require(!addon::decode_session_chat_submit_request(submit, &failure), "human input cannot contain NUL");
    for (auto disposition : {addon::Session_chat_disposition::ACCEPTED, addon::Session_chat_disposition::REJECTED,
            addon::Session_chat_disposition::UNAVAILABLE, addon::Session_chat_disposition::UNCERTAIN})
    {
        addon::Session_chat_submit_result result{disposition, disposition == addon::Session_chat_disposition::ACCEPTED ? "" : "native_state_changed", {}};
        require(addon::decode_session_chat_submit_result(addon::encode_session_chat_submit_result(result), &failure).has_value(),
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
    invocation.set("payload", addon::encode_session_chat_open_request({bound, stream}));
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
    require(channel.replace_records({}, true), "empty native branch replacement is valid");
    cursor = drain(channel, context, seen, cursor);
    require(seen.empty(), "explicit native reset clears all previous rows");
    channel.set_input_available(false, "approval_pending");
    addon::Contract_failure failure;
    auto readiness = channel.observe(context, {stream, cursor}, &failure);
    require(readiness && readiness->changes.empty() && readiness->cursor == cursor && !readiness->input_available,
        "readiness-only event changes no transcript cursor or record");
    channel.set_input_available(true);
    auto next = channel.observe(context, {stream, cursor}, &failure);
    require(next && next->changes.empty() && next->input_available,
        "empty response cannot become a replay page that hides later readiness");
    channel.replace_records({record("new", "event after empty page")});
    cursor = drain(channel, context, seen, cursor);
    require(seen.size() == 1, "same cursor after an empty response observes subsequent transcript data");
    auto wrong = channel.observe(context, {std::string(32, 'd'), cursor}, &failure);
    require(!wrong, "a different stream cannot use this channel's cursor");
    channel.replace_records({record("oversize", std::string(addon::k_max_session_chat_retained_bytes + 1, 'x'))});
    require(!channel.observe(context, {stream, cursor}, &failure) && failure.reason_code == "session_chat_resync_required",
        "finite retained-state exhaustion must explicitly require resync");
}

void coalescing_preserves_unacknowledged_page()
{
    Context context;
    addon::Session_chat_channel channel(stream);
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

void coalesced_revisions_cannot_exceed_the_exposed_state_bound()
{
    Context context;
    unsigned dispatched = 0;
    addon::Session_chat_channel channel(stream, [&](addon::Invocation_context&, const addon::Session_chat_submit_request&) {
        ++dispatched;
        return addon::Session_chat_submit_result{addon::Session_chat_disposition::ACCEPTED, {}, {}};
    });
    channel.set_input_available(true);
    addon::Contract_failure failure;
    std::vector<Record> desired;
    for (unsigned index = 0; index != 10; ++index) {
        desired.push_back(record("record-" + std::to_string(index), {}));
    }
    require(channel.replace_records(desired), "initial empty native records are valid");
    std::vector<Record> seen;
    auto cursor = drain(channel, context, seen);
    constexpr std::size_t body_bytes = 1024 * 1024;
    bool resync_required = false;
    // Every native snapshot contains only one MiB. Before the later shrink
    // deltas are exposed, a new native revision grows the preceding record.
    // This public-wire oracle must not accumulate an unbounded old projection.
    for (int index = 9; index >= 0 && !resync_required; --index) {
        for (auto& value : desired) value.text.clear();
        desired[index].text.assign(body_bytes, static_cast<char>('a' + index));
        require(channel.replace_records(desired, false, &failure), "each one-MiB native snapshot remains within its own bound");
        for (unsigned page = 0; page != 128 && seen[index].text.size() != body_bytes; ++page) {
            const addon::Session_chat_observe_request request{stream, cursor, 1};
            const auto batch = channel.observe(context, request, &failure);
            if (!batch) {
                require(failure.reason_code == "session_chat_resync_required", "exposed-state exhaustion must report explicit resync");
                resync_required = true;
                break;
            }
            const auto replay = channel.observe(context, request, &failure);
            require(replay && addon::serialize_json(addon::encode_session_chat_batch(*replay)) ==
                addon::serialize_json(addon::encode_session_chat_batch(*batch)),
                "retained-state accounting cannot charge a replay twice or rewrite its page");
            for (const auto& change : batch->changes) apply(seen, change);
            std::size_t exposed_bytes = 0;
            for (const auto& value : seen) {
                exposed_bytes += value.id.size() + value.role.size() + value.label.size() + value.text.size();
            }
            require(exposed_bytes <= addon::k_max_session_chat_retained_bytes,
                "every exposed intermediate state must fit the text and string-metadata bound");
            cursor = batch->cursor;
        }
        require(resync_required || seen[index].text.size() == body_bytes, "bounded pages must make progress or explicitly require resync");
    }
    require(resync_required, "coalesced partial projections must stop before growing beyond the retained-state bound");
    require(channel.submit(context, {stream, std::string(32, 'b'), "Continue."}).disposition ==
        addon::Session_chat_disposition::UNAVAILABLE && dispatched == 0,
        "a stream requiring resync cannot dispatch new human input");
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
    addon::Session_chat_channel channel(stream, [&](addon::Invocation_context&, const addon::Session_chat_submit_request& request) {
        ++dispatched;
        return addon::Session_chat_submit_result{request.text == "uncertain" ? addon::Session_chat_disposition::UNCERTAIN :
            addon::Session_chat_disposition::ACCEPTED, request.text == "uncertain" ? "native_receipt_lost" : "", {}};
    });
    channel.set_input_available(true);
    addon::Session_chat_submit_request request{stream, std::string(32, 'b'), "accepted"};
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED, "native acceptance must reach the caller");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED && dispatched == 1,
        "accepted request id must never cause a second native dispatch");
    request.text = "different";
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::REJECTED && dispatched == 1,
        "conflicting reuse of a message id is rejected before native dispatch");
    request = {stream, std::string(32, 'c'), "uncertain"};
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNCERTAIN, "lost native receipt must remain uncertain");
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNCERTAIN && dispatched == 2,
        "uncertain input must never be automatically or implicitly resubmitted");
    for (unsigned i = 2; i != addon::k_max_session_chat_message_ids; ++i) {
        request = {stream, addon::random_nonce_hex(), "accepted"};
        require(channel.submit(context, request).disposition == addon::Session_chat_disposition::ACCEPTED, "finite ledger admits its documented number of ids");
    }
    request = {stream, addon::random_nonce_hex(), "accepted"};
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNAVAILABLE &&
        dispatched == addon::k_max_session_chat_message_ids, "ledger exhaustion refuses new input before native dispatch");
    channel.close();
    require(channel.submit(context, request).disposition == addon::Session_chat_disposition::UNAVAILABLE,
        "a closed stream cannot regain submission authority");

    std::promise<void> started;
    std::promise<void> finish;
    auto finished = finish.get_future();
    addon::Session_chat_channel inflight(stream, [&](addon::Invocation_context&, const addon::Session_chat_submit_request&) {
        started.set_value();
        finished.wait();
        return addon::Session_chat_submit_result{addon::Session_chat_disposition::ACCEPTED, "", {}};
    });
    inflight.set_input_available(true);
    auto send = std::async(std::launch::async, [&] { return inflight.submit(context, request); });
    require(started.get_future().wait_for(1s) == std::future_status::ready, "native dispatch started");
    inflight.close();
    finish.set_value();
    require(send.get().disposition == addon::Session_chat_disposition::ACCEPTED,
        "closing observation cannot revoke or rewrite an already dispatched input outcome");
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
            coalesced_revisions_cannot_exceed_the_exposed_state_bound();
            native_events_and_cancellation();
            submission_admission();
        }
        std::cout << "PASS session-chat contract/channel" << std::endl;
        return 0;
    }
    catch (const std::exception& error) {
        std::cerr << "FAIL session-chat: " << error.what() << std::endl;
        return 1;
    }
}
