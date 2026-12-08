#include "logonomic_cli_addon/session_chat.h"

#include "logonomic_cli_addon/capability_ids.h"
#include "logonomic_cli_addon/limits.h"

#include "strict_json.h"

#include <initializer_list>
#include <string_view>
#include <utility>

namespace logonomic::cli_addon {
namespace {

constexpr strict::Name_entry<Session_chat_disposition> k_dispositions[] = {
    {Session_chat_disposition::ACCEPTED,    "accepted"},
    {Session_chat_disposition::REJECTED,    "rejected"},
    {Session_chat_disposition::UNAVAILABLE, "unavailable"},
    {Session_chat_disposition::UNCERTAIN,   "uncertain"},
};

bool fail(Contract_failure* failure, const char* code, const char* detail)
{
    if (failure != nullptr) {
        *failure = {code, detail};
    }
    return false;
}

bool object_members(const Json_value& value, std::initializer_list<std::string_view> members,
    Contract_failure* failure)
{
    if (!value.is_object()) {
        return fail(failure, reason::k_frame_violation, "session chat value is not an object");
    }
    if (strict::unexpected_member(value, members)) {
        return fail(failure, reason::k_unexpected_member, "session chat object has an unexpected member");
    }
    return true;
}

bool record_version(const Json_value& value, Contract_failure* failure)
{
    const auto version = strict::integer_member(value, "version", 1, 65535);
    if (!version) {
        return fail(failure, reason::k_frame_violation, "session chat record needs a positive version");
    }
    if (*version != k_session_chat_version) {
        return fail(failure, reason::k_unknown_capability, "session chat record version is unavailable");
    }
    return true;
}

bool text_member(const Json_value& value, const char* name, std::size_t maximum,
    bool allow_empty, std::string& result, Contract_failure* failure)
{
    const auto* text = strict::string_member(value, name);
    if (text == nullptr || (!allow_empty && text->empty()) || text->find('\0') != std::string::npos) {
        return fail(failure, reason::k_frame_violation, "session chat text is missing, empty or contains NUL");
    }
    if (text->size() > maximum) {
        return fail(failure, reason::k_payload_too_large, "session chat text exceeds its bound");
    }
    if (!is_valid_utf8(*text)) {
        return fail(failure, reason::k_invalid_utf8, "session chat text is not UTF-8");
    }
    result = *text;
    return true;
}

bool read_reason(const Json_value& value, std::string& result, Contract_failure* failure)
{
    const auto* code = strict::string_member(value, "reason");
    if (code == nullptr || !is_valid_reason_code(*code)) {
        return fail(failure, reason::k_frame_violation, "session chat refusal needs a reason code");
    }
    result = *code;
    return true;
}

bool read_binding(const Json_value& value, Json_value& binding, Contract_failure* failure)
{
    const auto* object = strict::member_of_type(value, "binding", Json_type::OBJECT);
    if (object == nullptr) {
        return fail(failure, reason::k_frame_violation, "session chat binding is not an object");
    }
    if (serialize_json_canonical(*object).size() > k_max_session_chat_binding_bytes) {
        return fail(failure, reason::k_payload_too_large, "session chat binding exceeds its bound");
    }
    binding = *object;
    return true;
}

bool read_availability(const Json_value& value, bool& available, std::string& refusal,
    Contract_failure* failure)
{
    const auto* flag = strict::member_of_type(value, "available", Json_type::BOOLEAN);
    if (flag == nullptr) {
        return fail(failure, reason::k_frame_violation, "session chat availability is missing");
    }
    available = flag->as_boolean();
    if (!available) {
        return read_reason(value, refusal, failure);
    }
    if (value.find("reason") != nullptr) {
        return fail(failure, reason::k_frame_violation, "available session chat cannot carry a refusal");
    }
    return true;
}

Json_value encode_target_impl(const Session_chat_target& target)
{
    Json_value argv = Json_value::array();
    for (const auto& argument : target.launcher_argv) {
        argv.push_back(Json_value(argument));
    }
    Json_value session = Json_value::object();
    session.set("provider_session_id", Json_value(target.provider_session_id));
    session.set("working_directory",   Json_value(target.working_directory));
    session.set("launcher_argv",       std::move(argv));
    session.set("launch_environment",  encode_launch_environment(target.launch_environment));
    Json_value correlation = Json_value::object();
    correlation.set("version",          Json_value(1));
    correlation.set("transition_nonce", Json_value(target.correlation.transition_nonce));
    Json_value payload = Json_value::object();
    payload.set("session",     std::move(session));
    payload.set("correlation", std::move(correlation));
    payload.set("binding",     target.binding);
    return payload;
}

std::optional<Session_chat_target> decode_target_impl(const Json_value& payload, Contract_failure* failure)
{
    const auto* session     = payload.find("session");
    const auto* correlation = payload.find("correlation");
    if (session == nullptr || correlation == nullptr) {
        fail(failure, reason::k_frame_violation, "session chat target or correlation is missing");
        return std::nullopt;
    }
    if (!object_members(*session,
            {"provider_session_id", "working_directory", "launcher_argv", "launch_environment"}, failure) ||
        !object_members(*correlation, {"version", "transition_nonce"}, failure))
    {
        return std::nullopt;
    }
    Session_chat_target target;
    if (!text_member(*session, "provider_session_id", k_max_session_chat_identity_bytes,
            false, target.provider_session_id, failure) ||
        !text_member(*session, "working_directory", limits::k_max_working_directory_bytes,
            false, target.working_directory, failure) ||
        !text_member(*correlation, "transition_nonce", limits::k_transition_nonce_hex_chars,
            false, target.correlation.transition_nonce, failure) ||
        !read_binding(payload, target.binding, failure))
    {
        return std::nullopt;
    }
    if (!strict::integer_member(*correlation, "version", 1, 1) ||
        !is_valid_transition_nonce_hex(target.correlation.transition_nonce))
    {
        fail(failure, reason::k_frame_violation, "session chat correlation is invalid");
        return std::nullopt;
    }
    const auto* environment = session->find("launch_environment");
    if (environment == nullptr) {
        fail(failure, reason::k_frame_violation, "session chat launch environment is missing");
        return std::nullopt;
    }
    auto decoded_environment = decode_launch_environment(*environment, failure);
    if (!decoded_environment) {
        return std::nullopt;
    }
    target.launch_environment = std::move(*decoded_environment);
    const auto* argv = strict::member_of_type(*session, "launcher_argv", Json_type::ARRAY);
    if (argv == nullptr || argv->as_array().empty()) {
        fail(failure, reason::k_frame_violation, "session chat argv is missing or empty");
        return std::nullopt;
    }
    if (argv->as_array().size() > limits::k_max_argv_entries) {
        fail(failure, reason::k_payload_too_large, "session chat argv has too many entries");
        return std::nullopt;
    }
    std::size_t bytes = 0;
    for (const auto& argument : argv->as_array()) {
        if (!argument.is_string() || argument.as_string().find('\0') != std::string::npos ||
            (target.launcher_argv.empty() && argument.as_string().empty()))
        {
            fail(failure, reason::k_frame_violation, "session chat argv entry is invalid");
            return std::nullopt;
        }
        const auto& text = argument.as_string();
        bytes += text.size();
        if (text.size() > limits::k_max_argv_entry_bytes || bytes > limits::k_max_argv_total_bytes) {
            fail(failure, reason::k_payload_too_large, "session chat argv exceeds its bound");
            return std::nullopt;
        }
        if (!is_valid_utf8(text)) {
            fail(failure, reason::k_invalid_utf8, "session chat argv is not UTF-8");
            return std::nullopt;
        }
        target.launcher_argv.push_back(text);
    }
    return target;
}

} // namespace

std::optional<Session_chat_declaration> decode_session_chat_declaration(
    const Json_value& payload, Contract_failure* out_failure)
{
    return decode_launcher_discovery_declaration(payload, out_failure);
}

bool validate_session_chat_declaration(const Json_value& payload, Contract_failure* out_failure)
{
    return decode_session_chat_declaration(payload, out_failure).has_value();
}

Json_value encode_session_chat_offer(const Session_chat_offer&)
{
    Json_value result = Json_value::object();
    result.set("version", Json_value(k_session_chat_version));
    return result;
}

std::optional<Session_chat_offer> decode_session_chat_offer(
    const Json_value& payload, Contract_failure* out_failure)
{
    if (!record_version(payload, out_failure) || !object_members(payload, {"version"}, out_failure)) {
        return std::nullopt;
    }
    return Session_chat_offer{};
}

Json_value encode_session_chat_preparation(const Session_chat_preparation& preparation)
{
    Json_value payload = encode_session_chat_offer();
    payload.set("available", Json_value(preparation.available));
    if (preparation.available) {
        payload.set("binding", preparation.binding);
    }
    else {
        payload.set("reason", Json_value(preparation.reason));
    }
    return payload;
}

std::optional<Session_chat_preparation> decode_session_chat_preparation(
    const Json_value& payload, Contract_failure* out_failure)
{
    if (!record_version(payload, out_failure) ||
        !object_members(payload, {"version", "available", "binding", "reason"}, out_failure))
    {
        return std::nullopt;
    }
    Session_chat_preparation result;
    if (!read_availability(payload, result.available, result.reason, out_failure)) {
        return std::nullopt;
    }
    if (result.available) {
        if (!read_binding(payload, result.binding, out_failure)) {
            return std::nullopt;
        }
    }
    else
    if (payload.find("binding") != nullptr) {
        fail(out_failure, reason::k_frame_violation, "unavailable session chat cannot carry a binding");
        return std::nullopt;
    }
    return result;
}

namespace {
constexpr strict::Name_entry<Session_chat_phase> k_phases[] = {
    {Session_chat_phase::UNKNOWN, "unknown"}, {Session_chat_phase::FINAL, "final"},
    {Session_chat_phase::COMMENTARY, "commentary"},
};
constexpr strict::Name_entry<Session_chat_record_kind> k_record_kinds[] = {
    {Session_chat_record_kind::TEXT, "text"}, {Session_chat_record_kind::REASONING, "reasoning"},
    {Session_chat_record_kind::TOOL_CALL, "tool_call"}, {Session_chat_record_kind::TOOL_RESULT, "tool_result"},
    {Session_chat_record_kind::ATTACHMENT, "attachment"},
};
constexpr strict::Name_entry<Session_chat_change_kind> k_change_kinds[] = {
    {Session_chat_change_kind::RESET, "reset"}, {Session_chat_change_kind::UPSERT, "upsert"},
    {Session_chat_change_kind::APPEND_TEXT, "append_text"}, {Session_chat_change_kind::REMOVE, "remove"},
};

bool nonce_member(const Json_value& value, const char* name, std::string& result, Contract_failure* failure)
{
    if (!text_member(value, name, 32, false, result, failure)) {
        return false;
    }
    return is_valid_generation_nonce_hex(result) ||
        fail(failure, reason::k_frame_violation, "session chat identity is not a lowercase hexadecimal nonce");
}

bool boolean_member(const Json_value& value, const char* name, bool& result, Contract_failure* failure)
{
    const auto* member = strict::member_of_type(value, name, Json_type::BOOLEAN);
    if (!member) {
        return fail(failure, reason::k_frame_violation, "session chat flag is missing or invalid");
    }
    result = member->as_boolean();
    return true;
}

bool input_readiness(const Json_value& value, bool& available, std::string& refusal, Contract_failure* failure)
{
    if (!boolean_member(value, "input_available", available, failure)) {
        return false;
    }
    const auto* code = strict::string_member(value, "input_reason");
    if (available) {
        return value.find("input_reason") == nullptr ||
            fail(failure, reason::k_frame_violation, "available chat input cannot carry a refusal");
    }
    if (!code || !is_valid_reason_code(*code)) {
        return fail(failure, reason::k_frame_violation, "unavailable chat input requires a reason code");
    }
    refusal = *code;
    return true;
}

void encode_input_readiness(Json_value& value, bool available, const std::string& reason)
{
    value.set("input_available", Json_value(available));
    if (!available) {
        value.set("input_reason", Json_value(reason));
    }
}
} // namespace

const char* session_chat_phase_name(Session_chat_phase phase) { return strict::name_of(k_phases, phase); }
const char* session_chat_record_kind_name(Session_chat_record_kind kind) { return strict::name_of(k_record_kinds, kind); }
const char* session_chat_change_kind_name(Session_chat_change_kind kind) { return strict::name_of(k_change_kinds, kind); }
const char* session_chat_disposition_name(Session_chat_disposition disposition) { return strict::name_of(k_dispositions, disposition); }

Json_value encode_session_chat_target(const Session_chat_target& target) { return encode_target_impl(target); }
std::optional<Session_chat_target> decode_session_chat_target(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"session", "correlation", "binding"}, failure)) {
        return std::nullopt;
    }
    return decode_target_impl(payload, failure);
}

Json_value encode_session_chat_record(const Session_chat_record& record)
{
    auto result = Json_value::object();
    result.set("id", Json_value(record.id));
    result.set("role", Json_value(record.role));
    result.set("phase", Json_value(session_chat_phase_name(record.phase)));
    result.set("kind", Json_value(session_chat_record_kind_name(record.kind)));
    result.set("label", Json_value(record.label));
    result.set("text", Json_value(record.text));
    return result;
}
std::optional<Session_chat_record> decode_session_chat_record(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"id", "role", "phase", "kind", "label", "text"}, failure)) {
        return std::nullopt;
    }
    Session_chat_record result;
    const auto* phase_name = strict::string_member(payload, "phase");
    const auto* kind_name = strict::string_member(payload, "kind");
    const auto phase = phase_name ? strict::value_of(k_phases, *phase_name) : std::nullopt;
    const auto kind = kind_name ? strict::value_of(k_record_kinds, *kind_name) : std::nullopt;
    if (!phase || !kind) {
        fail(failure, reason::k_frame_violation, "session chat record vocabulary is invalid");
        return std::nullopt;
    }
    result.phase = *phase;
    result.kind = *kind;
    if (!text_member(payload, "id", k_max_session_chat_identity_bytes, false, result.id, failure) ||
        !text_member(payload, "role", k_max_session_chat_role_bytes, false, result.role, failure) ||
        !text_member(payload, "label", k_max_session_chat_label_bytes, true, result.label, failure) ||
        !text_member(payload, "text", k_max_session_chat_text_chunk_bytes, true, result.text, failure))
    {
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_change(const Session_chat_change& change)
{
    auto result = Json_value::object();
    result.set("kind", Json_value(session_chat_change_kind_name(change.kind)));
    if (change.kind == Session_chat_change_kind::UPSERT) {
        result.set("record", encode_session_chat_record(change.record));
        result.set("after_id", Json_value(change.after_id));
    }
    else if (change.kind == Session_chat_change_kind::APPEND_TEXT) {
        result.set("id", Json_value(change.id));
        result.set("text", Json_value(change.text));
    }
    else if (change.kind == Session_chat_change_kind::REMOVE) {
        result.set("id", Json_value(change.id));
    }
    return result;
}
std::optional<Session_chat_change> decode_session_chat_change(const Json_value& payload, Contract_failure* failure)
{
    const auto* name = strict::string_member(payload, "kind");
    const auto kind = name ? strict::value_of(k_change_kinds, *name) : std::nullopt;
    if (!kind) {
        fail(failure, reason::k_frame_violation, "session chat change kind is invalid");
        return std::nullopt;
    }
    Session_chat_change result;
    result.kind = *kind;
    if (*kind == Session_chat_change_kind::RESET) {
        if (!object_members(payload, {"kind"}, failure)) return std::nullopt;
    }
    else if (*kind == Session_chat_change_kind::UPSERT) {
        if (!object_members(payload, {"kind", "record", "after_id"}, failure)) return std::nullopt;
        const auto* record = payload.find("record");
        auto decoded = record ? decode_session_chat_record(*record, failure) : std::nullopt;
        if (!record) fail(failure, reason::k_frame_violation, "upsert requires a record");
        if (!decoded || !text_member(payload, "after_id", k_max_session_chat_identity_bytes, true,
                result.after_id, failure)) return std::nullopt;
        result.record = std::move(*decoded);
        if (result.record.id == result.after_id) {
            fail(failure, reason::k_frame_violation, "chat record cannot follow itself");
            return std::nullopt;
        }
    }
    else {
        const bool append = *kind == Session_chat_change_kind::APPEND_TEXT;
        if (!(append ? object_members(payload, {"kind", "id", "text"}, failure) :
                object_members(payload, {"kind", "id"}, failure)) ||
            !text_member(payload, "id", k_max_session_chat_identity_bytes, false, result.id, failure) ||
            (append && !text_member(payload, "text", k_max_session_chat_text_chunk_bytes, false, result.text, failure)))
            return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_open_request(const Session_chat_open_request& request)
{
    auto result = encode_target_impl(request.target);
    result.set("subscription_id", Json_value(request.subscription_id));
    return result;
}
std::optional<Session_chat_open_request> decode_session_chat_open_request(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"session", "correlation", "binding", "subscription_id"}, failure)) return std::nullopt;
    auto target = decode_target_impl(payload, failure);
    Session_chat_open_request result;
    if (!target || !nonce_member(payload, "subscription_id", result.subscription_id, failure)) return std::nullopt;
    result.target = std::move(*target);
    return result;
}
Json_value encode_session_chat_open_result(const Session_chat_open_result& result)
{
    auto value = Json_value::object();
    value.set("available", Json_value(result.available));
    if (result.available) {
        value.set("stream_id", Json_value(result.stream_id));
        encode_input_readiness(value, result.input_available, result.input_reason);
    }
    else value.set("reason", Json_value(result.reason));
    return value;
}
std::optional<Session_chat_open_result> decode_session_chat_open_result(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"available", "reason", "stream_id", "input_available", "input_reason"}, failure)) return std::nullopt;
    Session_chat_open_result result;
    if (!read_availability(payload, result.available, result.reason, failure)) return std::nullopt;
    if (result.available) {
        if (!nonce_member(payload, "stream_id", result.stream_id, failure) ||
            !input_readiness(payload, result.input_available, result.input_reason, failure)) return std::nullopt;
    }
    else if (payload.find("stream_id") || payload.find("input_available") || payload.find("input_reason")) {
        fail(failure, reason::k_frame_violation, "unavailable chat cannot carry a stream or input readiness");
        return std::nullopt;
    }
    return result;
}
Json_value encode_session_chat_observe_request(const Session_chat_observe_request& request)
{
    auto result = Json_value::object();
    result.set("stream_id", Json_value(request.stream_id));
    result.set("cursor", Json_value(request.cursor));
    result.set("limit", Json_value(static_cast<int>(request.limit)));
    result.set("window_ms", Json_value(request.window_ms));
    return result;
}
std::optional<Session_chat_observe_request> decode_session_chat_observe_request(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"stream_id", "cursor", "limit", "window_ms"}, failure)) return std::nullopt;
    Session_chat_observe_request result;
    if (!nonce_member(payload, "stream_id", result.stream_id, failure) ||
        !text_member(payload, "cursor", k_max_session_chat_cursor_bytes, true, result.cursor, failure)) return std::nullopt;
    const auto limit = strict::integer_member(payload, "limit", 1, k_max_session_chat_changes);
    const auto window = strict::integer_member(payload, "window_ms", k_session_chat_window_ms, k_session_chat_window_ms);
    if (!limit || !window) {
        fail(failure, reason::k_frame_violation, "session chat observe limit or window is invalid");
        return std::nullopt;
    }
    result.limit = static_cast<std::uint32_t>(*limit);
    result.window_ms = static_cast<int>(*window);
    return result;
}
Json_value encode_session_chat_batch(const Session_chat_batch& batch)
{
    auto result = Json_value::object();
    result.set("cursor", Json_value(batch.cursor));
    auto changes = Json_value::array();
    for (const auto& change : batch.changes) changes.push_back(encode_session_chat_change(change));
    result.set("changes", std::move(changes));
    result.set("more", Json_value(batch.more));
    encode_input_readiness(result, batch.input_available, batch.input_reason);
    return result;
}
std::optional<Session_chat_batch> decode_session_chat_batch(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"cursor", "changes", "more", "input_available", "input_reason"}, failure)) return std::nullopt;
    if (serialize_json(payload).size() > k_max_session_chat_batch_bytes) {
        fail(failure, reason::k_payload_too_large, "encoded session chat batch exceeds its bound");
        return std::nullopt;
    }
    Session_chat_batch result;
    if (!text_member(payload, "cursor", k_max_session_chat_cursor_bytes, true, result.cursor, failure) ||
        !boolean_member(payload, "more", result.more, failure) ||
        !input_readiness(payload, result.input_available, result.input_reason, failure)) return std::nullopt;
    const auto* changes = strict::member_of_type(payload, "changes", Json_type::ARRAY);
    if (!changes || changes->as_array().size() > k_max_session_chat_changes) {
        fail(failure, reason::k_frame_violation, "session chat changes are missing or exceed their bound");
        return std::nullopt;
    }
    for (const auto& value : changes->as_array()) {
        auto change = decode_session_chat_change(value, failure);
        if (!change) return std::nullopt;
        result.changes.push_back(std::move(*change));
    }
    if ((result.changes.empty() && result.more) || (!result.changes.empty() && result.cursor.empty())) {
        fail(failure, reason::k_frame_violation, "session chat batch cursor or continuation is invalid");
        return std::nullopt;
    }
    return result;
}
Json_value encode_session_chat_close_request(const Session_chat_close_request& request)
{
    auto result = Json_value::object();
    result.set("stream_id", Json_value(request.stream_id));
    return result;
}
std::optional<Session_chat_close_request> decode_session_chat_close_request(const Json_value& payload, Contract_failure* failure)
{
    Session_chat_close_request result;
    if (!object_members(payload, {"stream_id"}, failure) ||
        !nonce_member(payload, "stream_id", result.stream_id, failure)) return std::nullopt;
    return result;
}
Json_value encode_session_chat_submit_request(const Session_chat_submit_request& request)
{
    auto result = Json_value::object();
    result.set("stream_id", Json_value(request.stream_id));
    result.set("message_id", Json_value(request.message_id));
    result.set("text", Json_value(request.text));
    return result;
}
std::optional<Session_chat_submit_request> decode_session_chat_submit_request(const Json_value& payload, Contract_failure* failure)
{
    Session_chat_submit_request result;
    if (!object_members(payload, {"stream_id", "message_id", "text"}, failure) ||
        !nonce_member(payload, "stream_id", result.stream_id, failure) ||
        !nonce_member(payload, "message_id", result.message_id, failure) ||
        !text_member(payload, "text", k_max_session_chat_submit_bytes, false, result.text, failure)) return std::nullopt;
    return result;
}
Json_value encode_session_chat_submit_result(const Session_chat_submit_result& result)
{
    auto payload = Json_value::object();
    payload.set("disposition", Json_value(session_chat_disposition_name(result.disposition)));
    if (result.disposition == Session_chat_disposition::ACCEPTED) {
        if (result.receipt) payload.set("receipt", Json_value(*result.receipt));
    }
    else payload.set("reason", Json_value(result.reason));
    return payload;
}
std::optional<Session_chat_submit_result> decode_session_chat_submit_result(const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"disposition", "reason", "receipt"}, failure)) return std::nullopt;
    const auto* name = strict::string_member(payload, "disposition");
    const auto disposition = name ? strict::value_of(k_dispositions, *name) : std::nullopt;
    if (!disposition) {
        fail(failure, reason::k_frame_violation, "session chat disposition is invalid");
        return std::nullopt;
    }
    Session_chat_submit_result result;
    result.disposition = *disposition;
    if (*disposition == Session_chat_disposition::ACCEPTED) {
        if (payload.find("reason")) {
            fail(failure, reason::k_frame_violation, "accepted chat input cannot carry a refusal");
            return std::nullopt;
        }
        if (payload.find("receipt")) {
            std::string receipt;
            if (!text_member(payload, "receipt", k_max_session_chat_identity_bytes, false, receipt, failure)) return std::nullopt;
            result.receipt = std::move(receipt);
        }
    }
    else {
        if (!read_reason(payload, result.reason, failure)) return std::nullopt;
        if (payload.find("receipt")) {
            fail(failure, reason::k_frame_violation, "unaccepted chat input cannot carry a receipt");
            return std::nullopt;
        }
    }
    return result;
}

} // namespace logonomic::cli_addon
