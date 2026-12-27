#pragma once

#include "logonomic_cli_addon/session_chat_native_bridge.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace native_chat_fixture {

namespace addon = logonomic::cli_addon;
using Json = addon::Json_value;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

inline void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

inline Json json(std::string_view text)
{
    addon::Json_parse_limits limits;
    limits.max_bytes = 64 * 1024 * 1024;
    limits.max_string_bytes = limits.max_bytes;
    const auto value = addon::parse_json(text, limits, nullptr);
    require(value.has_value(), "invalid fixture JSON");
    return *value;
}

inline const Json& member(const Json& value, const char* name)
{
    const auto* found = value.find(name);
    require(found != nullptr, std::string("missing JSON member: ") + name);
    return *found;
}

class Network
{
public:
    Network()
    {
#ifdef _WIN32
        WSADATA data{};
        require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "fixture Winsock initialization failed");
#endif
    }
    ~Network()
    {
#ifdef _WIN32
        WSACleanup();
#endif
    }
};

#ifdef _WIN32
using Socket_id = SOCKET;
constexpr Socket_id invalid_socket = INVALID_SOCKET;
#else
using Socket_id = int;
constexpr Socket_id invalid_socket = -1;
#endif

class Socket
{
public:
    Socket() = default;
    explicit Socket(Socket_id socket) : m_socket(socket)
    {
        require(socket != invalid_socket, "fixture socket creation failed");
#ifdef _WIN32
        u_long nonblocking = 1;
        require(ioctlsocket(socket, FIONBIO, &nonblocking) == 0, "fixture nonblocking socket failed");
#else
        require(socket < FD_SETSIZE && fcntl(socket, F_SETFL, O_NONBLOCK) == 0 &&
            fcntl(socket, F_SETFD, FD_CLOEXEC) == 0, "fixture nonblocking socket failed");
#ifdef __APPLE__
        const int no_sigpipe = 1;
        require(setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0,
            "fixture SIGPIPE suppression failed");
#endif
#endif
    }
    ~Socket() { close(); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : m_socket(std::exchange(other.m_socket, invalid_socket)) {}
    Socket& operator=(Socket&& other) noexcept
    {
        if (this != &other) {
            close();
            m_socket = std::exchange(other.m_socket, invalid_socket);
        }
        return *this;
    }
    Socket_id get() const { return m_socket; }
    void close()
    {
        if (m_socket == invalid_socket) return;
#ifdef _WIN32
        shutdown(m_socket, SD_BOTH);
        closesocket(m_socket);
#else
        shutdown(m_socket, SHUT_RDWR);
        ::close(m_socket);
#endif
        m_socket = invalid_socket;
    }
    bool ready(bool write, std::chrono::milliseconds timeout = 5s) const
    {
        require(m_socket != invalid_socket, "fixture used a closed socket");
        fd_set selected;
        FD_ZERO(&selected);
        FD_SET(m_socket, &selected);
        timeval interval{static_cast<long>(timeout.count() / 1000),
            static_cast<long>((timeout.count() % 1000) * 1000)};
        const auto result = select(static_cast<int>(m_socket + 1), write ? nullptr : &selected,
            write ? &selected : nullptr, nullptr, &interval);
        require(result >= 0, "fixture socket select failed");
        return result != 0;
    }
    void send_bytes(std::string_view bytes, std::size_t fragment = 8192) const
    {
        while (!bytes.empty()) {
            require(ready(true), "native fixture write timed out");
#if defined(_WIN32) || defined(__APPLE__)
            constexpr int flags = 0;
#else
            constexpr int flags = MSG_NOSIGNAL;
#endif
            const auto sent = ::send(m_socket, bytes.data(),
                static_cast<int>(std::min(bytes.size(), fragment)), flags);
            require(sent > 0, "native fixture write failed");
            bytes.remove_prefix(static_cast<std::size_t>(sent));
        }
    }
    void send(const Json& value, std::size_t fragment = 8192) const
    {
        send_bytes(addon::serialize_json(value) + '\n', fragment);
    }
    Json request() const
    {
        std::string bytes;
        std::size_t searched = 0;
        const auto deadline = Clock::now() + 5s;
        for (;;) {
            const auto newline = bytes.find('\n', searched);
            searched = bytes.size();
            if (newline != std::string::npos) {
                require(newline + 1 == bytes.size(), "one exchange must carry exactly one native request");
                return json(std::string_view(bytes).substr(0, newline));
            }
            require(Clock::now() < deadline, "native fixture request timed out");
            if (!ready(false, 100ms)) continue;
            char buffer[8192];
            const auto count = recv(m_socket, buffer, sizeof(buffer), 0);
            require(count > 0 && bytes.size() + static_cast<std::size_t>(count) <= 64 * 1024 * 1024,
                "native fixture request closed or exceeded its finite bound");
            bytes.append(buffer, static_cast<std::size_t>(count));
        }
    }
    void require_eof() const
    {
        require(ready(false, 2s), "cancellation did not release its held native socket");
        char byte = 0;
        require(recv(m_socket, &byte, 1, 0) == 0, "held native socket did not reach clean EOF");
    }

private:
    Socket_id m_socket = invalid_socket;
};

class Peer
{
public:
    Peer() : m_listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP))
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(m_listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
            "fixture loopback bind failed");
        require(listen(m_listener.get(), 16) == 0, "fixture listen failed");
#ifdef _WIN32
        int size = sizeof(address);
#else
        socklen_t size = sizeof(address);
#endif
        require(getsockname(m_listener.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0,
            "fixture ephemeral port lookup failed");
        m_port = ntohs(address.sin_port);
    }
    std::uint16_t port() const { return m_port; }
    Socket accept() const
    {
        require(m_listener.ready(false), "expected native exchange was not dispatched");
        return Socket(::accept(m_listener.get(), nullptr, nullptr));
    }
    bool has_exchange() const { return m_listener.ready(false, 0ms); }
    void require_no_exchange() const
    {
        require(!has_exchange(), "ledger or revoked authority dispatched an extra native exchange");
    }
    void stop_listening() { m_listener.close(); }

private:
    Socket m_listener;
    std::uint16_t m_port = 0;
};

class Directory
{
public:
    Directory() : path(std::filesystem::temp_directory_path() / ("native-chat-" + addon::random_nonce_hex()))
    {
        require(std::filesystem::create_directory(path), "fixture private directory was not new");
    }
    ~Directory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path path;
};

inline void registration(const std::filesystem::path& path, const Peer& peer,
    std::string token = std::string(64, 'b'), std::string instance = std::string(32, 'c'))
{
    auto value = json(R"({"version":1})");
    value.set("port", Json(static_cast<int>(peer.port())));
    value.set("token", Json(std::move(token)));
    value.set("instance_id", Json(std::move(instance)));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << addon::serialize_json(value);
    output.close();
    require(static_cast<bool>(output), "fixture registration write failed");
}

struct Outcome
{
    addon::Result_status status = addon::Result_status::FAILED;
    Json payload = Json::object();
    std::string reason;
};

class Context final : public addon::Invocation_context
{
public:
    using Cancellation_probe = std::function<void(const std::atomic_bool&)>;
    Context(std::string operation, Json payload, Cancellation_probe probe = {}) : m_probe(std::move(probe))
    {
        invocation.operation = std::move(operation);
        invocation.payload = std::move(payload);
    }
    const addon::Invoke_request& request() const override { return invocation; }
    bool cancel_requested() const override
    {
        if (m_probe) m_probe(cancelled);
        return cancelled.load();
    }
    bool wait_for_cancel(int milliseconds) override
    {
        const auto deadline = Clock::now() + std::chrono::milliseconds(milliseconds);
        while (!cancel_requested() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
        return cancel_requested();
    }
    void report_progress(std::uint64_t, std::optional<std::uint64_t>, std::string) override {}
    void succeed(Json payload) override
    {
        require(!completed, "native utility completed an invocation twice");
        result = {addon::Result_status::SUCCESS, std::move(payload), {}};
        completed = true;
    }
    void fail(addon::Result_status status, std::string reason, std::string) override
    {
        require(!completed, "native utility completed an invocation twice");
        result = {status, Json::object(), std::move(reason)};
        completed = true;
    }
    bool finished() const override { return completed; }
    addon::Invoke_request invocation;
    std::atomic_bool cancelled = false;
    Outcome result;

private:
    bool completed = false;
    Cancellation_probe m_probe;
};

class Call
{
public:
    Call(addon::Session_chat_native_bridge& bridge, const char* operation, Json payload,
        Context::Cancellation_probe probe = {})
        : context(operation, std::move(payload), std::move(probe)), m_ready(m_done.get_future()),
          m_thread([this, &bridge] {
              try {
                  bridge.handle(context);
                  require(context.finished(), "native utility returned without an invocation result");
                  m_done.set_value();
              }
              catch (...) { m_done.set_exception(std::current_exception()); }
          }) {}
    ~Call()
    {
        context.cancelled = true;
        if (m_thread.joinable()) m_thread.join();
    }
    Outcome finish(std::chrono::milliseconds timeout = 5s)
    {
        require(m_ready.wait_for(timeout) == std::future_status::ready, "native utility invocation did not settle");
        m_thread.join();
        m_ready.get();
        return context.result;
    }
    void cancel() { context.cancelled = true; }
    Context context;

private:
    std::promise<void> m_done;
    std::future<void> m_ready;
    std::thread m_thread;
};

inline Json succeeded(const Outcome& result)
{
    require(result.status == addon::Result_status::SUCCESS, "unexpected invocation failure: " + result.reason);
    return result.payload;
}

inline Json call(addon::Session_chat_native_bridge& bridge, const char* operation, Json payload)
{
    Call invocation(bridge, operation, std::move(payload));
    return succeeded(invocation.finish());
}

} // namespace native_chat_fixture
