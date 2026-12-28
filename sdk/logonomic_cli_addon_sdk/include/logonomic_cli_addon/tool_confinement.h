#pragma once

#include "logonomic_cli_addon/capability_ids.h"
#include "logonomic_cli_addon/ids.h"
#include "logonomic_cli_addon/json.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace logonomic::cli_addon {

/**
 * @brief tool-confinement@2 (docs/tool_confinement_2.md): the independently
 * versioned `tool_confinement` member of a launch-preparation@3 `prepare`
 * request and of its success patch. The program that the prepared launch
 * starts can use exactly the tools of one MCP server the host names. Of the
 * person's own setup it has the sign-in and the choice of the model.
 */
inline constexpr const char* k_tool_confinement_member = "tool_confinement";
inline constexpr std::size_t k_max_confined_tools              = 64;
inline constexpr std::size_t k_max_confined_command_arguments  = 32;
inline constexpr std::size_t k_max_confined_name_bytes         = 64;
inline constexpr std::size_t k_max_confined_tool_name_bytes    = 256;
inline constexpr std::size_t k_max_confined_environment_names  = 32;

/// The MCP server that supplies the tools. The program starts `command`
/// itself; the server finds its application through the environment the host
/// gives to the program.
struct Confined_tool_server
{
    std::string              name;      // [a-z][a-z0-9_]*
    std::vector<std::string> command;   // an absolute program path and its arguments
    std::vector<std::string> tools;     // [A-Za-z0-9_-]+, each once
};

struct Tool_confinement_request
{
    // All three are the host's. The first one stays between launches, for what
    // the program needs to start again. The second one is for one conversation
    // and what the program needs to go on with it. Everything else that the
    // program records is for the third one, which the host deletes when the
    // program has ended.
    std::string          private_directory;
    std::string          conversation_directory;
    std::string          run_directory;
    // The second one holds the conversation of an earlier launch, and the
    // program goes on with it. Otherwise it is empty.
    bool                 continue_conversation = false;
    Confined_tool_server server;
};

/// `enforced` is the package's statement about the launch it prepared. A
/// refusal names why and prepares nothing. `tool_names` are the labels of the
/// tools in the records of the program's conversation, in the order of the
/// request, so that the host can recognize its tools there.
/// `environment_names` are the variables of the person's environment that the
/// program's own sign-in or model uses. The host passes on those that are set.
struct Tool_confinement_acknowledgment
{
    bool                     enforced = false;
    std::string              reason;
    std::vector<std::string> tool_names        = {};
    std::vector<std::string> environment_names = {};
};

Json_value encode_tool_confinement_request(const Tool_confinement_request& request);
std::optional<Tool_confinement_request> decode_tool_confinement_request(
    const Json_value& payload, Contract_failure* out_failure);
Json_value encode_tool_confinement_acknowledgment(const Tool_confinement_acknowledgment& acknowledgment);
std::optional<Tool_confinement_acknowledgment> decode_tool_confinement_acknowledgment(
    const Json_value& payload, Contract_failure* out_failure);

} // namespace logonomic::cli_addon
