#pragma once

#include "logonomic_cli_addon/adapter_runtime.h"
#include "logonomic_cli_addon/session_chat.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

namespace logonomic::cli_addon {

/// Strict readers for the two native bridge binding shapes. Providers select
/// their launch contract; directory bindings resolve to native-chat.json.
std::optional<std::filesystem::path> session_chat_registration_file(
    const Session_chat_target& target, Invocation_context& context);
std::optional<std::filesystem::path> session_chat_registration_directory(
    const Session_chat_target& target, Invocation_context& context);

/// Adapter-side infrastructure for a provider-owned native integration. The
/// provider resolves its private launch binding; this class never discovers a
/// provider, reads a transcript, selects a native session, or creates an endpoint.
/// The loopback endpoint carries the existing v2 records/requests/resources.
class Session_chat_native_bridge
{
public:
    using Registration = std::function<std::optional<std::filesystem::path>(
        const Session_chat_target&, Invocation_context&)>;

    explicit Session_chat_native_bridge(Registration registration);
    ~Session_chat_native_bridge();
    Session_chat_native_bridge(const Session_chat_native_bridge&) = delete;
    Session_chat_native_bridge& operator=(const Session_chat_native_bridge&) = delete;

    void handle(Invocation_context& context);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace logonomic::cli_addon
