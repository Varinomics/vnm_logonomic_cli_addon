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
inline constexpr const char* k_session_chat_open_operation = "open";
inline constexpr const char* k_session_chat_observe_operation = "observe";
inline constexpr const char* k_session_chat_close_operation = "close";
inline constexpr const char* k_session_chat_submit_operation = "submit";
inline constexpr std::size_t k_max_session_chat_binding_bytes = 16384;
inline constexpr std::size_t k_max_session_chat_identity_bytes = 256;
inline constexpr std::size_t k_max_session_chat_cursor_bytes = 256;
inline constexpr std::size_t k_max_session_chat_role_bytes = 64;
inline constexpr std::size_t k_max_session_chat_label_bytes = 1024;
inline constexpr std::size_t k_max_session_chat_text_chunk_bytes = 16384;
inline constexpr std::size_t k_max_session_chat_submit_bytes = 49152;
inline constexpr std::size_t k_max_session_chat_batch_bytes = 98304;
inline constexpr std::size_t k_max_session_chat_changes = 16;
inline constexpr std::size_t k_max_session_chat_message_ids = 1024;
inline constexpr int k_session_chat_window_ms = 60000;
inline constexpr int k_session_chat_deadline_ms = 65000;

struct Session_chat_offer {};

/// Private launch evidence. It does not derive authority from export or wake.
struct Session_chat_preparation
{
    bool available = false;
    Json_value binding = Json_value::object();
    std::string reason;
};

using Session_chat_declaration = Launcher_discovery_declaration;

std::optional<Session_chat_declaration> decode_session_chat_declaration(
    const Json_value& payload, Contract_failure* out_failure);
bool validate_session_chat_declaration(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_offer(const Session_chat_offer& offer = {});
std::optional<Session_chat_offer> decode_session_chat_offer(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_preparation(const Session_chat_preparation& preparation);
std::optional<Session_chat_preparation> decode_session_chat_preparation(
    const Json_value& payload, Contract_failure* out_failure);

struct Session_chat_target
{
    std::string provider_session_id;
    std::string working_directory;
    std::vector<std::string> launcher_argv;
    Launch_environment launch_environment;
    Session_correlation correlation;
    Json_value binding = Json_value::object();
};

struct Session_chat_open_request
{
    Session_chat_target target;
    std::string subscription_id;
};

struct Session_chat_open_result
{
    bool available = false;
    std::string reason;
    std::string stream_id;
    bool input_available = false;
    std::string input_reason;
};

enum class Session_chat_phase { UNKNOWN, FINAL, COMMENTARY };
enum class Session_chat_record_kind { TEXT, REASONING, TOOL_CALL, TOOL_RESULT, ATTACHMENT };

/// The channel accepts complete native records. Wire records carry at most one
/// text chunk; subsequent APPEND_TEXT changes reconstruct a long body exactly.
struct Session_chat_record
{
    std::string id;
    std::string role;
    Session_chat_phase phase = Session_chat_phase::UNKNOWN;
    Session_chat_record_kind kind = Session_chat_record_kind::TEXT;
    std::string label;
    std::string text;
    bool operator==(const Session_chat_record&) const = default;
};

enum class Session_chat_change_kind { RESET, UPSERT, APPEND_TEXT, REMOVE };

struct Session_chat_change
{
    Session_chat_change_kind kind = Session_chat_change_kind::RESET;
    Session_chat_record record; // UPSERT only
    std::string after_id;       // UPSERT only; empty inserts at the start
    std::string id;             // APPEND_TEXT or REMOVE only
    std::string text;           // APPEND_TEXT only
};

struct Session_chat_observe_request
{
    std::string stream_id;
    std::string cursor;
    std::uint32_t limit = k_max_session_chat_changes;
    int window_ms = k_session_chat_window_ms;
};

struct Session_chat_batch
{
    std::string cursor;
    std::vector<Session_chat_change> changes;
    bool more = false;
    bool input_available = false;
    std::string input_reason;
};

struct Session_chat_close_request { std::string stream_id; };
struct Session_chat_submit_request
{
    std::string stream_id;
    std::string message_id;
    std::string text;
};

enum class Session_chat_disposition { ACCEPTED, REJECTED, UNAVAILABLE, UNCERTAIN };

struct Session_chat_submit_result
{
    Session_chat_disposition disposition = Session_chat_disposition::UNAVAILABLE;
    std::string reason;
    std::optional<std::string> receipt;
};

const char* session_chat_phase_name(Session_chat_phase phase);
const char* session_chat_record_kind_name(Session_chat_record_kind kind);
const char* session_chat_change_kind_name(Session_chat_change_kind kind);
const char* session_chat_disposition_name(Session_chat_disposition disposition);

Json_value encode_session_chat_target(const Session_chat_target& target);
std::optional<Session_chat_target> decode_session_chat_target(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_record(const Session_chat_record& record);
std::optional<Session_chat_record> decode_session_chat_record(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_change(const Session_chat_change& change);
std::optional<Session_chat_change> decode_session_chat_change(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_open_request(const Session_chat_open_request& request);
std::optional<Session_chat_open_request> decode_session_chat_open_request(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_open_result(const Session_chat_open_result& result);
std::optional<Session_chat_open_result> decode_session_chat_open_result(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_observe_request(const Session_chat_observe_request& request);
std::optional<Session_chat_observe_request> decode_session_chat_observe_request(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_batch(const Session_chat_batch& batch);
std::optional<Session_chat_batch> decode_session_chat_batch(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_close_request(const Session_chat_close_request& request);
std::optional<Session_chat_close_request> decode_session_chat_close_request(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_submit_request(const Session_chat_submit_request& request);
std::optional<Session_chat_submit_request> decode_session_chat_submit_request(const Json_value& payload, Contract_failure* out_failure);
Json_value encode_session_chat_submit_result(const Session_chat_submit_result& result);
std::optional<Session_chat_submit_result> decode_session_chat_submit_result(const Json_value& payload, Contract_failure* out_failure);

} // namespace logonomic::cli_addon
