#include "logonomic_cli_addon/session_chat_channel.h"

#include "logonomic_cli_addon/sha256.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace logonomic::cli_addon {
namespace {

void set_failure(Contract_failure* failure, const char* reason, const char* detail)
{
    if (failure) {
        *failure = {reason, detail};
    }
}

std::size_t utf8_prefix(std::string_view text, std::size_t maximum)
{
    std::size_t size = std::min(maximum, text.size());
    if (size == text.size()) {
        return size;
    }
    while (size && (static_cast<unsigned char>(text[size]) & 0xc0) == 0x80) {
        --size;
    }
    return size;
}

bool same_metadata(const Session_chat_record& a, const Session_chat_record& b)
{
    return a.id == b.id && a.message_id == b.message_id && a.turn_id == b.turn_id &&
        a.role == b.role && a.phase == b.phase && a.kind == b.kind && a.state == b.state &&
        a.label == b.label && a.tool_call_id == b.tool_call_id && a.data == b.data &&
        a.resource == b.resource && a.data_resource == b.data_resource && a.widget == b.widget;
}

using Records = std::vector<Session_chat_record>;
using Requests = std::vector<Session_chat_pending_request>;

Session_chat_record record_metadata(const Session_chat_record& record)
{
    Session_chat_record result;
    result.id = record.id;
    result.message_id = record.message_id;
    result.turn_id = record.turn_id;
    result.role = record.role;
    result.phase = record.phase;
    result.kind = record.kind;
    result.state = record.state;
    result.revision = record.revision;
    result.label = record.label;
    result.tool_call_id = record.tool_call_id;
    result.data = record.data;
    result.resource = record.resource;
    result.data_resource = record.data_resource;
    result.widget = record.widget;
    return result;
}

bool valid_record(const Session_chat_record& record)
{
    return decode_session_chat_record(encode_session_chat_record(record_metadata(record)), nullptr) &&
        is_valid_utf8(record.text) && record.text.find('\0') == std::string::npos;
}

/// The rows of a conversation in their order, and what a reader has of them.
/// Every text is kept once. A change costs what it changes and not what the
/// conversation has grown to.
class Conversation
{
public:
    using Admission = std::function<bool(const Session_chat_record&)>;

    /// Admission is asked about each row that is new or no longer the same.
    explicit Conversation(Admission admission)
    :
        m_admission(std::move(admission))
    {}

    bool replace(Records records);
    bool change(Session_chat_change change);

    /// The ID of a widget names one row. While a source tells its changes one by
    /// one, a widget that moves can stand in two.
    bool widgets_are_distinct() const { return m_widget_rows == m_widgets.size(); }

    const Session_chat_record* find(const std::string& id) const;

    void clear();

    /// The reader starts again without a row.
    void restart_reader();

    /// What the reader needs next. It has it once show() was called with it, or
    /// with the same change and less of its text.
    std::optional<Session_chat_change> next_change();
    void show(const Session_chat_change& change);

private:
    struct Row
    {
        Session_chat_record record;
        std::uint64_t incarnation = 0; // Ends when the source removes the row; its ID can come again.
        std::uint64_t version     = 0; // Ends when anything but the end of the text changes.
    };

    struct Shown_row
    {
        std::string id;
        std::uint64_t incarnation = 0;
        std::uint64_t version     = 0;
        std::size_t text_bytes    = 0;
    };

    std::size_t position_of(const std::string& id) const;
    bool update(Row& row, Session_chat_record record);
    bool insert(std::size_t position, Session_chat_record record);
    void forget(const Row& row);
    void hold_widget(const Session_chat_record& record);
    void release_widget(const Session_chat_record& record);

    Admission m_admission;
    std::vector<Row> m_rows;
    std::unordered_map<std::string, std::uint64_t> m_incarnations;
    std::unordered_map<std::string, std::size_t> m_widgets; // How many rows have the widget with this ID.
    std::size_t m_widget_rows   = 0;
    std::uint64_t m_last_number = 0;

    std::vector<Shown_row> m_shown;
    std::size_t m_kept    = 0; // The source still has all that is shown before this row.
    std::size_t m_settled = 0; // The reader has all rows before this one as they are.
};

std::size_t Conversation::position_of(const std::string& id) const
{
    // An answer grows at the end.
    std::size_t position = m_rows.size();
    while (position && m_rows[position - 1].record.id != id) {
        --position;
    }
    return position ? position - 1 : m_rows.size();
}

const Session_chat_record* Conversation::find(const std::string& id) const
{
    const auto position = position_of(id);
    return position == m_rows.size() ? nullptr : &m_rows[position].record;
}

void Conversation::hold_widget(const Session_chat_record& record)
{
    if (record.widget) {
        ++m_widgets[record.widget->id];
        ++m_widget_rows;
    }
}

void Conversation::release_widget(const Session_chat_record& record)
{
    if (record.widget) {
        const auto held = m_widgets.find(record.widget->id);
        if (!--held->second) {
            m_widgets.erase(held);
        }
        --m_widget_rows;
    }
}

bool Conversation::update(Row& row, Session_chat_record record)
{
    if (record == row.record) {
        return true;
    }
    if (record.revision < row.record.revision || !m_admission(record)) {
        return false;
    }
    const bool grown = same_metadata(record, row.record) && record.text.size() > row.record.text.size() &&
        record.text.starts_with(row.record.text);
    if (!grown) {
        row.version = ++m_last_number;
    }
    release_widget(row.record);
    hold_widget(record);
    row.record = std::move(record);
    return true;
}

bool Conversation::insert(std::size_t position, Session_chat_record record)
{
    if (!m_admission(record) || !m_incarnations.emplace(record.id, m_last_number + 1).second) {
        return false;
    }
    ++m_last_number;
    hold_widget(record);
    m_rows.insert(m_rows.begin() + position, Row{std::move(record), m_last_number, m_last_number});
    return true;
}

void Conversation::forget(const Row& row)
{
    release_widget(row.record);
    m_incarnations.erase(row.record.id);
    m_kept = 0;
}

bool Conversation::replace(Records records)
{
    std::size_t first = 0;
    while (first < std::min(records.size(), m_rows.size()) && records[first] == m_rows[first].record) {
        ++first;
    }
    m_settled = std::min(m_settled, first);

    std::vector<Row> former(
        std::make_move_iterator(m_rows.begin() + first), std::make_move_iterator(m_rows.end()));
    m_rows.resize(first);
    std::unordered_map<std::string, std::size_t> positions;
    for (std::size_t i = 0; i != former.size(); ++i) {
        positions.emplace(former[i].record.id, i);
    }
    for (std::size_t i = first; i != records.size(); ++i) {
        const auto known = positions.find(records[i].id);
        if (known == positions.end()) {
            if (!insert(i, std::move(records[i]))) {
                return false;
            }
            continue;
        }
        m_rows.push_back(std::move(former[known->second]));
        positions.erase(known);
        if (!update(m_rows.back(), std::move(records[i]))) {
            return false;
        }
    }
    for (const auto& [id, position] : positions) {
        forget(former[position]);
    }
    return true;
}

bool Conversation::change(Session_chat_change change)
{
    const auto& id = change.kind == Session_chat_change_kind::UPSERT ? change.record.id : change.id;
    const bool known    = m_incarnations.contains(id);
    const auto position = known ? position_of(id) : m_rows.size();
    if (change.kind == Session_chat_change_kind::UPSERT) {
        std::size_t target = 0;
        if (!change.after_id.empty()) {
            const auto previous = position_of(change.after_id);
            if (previous == m_rows.size() || previous == position) {
                return false;
            }
            target = previous + 1;
        }
        if (!known) {
            m_settled = std::min(m_settled, target);
            return insert(target, std::move(change.record));
        }
        const auto row = m_rows.begin() + position;
        if (position < target) {
            std::rotate(row, row + 1, m_rows.begin() + target);
            --target;
        }
        else {
            std::rotate(m_rows.begin() + target, row, row + 1);
        }
        m_settled = std::min({m_settled, position, target});
        return update(m_rows[target], std::move(change.record));
    }
    if (!known) {
        return change.kind == Session_chat_change_kind::REMOVE;
    }
    m_settled = std::min(m_settled, position);
    auto& row = m_rows[position];
    if (change.kind == Session_chat_change_kind::REMOVE) {
        forget(row);
        m_rows.erase(m_rows.begin() + position);
        return true;
    }
    if (change.revision <= row.record.revision || !is_valid_utf8(change.text) ||
        change.text.find('\0') != std::string::npos)
    {
        return false;
    }
    row.record.text += change.text;
    row.record.revision = change.revision;
    return true;
}

void Conversation::clear()
{
    m_rows.clear();
    m_incarnations.clear();
    m_widgets.clear();
    m_widget_rows = 0;
    m_kept        = 0;
    m_settled     = 0;
}

void Conversation::restart_reader()
{
    m_shown.clear();
    m_kept    = 0;
    m_settled = 0;
}

std::optional<Session_chat_change> Conversation::next_change()
{
    for (; m_kept < m_shown.size(); ++m_kept) {
        const auto current = m_incarnations.find(m_shown[m_kept].id);
        if (current == m_incarnations.end() || current->second != m_shown[m_kept].incarnation) {
            Session_chat_change change;
            change.kind = Session_chat_change_kind::REMOVE;
            change.id   = m_shown[m_kept].id;
            return change;
        }
    }
    for (; m_settled < m_rows.size(); ++m_settled) {
        const auto& row    = m_rows[m_settled];
        const auto& record = row.record;
        const auto* shown  = m_settled < m_shown.size() ? &m_shown[m_settled] : nullptr;
        const bool begun   = shown && shown->incarnation == row.incarnation && shown->version == row.version;
        if (begun && shown->text_bytes == record.text.size()) {
            continue;
        }
        Session_chat_change change;
        const auto rest  = std::string_view(record.text).substr(begun ? shown->text_bytes : 0);
        const auto chunk = rest.substr(0, utf8_prefix(rest, k_max_session_chat_text_chunk_bytes));
        if (begun) {
            change.kind     = Session_chat_change_kind::APPEND_TEXT;
            change.id       = record.id;
            change.revision = record.revision;
            change.text     = chunk;
        }
        else {
            change.kind        = Session_chat_change_kind::UPSERT;
            change.record      = record_metadata(record);
            change.record.text = chunk;
            if (m_settled) {
                change.after_id = m_rows[m_settled - 1].record.id;
            }
        }
        return change;
    }
    return std::nullopt;
}

void Conversation::show(const Session_chat_change& change)
{
    if (change.kind == Session_chat_change_kind::REMOVE) {
        m_shown.erase(m_shown.begin() + m_kept);
        return;
    }
    if (change.kind == Session_chat_change_kind::APPEND_TEXT) {
        m_shown[m_settled].text_bytes += change.text.size();
        return;
    }
    const auto& row     = m_rows[m_settled];
    const auto place    = m_shown.begin() + m_settled;
    const auto previous = std::find_if(place, m_shown.end(), [&](const auto& shown) {
        return shown.incarnation == row.incarnation;
    });
    Shown_row shown{row.record.id, row.incarnation, row.version, change.record.text.size()};
    if (previous == m_shown.end()) {
        m_shown.insert(place, std::move(shown));
        ++m_kept;
    }
    else {
        std::rotate(place, previous, previous + 1);
        *place = std::move(shown);
    }
}

Session_chat_mutation_result outcome(Session_chat_disposition disposition, const char* reason)
{
    Session_chat_mutation_result result;
    result.disposition = disposition;
    result.reason = reason;
    return result;
}

Session_chat_mutation_result unavailable(const char* reason)
{
    return outcome(Session_chat_disposition::UNAVAILABLE, reason);
}

Session_chat_read_resource_result missing_resource(const char* reason)
{
    Session_chat_read_resource_result result;
    result.reason = reason;
    return result;
}
} // namespace

struct Session_chat_channel::Impl
{
    struct Mutation
    {
        Sha256_digest digest;
        std::uint64_t generation;
        std::optional<Session_chat_mutation_result> result;
    };
    struct Resource
    {
        Session_chat_resource reference;
        Resource_reader reader;
    };
    struct Request_claim
    {
        std::uint64_t revision;
        std::string operation_id;
    };

    explicit Impl(std::string id, Handlers operations)
    :
        stream_id(std::move(id)),
        conversation([this](const Session_chat_record& record) {
            return valid_record(record) && resource_current(record.resource) &&
                resource_current(record.data_resource) &&
                (!record.widget || resource_current(record.widget->resource));
        }),
        handlers(std::move(operations))
    {}

    bool feature_available(std::string_view id) const
    {
        return std::any_of(features.begin(), features.end(), [&](const auto& feature) {
            return feature.id == id && feature.available;
        });
    }

    bool resource_current(const std::optional<Session_chat_resource>& reference) const
    {
        if (!reference) {
            return true;
        }
        const auto found = resources.find(reference->id);
        return found != resources.end() && found->second->reference == *reference;
    }

    std::optional<Session_chat_change> next_change()
    {
        if (reset_pending) {
            return Session_chat_change{};
        }
        const auto with_id = [](const Requests& requests, const std::string& id) {
            return std::find_if(requests.begin(), requests.end(), [&](const auto& request) { return request.id == id; });
        };
        for (const auto& request : shown_requests) {
            if (with_id(requests, request.id) == requests.end()) {
                Session_chat_change change;
                change.kind = Session_chat_change_kind::REQUEST_REMOVE;
                change.id   = request.id;
                return change;
            }
        }
        for (const auto& request : requests) {
            const auto shown = with_id(shown_requests, request.id);
            if (shown == shown_requests.end() || *shown != request) {
                Session_chat_change change;
                change.kind    = Session_chat_change_kind::REQUEST_UPSERT;
                change.request = request;
                return change;
            }
        }
        return conversation.next_change();
    }

    void show(const Session_chat_change& change)
    {
        switch (change.kind) {
            case Session_chat_change_kind::RESET:
                reset_pending = false;
                shown_requests.clear();
                conversation.restart_reader();
                break;
            case Session_chat_change_kind::REQUEST_REMOVE:
            case Session_chat_change_kind::REQUEST_UPSERT:
            {
                const bool gone = change.kind == Session_chat_change_kind::REQUEST_REMOVE;
                const auto& id  = gone ? change.id : change.request.id;
                std::erase_if(shown_requests, [&](const auto& request) { return request.id == id; });
                if (!gone) {
                    shown_requests.push_back(change.request);
                }
                break;
            }
            default:
                conversation.show(change);
                break;
        }
    }

    /// What a source says of its rows. After a contradiction nothing of the view can be relied on.
    bool publish(const std::function<bool()>& tell, Contract_failure* failure)
    {
        const std::lock_guard lock(mutex);
        if (closed || resync_required) {
            set_failure(failure, "session_chat_closed", "the native chat activation is unavailable");
            return false;
        }
        if (!tell()) {
            resync_required = true;
            retire_authority();
            changed.notify_all();
            set_failure(failure, "session_chat_resync_required", "native chat content violates the rich contract");
            return false;
        }
        changed.notify_all();
        return true;
    }

    void retire_authority()
    {
        conversation.clear();
        requests.clear();
        resources.clear();
        input_available = false;
        input_reason = "native_input_unavailable";
        if (working) {
            working = false;
        }
        history_complete = false;
        ++authority_generation;
        ++readiness_revision;
    }

    template <class Request, class Handler, class Admission>
    Session_chat_mutation_result mutate(Invocation_context& context, const char* operation,
        const Request& request, const Json_value& encoded, const Handler& handler, Admission admit)
    {
        auto identity = Json_value::object();
        identity.set("operation", Json_value(operation));
        identity.set("request", encoded);
        const auto digest = Sha256::digest(serialize_json_canonical(identity));
        std::uint64_t admitted_generation = 0;
        {
            const std::lock_guard lock(mutex);
            if (request.stream_id != stream_id) {
                return unavailable("session_chat_closed");
            }
            const auto existing = mutations.find(request.operation_id);
            if (existing != mutations.end()) {
                if (existing->second.digest != digest) {
                    return outcome(Session_chat_disposition::REJECTED, "operation_id_conflict");
                }
                return existing->second.result.value_or(
                    outcome(Session_chat_disposition::UNCERTAIN, "operation_in_progress"));
            }
            if (closed || resync_required) {
                return unavailable(closed ? "session_chat_closed" : failure_reason.c_str());
            }
            if (!handler) {
                return unavailable("native_operation_unavailable");
            }
            if (mutations.size() >= k_max_session_chat_mutations) {
                return unavailable("session_chat_ledger_full");
            }
            if (context.cancel_requested()) {
                return outcome(Session_chat_disposition::REJECTED, "operation_cancelled");
            }
            if (auto refusal = admit()) {
                return *refusal;
            }
            admitted_generation = authority_generation;
            mutations.emplace(request.operation_id, Mutation{digest, admitted_generation, std::nullopt});
        }
        Session_chat_mutation_result result;
        try {
            result = handler(context, request);
            if (!decode_session_chat_mutation_result(encode_session_chat_mutation_result(result), nullptr)) {
                result = outcome(Session_chat_disposition::UNCERTAIN, "invalid_native_operation_result");
            }
        }
        catch (...) {
            result = outcome(Session_chat_disposition::UNCERTAIN, "native_operation_interrupted");
        }
        {
            const std::lock_guard lock(mutex);
            if (result.data_resource && admitted_generation == authority_generation &&
                !resource_current(result.data_resource))
            {
                result = outcome(Session_chat_disposition::UNCERTAIN, "invalid_native_operation_resource");
            }
            mutations.at(request.operation_id).result = result;
        }
        return result;
    }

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
    std::optional<bool> working;
    bool history_complete = false;
    Session_chat_history_coverage history_coverage = Session_chat_history_coverage::COMPLETE;
    std::vector<Session_chat_feature> features;
    std::uint64_t authority_generation = 0;
    std::uint64_t readiness_revision = 0;
    std::uint64_t reported_readiness = 0;
    std::uint64_t next_cursor = 0;
    std::string cursor;
    std::string pending_input_cursor;
    std::optional<Session_chat_batch> pending;
    Conversation conversation;
    Requests requests;
    Requests shown_requests;
    Handlers handlers;
    Refresh_handler refresh_handler;
    std::unordered_map<std::string, Mutation> mutations;
    std::unordered_map<std::string, std::shared_ptr<Resource>> resources;
    std::unordered_set<std::string> resource_ids;
    std::unordered_map<std::string, Request_claim> request_claims;
    std::unordered_map<std::string, std::uint64_t> request_revisions;
};

Session_chat_channel::Session_chat_channel(std::string stream_id)
:
    Session_chat_channel(std::move(stream_id), Handlers{})
{}

Session_chat_channel::Session_chat_channel(std::string stream_id, Handlers handlers)
:
    m_impl(std::make_unique<Impl>(std::move(stream_id), std::move(handlers)))
{
    if (!is_valid_generation_nonce_hex(m_impl->stream_id)) {
        throw std::invalid_argument("invalid session chat stream identity");
    }
}
Session_chat_channel::~Session_chat_channel() = default;
const std::string& Session_chat_channel::stream_id() const { return m_impl->stream_id; }
bool Session_chat_channel::closed() const
{
    const std::lock_guard lock(m_impl->mutex);
    return m_impl->closed;
}

std::optional<std::string> Session_chat_channel::unavailable_reason() const
{
    const std::lock_guard lock(m_impl->mutex);
    if (m_impl->closed) {
        return "session_chat_closed";
    }
    if (m_impl->resync_required) {
        return m_impl->failure_reason;
    }
    return std::nullopt;
}

bool Session_chat_channel::dispatch_if_current(
    const std::string& operation_id, const std::function<bool()>& write)
{
    auto& state = *m_impl;
    const std::lock_guard lock(state.mutex);
    const auto mutation = state.mutations.find(operation_id);
    if (state.closed || state.resync_required || mutation == state.mutations.end() ||
        mutation->second.result || mutation->second.generation != state.authority_generation)
    {
        return false;
    }
    return write();
}

bool Session_chat_channel::replace_records(Records records, Contract_failure* failure)
{
    return m_impl->publish(
        [&] {
            return m_impl->conversation.replace(std::move(records)) && m_impl->conversation.widgets_are_distinct();
        },
        failure);
}

bool Session_chat_channel::change_records(
    std::vector<Session_chat_change> changes, Contract_failure* failure)
{
    return m_impl->publish(
        [&] {
            return std::all_of(changes.begin(), changes.end(), [&](auto& change) {
                return m_impl->conversation.change(std::move(change));
            }) && m_impl->conversation.widgets_are_distinct();
        },
        failure);
}

bool Session_chat_channel::replace_requests(Requests requests, Contract_failure* failure)
{
    auto& state = *m_impl;
    return state.publish(
        [&] {
            std::erase_if(requests, [&](const auto& request) {
                const auto claim = state.request_claims.find(request.id);
                if (claim == state.request_claims.end() || claim->second.revision != request.revision) {
                    return false;
                }
                const auto mutation = state.mutations.find(claim->second.operation_id);
                return mutation != state.mutations.end() && mutation->second.result &&
                    mutation->second.result->disposition == Session_chat_disposition::ACCEPTED;
            });
            std::unordered_set<std::string_view> ids;
            for (const auto& request : requests) {
                if (!decode_session_chat_pending_request(encode_session_chat_pending_request(request), nullptr) ||
                    !state.resource_current(request.data_resource) || !ids.insert(request.id).second)
                {
                    return false;
                }
                const auto known = state.request_revisions.find(request.id);
                if (known == state.request_revisions.end()) {
                    continue;
                }
                const bool still_pending = std::any_of(state.requests.begin(), state.requests.end(),
                    [&](const auto& pending) { return pending.id == request.id; });
                if (request.revision < known->second || (!still_pending && request.revision == known->second)) {
                    return false;
                }
            }
            for (const auto& request : requests) {
                state.request_revisions[request.id] = request.revision;
            }
            state.requests = std::move(requests);
            return true;
        },
        failure);
}

void Session_chat_channel::set_features(std::vector<Session_chat_feature> features)
{
    std::unordered_set<std::string> ids;
    for (const auto& feature : features) {
        if (!decode_session_chat_feature(encode_session_chat_feature(feature), nullptr) ||
            !ids.insert(feature.id).second)
        {
            invalidate("invalid_chat_features");
            return;
        }
    }
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && m_impl->features != features) {
        m_impl->features = std::move(features);
        ++m_impl->readiness_revision;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::set_input_available(bool available, std::string reason)
{
    if (!available && !is_valid_reason_code(reason)) {
        reason = "native_input_unavailable";
    }
    if (available) {
        reason.clear();
    }
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && (m_impl->input_available != available || m_impl->input_reason != reason)) {
        m_impl->input_available = available;
        m_impl->input_reason = std::move(reason);
        ++m_impl->readiness_revision;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::set_working(bool working)
{
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && m_impl->working != working) {
        m_impl->working = working;
        ++m_impl->readiness_revision;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::set_history_state(bool complete, Session_chat_history_coverage coverage)
{
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && (m_impl->history_complete != complete || m_impl->history_coverage != coverage)) {
        m_impl->history_complete = complete;
        m_impl->history_coverage = coverage;
        ++m_impl->readiness_revision;
        m_impl->changed.notify_all();
    }
}
void Session_chat_channel::reset()
{
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed && !m_impl->resync_required) {
        m_impl->retire_authority();
        m_impl->reset_pending = true;
        m_impl->changed.notify_all();
    }
}

bool Session_chat_channel::add_resource(Session_chat_resource resource, std::string bytes,
    Contract_failure* failure)
{
    if (resource.byte_length != bytes.size()) {
        set_failure(failure, "invalid_chat_resource", "resource bytes do not match the immutable descriptor");
        return false;
    }
    auto content = std::make_shared<const std::string>(std::move(bytes));
    return add_resource(std::move(resource),
        [content](Invocation_context&, std::uint64_t offset, std::uint32_t maximum) {
            return std::optional<std::string>(content->substr(static_cast<std::size_t>(offset), maximum));
        }, failure);
}
bool Session_chat_channel::add_resource(Session_chat_resource resource, Resource_reader reader,
    Contract_failure* failure)
{
    if (!reader || !decode_session_chat_resource(encode_session_chat_resource(resource), failure)) {
        set_failure(failure, "invalid_chat_resource", "resource metadata or reader is invalid");
        return false;
    }
    auto& state = *m_impl;
    const std::lock_guard lock(state.mutex);
    if (state.closed || state.resync_required || state.resource_ids.contains(resource.id)) {
        set_failure(failure, "session_chat_resource_unavailable", "resource identity is retired");
        return false;
    }
    state.resource_ids.insert(resource.id);
    const auto id = resource.id;
    state.resources.emplace(id, std::make_shared<Impl::Resource>(
        Impl::Resource{std::move(resource), std::move(reader)}));
    return true;
}
Session_chat_read_resource_result Session_chat_channel::read_resource(Invocation_context& context,
    const Session_chat_read_resource_request& request)
{
    if (!decode_session_chat_read_resource_request(encode_session_chat_read_resource_request(request), nullptr)) {
        return missing_resource("invalid_chat_resource_request");
    }
    auto& state = *m_impl;
    std::shared_ptr<Impl::Resource> resource;
    {
        const std::lock_guard lock(state.mutex);
        const auto found = state.resources.find(request.resource_id);
        if (state.closed || state.resync_required || request.stream_id != state.stream_id ||
            !state.feature_available("resources") || found == state.resources.end() ||
            found->second->reference.version != request.version)
        {
            return missing_resource("session_chat_resource_unavailable");
        }
        resource = found->second;
        if (request.offset > resource->reference.byte_length) {
            return missing_resource("invalid_chat_resource_extent");
        }
    }
    if (context.cancel_requested()) {
        return missing_resource("resource_read_cancelled");
    }
    std::optional<std::string> bytes;
    try {
        bytes = resource->reader(context, request.offset, request.max_bytes);
    }
    catch (...) {
        return missing_resource("native_resource_unavailable");
    }
    if (!bytes || bytes->size() > request.max_bytes ||
        bytes->size() > resource->reference.byte_length - request.offset ||
        (bytes->empty() && request.offset != resource->reference.byte_length))
    {
        return missing_resource("invalid_native_resource_extent");
    }
    {
        const std::lock_guard lock(state.mutex);
        const auto current = state.resources.find(request.resource_id);
        if (state.closed || state.resync_required || current == state.resources.end() || current->second != resource) {
            return missing_resource("session_chat_resource_unavailable");
        }
    }
    Session_chat_read_resource_result result;
    result.available = true;
    result.resource = resource->reference;
    result.offset = request.offset;
    result.bytes = std::move(*bytes);
    result.eof = request.offset + result.bytes.size() == result.resource.byte_length;
    return result;
}

void Session_chat_channel::set_refresh_handler(Refresh_handler refresh)
{
    const std::lock_guard lock(m_impl->mutex);
    if (!m_impl->closed) {
        m_impl->refresh_handler = std::move(refresh);
    }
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
    m_impl->retire_authority();
    m_impl->changed.notify_all();
}
void Session_chat_channel::close()
{
    const std::lock_guard lock(m_impl->mutex);
    m_impl->closed = true;
    m_impl->retire_authority();
    m_impl->shown_requests.clear();
    m_impl->conversation.restart_reader();
    m_impl->pending.reset();
    m_impl->refresh_handler = {};
    m_impl->changed.notify_all();
}

std::optional<Session_chat_batch> Session_chat_channel::observe(Invocation_context& context,
    const Session_chat_observe_request& request, Contract_failure* failure)
{
    if (!decode_session_chat_observe_request(encode_session_chat_observe_request(request), failure)) {
        return std::nullopt;
    }
    auto& state = *m_impl;
    std::unique_lock lock(state.mutex);
    if (request.stream_id != state.stream_id || state.closed || state.resync_required) {
        set_failure(failure, state.resync_required ? state.failure_reason.c_str() : "session_chat_closed",
            "the native chat activation is unavailable");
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
            if (!lock.owns_lock()) {
                lock.lock();
            }
            state.observing = false;
            state.changed.notify_all();
        }
    } guard{state, lock};
    if (state.pending) {
        if (request.cursor == state.pending_input_cursor) {
            return state.pending;
        }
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
        if (state.closed || state.resync_required) {
            set_failure(failure, state.closed ? "session_chat_closed" : state.failure_reason.c_str(),
                "native chat authority is no longer available");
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
                state.retire_authority();
                set_failure(failure, "native_chat_acquisition_failed", "native event acquisition failed");
                return std::nullopt;
            }
            lock.lock();
            continue;
        }
        Session_chat_batch batch;
        batch.cursor = state.cursor;
        batch.input_available = state.input_available;
        batch.input_reason = state.input_reason;
        batch.working = state.working;
        batch.features = state.features;
        batch.history_complete = state.history_complete;
        batch.history_coverage = state.history_coverage;
        if (auto change = state.next_change()) {
            batch.cursor = state.stream_id + ":" + std::to_string(++state.next_cursor);
            auto bytes = serialize_json(encode_session_chat_batch(batch)).size();
            for (; change && batch.changes.size() < request.limit; change = state.next_change()) {
                auto& text = change->kind == Session_chat_change_kind::UPSERT ? change->record.text : change->text;
                // With the comma that separates it from the one before.
                auto added = serialize_json(encode_session_chat_change(*change)).size() + 1;
                while (bytes + added > k_max_session_chat_batch_bytes && !text.empty()) {
                    text.resize(utf8_prefix(text, text.size() / 2));
                    added = serialize_json(encode_session_chat_change(*change)).size() + 1;
                }
                if (bytes + added > k_max_session_chat_batch_bytes ||
                    (change->kind == Session_chat_change_kind::APPEND_TEXT && text.empty()))
                {
                    break;
                }
                bytes += added;
                state.show(*change);
                batch.changes.push_back(std::move(*change));
            }
            if (batch.changes.empty()) {
                state.resync_required = true;
                state.retire_authority();
                set_failure(failure, "session_chat_resync_required", "a native record cannot fit the wire page");
                return std::nullopt;
            }
            batch.more = change.has_value();
            batch.history_complete = state.history_complete && !batch.more;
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
        // Invocation cancellation is a predicate. This wait only bounds its
        // latency; expiry performs no native acquisition and changes no cursor.
        state.changed.wait_until(lock,
            std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
    }
}

Session_chat_mutation_result Session_chat_channel::submit(Invocation_context& context,
    const Session_chat_submit_request& request)
{
    const auto encoded = encode_session_chat_submit_request(request);
    if (!decode_session_chat_submit_request(encoded, nullptr)) {
        return outcome(Session_chat_disposition::REJECTED, "invalid_chat_submission");
    }
    auto& state = *m_impl;
    return state.mutate(context, k_session_chat_submit_operation, request, encoded, state.handlers.submit,
        [&]() -> std::optional<Session_chat_mutation_result> {
            if (!state.input_available) {
                return unavailable(state.input_reason.c_str());
            }
            for (const auto& input : request.inputs) {
                const std::string capability = std::string("input_") + session_chat_input_kind_name(input.kind);
                if (!state.feature_available(capability)) {
                    return unavailable("native_input_type_unavailable");
                }
            }
            return std::nullopt;
        });
}

Session_chat_mutation_result Session_chat_channel::respond(Invocation_context& context,
    const Session_chat_respond_request& request)
{
    const auto encoded = encode_session_chat_respond_request(request);
    if (!decode_session_chat_respond_request(encoded, nullptr)) {
        return outcome(Session_chat_disposition::REJECTED, "invalid_chat_response");
    }
    auto& state = *m_impl;
    bool owns_claim = false;
    auto result = state.mutate(context, k_session_chat_respond_operation, request, encoded, state.handlers.respond,
        [&]() -> std::optional<Session_chat_mutation_result> {
            const auto found = std::find_if(state.requests.begin(), state.requests.end(),
                [&](const auto& pending) { return pending.id == request.request_id; });
            if (found == state.requests.end() || found->revision != request.revision ||
                !found->response_available || !state.feature_available(session_chat_request_kind_name(found->kind)))
            {
                return unavailable("native_request_unavailable");
            }
            const auto claim = state.request_claims.find(request.request_id);
            if (claim != state.request_claims.end() && claim->second.revision == request.revision) {
                return outcome(Session_chat_disposition::UNCERTAIN, "native_request_claimed");
            }
            state.request_claims[request.request_id] = {request.revision, request.operation_id};
            owns_claim = true;
            return std::nullopt;
        });
    if (owns_claim) {
        const std::lock_guard lock(state.mutex);
        const auto claim = state.request_claims.find(request.request_id);
        if (claim != state.request_claims.end() && claim->second.operation_id == request.operation_id) {
            if (result.disposition == Session_chat_disposition::ACCEPTED) {
                std::erase_if(state.requests, [&](const auto& pending) {
                    return pending.id == request.request_id && pending.revision == request.revision;
                });
                state.changed.notify_all();
            }
            else
            if (result.disposition == Session_chat_disposition::REJECTED ||
                result.disposition == Session_chat_disposition::UNAVAILABLE)
            {
                state.request_claims.erase(claim);
            }
        }
    }
    return result;
}

Session_chat_mutation_result Session_chat_channel::app_action(Invocation_context& context,
    const Session_chat_app_action_request& request)
{
    const auto encoded = encode_session_chat_app_action_request(request);
    if (!decode_session_chat_app_action_request(encoded, nullptr)) {
        return outcome(Session_chat_disposition::REJECTED, "invalid_chat_app_action");
    }
    auto& state = *m_impl;
    return state.mutate(context, k_session_chat_app_action_operation, request, encoded, state.handlers.app_action,
        [&]() -> std::optional<Session_chat_mutation_result> {
            const auto* record = state.conversation.find(request.record_id);
            if (!state.feature_available("widgets") || !record ||
                record->message_id != request.message_id || record->tool_call_id != request.tool_call_id ||
                !record->widget || record->widget->id != request.widget_id ||
                record->widget->tool_call_id != request.tool_call_id ||
                record->widget->resource.id != request.resource_id ||
                record->widget->resource.version != request.resource_version ||
                !state.resource_current(record->widget->resource))
            {
                return unavailable("native_widget_unavailable");
            }
            return std::nullopt;
        });
}

Session_chat_mutation_result Session_chat_channel::interrupt(Invocation_context& context,
    const Session_chat_interrupt_request& request)
{
    const auto encoded = encode_session_chat_interrupt_request(request);
    if (!decode_session_chat_interrupt_request(encoded, nullptr)) {
        return outcome(Session_chat_disposition::REJECTED, "invalid_chat_interrupt");
    }
    // Whether an answer runs only the program knows at this moment.
    auto& state = *m_impl;
    return state.mutate(context, k_session_chat_interrupt_operation, request, encoded, state.handlers.interrupt,
        [] { return std::optional<Session_chat_mutation_result>(); });
}

} // namespace logonomic::cli_addon
