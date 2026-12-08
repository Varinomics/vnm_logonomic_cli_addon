#include "logonomic_cli_addon/session_chat_channel.h"

#include "logonomic_cli_addon/sha256.h"
#include "logonomic_cli_addon/conversation_export.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace logonomic::cli_addon {
namespace {

void set_failure(Contract_failure* failure, const char* reason, const char* detail)
{
    if (failure) *failure = {reason, detail};
}

std::size_t utf8_prefix(std::string_view text, std::size_t maximum)
{
    std::size_t size = std::min(maximum, text.size());
    if (size == text.size()) return size;
    while (size && (static_cast<unsigned char>(text[size]) & 0xc0) == 0x80) --size;
    return size;
}

bool same_metadata(const Session_chat_record& a, const Session_chat_record& b)
{
    return a.id == b.id && a.role == b.role && a.phase == b.phase && a.kind == b.kind && a.label == b.label;
}

using Records = std::vector<Session_chat_record>;

std::size_t record_data_bytes(const Session_chat_record& record)
{
    return record.id.size() + record.role.size() + record.label.size() + record.text.size();
}

bool apply_change(Records& records, std::size_t& retained_bytes, const Session_chat_change& change)
{
    if (change.kind == Session_chat_change_kind::RESET) {
        records.clear();
        retained_bytes = 0;
        return true;
    }
    const auto& id = change.kind == Session_chat_change_kind::UPSERT ? change.record.id : change.id;
    auto found = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == id; });
    if (change.kind == Session_chat_change_kind::APPEND_TEXT) {
        if (found == records.end() || change.text.size() > k_max_session_chat_retained_bytes - retained_bytes) return false;
        found->text += change.text;
        retained_bytes += change.text.size();
        return true;
    }
    const auto replaced_bytes = found == records.end() ? 0 : record_data_bytes(*found);
    const auto remaining_bytes = retained_bytes - replaced_bytes;
    if (change.kind == Session_chat_change_kind::UPSERT &&
        ((found == records.end() && records.size() >= k_max_session_chat_retained_records) ||
            record_data_bytes(change.record) > k_max_session_chat_retained_bytes - remaining_bytes))
    {
        return false;
    }
    if (found != records.end()) records.erase(found);
    retained_bytes = remaining_bytes;
    if (change.kind == Session_chat_change_kind::REMOVE) return true;
    auto insertion = records.begin();
    if (!change.after_id.empty()) {
        insertion = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == change.after_id; });
        if (insertion != records.end()) ++insertion;
    }
    records.insert(insertion, change.record);
    retained_bytes += record_data_bytes(change.record);
    return true;
}

std::optional<Session_chat_change> next_change(const Records& shown, const Records& desired, bool reset)
{
    if (reset) return Session_chat_change{};
    std::unordered_set<std::string_view> desired_ids;
    desired_ids.reserve(desired.size());
    for (const auto& record : desired) desired_ids.insert(record.id);
    for (const auto& record : shown) {
        if (!desired_ids.contains(record.id)) {
            Session_chat_change change;
            change.kind = Session_chat_change_kind::REMOVE;
            change.id = record.id;
            return change;
        }
    }
    for (std::size_t i = 0; i != desired.size(); ++i) {
        const auto& record = desired[i];
        if (i < shown.size() && shown[i] == record) continue;
        Session_chat_change change;
        if (i < shown.size() && same_metadata(shown[i], record) && record.text.starts_with(shown[i].text)) {
            change.kind = Session_chat_change_kind::APPEND_TEXT;
            change.id = record.id;
            const std::string_view tail(record.text.data() + shown[i].text.size(), record.text.size() - shown[i].text.size());
            change.text = tail.substr(0, utf8_prefix(tail, k_max_session_chat_text_chunk_bytes));
        }
        else {
            change.kind = Session_chat_change_kind::UPSERT;
            change.record = record;
            change.record.text.resize(utf8_prefix(record.text, k_max_session_chat_text_chunk_bytes));
            if (i) change.after_id = desired[i - 1].id;
        }
        return change;
    }
    return std::nullopt;
}

bool valid_records(const Records& records, Contract_failure* failure)
{
    if (records.size() > k_max_session_chat_retained_records) {
        set_failure(failure, "session_chat_resync_required", "native record count exceeds the retained channel bound");
        return false;
    }
    std::unordered_set<std::string_view> ids;
    std::size_t bytes = 0;
    for (const auto& record : records) {
        bytes += record_data_bytes(record);
        if (bytes > k_max_session_chat_retained_bytes) {
            set_failure(failure, "session_chat_resync_required", "native transcript exceeds the retained channel bound");
            return false;
        }
        auto metadata = record;
        metadata.text.clear();
        if (!decode_session_chat_record(encode_session_chat_record(metadata), failure) ||
            !is_valid_utf8(record.text) || record.text.find('\0') != std::string::npos || !ids.insert(record.id).second)
        {
            set_failure(failure, "session_chat_resync_required", "native transcript has invalid or duplicate records");
            return false;
        }
    }
    return true;
}

Session_chat_submit_result unavailable(const char* reason)
{
    return {Session_chat_disposition::UNAVAILABLE, reason, std::nullopt};
}

} // namespace

struct Session_chat_channel::Impl
{
    struct Submission
    {
        Sha256_digest digest;
        std::optional<Session_chat_submit_result> result;
    };
    explicit Impl(std::string id, Submit_handler handler) : stream_id(std::move(id)), submit_handler(std::move(handler)) {}
    std::string stream_id;
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool closed = false;
    bool observing = false;
    bool reset_pending = true;
    bool resync_required = false;
    std::string failure_reason = "session_chat_resync_required";
    bool source_changed = false;
    bool input_available = false;
    std::string input_reason = "native_input_unavailable";
    std::uint64_t readiness_revision = 0;
    std::uint64_t reported_readiness = 0;
    std::uint64_t next_cursor = 0;
    std::string cursor;
    std::string pending_input_cursor;
    std::optional<Session_chat_batch> pending;
    Records desired;
    Records shown;
    std::size_t shown_bytes = 0;
    Submit_handler submit_handler;
    Refresh_handler refresh_handler;
    std::unordered_map<std::string, Submission> submissions;
};

std::vector<Session_chat_record> session_chat_records(std::string_view message_id, const Conversation_message& message)
{
    std::vector<Session_chat_record> result;
    result.reserve(message.content.size());
    const std::string prefix = message_id.size() > 220 ? to_hex(Sha256::digest(message_id)) : std::string(message_id);
    for (std::size_t index = 0; index != message.content.size(); ++index) {
        const auto& block = message.content[index];
        Session_chat_record record;
        record.id = prefix + ":" + std::to_string(index);
        record.role = message.role;
        record.phase = message.phase == Conversation_message_phase::FINAL ? Session_chat_phase::FINAL :
            message.phase == Conversation_message_phase::COMMENTARY ? Session_chat_phase::COMMENTARY : Session_chat_phase::UNKNOWN;
        switch (block.kind) {
            case Conversation_block_kind::TEXT: record.kind = Session_chat_record_kind::TEXT; break;
            case Conversation_block_kind::TOOL_CALL: record.kind = Session_chat_record_kind::TOOL_CALL; break;
            case Conversation_block_kind::TOOL_RESULT: record.kind = Session_chat_record_kind::TOOL_RESULT; break;
            case Conversation_block_kind::ATTACHMENT: record.kind = Session_chat_record_kind::ATTACHMENT; break;
        }
        if (record.kind == Session_chat_record_kind::TEXT && message.role == "reasoning") record.kind = Session_chat_record_kind::REASONING;
        record.label = block.label;
        record.text = block.text;
        result.push_back(std::move(record));
    }
    return result;
}

Session_chat_channel::Session_chat_channel(std::string stream_id, Submit_handler submit)
    : m_impl(std::make_unique<Impl>(std::move(stream_id), std::move(submit)))
{
    if (!is_valid_generation_nonce_hex(m_impl->stream_id)) throw std::invalid_argument("invalid session chat stream identity");
}
Session_chat_channel::~Session_chat_channel() = default;
const std::string& Session_chat_channel::stream_id() const { return m_impl->stream_id; }
bool Session_chat_channel::closed() const
{
    const std::lock_guard lock(m_impl->mutex);
    return m_impl->closed;
}
bool Session_chat_channel::replace_records(std::vector<Session_chat_record> records, bool reset, Contract_failure* failure)
{
    const bool valid = valid_records(records, failure);
    const std::lock_guard lock(m_impl->mutex);
    if (m_impl->closed) {
        set_failure(failure, "session_chat_closed", "the native chat activation is closed");
        return false;
    }
    if (!valid) {
        m_impl->resync_required = true;
        m_impl->changed.notify_all();
        return false;
    }
    if (reset || m_impl->desired != records) {
        m_impl->desired = std::move(records);
        m_impl->reset_pending |= reset;
        m_impl->changed.notify_all();
    }
    return true;
}
void Session_chat_channel::set_input_available(bool available, std::string reason)
{
    if (!available && !is_valid_reason_code(reason)) reason = "native_input_unavailable";
    if (available) reason.clear();
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && (m_impl->input_available != available || m_impl->input_reason != reason)) {
        m_impl->input_available = available;
        m_impl->input_reason = std::move(reason);
        ++m_impl->readiness_revision;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::set_refresh_handler(Refresh_handler refresh)
{
    const std::lock_guard lock(m_impl->mutex);
    m_impl->refresh_handler = std::move(refresh);
}
void Session_chat_channel::notify_source_changed()
{
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed) {
        m_impl->source_changed = true;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::invalidate(std::string reason)
{
    const std::lock_guard lock(m_impl->mutex);
    m_impl->resync_required = true;
    m_impl->failure_reason = is_valid_reason_code(reason) ? std::move(reason) : "session_chat_resync_required";
    m_impl->changed.notify_all();
}
void Session_chat_channel::close()
{
    const std::lock_guard lock(m_impl->mutex);
    m_impl->closed = true;
    m_impl->desired.clear();
    m_impl->shown.clear();
    m_impl->shown_bytes = 0;
    m_impl->pending.reset();
    m_impl->refresh_handler = {};
    m_impl->changed.notify_all();
}

std::optional<Session_chat_batch> Session_chat_channel::observe(Invocation_context& context,
    const Session_chat_observe_request& request, Contract_failure* failure)
{
    if (!decode_session_chat_observe_request(encode_session_chat_observe_request(request), failure)) return std::nullopt;
    auto& state = *m_impl;
    std::unique_lock lock(state.mutex);
    if (request.stream_id != state.stream_id || state.closed) {
        set_failure(failure, "session_chat_closed", "the native chat activation is closed or different");
        return std::nullopt;
    }
    if (state.observing) {
        set_failure(failure, "session_chat_observe_active", "only one observe may be active for a stream");
        return std::nullopt;
    }
    state.observing = true;
    struct Observe_guard
    {
        Impl& state;
        std::unique_lock<std::mutex>& lock;
        ~Observe_guard()
        {
            if (!lock.owns_lock()) lock.lock();
            state.observing = false;
            state.changed.notify_all();
        }
    } guard{state, lock};
    if (state.pending) {
        if (request.cursor == state.pending_input_cursor) return state.pending;
        if (request.cursor != state.pending->cursor) {
            set_failure(failure, "session_chat_cursor_invalid", "cursor does not acknowledge the outstanding page");
            return std::nullopt;
        }
        state.pending.reset();
    }
    if (request.cursor != state.cursor) {
        set_failure(failure, "session_chat_cursor_invalid", "cursor belongs to a different stream or page");
        return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(request.window_ms);
    while (true) {
        if (context.cancel_requested()) {
            set_failure(failure, "session_chat_cancelled", "the observe window was cancelled");
            return std::nullopt;
        }
        if (state.closed) {
            set_failure(failure, "session_chat_closed", "the native chat activation is closed");
            return std::nullopt;
        }
        if (state.resync_required) {
            set_failure(failure, state.failure_reason.c_str(), "native chat state requires a fresh subscription");
            return std::nullopt;
        }
        if (state.source_changed && state.refresh_handler) {
            state.source_changed = false;
            auto refresh = state.refresh_handler;
            lock.unlock();
            try {
                refresh();
            }
            catch (...) {
                lock.lock();
                state.resync_required = true;
                throw;
            }
            lock.lock();
            continue;
        }
        Session_chat_batch batch;
        batch.cursor = state.cursor;
        batch.input_available = state.input_available;
        batch.input_reason = state.input_reason;
        if (next_change(state.shown, state.desired, state.reset_pending)) {
            batch.cursor = state.stream_id + ":" + std::to_string(++state.next_cursor);
            while (batch.changes.size() < request.limit) {
                auto change = next_change(state.shown, state.desired, state.reset_pending);
                if (!change) break;
                batch.changes.push_back(std::move(*change));
                auto& last = batch.changes.back();
                auto& text = last.kind == Session_chat_change_kind::UPSERT ? last.record.text : last.text;
                while (serialize_json(encode_session_chat_batch(batch)).size() > k_max_session_chat_batch_bytes && !text.empty()) {
                    text.resize(utf8_prefix(text, text.size() / 2));
                }
                if (serialize_json(encode_session_chat_batch(batch)).size() > k_max_session_chat_batch_bytes ||
                    (last.kind == Session_chat_change_kind::APPEND_TEXT && text.empty()))
                {
                    batch.changes.pop_back();
                    break;
                }
                // Coalesced native revisions can grow earlier records before
                // later exposed bodies shrink. Bound every intermediate state,
                // before either retaining or publishing the next change.
                if (!apply_change(state.shown, state.shown_bytes, last)) {
                    state.resync_required = true;
                    set_failure(failure, "session_chat_resync_required", "exposed transcript exceeds the retained channel bound");
                    return std::nullopt;
                }
                if (last.kind == Session_chat_change_kind::RESET) state.reset_pending = false;
            }
            if (batch.changes.empty()) {
                state.resync_required = true;
                set_failure(failure, "session_chat_resync_required", "a native record cannot fit the bounded wire page");
                return std::nullopt;
            }
            batch.more = next_change(state.shown, state.desired, state.reset_pending).has_value();
            state.pending_input_cursor = request.cursor;
            state.cursor = batch.cursor;
            state.pending = batch;
            state.reported_readiness = state.readiness_revision;
            return batch;
        }
        if (state.readiness_revision != state.reported_readiness || std::chrono::steady_clock::now() >= deadline) {
            state.reported_readiness = state.readiness_revision;
            return batch;
        }
        // Invocation_context exposes cancellation as a predicate. This short
        // wait bounds cancellation latency only: no native acquisition happens
        // here, and expiry cannot invoke refresh or advance a transcript cursor.
        state.changed.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
    }
}

Session_chat_submit_result Session_chat_channel::submit(Invocation_context& context,
    const Session_chat_submit_request& request)
{
    Contract_failure failure;
    if (!decode_session_chat_submit_request(encode_session_chat_submit_request(request), &failure)) {
        return {Session_chat_disposition::REJECTED, "invalid_chat_submission", std::nullopt};
    }
    auto& state = *m_impl;
    const auto digest = Sha256::digest(request.text);
    Submit_handler handler;
    {
        const std::lock_guard lock(state.mutex);
        if (state.closed || request.stream_id != state.stream_id) return unavailable("session_chat_closed");
        if (state.resync_required) return unavailable("session_chat_resync_required");
        const auto existing = state.submissions.find(request.message_id);
        if (existing != state.submissions.end()) {
            if (existing->second.digest != digest) return {Session_chat_disposition::REJECTED, "message_id_conflict", std::nullopt};
            return existing->second.result.value_or(Session_chat_submit_result{
                Session_chat_disposition::UNCERTAIN, "submission_in_progress", std::nullopt});
        }
        if (!state.submit_handler || !state.input_available) return unavailable("native_input_unavailable");
        if (state.submissions.size() >= k_max_session_chat_message_ids) return unavailable("session_chat_ledger_full");
        if (context.cancel_requested()) return {Session_chat_disposition::REJECTED, "submission_cancelled", std::nullopt};
        state.submissions.emplace(request.message_id, Impl::Submission{digest, std::nullopt});
        handler = state.submit_handler;
    }
    Session_chat_submit_result result;
    try {
        result = handler(context, request);
        if (!decode_session_chat_submit_result(encode_session_chat_submit_result(result), &failure)) {
            result = {Session_chat_disposition::UNCERTAIN, "invalid_native_submission_result", std::nullopt};
        }
    }
    catch (...) {
        result = {Session_chat_disposition::UNCERTAIN, "native_submission_interrupted", std::nullopt};
    }
    {
        const std::lock_guard lock(state.mutex);
        state.submissions.at(request.message_id).result = result;
    }
    return result;
}

} // namespace logonomic::cli_addon
