#pragma once

#include "logonomic_cli_addon/adapter_runtime.h"
#include "logonomic_cli_addon/session_chat.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace logonomic::cli_addon {

/// One immutable selected native conversation. Providers acquire native events;
/// this channel owns publication in bounded pages, resources and mutation replay.
/// A conversation is as long as its provider's: what the pages do not hold yet
/// waits here.
class Session_chat_channel
{
public:
    using Submit_handler = std::function<Session_chat_mutation_result(
        Invocation_context&, const Session_chat_submit_request&)>;
    using Respond_handler = std::function<Session_chat_mutation_result(
        Invocation_context&, const Session_chat_respond_request&)>;
    using App_action_handler = std::function<Session_chat_mutation_result(
        Invocation_context&, const Session_chat_app_action_request&)>;
    using Interrupt_handler = std::function<Session_chat_mutation_result(
        Invocation_context&, const Session_chat_interrupt_request&)>;
    using Resource_reader = std::function<std::optional<std::string>(
        Invocation_context&, std::uint64_t offset, std::uint32_t max_bytes)>;
    using Refresh_handler = std::function<void()>;

    struct Handlers
    {
        Submit_handler submit = {};
        Respond_handler respond = {};
        App_action_handler app_action = {};
        Interrupt_handler interrupt = {};
    };

    explicit Session_chat_channel(std::string stream_id);
    Session_chat_channel(std::string stream_id, Handlers handlers);
    ~Session_chat_channel();
    Session_chat_channel(const Session_chat_channel&) = delete;
    Session_chat_channel& operator=(const Session_chat_channel&) = delete;

    const std::string& stream_id() const;
    bool closed() const;

    /// Only terminal failure ends authority; cancellation and cursor errors do not.
    std::optional<std::string> unavailable_reason() const;

    bool replace_records(std::vector<Session_chat_record> records,
        Contract_failure* out_failure = nullptr);

    /// The same for a source that knows what has changed: upserts with their
    /// complete text, appended text and removals, in their order.
    bool change_records(std::vector<Session_chat_change> changes,
        Contract_failure* out_failure = nullptr);
    bool replace_requests(std::vector<Session_chat_pending_request> requests,
        Contract_failure* out_failure = nullptr);
    void set_features(std::vector<Session_chat_feature> features);
    void set_input_available(bool available, std::string reason = {});
    /// For a stream whose open request asked for the program's activity.
    void set_working(bool working);
    void set_history_state(bool complete, Session_chat_history_coverage coverage);

    /// Reset retires all request, widget and resource authority. Register the new
    /// immutable resources and publish the new records after this call.
    void reset();

    /// Reusing an ID in one stream is rejected; providers give each immutable
    /// revision a fresh ID.
    bool add_resource(Session_chat_resource resource, std::string bytes,
        Contract_failure* out_failure = nullptr);
    bool add_resource(Session_chat_resource resource, Resource_reader reader,
        Contract_failure* out_failure = nullptr);
    Session_chat_read_resource_result read_resource(Invocation_context& context,
        const Session_chat_read_resource_request& request);

    /// Deferred acquisition runs only after a native event, never on a timeout.
    void set_refresh_handler(Refresh_handler refresh);
    void notify_source_changed();
    void invalidate(std::string reason = "session_chat_resync_required");

    /// One outstanding acknowledged page; repeated cursors replay that page.
    std::optional<Session_chat_batch> observe(Invocation_context& context,
        const Session_chat_observe_request& request, Contract_failure* out_failure);

    /// All mutations share one bounded ID/digest ledger. In-flight duplicates
    /// return uncertain; close preserves outcomes admitted under the old identity.
    Session_chat_mutation_result submit(Invocation_context& context,
        const Session_chat_submit_request& request);
    Session_chat_mutation_result respond(Invocation_context& context,
        const Session_chat_respond_request& request);
    Session_chat_mutation_result app_action(Invocation_context& context,
        const Session_chat_app_action_request& request);
    Session_chat_mutation_result interrupt(Invocation_context& context,
        const Session_chat_interrupt_request& request);

    /// Serialize a handler's first native write with every authority retirement,
    /// including observe-side failure. The write must be nonblocking and must not
    /// re-enter this channel. Once bytes are written, finish that original exchange
    /// independently so its native receipt keeps its meaning after retirement.
    bool dispatch_if_current(const std::string& operation_id, const std::function<bool()>& write);

    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace logonomic::cli_addon
