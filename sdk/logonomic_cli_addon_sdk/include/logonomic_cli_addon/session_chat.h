#pragma once

#include "logonomic_cli_addon/ids.h"
#include "logonomic_cli_addon/json.h"
#include "logonomic_cli_addon/launcher_discovery.h"
#include "logonomic_cli_addon/lifecycle_events.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace logonomic::cli_addon {

inline constexpr const char* k_session_chat_member = "session_chat";
inline constexpr const char* k_session_chat_list_operation = "list";
inline constexpr const char* k_session_chat_open_operation = "open";
inline constexpr const char* k_session_chat_observe_operation = "observe";
inline constexpr const char* k_session_chat_close_operation = "close";
inline constexpr const char* k_session_chat_submit_operation = "submit";
inline constexpr const char* k_session_chat_respond_operation = "respond";
inline constexpr const char* k_session_chat_read_resource_operation = "read_resource";
inline constexpr const char* k_session_chat_app_action_operation = "app_action";
inline constexpr const char* k_session_chat_interrupt_operation = "interrupt";
inline constexpr std::size_t k_max_session_chat_binding_bytes = 16384;
inline constexpr std::size_t k_max_session_chat_identity_bytes = 256;
inline constexpr std::size_t k_max_session_chat_cursor_bytes = 256;
inline constexpr std::size_t k_max_session_chat_role_bytes = 64;
inline constexpr std::size_t k_max_session_chat_label_bytes = 1024;
inline constexpr std::size_t k_max_session_chat_text_chunk_bytes = 16384;
inline constexpr std::size_t k_max_session_chat_data_bytes = 16384;
inline constexpr std::size_t k_max_session_chat_batch_bytes = 98304;
inline constexpr std::size_t k_max_session_chat_resource_chunk_bytes = 32768;
inline constexpr std::size_t k_max_session_chat_resource_bytes = 64 * 1024 * 1024;
inline constexpr std::size_t k_max_session_chat_changes = 16;
inline constexpr std::size_t k_max_session_chat_mutations = 1024;
inline constexpr std::size_t k_max_session_chat_candidates = 32;
inline constexpr std::uint64_t k_max_session_chat_revision = 9007199254740991;
inline constexpr int k_session_chat_window_ms = 60000;
inline constexpr int k_session_chat_deadline_ms = 65000;

struct Session_chat_offer {};

/// Launch evidence belongs to the provider runtime, independently of terminal navigation.
struct Session_chat_preparation
{
    bool available = false;
    Json_value binding = Json_value::object();
    std::string reason;
};

using Session_chat_declaration = Launcher_discovery_declaration;

struct Session_chat_target
{
    std::string provider_session_id;
    std::string working_directory;
    std::vector<std::string> launcher_argv;
    Launch_environment launch_environment;
    Session_correlation correlation;
    Json_value binding = Json_value::object();
};

/// Availability is advertised per native path; absence never implies support.
/// IDs: text, markdown, reasoning, tools, image, audio, video, file,
/// input_text, input_image, input_audio, input_file, approval, form, choice,
/// url, resources, widgets.
struct Session_chat_feature
{
    std::string id;
    bool available = false;
    std::string reason;
    bool operator==(const Session_chat_feature&) const = default;
};

struct Session_chat_candidate
{
    std::string id;
    std::string title;
};

struct Session_chat_list_request
{
    Session_chat_target target;
    std::string cursor;
    std::uint32_t limit = k_max_session_chat_candidates;
};

struct Session_chat_list_result
{
    bool available = false;
    std::string reason;
    std::vector<Session_chat_candidate> candidates;
    std::string cursor;
    bool more = false;
};

struct Session_chat_open_request
{
    Session_chat_target target;
    std::string subscription_id;
    std::string conversation_id;
    /// Asks for the program's activity in every batch. Set only while
    /// session-chat-activity@1 is live.
    bool activity = false;
};

struct Session_chat_open_result
{
    bool available = false;
    std::string reason;
    std::string stream_id;
    std::string conversation_id;
    std::string title;
    std::vector<Session_chat_feature> features;
    bool input_available = false;
    std::string input_reason;
};

/// IDs and versions are opaque. A reference grants no host-path or URL authority.
struct Session_chat_resource
{
    std::string id;
    std::string version;
    std::string mime_type;
    std::uint64_t byte_length = 0;
    bool operator==(const Session_chat_resource&) const = default;
};

struct Session_chat_widget
{
    std::string id;
    std::string tool_call_id;
    Session_chat_resource resource;
    Json_value data = Json_value::object();
    bool operator==(const Session_chat_widget&) const = default;
};

enum class Session_chat_phase { UNKNOWN, FINAL, COMMENTARY };
enum class Session_chat_record_kind
{
    TEXT, MARKDOWN, REASONING, TOOL_CALL, TOOL_RESULT, IMAGE, AUDIO, VIDEO, FILE, WIDGET
};
enum class Session_chat_record_state { IN_PROGRESS, COMPLETED, FAILED, CANCELLED };

/// One ordered native content block. Text may span acknowledged APPEND_TEXT pages;
/// data retains structured native values, with large values addressed by data_resource.
struct Session_chat_record
{
    std::string id;
    std::string message_id;
    std::string turn_id;
    std::string role;
    Session_chat_phase phase = Session_chat_phase::UNKNOWN;
    Session_chat_record_kind kind = Session_chat_record_kind::TEXT;
    Session_chat_record_state state = Session_chat_record_state::COMPLETED;
    std::uint64_t revision = 1;
    std::string label;
    std::string text;
    std::string tool_call_id;
    Json_value data = Json_value::object();
    std::optional<Session_chat_resource> resource;
    std::optional<Session_chat_resource> data_resource;
    std::optional<Session_chat_widget> widget;
    bool operator==(const Session_chat_record&) const = default;
};

enum class Session_chat_request_kind { APPROVAL, FORM, CHOICE, URL };

struct Session_chat_pending_request
{
    std::string id;
    std::uint64_t revision = 1;
    Session_chat_request_kind kind = Session_chat_request_kind::FORM;
    std::string message_id;
    std::string record_id;
    std::string title;
    std::string prompt;
    Json_value data = Json_value::object();
    std::optional<Session_chat_resource> data_resource;
    bool response_available = false;
    std::string response_reason;
    bool operator==(const Session_chat_pending_request&) const = default;
};

enum class Session_chat_change_kind
{
    RESET, UPSERT, APPEND_TEXT, REMOVE, REQUEST_UPSERT, REQUEST_REMOVE
};

struct Session_chat_change
{
    Session_chat_change_kind kind = Session_chat_change_kind::RESET;
    Session_chat_record record;
    Session_chat_pending_request request;
    std::string after_id;
    std::string id;
    std::string text;
    std::uint64_t revision = 1;
};

struct Session_chat_observe_request
{
    std::string stream_id;
    std::string cursor;
    std::uint32_t limit = k_max_session_chat_changes;
    int window_ms = k_session_chat_window_ms;
};

enum class Session_chat_history_coverage { COMPLETE, RETAINED_WINDOW };

struct Session_chat_batch
{
    std::string cursor;
    std::vector<Session_chat_change> changes;
    bool more = false;
    bool history_complete = false;
    Session_chat_history_coverage history_coverage = Session_chat_history_coverage::COMPLETE;
    std::vector<Session_chat_feature> features;
    bool input_available = false;
    std::string input_reason;
    /// Whether the program works on an answer; only if the open request asked.
    std::optional<bool> working;
};

struct Session_chat_close_request { std::string stream_id; };
enum class Session_chat_input_kind { TEXT, IMAGE, AUDIO, FILE };

/// File paths originate in the host's native file selection, never a widget message.
struct Session_chat_input
{
    Session_chat_input_kind kind = Session_chat_input_kind::TEXT;
    std::string text;
    std::string path;
    std::string mime_type;
};

struct Session_chat_submit_request
{
    std::string stream_id;
    std::string operation_id;
    std::vector<Session_chat_input> inputs;
    /// The host's words for the model beside the inputs; empty: none. Present
    /// only while session-chat-note@2 is live.
    std::string note = {};
};

enum class Session_chat_response_kind { ANSWER, CANCEL };

struct Session_chat_respond_request
{
    std::string stream_id;
    std::string operation_id;
    std::string request_id;
    std::uint64_t revision = 1;
    Session_chat_response_kind kind = Session_chat_response_kind::ANSWER;
    Json_value response = Json_value::object();
};

struct Session_chat_app_action_request
{
    std::string stream_id;
    std::string operation_id;
    std::string message_id;
    std::string record_id;
    std::string widget_id;
    std::string tool_call_id;
    std::string resource_id;
    std::string resource_version;
    std::string name;
    Json_value arguments = Json_value::object();
};

/// Only while session-chat-interrupt@1 is live.
struct Session_chat_interrupt_request
{
    std::string stream_id;
    std::string operation_id;
};

enum class Session_chat_disposition { ACCEPTED, REJECTED, UNAVAILABLE, UNCERTAIN };

struct Session_chat_mutation_result
{
    Session_chat_disposition disposition = Session_chat_disposition::UNAVAILABLE;
    std::string reason;
    std::optional<std::string> receipt = std::nullopt;
    Json_value data = Json_value::object();
    std::optional<Session_chat_resource> data_resource = std::nullopt;
};

struct Session_chat_read_resource_request
{
    std::string stream_id;
    std::string resource_id;
    std::string version;
    std::uint64_t offset = 0;
    std::uint32_t max_bytes = k_max_session_chat_resource_chunk_bytes;
};

struct Session_chat_read_resource_result
{
    bool available = false;
    std::string reason;
    Session_chat_resource resource;
    std::uint64_t offset = 0;
    std::string bytes; // Binary bytes; encoded as bytes_base64 on the wire.
    bool eof = false;
};

const char* session_chat_phase_name(Session_chat_phase phase);
const char* session_chat_record_kind_name(Session_chat_record_kind kind);
const char* session_chat_record_state_name(Session_chat_record_state state);
const char* session_chat_request_kind_name(Session_chat_request_kind kind);
const char* session_chat_change_kind_name(Session_chat_change_kind kind);
const char* session_chat_history_coverage_name(Session_chat_history_coverage coverage);
const char* session_chat_input_kind_name(Session_chat_input_kind kind);
const char* session_chat_response_kind_name(Session_chat_response_kind kind);
const char* session_chat_disposition_name(Session_chat_disposition disposition);

std::optional<Session_chat_declaration> decode_session_chat_declaration(
    const Json_value& payload, Contract_failure* out_failure);
bool validate_session_chat_declaration(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_offer(const Session_chat_offer& offer = {});
std::optional<Session_chat_offer> decode_session_chat_offer(
    const Json_value& payload, Contract_failure* out_failure);

Json_value encode_session_chat_preparation(const Session_chat_preparation& value);
std::optional<Session_chat_preparation> decode_session_chat_preparation(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_target(const Session_chat_target& value);
std::optional<Session_chat_target> decode_session_chat_target(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_feature(const Session_chat_feature& value);
std::optional<Session_chat_feature> decode_session_chat_feature(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_resource(const Session_chat_resource& value);
std::optional<Session_chat_resource> decode_session_chat_resource(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_record(const Session_chat_record& value);
std::optional<Session_chat_record> decode_session_chat_record(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_pending_request(const Session_chat_pending_request& value);
std::optional<Session_chat_pending_request> decode_session_chat_pending_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_change(const Session_chat_change& value);
std::optional<Session_chat_change> decode_session_chat_change(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_list_request(const Session_chat_list_request& value);
std::optional<Session_chat_list_request> decode_session_chat_list_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_list_result(const Session_chat_list_result& value);
std::optional<Session_chat_list_result> decode_session_chat_list_result(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_open_request(const Session_chat_open_request& value);
std::optional<Session_chat_open_request> decode_session_chat_open_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_open_result(const Session_chat_open_result& value);
std::optional<Session_chat_open_result> decode_session_chat_open_result(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_observe_request(const Session_chat_observe_request& value);
std::optional<Session_chat_observe_request> decode_session_chat_observe_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_batch(const Session_chat_batch& value);
std::optional<Session_chat_batch> decode_session_chat_batch(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_close_request(const Session_chat_close_request& value);
std::optional<Session_chat_close_request> decode_session_chat_close_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_submit_request(const Session_chat_submit_request& value);
std::optional<Session_chat_submit_request> decode_session_chat_submit_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_respond_request(const Session_chat_respond_request& value);
std::optional<Session_chat_respond_request> decode_session_chat_respond_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_app_action_request(const Session_chat_app_action_request& value);
std::optional<Session_chat_app_action_request> decode_session_chat_app_action_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_interrupt_request(const Session_chat_interrupt_request& value);
std::optional<Session_chat_interrupt_request> decode_session_chat_interrupt_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_mutation_result(const Session_chat_mutation_result& value);
std::optional<Session_chat_mutation_result> decode_session_chat_mutation_result(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_read_resource_request(const Session_chat_read_resource_request& value);
std::optional<Session_chat_read_resource_request> decode_session_chat_read_resource_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_read_resource_result(const Session_chat_read_resource_result& value);
std::optional<Session_chat_read_resource_result> decode_session_chat_read_resource_result(
    const Json_value& payload, Contract_failure* out_failure);

} // namespace logonomic::cli_addon
