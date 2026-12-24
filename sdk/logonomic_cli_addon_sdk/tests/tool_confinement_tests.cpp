#include "sdk_test_support.h"

#include "logonomic_cli_addon/launch_preparation.h"

#include <functional>
#include <string>

namespace sdk_tests {
namespace {

namespace addon = logonomic::cli_addon;

std::string absolute_path(const std::string& name)
{
#if defined(_WIN32)
    return "C:\\workshop\\" + name;
#else
    return "/opt/workshop/" + name;
#endif
}

addon::Tool_confinement_request confinement()
{
    return {absolute_path("assistant"), absolute_path("conversation"),
        {"workshop", {absolute_path("control_mcp")}, {"find_parts", "propose_order"}}};
}

addon::Prepare_request confined_request()
{
    addon::Prepare_request request;
    request.launcher           = {"example-cli", addon::k_runner_direct, ""};
    request.launcher_argv      = {"example-cli"};
    request.working_directory  = absolute_path("empty");
    request.title_instruction  = "You help in a workshop.";
    request.launch_environment =
        addon::Launch_environment{addon::host_platform_id(), addon::Json_value::object(), std::nullopt};
    request.tool_confinement   = confinement();
    return request;
}

addon::Launch_patch answering_patch(bool enforced, std::string reason)
{
    addon::Launch_patch patch;
    patch.disposition      = addon::Launch_disposition{enforced, false, false};
    patch.tool_confinement = addon::Tool_confinement_acknowledgment{enforced, std::move(reason)};
    if (enforced) {
        patch.tool_confinement->tool_names        = {"workshop_find_parts", "workshop_propose_order"};
        patch.tool_confinement->environment_names = {"WORKSHOP_SERVER_KEY"};
    }
    return patch;
}

} // namespace

bool test_tool_confinement_contracts()
{
    // Oracle: docs/tool_confinement_1.md.
    bool ok = true;
    const char* id = __func__;
    addon::Contract_failure failure;

    const auto request = confined_request();
    const auto payload = addon::encode_prepare_request(request);
    const auto decoded = addon::decode_prepare_request(payload, &failure);
    ok &= check(decoded && decoded->tool_confinement &&
        addon::encode_tool_confinement_request(*decoded->tool_confinement) ==
            addon::encode_tool_confinement_request(*request.tool_confinement), id,
        "a request carries the server and the tools unchanged");

    const std::pair<const char*, std::function<void(addon::Tool_confinement_request&)>> defects[] = {
        {"a relative directory",     [](auto& value) { value.private_directory = "assistant"; }},
        {"no place for a conversation", [](auto& value) { value.conversation_directory.clear(); }},
        {"a relative server",        [](auto& value) { value.server.command = {"control_mcp"}; }},
        {"no tool",                  [](auto& value) { value.server.tools.clear(); }},
        {"a repeated tool",          [](auto& value) { value.server.tools = {"a", "a"}; }},
        {"a tool pattern",           [](auto& value) { value.server.tools = {"*"}; }},
    };
    for (const auto& [name, damage] : defects) {
        auto damaged = request;
        damage(*damaged.tool_confinement);
        ok &= check(!addon::decode_prepare_request(addon::encode_prepare_request(damaged), &failure) &&
            failure.reason_code == addon::reason::k_frame_violation, id, std::string("rejects ") + name);
    }
    auto later = payload;
    later.find(addon::k_tool_confinement_member)->set("version", addon::Json_value(2));
    ok &= check(!addon::decode_prepare_request(later, &failure), id,
        "a record version the package cannot read is no launch without confinement");

    const auto discover = [&](bool confined, int version = 1) {
        auto search = addon::encode_discover_request(
            addon::Json_value::object(), absolute_path("home"), addon::host_platform_id(), confined);
        if (confined) {
            search.find(addon::k_tool_confinement_member)->set("version", addon::Json_value(version));
        }
        return addon::decode_discover_request(search, &failure);
    };
    ok &= check(discover(true)   && discover(true)->confined,   id, "a search for a program to confine says so");
    ok &= check(discover(false)  && !discover(false)->confined, id, "any other search does not");
    ok &= check(!discover(true, 2), id, "a search the package cannot read is not taken for any other");

    const auto answer = [&](const addon::Launch_patch& patch) -> std::string {
        const auto read = addon::decode_launch_patch(addon::encode_launch_patch(patch), &failure);
        return read && addon::validate_tool_confinement_acknowledgment(request.tool_confinement, *read, &failure)
            ? "enforced" : failure.reason_code;
    };
    ok &= check(answer(answering_patch(true, "")) == "enforced", id, "an enforced, prepared launch is admitted");
    ok &= check(answer(answering_patch(false, addon::reason::k_sign_in_required)) ==
        addon::reason::k_sign_in_required, id, "a refusal reaches the host with its reason");
    auto silent = answering_patch(true, "");
    silent.tool_confinement.reset();
    ok &= check(answer(silent) == addon::reason::k_tool_confinement_unacknowledged, id,
        "a launch that does not mention confinement is not confined");
    auto unprepared = answering_patch(true, "");
    unprepared.disposition->prepared = false;
    ok &= check(answer(unprepared) == addon::reason::k_launch_patch_invalid, id,
        "an unprepared launch cannot be enforced");
    auto unnamed = answering_patch(true, "");
    unnamed.tool_confinement->tool_names.pop_back();
    ok &= check(answer(unnamed) == addon::reason::k_launch_patch_invalid, id,
        "every tool of an enforced launch can be recognized in the conversation");
    ok &= check(answer(answering_patch(true, "but")) == addon::reason::k_launch_patch_invalid, id,
        "an enforced launch has no reason");
    for (const auto* name : {"a key instead of a name", "LOGONOMIC_INSTANCE"}) {
        auto odd = answering_patch(true, "");
        odd.tool_confinement->environment_names = {name};
        ok &= check(answer(odd) == addon::reason::k_launch_patch_invalid, id,
            "only a variable of the person's can be asked for");
    }
    return ok;
}

} // namespace sdk_tests
