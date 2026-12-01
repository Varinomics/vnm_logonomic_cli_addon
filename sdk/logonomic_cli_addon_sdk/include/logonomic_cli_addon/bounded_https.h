#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace logonomic::cli_addon {

// One synchronous HTTPS GET. Endpoint selection, credentials and response
// interpretation remain with the provider. Views only need to live for the call.
struct bounded_https_request_t
{
    std::string_view host;
    std::string_view path;
    std::string_view bearer;
    std::string_view user_agent; // WinHTTP session name; curl retains its default.
    std::span<const std::string_view> headers;
    std::size_t max_response_bytes;
    std::chrono::steady_clock::time_point deadline;
};

// Uses direct transport, accepts only HTTP 200 and never follows redirects.
// A transport failure, expired deadline or oversized body returns nullopt.
// Native synchronous operations use the remaining budget as their timeout;
// this is not a cancellation guarantee for an already running OS operation.
std::optional<std::string> bounded_https_get(const bounded_https_request_t& request);

} // namespace logonomic::cli_addon
