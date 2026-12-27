#include "logonomic_cli_addon/tool_confinement.h"
#include "logonomic_cli_addon/limits.h"
#include "strict_json.h"

#include <algorithm>
#include <initializer_list>
#include <set>
#include <string_view>
#include <utility>

namespace logonomic::cli_addon {
namespace {

bool report(Contract_failure* out_failure, const char* reason_code, std::string detail)
{
    if (out_failure != nullptr) {
        out_failure->reason_code = reason_code;
        out_failure->detail      = std::move(detail);
    }
    return false;
}

bool is_name(std::string_view text, bool (*first)(char), bool (*following)(char))
{
    return !text.empty() && text.size() <= k_max_confined_name_bytes && first(text.front()) &&
        std::all_of(text.begin() + 1, text.end(), following);
}

bool is_lower(char c) { return c >= 'a' && c <= 'z'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool is_server_name(std::string_view text)
{
    return is_name(text, is_lower, [](char c) { return is_lower(c) || is_digit(c) || c == '_'; });
}

bool is_tool_name(std::string_view text)
{
    const auto admitted = [](char c) {
        return is_lower(c) || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_' || c == '-';
    };
    return is_name(text, admitted, admitted);
}

bool is_line(std::string_view text, std::size_t maximum_bytes)
{
    return text.size() <= maximum_bytes && is_valid_utf8(text) && strict::has_no_control_characters(text) &&
        text.find("{{") == std::string_view::npos;
}

Json_value encode_strings(const std::vector<std::string>& values)
{
    Json_value result = Json_value::array();
    for (const auto& value : values) result.push_back(Json_value(value));
    return result;
}

std::optional<std::vector<std::string>> decode_strings(const Json_value& owner, const char* name, std::size_t maximum)
{
    const auto* values = strict::member_of_type(owner, name, Json_type::ARRAY);
    if (!values || values->as_array().size() > maximum) return std::nullopt;
    std::vector<std::string> result;
    for (const auto& value : values->as_array()) {
        if (!value.is_string()) return std::nullopt;
        result.push_back(value.as_string());
    }
    return result;
}

const Json_value* object_member(
    const Json_value& owner, const char* name, std::initializer_list<std::string_view> members)
{
    const auto* value = strict::member_of_type(owner, name, Json_type::OBJECT);
    return value && !strict::unexpected_member(*value, members) ? value : nullptr;
}

} // namespace

Json_value encode_tool_confinement_request(const Tool_confinement_request& request)
{
    Json_value server = Json_value::object();
    server.set("name",    Json_value(request.server.name));
    server.set("command", encode_strings(request.server.command));
    server.set("tools",   encode_strings(request.server.tools));
    Json_value payload = Json_value::object();
    payload.set("version",                Json_value(k_tool_confinement_version));
    payload.set("private_directory",      Json_value(request.private_directory));
    payload.set("conversation_directory", Json_value(request.conversation_directory));
    payload.set("run_directory",          Json_value(request.run_directory));
    payload.set("continue_conversation",  Json_value(request.continue_conversation));
    payload.set("server",                 std::move(server));
    return payload;
}

std::optional<Tool_confinement_request> decode_tool_confinement_request(
    const Json_value& payload, Contract_failure* out_failure)
{
    const auto defect = [out_failure](const char* detail) {
        report(out_failure, reason::k_frame_violation, detail);
        return std::nullopt;
    };
    if (!payload.is_object() ||
        strict::unexpected_member(payload,
            {"version", "private_directory", "conversation_directory", "run_directory", "continue_conversation",
                "server"}) ||
        !strict::integer_member(payload, "version", k_tool_confinement_version, k_tool_confinement_version))
    {
        return defect("tool_confinement has an unsupported version or shape");
    }
    Tool_confinement_request request;
    for (const auto& [name, directory] : {
             std::pair{"private_directory",      &request.private_directory},
             std::pair{"conversation_directory", &request.conversation_directory},
             std::pair{"run_directory",          &request.run_directory}})
    {
        const auto* value = strict::string_member(payload, name);
        if (!value || !strict::is_bounded_absolute_path(*value) ||
            !strict::has_no_control_characters(*value) || value->find("{{") != std::string::npos)
        {
            return defect("a directory of tool_confinement is not a bounded absolute path");
        }
        *directory = *value;
    }
    const auto* continues = strict::member_of_type(payload, "continue_conversation", Json_type::BOOLEAN);
    if (!continues) {
        return defect("tool_confinement does not say whether an earlier conversation goes on");
    }
    request.continue_conversation = continues->as_boolean();

    const auto* server = object_member(payload, "server", {"name", "command", "tools"});
    const auto* name   = server ? strict::string_member(*server, "name") : nullptr;
    auto command = server ? decode_strings(*server, "command", k_max_confined_command_arguments) : std::nullopt;
    auto tools   = server ? decode_strings(*server, "tools", k_max_confined_tools) : std::nullopt;
    if (!name || !is_server_name(*name) || !command || command->empty() || !tools || tools->empty()) {
        return defect("tool_confinement.server needs a name, a command and at least one tool");
    }
    if (!strict::is_bounded_absolute_path(command->front()) ||
        !std::all_of(command->begin(), command->end(),
            [](const auto& argument) { return is_line(argument, limits::k_max_argv_entry_bytes); }))
    {
        return defect("tool_confinement.server.command does not start with a bounded absolute path");
    }
    if (!std::all_of(tools->begin(), tools->end(), [](const auto& tool) { return is_tool_name(tool); }) ||
        std::set<std::string>(tools->begin(), tools->end()).size() != tools->size())
    {
        return defect("tool_confinement.server.tools has an invalid or repeated name");
    }
    request.server = {*name, std::move(*command), std::move(*tools)};
    return request;
}

Json_value encode_tool_confinement_acknowledgment(const Tool_confinement_acknowledgment& acknowledgment)
{
    Json_value payload = Json_value::object();
    payload.set("version",           Json_value(k_tool_confinement_version));
    payload.set("enforced",          Json_value(acknowledgment.enforced));
    payload.set("reason",            Json_value(acknowledgment.reason));
    payload.set("tool_names",        encode_strings(acknowledgment.tool_names));
    payload.set("environment_names", encode_strings(acknowledgment.environment_names));
    return payload;
}

std::optional<Tool_confinement_acknowledgment> decode_tool_confinement_acknowledgment(
    const Json_value& payload, Contract_failure* out_failure)
{
    const auto* enforced = strict::member_of_type(payload, "enforced", Json_type::BOOLEAN);
    const auto* reason   = strict::string_member(payload, "reason");
    auto        names    = decode_strings(payload, "tool_names", k_max_confined_tools);
    auto        needed   = decode_strings(payload, "environment_names", k_max_confined_environment_names);
    if (!payload.is_object() ||
        strict::unexpected_member(payload, {"version", "enforced", "reason", "tool_names", "environment_names"}) ||
        !strict::integer_member(payload, "version", k_tool_confinement_version, k_tool_confinement_version) ||
        !enforced || !reason || enforced->as_boolean() != reason->empty() ||
        (!reason->empty() && !is_valid_reason_code(*reason)))
    {
        report(out_failure, reason::k_launch_patch_invalid,
            "tool_confinement must match {version, enforced, reason, tool_names, environment_names}, "
            "with a reason exactly when it is not enforced");
        return std::nullopt;
    }
    if (!names || names->empty() == enforced->as_boolean() ||
        !std::all_of(names->begin(), names->end(), [](const auto& name) {
            return !name.empty() && is_line(name, k_max_confined_tool_name_bytes);
        }) ||
        std::set<std::string>(names->begin(), names->end()).size() != names->size())
    {
        report(out_failure, reason::k_launch_patch_invalid,
            "tool_confinement.tool_names does not name each tool of an enforced launch once");
        return std::nullopt;
    }
    if (!needed || (!needed->empty() && !enforced->as_boolean()) ||
        !std::all_of(needed->begin(), needed->end(), [](const auto& name) {
            return is_valid_environment_name(name) && !is_reserved_environment_name(name);
        }))
    {
        report(out_failure, reason::k_launch_patch_invalid,
            "tool_confinement.environment_names does not name variables of an enforced launch");
        return std::nullopt;
    }
    return Tool_confinement_acknowledgment{enforced->as_boolean(), *reason, std::move(*names), std::move(*needed)};
}

} // namespace logonomic::cli_addon
