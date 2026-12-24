#include "logonomic_cli_addon/session_chat_channel.h"

#include "logonomic_cli_addon/sha256.h"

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

std::size_t record_data_bytes(const Session_chat_record& record)
{
    return serialize_json(encode_session_chat_record(record_metadata(record))).size() + record.text.size();
}

struct Projection
{
    Records records;
    Requests requests;
    std::size_t bytes = 0;
};

bool apply_change(Projection& projection, const Session_chat_change& change)
{
    if (change.kind == Session_chat_change_kind::RESET) {
        projection = {};
        return true;
    }
    if (change.kind == Session_chat_change_kind::REQUEST_UPSERT ||
        change.kind == Session_chat_change_kind::REQUEST_REMOVE)
    {
        auto& requests = projection.requests;
        const auto& id = change.kind == Session_chat_change_kind::REQUEST_UPSERT ? change.request.id : change.id;
        auto found = std::find_if(requests.begin(), requests.end(), [&](const auto& request) {
            return request.id == id;
        });
        const auto previous = found == requests.end() ? 0 :
            serialize_json(encode_session_chat_pending_request(*found)).size();
        const auto next = change.kind == Session_chat_change_kind::REQUEST_REMOVE ? 0 :
            serialize_json(encode_session_chat_pending_request(change.request)).size();
        if (next > k_max_session_chat_retained_bytes - (projection.bytes - previous)) {
            return false;
        }
        if (found != requests.end()) {
            requests.erase(found);
        }
        if (change.kind == Session_chat_change_kind::REQUEST_UPSERT) {
            if (requests.size() >= k_max_session_chat_pending_requests) {
                return false;
            }
            requests.push_back(change.request);
        }
        projection.bytes = projection.bytes - previous + next;
        return true;
    }
    auto& records = projection.records;
    const auto& id = change.kind == Session_chat_change_kind::UPSERT ? change.record.id : change.id;
    auto found = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == id; });
    if (change.kind == Session_chat_change_kind::APPEND_TEXT) {
        if (found == records.end() || change.revision < found->revision ||
            change.text.size() > k_max_session_chat_retained_bytes - projection.bytes)
        {
            return false;
        }
        const auto previous = record_data_bytes(*found);
        found->text += change.text;
        found->revision = change.revision;
        projection.bytes = projection.bytes - previous + record_data_bytes(*found);
        return projection.bytes <= k_max_session_chat_retained_bytes;
    }
    const auto previous = found == records.end() ? 0 : record_data_bytes(*found);
    const auto remaining = projection.bytes - previous;
    if (change.kind == Session_chat_change_kind::UPSERT &&
        ((found == records.end() && records.size() >= k_max_session_chat_retained_records) ||
            record_data_bytes(change.record) > k_max_session_chat_retained_bytes - remaining))
    {
        return false;
    }
    if (found != records.end()) {
        records.erase(found);
    }
    projection.bytes = remaining;
    if (change.kind == Session_chat_change_kind::REMOVE) {
        return true;
    }
    auto insertion = records.begin();
    if (!change.after_id.empty()) {
        insertion = std::find_if(records.begin(), records.end(), [&](const auto& record) {
            return record.id == change.after_id;
        });
        if (insertion == records.end()) {
            return false;
        }
        ++insertion;
    }
    records.insert(insertion, change.record);
    projection.bytes += record_data_bytes(change.record);
    return true;
}

std::optional<Session_chat_change> next_change(const Projection& shown, const Projection& desired, bool reset)
{
    if (reset) {
        return Session_chat_change{};
    }
    for (const auto& request : shown.requests) {
        if (std::none_of(desired.requests.begin(), desired.requests.end(), [&](const auto& current) {
            return current.id == request.id;
        })) {
            Session_chat_change change;
            change.kind = Session_chat_change_kind::REQUEST_REMOVE;
            change.id = request.id;
            return change;
        }
    }
    for (const auto& request : desired.requests) {
        const auto found = std::find_if(shown.requests.begin(), shown.requests.end(), [&](const auto& current) {
            return current.id == request.id;
        });
        if (found == shown.requests.end() || *found != request) {
            Session_chat_change change;
            change.kind = Session_chat_change_kind::REQUEST_UPSERT;
            change.request = request;
            return change;
        }
    }
    std::unordered_map<std::string_view, std::uint64_t> desired_revisions;
    desired_revisions.reserve(desired.records.size());
    for (const auto& record : desired.records) {
        desired_revisions.emplace(record.id, record.revision);
    }
    for (const auto& record : shown.records) {
        // A provider can remove a block and use its ID again. When both came
        // unseen, only the revision that starts over still tells of the removal.
        const auto current = desired_revisions.find(record.id);
        if (current == desired_revisions.end() || current->second < record.revision) {
            Session_chat_change change;
            change.kind = Session_chat_change_kind::REMOVE;
            change.id = record.id;
            return change;
        }
    }
    for (std::size_t i = 0; i != desired.records.size(); ++i) {
        const auto& record = desired.records[i];
        if (i < shown.records.size() && shown.records[i] == record) {
            continue;
        }
        Session_chat_change change;
        if (i < shown.records.size() && same_metadata(shown.records[i], record) &&
            record.text.size() > shown.records[i].text.size() && record.text.starts_with(shown.records[i].text))
        {
            change.kind = Session_chat_change_kind::APPEND_TEXT;
            change.id = record.id;
            change.revision = record.revision;
            const std::string_view tail(record.text.data() + shown.records[i].text.size(),
                record.text.size() - shown.records[i].text.size());
            change.text = tail.substr(0, utf8_prefix(tail, k_max_session_chat_text_chunk_bytes));
        }
        else {
            change.kind = Session_chat_change_kind::UPSERT;
            change.record = record_metadata(record);
            change.record.text = record.text.substr(0, utf8_prefix(record.text, k_max_session_chat_text_chunk_bytes));
            if (i) {
                change.after_id = desired.records[i - 1].id;
            }
        }
        return change;
    }
    return std::nullopt;
}

bool valid_records(const Records& records, std::size_t& bytes, Contract_failure* failure)
{
    if (records.size() > k_max_session_chat_retained_records) {
        set_failure(failure, "session_chat_resync_required", "native record count exceeds the channel bound");
        return false;
    }
    std::unordered_set<std::string_view> ids;
    std::unordered_set<std::string_view> widget_ids;
    bytes = 0;
    for (const auto& record : records) {
        bytes += record_data_bytes(record);
        const auto metadata = record_metadata(record);
        if (bytes > k_max_session_chat_retained_bytes ||
            !decode_session_chat_record(encode_session_chat_record(metadata), failure) ||
            !is_valid_utf8(record.text) || record.text.find('\0') != std::string::npos ||
            !ids.insert(record.id).second || (record.widget && !widget_ids.insert(record.widget->id).second))
        {
            set_failure(failure, "session_chat_resync_required", "native records violate the bounded rich contract");
            return false;
        }
    }
    return true;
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

    void retire_authority()
    {
        desired = {};
        resources.clear();
        resource_bytes = 0;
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
    Projection desired;
    Projection shown;
    Handlers handlers;
    Refresh_handler refresh_handler;
    std::unordered_map<std::string, Mutation> mutations;
    std::unordered_map<std::string, std::shared_ptr<Resource>> resources;
    std::unordered_set<std::string> resource_ids;
    std::uint64_t resource_bytes = 0;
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
    std::size_t bytes = 0;
    bool valid = valid_records(records, bytes, failure);
    auto& state = *m_impl;
    const std::lock_guard lock(state.mutex);
    if (state.closed || state.resync_required) {
        set_failure(failure, "session_chat_closed", "the native chat activation is unavailable");
        return false;
    }
    std::size_t request_bytes = 0;
    for (const auto& request : state.desired.requests) {
        request_bytes += serialize_json(encode_session_chat_pending_request(request)).size();
    }
    valid = valid && bytes <= k_max_session_chat_retained_bytes - request_bytes;
    std::unordered_map<std::string_view, std::uint64_t> previous_revisions;
    previous_revisions.reserve(state.desired.records.size());
    for (const auto& record : state.desired.records) {
        previous_revisions.emplace(record.id, record.revision);
    }
    for (const auto& record : records) {
        valid = valid && state.resource_current(record.resource) && state.resource_current(record.data_resource) &&
            (!record.widget || state.resource_current(record.widget->resource));
        const auto previous = previous_revisions.find(record.id);
        valid = valid && (previous == previous_revisions.end() || record.revision >= previous->second);
    }
    if (!valid) {
        state.resync_required = true;
        state.retire_authority();
        state.changed.notify_all();
        set_failure(failure, "session_chat_resync_required", "native record metadata, resource or bound is invalid");
        return false;
    }
    state.desired.records = std::move(records);
    state.desired.bytes = bytes + request_bytes;
    state.changed.notify_all();
    return true;
}

bool Session_chat_channel::replace_requests(Requests requests, Contract_failure* failure)
{
    auto& state = *m_impl;
    const std::lock_guard lock(state.mutex);
    if (state.closed || state.resync_required) {
        set_failure(failure, "session_chat_closed", "the native chat activation is unavailable");
        return false;
    }
    std::erase_if(requests, [&](const auto& request) {
        const auto claim = state.request_claims.find(request.id);
        if (claim == state.request_claims.end() || claim->second.revision != request.revision) {
            return false;
        }
        const auto mutation = state.mutations.find(claim->second.operation_id);
        return mutation != state.mutations.end() && mutation->second.result &&
            mutation->second.result->disposition == Session_chat_disposition::ACCEPTED;
    });
    std::unordered_set<std::string> ids;
    std::size_t bytes = 0;
    bool valid = requests.size() <= k_max_session_chat_pending_requests;
    std::size_t new_identities = 0;
    for (const auto& request : requests) {
        const auto encoded = encode_session_chat_pending_request(request);
        valid = valid && decode_session_chat_pending_request(encoded, failure).has_value() &&
            state.resource_current(request.data_resource) && ids.insert(request.id).second;
        bytes += serialize_json(encoded).size();
        const auto revision = state.request_revisions.find(request.id);
        const bool still_pending = std::any_of(state.desired.requests.begin(), state.desired.requests.end(),
            [&](const auto& pending) { return pending.id == request.id; });
        if (revision == state.request_revisions.end()) {
            ++new_identities;
        }
        else {
            valid = valid && (still_pending ? request.revision >= revision->second : request.revision > revision->second);
        }
    }
    for (const auto& record : state.desired.records) {
        bytes += record_data_bytes(record);
    }
    if (!valid || bytes > k_max_session_chat_retained_bytes ||
        new_identities > k_max_session_chat_mutations - state.request_revisions.size())
    {
        state.resync_required = true;
        state.retire_authority();
        state.changed.notify_all();
        set_failure(failure, "session_chat_resync_required", "native requests violate the bounded rich contract");
        return false;
    }
    for (const auto& request : requests) {
        state.request_revisions[request.id] = request.revision;
    }
    state.desired.requests = std::move(requests);
    state.desired.bytes = bytes;
    state.changed.notify_all();
    return true;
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
    if (state.closed || state.resync_required || state.resource_ids.contains(resource.id) ||
        state.resource_ids.size() >= k_max_session_chat_resources ||
        resource.byte_length > k_max_session_chat_resource_bytes - state.resource_bytes)
    {
        set_failure(failure, "session_chat_resource_unavailable", "resource identity is retired or budget exhausted");
        return false;
    }
    state.resource_ids.insert(resource.id);
    state.resource_bytes += resource.byte_length;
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
    m_impl->shown = {};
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
        if (next_change(state.shown, state.desired, state.reset_pending)) {
            batch.cursor = state.stream_id + ":" + std::to_string(++state.next_cursor);
            while (batch.changes.size() < request.limit) {
                auto change = next_change(state.shown, state.desired, state.reset_pending);
                if (!change) {
                    break;
                }
                batch.changes.push_back(std::move(*change));
                auto& last = batch.changes.back();
                auto& text = last.kind == Session_chat_change_kind::UPSERT ? last.record.text : last.text;
                while (serialize_json(encode_session_chat_batch(batch)).size() > k_max_session_chat_batch_bytes &&
                    !text.empty())
                {
                    text.resize(utf8_prefix(text, text.size() / 2));
                }
                if (serialize_json(encode_session_chat_batch(batch)).size() > k_max_session_chat_batch_bytes ||
                    (last.kind == Session_chat_change_kind::APPEND_TEXT && text.empty()))
                {
                    batch.changes.pop_back();
                    break;
                }
                // Every exposed intermediate projection must fit even when a
                // coalesced update grows an early record before removing a later one.
                if (!apply_change(state.shown, last)) {
                    state.resync_required = true;
                    state.retire_authority();
                    set_failure(failure, "session_chat_resync_required", "exposed conversation exceeds its bound");
                    return std::nullopt;
                }
                if (last.kind == Session_chat_change_kind::RESET) {
                    state.reset_pending = false;
                }
            }
            if (batch.changes.empty()) {
                state.resync_required = true;
                state.retire_authority();
                set_failure(failure, "session_chat_resync_required", "a native record cannot fit the wire page");
                return std::nullopt;
            }
            batch.more = next_change(state.shown, state.desired, state.reset_pending).has_value();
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
            const auto found = std::find_if(state.desired.requests.begin(), state.desired.requests.end(),
                [&](const auto& pending) { return pending.id == request.request_id; });
            if (found == state.desired.requests.end() || found->revision != request.revision ||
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
                std::erase_if(state.desired.requests, [&](const auto& pending) {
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
            const auto record = std::find_if(state.desired.records.begin(), state.desired.records.end(),
                [&](const auto& current) { return current.id == request.record_id; });
            if (!state.feature_available("widgets") || record == state.desired.records.end() ||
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

} // namespace logonomic::cli_addon
