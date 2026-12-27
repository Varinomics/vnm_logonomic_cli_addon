#include "logonomic_cli_addon/session_chat.h"

#include "logonomic_cli_addon/capability_ids.h"
#include "logonomic_cli_addon/limits.h"
#include "logonomic_cli_addon/session_contracts.h"

#include "strict_json.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <unordered_set>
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

// What a person writes, answers or does in a widget is as long as it is. Only
// the frame that carries it bounds it.
constexpr std::size_t k_unbounded = std::numeric_limits<std::size_t>::max();

bool fail(Contract_failure* failure, const char* code, const char* detail)
{
    if (failure != nullptr) {
        *failure = {code, detail};
    }
    return false;
}

bool known_members(const Json_value& value, std::initializer_list<std::string_view> members,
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

bool object_members(const Json_value& value, std::initializer_list<std::string_view> members,
    Contract_failure* failure)
{
    if (!known_members(value, members, failure)) {
        return false;
    }
    if (serialize_json(value).size() > k_max_session_chat_batch_bytes) {
        return fail(failure, reason::k_payload_too_large, "session chat value exceeds its wire bound");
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
            true, target.provider_session_id, failure) ||
        !text_member(*session, "working_directory", limits::k_max_working_directory_bytes,
            false, target.working_directory, failure) ||
        !text_member(*correlation, "transition_nonce", limits::k_transition_nonce_hex_chars,
            true, target.correlation.transition_nonce, failure) ||
        !read_binding(payload, target.binding, failure))
    {
        return std::nullopt;
    }
    if (!strict::integer_member(*correlation, "version", 1, 1) ||
        (!target.correlation.transition_nonce.empty() &&
            !is_valid_transition_nonce_hex(target.correlation.transition_nonce)))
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
    {Session_chat_phase::UNKNOWN,    "unknown"},
    {Session_chat_phase::FINAL,      "final"},
    {Session_chat_phase::COMMENTARY, "commentary"},
};
constexpr strict::Name_entry<Session_chat_record_kind> k_record_kinds[] = {
    {Session_chat_record_kind::TEXT,        "text"},
    {Session_chat_record_kind::MARKDOWN,    "markdown"},
    {Session_chat_record_kind::REASONING,   "reasoning"},
    {Session_chat_record_kind::TOOL_CALL,   "tool_call"},
    {Session_chat_record_kind::TOOL_RESULT, "tool_result"},
    {Session_chat_record_kind::IMAGE,       "image"},
    {Session_chat_record_kind::AUDIO,       "audio"},
    {Session_chat_record_kind::VIDEO,       "video"},
    {Session_chat_record_kind::FILE,        "file"},
    {Session_chat_record_kind::WIDGET,      "widget"},
};
constexpr strict::Name_entry<Session_chat_record_state> k_record_states[] = {
    {Session_chat_record_state::IN_PROGRESS, "in_progress"},
    {Session_chat_record_state::COMPLETED,   "completed"},
    {Session_chat_record_state::FAILED,      "failed"},
    {Session_chat_record_state::CANCELLED,   "cancelled"},
};
constexpr strict::Name_entry<Session_chat_request_kind> k_request_kinds[] = {
    {Session_chat_request_kind::APPROVAL, "approval"},
    {Session_chat_request_kind::FORM,     "form"},
    {Session_chat_request_kind::CHOICE,   "choice"},
    {Session_chat_request_kind::URL,      "url"},
};
constexpr strict::Name_entry<Session_chat_change_kind> k_change_kinds[] = {
    {Session_chat_change_kind::RESET,          "reset"},
    {Session_chat_change_kind::UPSERT,         "upsert"},
    {Session_chat_change_kind::APPEND_TEXT,    "append_text"},
    {Session_chat_change_kind::REMOVE,         "remove"},
    {Session_chat_change_kind::REQUEST_UPSERT, "request_upsert"},
    {Session_chat_change_kind::REQUEST_REMOVE, "request_remove"},
};
constexpr strict::Name_entry<Session_chat_history_coverage> k_history_coverages[] = {
    {Session_chat_history_coverage::COMPLETE,        "complete"},
    {Session_chat_history_coverage::RETAINED_WINDOW, "retained_window"},
};
constexpr strict::Name_entry<Session_chat_input_kind> k_input_kinds[] = {
    {Session_chat_input_kind::TEXT,  "text"},
    {Session_chat_input_kind::IMAGE, "image"},
    {Session_chat_input_kind::AUDIO, "audio"},
    {Session_chat_input_kind::FILE,  "file"},
};
constexpr strict::Name_entry<Session_chat_response_kind> k_response_kinds[] = {
    {Session_chat_response_kind::ANSWER, "answer"},
    {Session_chat_response_kind::CANCEL, "cancel"},
};
constexpr std::string_view k_feature_ids[] = {
    "text", "markdown", "reasoning", "tools", "image", "audio", "video", "file",
    "input_text", "input_image", "input_audio", "input_file",
    "approval", "form", "choice", "url", "resources", "widgets",
};

bool nonce_member(const Json_value& value, const char* name,
    std::string& result, Contract_failure* failure)
{
    if (!text_member(value, name, 32, false, result, failure)) {
        return false;
    }
    return is_valid_generation_nonce_hex(result) ||
        fail(failure, reason::k_frame_violation, "session chat identity is not a lowercase hexadecimal nonce");
}

bool identity_member(const Json_value& value, const char* name,
    std::string& result, Contract_failure* failure, bool allow_empty = false)
{
    return text_member(value, name, k_max_session_chat_identity_bytes, allow_empty, result, failure);
}

bool boolean_member(const Json_value& value, const char* name,
    bool& result, Contract_failure* failure)
{
    const auto* member = strict::member_of_type(value, name, Json_type::BOOLEAN);
    if (!member) {
        return fail(failure, reason::k_frame_violation, "session chat flag is missing or invalid");
    }
    result = member->as_boolean();
    return true;
}

bool integer_member(const Json_value& value, const char* name,
    std::uint64_t minimum, std::uint64_t maximum, std::uint64_t& result, Contract_failure* failure)
{
    auto number = strict::integer_member(value, name,
        static_cast<std::int64_t>(minimum), static_cast<std::int64_t>(maximum));
    if (!number) {
        return fail(failure, reason::k_frame_violation, "session chat integer is outside its bound");
    }
    result = static_cast<std::uint64_t>(*number);
    return true;
}

template <class Enum, std::size_t Size>
bool enum_member(const Json_value& value, const char* member,
    const strict::Name_entry<Enum> (&names)[Size], Enum& result, Contract_failure* failure)
{
    const auto* name = strict::string_member(value, member);
    const auto decoded = name ? strict::value_of(names, *name) : std::nullopt;
    if (!decoded) {
        return fail(failure, reason::k_frame_violation, "session chat vocabulary is invalid");
    }
    result = *decoded;
    return true;
}

bool data_member(const Json_value& value, const char* name,
    Json_value& result, Contract_failure* failure, std::size_t maximum = k_max_session_chat_data_bytes)
{
    const auto* member = strict::member_of_type(value, name, Json_type::OBJECT);
    if (!member) {
        return fail(failure, reason::k_frame_violation, "session chat structured data is not an object");
    }
    const auto bytes = serialize_json(*member);
    if (bytes.size() > maximum) {
        return fail(failure, reason::k_payload_too_large, "session chat structured data requires a resource");
    }
    Json_parse_limits bounds;
    bounds.max_bytes = maximum;
    bounds.max_string_bytes = maximum;
    if (!parse_json(bytes, bounds, nullptr)) {
        return fail(failure, reason::k_frame_violation, "session chat structured data is invalid");
    }
    result = *member;
    return true;
}

bool readiness(const Json_value& value, const char* flag, const char* reason_name,
    bool& available, std::string& refusal, Contract_failure* failure)
{
    if (!boolean_member(value, flag, available, failure)) {
        return false;
    }
    const auto* code = strict::string_member(value, reason_name);
    if (available) {
        return value.find(reason_name) == nullptr ||
            fail(failure, reason::k_frame_violation, "available chat input cannot carry a refusal");
    }
    if (!code || !is_valid_reason_code(*code)) {
        return fail(failure, reason::k_frame_violation, "unavailable chat input requires a reason code");
    }
    refusal = *code;
    return true;
}

void encode_readiness(Json_value& value, const char* flag, const char* reason_name,
    bool available, const std::string& reason)
{
    value.set(flag, Json_value(available));
    if (!available) {
        value.set(reason_name, Json_value(reason));
    }
}

bool read_resource_member(const Json_value& value, const char* name,
    std::optional<Session_chat_resource>& result, Contract_failure* failure)
{
    const auto* member = value.find(name);
    if (!member) {
        return true;
    }
    result = decode_session_chat_resource(*member, failure);
    return result.has_value();
}

Json_value encode_features(const std::vector<Session_chat_feature>& features)
{
    auto result = Json_value::array();
    for (const auto& feature : features) {
        result.push_back(encode_session_chat_feature(feature));
    }
    return result;
}

bool read_features(const Json_value& value, std::vector<Session_chat_feature>& result,
    Contract_failure* failure)
{
    const auto* features = strict::member_of_type(value, "features", Json_type::ARRAY);
    if (!features || features->as_array().size() > std::size(k_feature_ids)) {
        return fail(failure, reason::k_frame_violation, "session chat features are missing or exceed their bound");
    }
    std::unordered_set<std::string> ids;
    for (const auto& feature : features->as_array()) {
        auto decoded = decode_session_chat_feature(feature, failure);
        if (!decoded) {
            return false;
        }
        if (!ids.insert(decoded->id).second) {
            return fail(failure, reason::k_frame_violation, "session chat feature is repeated");
        }
        result.push_back(std::move(*decoded));
    }
    return true;
}

bool mutation_identity(const Json_value& value, std::string& stream_id,
    std::string& operation_id, Contract_failure* failure)
{
    return nonce_member(value, "stream_id", stream_id, failure) &&
        nonce_member(value, "operation_id", operation_id, failure);
}

Json_value encode_mutation_identity(const std::string& stream_id, const std::string& operation_id)
{
    auto value = Json_value::object();
    value.set("stream_id", Json_value(stream_id));
    value.set("operation_id", Json_value(operation_id));
    return value;
}
} // namespace

const char* session_chat_phase_name(Session_chat_phase phase) { return strict::name_of(k_phases, phase); }
const char* session_chat_record_kind_name(Session_chat_record_kind kind) { return strict::name_of(k_record_kinds, kind); }
const char* session_chat_record_state_name(Session_chat_record_state state) { return strict::name_of(k_record_states, state); }
const char* session_chat_request_kind_name(Session_chat_request_kind kind) { return strict::name_of(k_request_kinds, kind); }
const char* session_chat_change_kind_name(Session_chat_change_kind kind) { return strict::name_of(k_change_kinds, kind); }
const char* session_chat_history_coverage_name(Session_chat_history_coverage coverage)
{
    return strict::name_of(k_history_coverages, coverage);
}
const char* session_chat_input_kind_name(Session_chat_input_kind kind) { return strict::name_of(k_input_kinds, kind); }
const char* session_chat_response_kind_name(Session_chat_response_kind kind) { return strict::name_of(k_response_kinds, kind); }
const char* session_chat_disposition_name(Session_chat_disposition disposition)
{
    return strict::name_of(k_dispositions, disposition);
}

Json_value encode_session_chat_target(const Session_chat_target& target) { return encode_target_impl(target); }
std::optional<Session_chat_target> decode_session_chat_target(
    const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"session", "correlation", "binding"}, failure)) {
        return std::nullopt;
    }
    return decode_target_impl(payload, failure);
}

Json_value encode_session_chat_feature(const Session_chat_feature& feature)
{
    auto value = Json_value::object();
    value.set("id", Json_value(feature.id));
    encode_readiness(value, "available", "reason", feature.available, feature.reason);
    return value;
}
std::optional<Session_chat_feature> decode_session_chat_feature(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_feature result;
    if (!object_members(payload, {"id", "available", "reason"}, failure) ||
        !identity_member(payload, "id", result.id, failure) ||
        !read_availability(payload, result.available, result.reason, failure))
    {
        return std::nullopt;
    }
    if (std::find(std::begin(k_feature_ids), std::end(k_feature_ids), result.id) == std::end(k_feature_ids)) {
        fail(failure, reason::k_frame_violation, "session chat feature is unknown");
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_resource(const Session_chat_resource& resource)
{
    auto value = Json_value::object();
    value.set("id", Json_value(resource.id));
    value.set("version", Json_value(resource.version));
    value.set("mime_type", Json_value(resource.mime_type));
    value.set("byte_length", Json_value(resource.byte_length));
    return value;
}
std::optional<Session_chat_resource> decode_session_chat_resource(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_resource result;
    if (!object_members(payload, {"id", "version", "mime_type", "byte_length"}, failure) ||
        !identity_member(payload, "id", result.id, failure) ||
        !identity_member(payload, "version", result.version, failure) ||
        !text_member(payload, "mime_type", 256, false, result.mime_type, failure) ||
        !integer_member(payload, "byte_length", 0, k_max_session_chat_resource_bytes,
            result.byte_length, failure))
    {
        return std::nullopt;
    }
    if (result.mime_type.find('/') == std::string::npos ||
        result.mime_type.find_first_of("\r\n") != std::string::npos)
    {
        fail(failure, reason::k_frame_violation, "session chat MIME type is invalid");
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_record(const Session_chat_record& record)
{
    auto result = Json_value::object();
    result.set("id", Json_value(record.id));
    result.set("message_id", Json_value(record.message_id));
    result.set("turn_id", Json_value(record.turn_id));
    result.set("role", Json_value(record.role));
    result.set("phase", Json_value(session_chat_phase_name(record.phase)));
    result.set("kind", Json_value(session_chat_record_kind_name(record.kind)));
    result.set("state", Json_value(session_chat_record_state_name(record.state)));
    result.set("revision", Json_value(record.revision));
    result.set("label", Json_value(record.label));
    result.set("text", Json_value(record.text));
    result.set("tool_call_id", Json_value(record.tool_call_id));
    result.set("data", record.data);
    if (record.resource) {
        result.set("resource", encode_session_chat_resource(*record.resource));
    }
    if (record.data_resource) {
        result.set("data_resource", encode_session_chat_resource(*record.data_resource));
    }
    if (record.widget) {
        auto widget = Json_value::object();
        widget.set("id", Json_value(record.widget->id));
        widget.set("tool_call_id", Json_value(record.widget->tool_call_id));
        widget.set("resource", encode_session_chat_resource(record.widget->resource));
        widget.set("data", record.widget->data);
        result.set("widget", std::move(widget));
    }
    return result;
}
std::optional<Session_chat_record> decode_session_chat_record(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_record result;
    if (!object_members(payload, {"id", "message_id", "turn_id", "role", "phase", "kind",
            "state", "revision", "label", "text", "tool_call_id", "data", "resource",
            "data_resource", "widget"}, failure) ||
        !identity_member(payload, "id", result.id, failure) ||
        !identity_member(payload, "message_id", result.message_id, failure) ||
        !identity_member(payload, "turn_id", result.turn_id, failure, true) ||
        !identity_member(payload, "tool_call_id", result.tool_call_id, failure, true) ||
        !text_member(payload, "role", k_max_session_chat_role_bytes, false, result.role, failure) ||
        !text_member(payload, "label", k_max_session_chat_label_bytes, true, result.label, failure) ||
        !text_member(payload, "text", k_max_session_chat_text_chunk_bytes, true, result.text, failure) ||
        !enum_member(payload, "phase", k_phases, result.phase, failure) ||
        !enum_member(payload, "kind", k_record_kinds, result.kind, failure) ||
        !enum_member(payload, "state", k_record_states, result.state, failure) ||
        !integer_member(payload, "revision", 1, k_max_session_chat_revision, result.revision, failure) ||
        !data_member(payload, "data", result.data, failure) ||
        !read_resource_member(payload, "resource", result.resource, failure) ||
        !read_resource_member(payload, "data_resource", result.data_resource, failure))
    {
        return std::nullopt;
    }
    if (const auto* widget = payload.find("widget")) {
        Session_chat_widget decoded;
        if (!object_members(*widget, {"id", "tool_call_id", "resource", "data"}, failure) ||
            !identity_member(*widget, "id", decoded.id, failure) ||
            !identity_member(*widget, "tool_call_id", decoded.tool_call_id, failure) ||
            !data_member(*widget, "data", decoded.data, failure))
        {
            return std::nullopt;
        }
        const auto* resource = widget->find("resource");
        auto reference = resource ? decode_session_chat_resource(*resource, failure) : std::nullopt;
        if (!reference || result.kind != Session_chat_record_kind::WIDGET ||
            decoded.tool_call_id != result.tool_call_id)
        {
            fail(failure, reason::k_frame_violation, "session chat widget origin or resource is invalid");
            return std::nullopt;
        }
        decoded.resource = std::move(*reference);
        result.widget = std::move(decoded);
    }
    if (result.kind == Session_chat_record_kind::WIDGET && !result.widget) {
        fail(failure, reason::k_frame_violation, "session chat widget descriptor is missing");
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_pending_request(const Session_chat_pending_request& request)
{
    auto value = Json_value::object();
    value.set("id", Json_value(request.id));
    value.set("revision", Json_value(request.revision));
    value.set("kind", Json_value(session_chat_request_kind_name(request.kind)));
    value.set("message_id", Json_value(request.message_id));
    value.set("record_id", Json_value(request.record_id));
    value.set("title", Json_value(request.title));
    value.set("prompt", Json_value(request.prompt));
    value.set("data", request.data);
    if (request.data_resource) {
        value.set("data_resource", encode_session_chat_resource(*request.data_resource));
    }
    encode_readiness(value, "response_available", "response_reason",
        request.response_available, request.response_reason);
    return value;
}
std::optional<Session_chat_pending_request> decode_session_chat_pending_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_pending_request result;
    if (!object_members(payload, {"id", "revision", "kind", "message_id", "record_id", "title",
            "prompt", "data", "data_resource", "response_available", "response_reason"}, failure) ||
        !identity_member(payload, "id", result.id, failure) ||
        !integer_member(payload, "revision", 1, k_max_session_chat_revision, result.revision, failure) ||
        !enum_member(payload, "kind", k_request_kinds, result.kind, failure) ||
        !identity_member(payload, "message_id", result.message_id, failure, true) ||
        !identity_member(payload, "record_id", result.record_id, failure, true) ||
        !text_member(payload, "title", k_max_session_chat_label_bytes, true, result.title, failure) ||
        !text_member(payload, "prompt", k_max_session_chat_text_chunk_bytes, true, result.prompt, failure) ||
        !data_member(payload, "data", result.data, failure) ||
        !read_resource_member(payload, "data_resource", result.data_resource, failure) ||
        !readiness(payload, "response_available", "response_reason",
            result.response_available, result.response_reason, failure))
    {
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_change(const Session_chat_change& change)
{
    auto result = Json_value::object();
    result.set("kind", Json_value(session_chat_change_kind_name(change.kind)));
    switch (change.kind) {
        case Session_chat_change_kind::RESET:
            break;
        case Session_chat_change_kind::UPSERT:
            result.set("record", encode_session_chat_record(change.record));
            result.set("after_id", Json_value(change.after_id));
            break;
        case Session_chat_change_kind::APPEND_TEXT:
            result.set("id", Json_value(change.id));
            result.set("text", Json_value(change.text));
            result.set("revision", Json_value(change.revision));
            break;
        case Session_chat_change_kind::REQUEST_UPSERT:
            result.set("request", encode_session_chat_pending_request(change.request));
            break;
        case Session_chat_change_kind::REMOVE:
        case Session_chat_change_kind::REQUEST_REMOVE:
            result.set("id", Json_value(change.id));
            break;
    }
    return result;
}
std::optional<Session_chat_change> decode_session_chat_change(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_change result;
    if (!enum_member(payload, "kind", k_change_kinds, result.kind, failure)) {
        return std::nullopt;
    }
    switch (result.kind) {
        case Session_chat_change_kind::RESET:
            if (!object_members(payload, {"kind"}, failure)) {
                return std::nullopt;
            }
            break;
        case Session_chat_change_kind::UPSERT: {
            if (!object_members(payload, {"kind", "record", "after_id"}, failure) ||
                !identity_member(payload, "after_id", result.after_id, failure, true))
            {
                return std::nullopt;
            }
            const auto* record = payload.find("record");
            auto decoded = record ? decode_session_chat_record(*record, failure) : std::nullopt;
            if (!decoded || decoded->id == result.after_id) {
                fail(failure, reason::k_frame_violation, "session chat upsert or position is invalid");
                return std::nullopt;
            }
            result.record = std::move(*decoded);
            break;
        }
        case Session_chat_change_kind::APPEND_TEXT:
            if (!object_members(payload, {"kind", "id", "text", "revision"}, failure) ||
                !identity_member(payload, "id", result.id, failure) ||
                !text_member(payload, "text", k_max_session_chat_text_chunk_bytes,
                    false, result.text, failure) ||
                !integer_member(payload, "revision", 1, k_max_session_chat_revision,
                    result.revision, failure))
            {
                return std::nullopt;
            }
            break;
        case Session_chat_change_kind::REQUEST_UPSERT: {
            if (!object_members(payload, {"kind", "request"}, failure)) {
                return std::nullopt;
            }
            const auto* request = payload.find("request");
            auto decoded = request ? decode_session_chat_pending_request(*request, failure) : std::nullopt;
            if (!decoded) {
                fail(failure, reason::k_frame_violation, "session chat request upsert is invalid");
                return std::nullopt;
            }
            result.request = std::move(*decoded);
            break;
        }
        case Session_chat_change_kind::REMOVE:
        case Session_chat_change_kind::REQUEST_REMOVE:
            if (!object_members(payload, {"kind", "id"}, failure) ||
                !identity_member(payload, "id", result.id, failure))
            {
                return std::nullopt;
            }
            break;
    }
    return result;
}

Json_value encode_session_chat_list_request(const Session_chat_list_request& request)
{
    auto result = encode_target_impl(request.target);
    result.set("cursor", Json_value(request.cursor));
    result.set("limit", Json_value(static_cast<int>(request.limit)));
    return result;
}
std::optional<Session_chat_list_request> decode_session_chat_list_request(
    const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload, {"session", "correlation", "binding", "cursor", "limit"}, failure)) {
        return std::nullopt;
    }
    auto target = decode_target_impl(payload, failure);
    Session_chat_list_request result;
    std::uint64_t limit = 0;
    if (!target || !text_member(payload, "cursor", k_max_session_chat_cursor_bytes,
            true, result.cursor, failure) ||
        !integer_member(payload, "limit", 1, k_max_session_chat_candidates, limit, failure))
    {
        return std::nullopt;
    }
    result.target = std::move(*target);
    result.limit = static_cast<std::uint32_t>(limit);
    return result;
}
Json_value encode_session_chat_list_result(const Session_chat_list_result& result)
{
    auto value = Json_value::object();
    encode_readiness(value, "available", "reason", result.available, result.reason);
    if (result.available) {
        auto candidates = Json_value::array();
        for (const auto& candidate : result.candidates) {
            auto entry = Json_value::object();
            entry.set("id", Json_value(candidate.id));
            entry.set("title", Json_value(candidate.title));
            candidates.push_back(std::move(entry));
        }
        value.set("candidates", std::move(candidates));
        value.set("cursor", Json_value(result.cursor));
        value.set("more", Json_value(result.more));
    }
    return value;
}
std::optional<Session_chat_list_result> decode_session_chat_list_result(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_list_result result;
    if (!object_members(payload, {"available", "reason", "candidates", "cursor", "more"}, failure) ||
        !read_availability(payload, result.available, result.reason, failure))
    {
        return std::nullopt;
    }
    if (!result.available) {
        if (payload.find("candidates") || payload.find("cursor") || payload.find("more")) {
            fail(failure, reason::k_frame_violation, "unavailable conversation list carries state");
            return std::nullopt;
        }
        return result;
    }
    if (!text_member(payload, "cursor", k_max_session_chat_cursor_bytes, true, result.cursor, failure) ||
        !boolean_member(payload, "more", result.more, failure))
    {
        return std::nullopt;
    }
    const auto* candidates = strict::member_of_type(payload, "candidates", Json_type::ARRAY);
    if (!candidates || candidates->as_array().size() > k_max_session_chat_candidates ||
        (result.more && (result.cursor.empty() || candidates->as_array().empty())))
    {
        fail(failure, reason::k_frame_violation, "conversation list page is invalid");
        return std::nullopt;
    }
    std::unordered_set<std::string> ids;
    for (const auto& candidate : candidates->as_array()) {
        Session_chat_candidate entry;
        if (!object_members(candidate, {"id", "title"}, failure) ||
            !identity_member(candidate, "id", entry.id, failure) ||
            !text_member(candidate, "title", k_max_session_chat_label_bytes, true, entry.title, failure))
        {
            return std::nullopt;
        }
        if (!ids.insert(entry.id).second) {
            fail(failure, reason::k_frame_violation, "conversation candidate is repeated");
            return std::nullopt;
        }
        result.candidates.push_back(std::move(entry));
    }
    return result;
}

Json_value encode_session_chat_open_request(const Session_chat_open_request& request)
{
    auto result = encode_target_impl(request.target);
    result.set("subscription_id", Json_value(request.subscription_id));
    result.set("conversation_id", Json_value(request.conversation_id));
    if (request.activity) {
        result.set("activity", Json_value(true));
    }
    return result;
}
std::optional<Session_chat_open_request> decode_session_chat_open_request(
    const Json_value& payload, Contract_failure* failure)
{
    if (!object_members(payload,
        {"session", "correlation", "binding", "subscription_id", "conversation_id", "activity"}, failure))
    {
        return std::nullopt;
    }
    auto target = decode_target_impl(payload, failure);
    Session_chat_open_request result;
    if (!target || !nonce_member(payload, "subscription_id", result.subscription_id, failure) ||
        !identity_member(payload, "conversation_id", result.conversation_id, failure) ||
        (payload.find("activity") && !boolean_member(payload, "activity", result.activity, failure)))
    {
        return std::nullopt;
    }
    result.target = std::move(*target);
    return result;
}
Json_value encode_session_chat_open_result(const Session_chat_open_result& result)
{
    auto value = Json_value::object();
    encode_readiness(value, "available", "reason", result.available, result.reason);
    if (result.available) {
        value.set("stream_id", Json_value(result.stream_id));
        value.set("conversation_id", Json_value(result.conversation_id));
        value.set("title", Json_value(result.title));
        value.set("features", encode_features(result.features));
        encode_readiness(value, "input_available", "input_reason", result.input_available, result.input_reason);
    }
    return value;
}
std::optional<Session_chat_open_result> decode_session_chat_open_result(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_open_result result;
    if (!object_members(payload, {"available", "reason", "stream_id", "conversation_id", "title",
            "features", "input_available", "input_reason"}, failure) ||
        !read_availability(payload, result.available, result.reason, failure))
    {
        return std::nullopt;
    }
    if (result.available) {
        if (!nonce_member(payload, "stream_id", result.stream_id, failure) ||
            !identity_member(payload, "conversation_id", result.conversation_id, failure) ||
            !text_member(payload, "title", k_max_session_chat_label_bytes, true, result.title, failure) ||
            !read_features(payload, result.features, failure) ||
            !readiness(payload, "input_available", "input_reason",
                result.input_available, result.input_reason, failure))
        {
            return std::nullopt;
        }
    }
    else
    if (payload.as_object().size() != 2) {
        fail(failure, reason::k_frame_violation, "unavailable chat cannot carry a stream or capabilities");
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
std::optional<Session_chat_observe_request> decode_session_chat_observe_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_observe_request result;
    std::uint64_t limit = 0;
    std::uint64_t window = 0;
    if (!object_members(payload, {"stream_id", "cursor", "limit", "window_ms"}, failure) ||
        !nonce_member(payload, "stream_id", result.stream_id, failure) ||
        !text_member(payload, "cursor", k_max_session_chat_cursor_bytes, true, result.cursor, failure) ||
        !integer_member(payload, "limit", 1, k_max_session_chat_changes, limit, failure) ||
        !integer_member(payload, "window_ms", k_session_chat_window_ms,
            k_session_chat_window_ms, window, failure))
    {
        return std::nullopt;
    }
    result.limit = static_cast<std::uint32_t>(limit);
    result.window_ms = static_cast<int>(window);
    return result;
}
Json_value encode_session_chat_batch(const Session_chat_batch& batch)
{
    auto result = Json_value::object();
    result.set("cursor", Json_value(batch.cursor));
    auto changes = Json_value::array();
    for (const auto& change : batch.changes) {
        changes.push_back(encode_session_chat_change(change));
    }
    result.set("changes", std::move(changes));
    result.set("more", Json_value(batch.more));
    result.set("history_complete", Json_value(batch.history_complete));
    result.set("history_coverage", Json_value(session_chat_history_coverage_name(batch.history_coverage)));
    result.set("features", encode_features(batch.features));
    encode_readiness(result, "input_available", "input_reason", batch.input_available, batch.input_reason);
    if (batch.working) {
        result.set("working", Json_value(*batch.working));
    }
    return result;
}
std::optional<Session_chat_batch> decode_session_chat_batch(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_batch result;
    if (!object_members(payload, {"cursor", "changes", "more", "history_complete", "history_coverage",
            "features", "input_available", "input_reason", "working"}, failure) ||
        !text_member(payload, "cursor", k_max_session_chat_cursor_bytes, true, result.cursor, failure) ||
        !boolean_member(payload, "more", result.more, failure) ||
        !boolean_member(payload, "history_complete", result.history_complete, failure) ||
        !enum_member(payload, "history_coverage", k_history_coverages, result.history_coverage, failure) ||
        !read_features(payload, result.features, failure) ||
        !readiness(payload, "input_available", "input_reason",
            result.input_available, result.input_reason, failure) ||
        (payload.find("working") && !boolean_member(payload, "working", result.working.emplace(), failure)))
    {
        return std::nullopt;
    }
    const auto* changes = strict::member_of_type(payload, "changes", Json_type::ARRAY);
    if (!changes || changes->as_array().size() > k_max_session_chat_changes) {
        fail(failure, reason::k_frame_violation, "session chat changes are missing or exceed their bound");
        return std::nullopt;
    }
    for (const auto& value : changes->as_array()) {
        auto change = decode_session_chat_change(value, failure);
        if (!change) {
            return std::nullopt;
        }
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
std::optional<Session_chat_close_request> decode_session_chat_close_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_close_request result;
    if (!object_members(payload, {"stream_id"}, failure) ||
        !nonce_member(payload, "stream_id", result.stream_id, failure))
    {
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_submit_request(const Session_chat_submit_request& request)
{
    auto result = encode_mutation_identity(request.stream_id, request.operation_id);
    auto inputs = Json_value::array();
    for (const auto& input : request.inputs) {
        auto value = Json_value::object();
        value.set("kind", Json_value(session_chat_input_kind_name(input.kind)));
        if (input.kind == Session_chat_input_kind::TEXT) {
            value.set("text", Json_value(input.text));
        }
        else {
            value.set("path", Json_value(input.path));
            value.set("mime_type", Json_value(input.mime_type));
        }
        inputs.push_back(std::move(value));
    }
    result.set("inputs", std::move(inputs));
    if (!request.note.empty()) {
        result.set("note", Json_value(request.note));
    }
    return result;
}
std::optional<Session_chat_submit_request> decode_session_chat_submit_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_submit_request result;
    if (!known_members(payload, {"stream_id", "operation_id", "inputs", "note"}, failure) ||
        !mutation_identity(payload, result.stream_id, result.operation_id, failure) ||
        (payload.find("note") &&
            !text_member(payload, "note", k_unbounded, false, result.note, failure)))
    {
        return std::nullopt;
    }
    const auto* inputs = strict::member_of_type(payload, "inputs", Json_type::ARRAY);
    if (!inputs || inputs->as_array().empty()) {
        fail(failure, reason::k_frame_violation, "session chat inputs are missing");
        return std::nullopt;
    }
    for (const auto& value : inputs->as_array()) {
        Session_chat_input input;
        if (!enum_member(value, "kind", k_input_kinds, input.kind, failure)) {
            return std::nullopt;
        }
        if (input.kind == Session_chat_input_kind::TEXT) {
            if (!known_members(value, {"kind", "text"}, failure) ||
                !text_member(value, "text", k_unbounded, false, input.text, failure))
            {
                return std::nullopt;
            }
        }
        else {
            if (!object_members(value, {"kind", "path", "mime_type"}, failure) ||
                !text_member(value, "path", limits::k_max_working_directory_bytes,
                    false, input.path, failure) ||
                !text_member(value, "mime_type", 256, false, input.mime_type, failure))
            {
                return std::nullopt;
            }
        }
        result.inputs.push_back(std::move(input));
    }
    return result;
}

Json_value encode_session_chat_respond_request(const Session_chat_respond_request& request)
{
    auto result = encode_mutation_identity(request.stream_id, request.operation_id);
    result.set("request_id", Json_value(request.request_id));
    result.set("revision", Json_value(request.revision));
    result.set("kind", Json_value(session_chat_response_kind_name(request.kind)));
    result.set("response", request.response);
    return result;
}
std::optional<Session_chat_respond_request> decode_session_chat_respond_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_respond_request result;
    if (!known_members(payload, {"stream_id", "operation_id", "request_id", "revision", "kind", "response"},
            failure) ||
        !mutation_identity(payload, result.stream_id, result.operation_id, failure) ||
        !identity_member(payload, "request_id", result.request_id, failure) ||
        !integer_member(payload, "revision", 1, k_max_session_chat_revision, result.revision, failure) ||
        !enum_member(payload, "kind", k_response_kinds, result.kind, failure) ||
        !data_member(payload, "response", result.response, failure, k_unbounded))
    {
        return std::nullopt;
    }
    if (result.kind == Session_chat_response_kind::CANCEL && !result.response.as_object().empty()) {
        fail(failure, reason::k_frame_violation, "native request cancellation cannot carry answers");
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_app_action_request(const Session_chat_app_action_request& request)
{
    auto result = encode_mutation_identity(request.stream_id, request.operation_id);
    result.set("message_id", Json_value(request.message_id));
    result.set("record_id", Json_value(request.record_id));
    result.set("widget_id", Json_value(request.widget_id));
    result.set("tool_call_id", Json_value(request.tool_call_id));
    result.set("resource_id", Json_value(request.resource_id));
    result.set("resource_version", Json_value(request.resource_version));
    result.set("name", Json_value(request.name));
    result.set("arguments", request.arguments);
    return result;
}
std::optional<Session_chat_app_action_request> decode_session_chat_app_action_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_app_action_request result;
    if (!known_members(payload, {"stream_id", "operation_id", "message_id", "record_id", "widget_id",
            "tool_call_id", "resource_id", "resource_version", "name", "arguments"}, failure) ||
        !mutation_identity(payload, result.stream_id, result.operation_id, failure) ||
        !identity_member(payload, "message_id", result.message_id, failure) ||
        !identity_member(payload, "record_id", result.record_id, failure) ||
        !identity_member(payload, "widget_id", result.widget_id, failure) ||
        !identity_member(payload, "tool_call_id", result.tool_call_id, failure) ||
        !identity_member(payload, "resource_id", result.resource_id, failure) ||
        !identity_member(payload, "resource_version", result.resource_version, failure) ||
        !identity_member(payload, "name", result.name, failure) ||
        !data_member(payload, "arguments", result.arguments, failure, k_unbounded))
    {
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_interrupt_request(const Session_chat_interrupt_request& request)
{
    return encode_mutation_identity(request.stream_id, request.operation_id);
}
std::optional<Session_chat_interrupt_request> decode_session_chat_interrupt_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_interrupt_request result;
    if (!object_members(payload, {"stream_id", "operation_id"}, failure) ||
        !mutation_identity(payload, result.stream_id, result.operation_id, failure))
    {
        return std::nullopt;
    }
    return result;
}

Json_value encode_session_chat_mutation_result(const Session_chat_mutation_result& result)
{
    auto value = Json_value::object();
    value.set("disposition", Json_value(session_chat_disposition_name(result.disposition)));
    if (result.disposition == Session_chat_disposition::ACCEPTED) {
        if (result.receipt) {
            value.set("receipt", Json_value(*result.receipt));
        }
        value.set("data", result.data);
        if (result.data_resource) {
            value.set("data_resource", encode_session_chat_resource(*result.data_resource));
        }
    }
    else {
        value.set("reason", Json_value(result.reason));
    }
    return value;
}
std::optional<Session_chat_mutation_result> decode_session_chat_mutation_result(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_mutation_result result;
    if (!object_members(payload, {"disposition", "reason", "receipt", "data", "data_resource"}, failure) ||
        !enum_member(payload, "disposition", k_dispositions, result.disposition, failure))
    {
        return std::nullopt;
    }
    if (result.disposition == Session_chat_disposition::ACCEPTED) {
        if (payload.find("reason") || !data_member(payload, "data", result.data, failure) ||
            !read_resource_member(payload, "data_resource", result.data_resource, failure))
        {
            fail(failure, reason::k_frame_violation, "accepted chat operation has an invalid result");
            return std::nullopt;
        }
        if (payload.find("receipt")) {
            std::string receipt;
            if (!identity_member(payload, "receipt", receipt, failure)) {
                return std::nullopt;
            }
            result.receipt = std::move(receipt);
        }
    }
    else {
        if (!read_reason(payload, result.reason, failure)) {
            return std::nullopt;
        }
        if (payload.find("receipt") || payload.find("data") || payload.find("data_resource")) {
            fail(failure, reason::k_frame_violation, "unaccepted chat operation cannot carry a receipt or result");
            return std::nullopt;
        }
    }
    return result;
}

Json_value encode_session_chat_read_resource_request(const Session_chat_read_resource_request& request)
{
    auto value = Json_value::object();
    value.set("stream_id", Json_value(request.stream_id));
    value.set("resource_id", Json_value(request.resource_id));
    value.set("version", Json_value(request.version));
    value.set("offset", Json_value(request.offset));
    value.set("max_bytes", Json_value(static_cast<int>(request.max_bytes)));
    return value;
}
std::optional<Session_chat_read_resource_request> decode_session_chat_read_resource_request(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_read_resource_request result;
    std::uint64_t maximum = 0;
    if (!object_members(payload, {"stream_id", "resource_id", "version", "offset", "max_bytes"}, failure) ||
        !nonce_member(payload, "stream_id", result.stream_id, failure) ||
        !identity_member(payload, "resource_id", result.resource_id, failure) ||
        !identity_member(payload, "version", result.version, failure) ||
        !integer_member(payload, "offset", 0, k_max_session_chat_resource_bytes, result.offset, failure) ||
        !integer_member(payload, "max_bytes", 1, k_max_session_chat_resource_chunk_bytes, maximum, failure))
    {
        return std::nullopt;
    }
    result.max_bytes = static_cast<std::uint32_t>(maximum);
    return result;
}

Json_value encode_session_chat_read_resource_result(const Session_chat_read_resource_result& result)
{
    auto value = Json_value::object();
    encode_readiness(value, "available", "reason", result.available, result.reason);
    if (result.available) {
        value.set("resource", encode_session_chat_resource(result.resource));
        value.set("offset", Json_value(result.offset));
        value.set("bytes_base64", Json_value(encode_base64(result.bytes)));
        value.set("eof", Json_value(result.eof));
    }
    return value;
}
std::optional<Session_chat_read_resource_result> decode_session_chat_read_resource_result(
    const Json_value& payload, Contract_failure* failure)
{
    Session_chat_read_resource_result result;
    if (!object_members(payload, {"available", "reason", "resource", "offset", "bytes_base64", "eof"}, failure) ||
        !read_availability(payload, result.available, result.reason, failure))
    {
        return std::nullopt;
    }
    if (!result.available) {
        if (payload.as_object().size() != 2) {
            fail(failure, reason::k_frame_violation, "unavailable resource cannot carry bytes or extent");
            return std::nullopt;
        }
        return result;
    }
    const auto* resource = payload.find("resource");
    auto decoded = resource ? decode_session_chat_resource(*resource, failure) : std::nullopt;
    const auto* base64 = strict::string_member(payload, "bytes_base64");
    auto bytes = base64 ? decode_base64(*base64) : std::nullopt;
    if (!decoded || !bytes || bytes->size() > k_max_session_chat_resource_chunk_bytes ||
        !integer_member(payload, "offset", 0, k_max_session_chat_resource_bytes, result.offset, failure) ||
        !boolean_member(payload, "eof", result.eof, failure))
    {
        fail(failure, reason::k_frame_violation, "resource chunk is invalid");
        return std::nullopt;
    }
    result.resource = std::move(*decoded);
    result.bytes = std::move(*bytes);
    if (result.offset > result.resource.byte_length ||
        result.bytes.size() > result.resource.byte_length - result.offset ||
        result.eof != (result.offset + result.bytes.size() == result.resource.byte_length) ||
        (!result.eof && result.bytes.empty()))
    {
        fail(failure, reason::k_frame_violation, "resource chunk extent is invalid");
        return std::nullopt;
    }
    return result;
}

} // namespace logonomic::cli_addon
