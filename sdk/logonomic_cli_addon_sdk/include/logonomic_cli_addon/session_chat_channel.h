#pragma once

#include "logonomic_cli_addon/adapter_runtime.h"
#include "logonomic_cli_addon/session_chat.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace logonomic::cli_addon {

struct Conversation_message;

/// Reuses a provider's normalized native message, never an exported document.
std::vector<Session_chat_record> session_chat_records(
    std::string_view message_id, const Conversation_message& message);

inline constexpr std::size_t k_max_session_chat_retained_bytes = 8 * 1024 * 1024;
inline constexpr std::size_t k_max_session_chat_retained_records = 16384;

/// One exact native activation. This class has no native path, export operation
/// or timer-driven read. Providers arm their source before the first capture,
/// then publish complete canonical records or notify an actual source event.
class Session_chat_channel
{
public:
    using Submit_handler = std::function<Session_chat_submit_result(
        Invocation_context&, const Session_chat_submit_request&)>;
    using Refresh_handler = std::function<void()>;

    explicit Session_chat_channel(std::string stream_id, Submit_handler submit = {});
    ~Session_chat_channel();
    Session_chat_channel(const Session_chat_channel&) = delete;
    Session_chat_channel& operator=(const Session_chat_channel&) = delete;

    const std::string& stream_id() const;
    bool closed() const;

    /// Coalesces unseen native state. false means invalid native records or a
    /// finite state boundary was exceeded; observes report explicit resync.
    bool replace_records(std::vector<Session_chat_record> records, bool reset = false,
        Contract_failure* out_failure = nullptr);
    void set_input_available(bool available, std::string reason = {});

    /// Optional deferred acquisition: event callbacks only wake; observe calls
    /// the provider refresh handler after an actual event, never on a timeout.
    /// A notification during acquisition remains pending for another capture.
    void set_refresh_handler(Refresh_handler refresh);
    void notify_source_changed();
    void invalidate(std::string reason = "session_chat_resync_required");

    /// Only one active observe. A repeated unacknowledged input cursor replays
    /// the same nonempty page. Empty responses never establish replay state.
    /// Cancellation ends this window only; it does not close the channel.
    std::optional<Session_chat_batch> observe(Invocation_context& context,
        const Session_chat_observe_request& request, Contract_failure* out_failure);

    /// At most one native dispatch per message id. The finite ledger refuses
    /// new ids before dispatch when full. close does not rewrite an in-flight
    /// submission's final outcome; the provider owns dispatch uncertainty.
    Session_chat_submit_result submit(Invocation_context& context,
        const Session_chat_submit_request& request);

    /// Wakes observes; future submit calls are unavailable. The provider also
    /// removes this stream from its registry and releases native interests.
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace logonomic::cli_addon
