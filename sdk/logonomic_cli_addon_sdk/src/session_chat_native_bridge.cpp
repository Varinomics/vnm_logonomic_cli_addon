#include "logonomic_cli_addon/session_chat_native_bridge.h"

#include "logonomic_cli_addon/package_source.h"
#include "logonomic_cli_addon/session_chat_channel.h"
#include "logonomic_cli_addon/session_contracts.h"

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
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace logonomic::cli_addon {
namespace {

using Clock = std::chrono::steady_clock;
using Json = Json_value;
constexpr std::size_t k_native_frame_bytes = 16 * 1024 * 1024;
constexpr auto k_native_deadline = std::chrono::seconds(60);

std::optional<std::filesystem::path> registration_path(
    const Session_chat_target& target, Invocation_context& context, const char* member)
{
    if (context.cancel_requested() || !target.binding.is_object() || target.binding.as_object().size() != 1) {
        return std::nullopt;
    }
    const auto* value = target.binding.find(member);
    if (!value || !value->is_string() || value->as_string().find('\0') != std::string::npos) {
        return std::nullopt;
    }
    const auto path = path_from_utf8(value->as_string());
    return path.is_absolute() ? std::optional(path) : std::nullopt;
}

std::string text(const Json& value, const char* name)
{
    const auto* member = value.find(name);
    return member && member->is_string() ? member->as_string() : std::string{};
}

bool flag(const Json& value, const char* name)
{
    const auto* member = value.find(name);
    return member && member->is_boolean() && member->as_boolean();
}

std::optional<Json> parse(std::string_view bytes)
{
    Json_parse_limits limits;
    limits.max_bytes = k_native_frame_bytes;
    limits.max_string_bytes = k_native_frame_bytes;
    return parse_json(bytes, limits, nullptr);
}

Session_chat_mutation_result unavailable(std::string reason)
{
    Session_chat_mutation_result result;
    result.disposition = Session_chat_disposition::UNAVAILABLE;
    result.reason = std::move(reason);
    return result;
}

#ifdef _WIN32
using Socket_id = SOCKET;
constexpr Socket_id k_invalid_socket = INVALID_SOCKET;
#else
using Socket_id = int;
constexpr Socket_id k_invalid_socket = -1;
#endif

class Socket
{
public:
    Socket()
    {
#ifdef _WIN32
        WSADATA data{};
        m_initialized = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        if (!m_initialized) return;
#endif
        m_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_socket == k_invalid_socket) return;
#ifdef _WIN32
        u_long nonblocking = 1;
        if (ioctlsocket(m_socket, FIONBIO, &nonblocking) != 0) close();
#else
        if (m_socket >= FD_SETSIZE || fcntl(m_socket, F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(m_socket, F_SETFD, FD_CLOEXEC) < 0) close();
#ifdef __APPLE__
        const int no_sigpipe = 1;
        if (m_socket != k_invalid_socket && setsockopt(m_socket, SOL_SOCKET, SO_NOSIGPIPE,
                &no_sigpipe, sizeof(no_sigpipe)) != 0) close();
#endif
#endif
    }
    ~Socket()
    {
        close();
#ifdef _WIN32
        if (m_initialized) WSACleanup();
#endif
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket_id get() const { return m_socket; }

private:
    void close()
    {
        if (m_socket == k_invalid_socket) return;
#ifdef _WIN32
        closesocket(m_socket);
#else
        ::close(m_socket);
#endif
        m_socket = k_invalid_socket;
    }
    Socket_id m_socket = k_invalid_socket;
#ifdef _WIN32
    bool m_initialized = false;
#endif
};

bool ready(Socket_id socket, bool write, Clock::time_point deadline,
    const std::function<bool()>& cancelled)
{
    while (!cancelled() && Clock::now() < deadline) {
        fd_set selected;
        FD_ZERO(&selected);
        FD_SET(socket, &selected);
        // Windows tells only here that a connection has been refused.
        fd_set failed = selected;
        timeval timeout{0, 100000};
        const auto result = select(static_cast<int>(socket + 1), write ? nullptr : &selected,
            write ? &selected : nullptr, write ? &failed : nullptr, &timeout);
        if (result > 0) return true;
        if (result < 0) return false;
    }
    return false;
}

bool connect(Socket& socket, std::uint16_t port, Clock::time_point deadline,
    const std::function<bool()>& cancelled)
{
    if (socket.get() == k_invalid_socket) return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    (void)::connect(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (!ready(socket.get(), true, deadline, cancelled)) return false;
    int error = 0;
#ifdef _WIN32
    int size = sizeof(error);
#else
    socklen_t size = sizeof(error);
#endif
    return getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) == 0 && !error;
}

struct Dispatch_authority
{
    std::mutex& mutex;
    const std::atomic_bool& stopped;
    const std::uint64_t& generation;
    std::uint64_t admitted_generation;
    Session_chat_channel& channel;
    std::string operation_id;

    // Native view retirement holds mutex. The channel separately serializes
    // first writes with authority loss discovered by its own publication/observe.
    bool current() const { return !stopped && generation == admitted_generation; }
};

bool send(Socket& socket, const std::string& bytes, Clock::time_point deadline,
    const std::function<bool()>& cancelled, bool& dispatched, const Dispatch_authority* authority = nullptr)
{
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        if (!ready(socket.get(), true, deadline, cancelled)) return false;
#if defined(_WIN32) || defined(__APPLE__)
        constexpr int flags = 0;
#else
        constexpr int flags = MSG_NOSIGNAL;
#endif
        const auto write = [
                &socket,
                &bytes,
                &offset,
                &dispatched
            ]()
            {
                const auto count = ::send(socket.get(), bytes.data() + offset,
                    static_cast<int>(bytes.size() - offset), flags);
                if (count <= 0) {
                    return false;
                }
                dispatched = true;
                offset += static_cast<std::size_t>(count);
                return true;
            };
        if (!dispatched && authority) {
            const std::lock_guard guard(authority->mutex);
            if (!authority->current() ||
                !authority->channel.dispatch_if_current(authority->operation_id, write))
            {
                return false;
            }
        }
        else
        if (!write()) {
            return false;
        }
    }
    return true;
}

std::optional<Json> receive(Socket& socket, std::string& pending, Clock::time_point deadline,
    const std::function<bool()>& cancelled)
{
    for (;;) {
        const auto newline = pending.find('\n');
        if (newline != std::string::npos) {
            const auto result = parse(std::string_view(pending).substr(0, newline));
            pending.erase(0, newline + 1);
            return result;
        }
        if (!ready(socket.get(), false, deadline, cancelled)) return {};
        char buffer[8192];
        const auto count = recv(socket.get(), buffer, sizeof(buffer), 0);
        if (count <= 0 || pending.size() + static_cast<std::size_t>(count) > k_native_frame_bytes) return {};
        pending.append(buffer, static_cast<std::size_t>(count));
    }
}

struct Endpoint
{
    std::uint16_t port = 0;
    Json authority = Json::object();
};

std::optional<Endpoint> endpoint(const std::filesystem::path& path, const Session_chat_target& target)
{
    std::error_code error;
    if (!path.is_absolute() || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error)) ||
        error || std::filesystem::file_size(path, error) > 2048 || error) return {};
    std::ifstream input(path, std::ios::binary);
    char buffer[2049];
    input.read(buffer, sizeof(buffer));
    if (input.bad() || input.gcount() < 1 || input.gcount() > 2048) return {};
    const auto value = parse(std::string_view(buffer, static_cast<std::size_t>(input.gcount())));
    if (!value || !value->is_object()) return {};
    const auto* port = value->find("port");
    const auto* version = value->find("version");
    const auto token = text(*value, "token");
    const auto instance = text(*value, "instance_id");
    const auto hex = [](const std::string& value, std::size_t size) {
        return value.size() == size && std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    };
    if (!version || *version != Json(1) || !port || !port->is_integer() ||
        port->as_integer() < 1 || port->as_integer() > 65535 || !hex(token, 64) || !hex(instance, 32)) return {};
    Endpoint result;
    result.port = static_cast<std::uint16_t>(port->as_integer());
    result.authority.set("version", Json(2));
    result.authority.set("token", Json(token));
    result.authority.set("instance_id", Json(instance));
    result.authority.set("provider_session_id", Json(target.provider_session_id));
    result.authority.set("transition_nonce", Json(target.correlation.transition_nonce));
    return result;
}

Json native_request(const Endpoint& endpoint, const char* operation, Json payload)
{
    auto request = endpoint.authority;
    request.set("operation", Json(operation));
    request.set("payload", std::move(payload));
    return request;
}

struct Exchange
{
    std::optional<Json> response;
    bool dispatched = false;
};

Exchange exchange(const Endpoint& endpoint, const char* operation, Json payload, Invocation_context& context,
    const Dispatch_authority* authority = nullptr)
{
    Exchange result;
    Socket socket;
    const auto deadline = Clock::now() + k_native_deadline;
    const auto cancelled = [&] {
        if (context.cancel_requested()) return true;
        // After any positive write, finishing the original request/receipt is
        // independent of watch retirement. Before it, retirement forbids send.
        if (!result.dispatched && authority) {
            std::lock_guard guard(authority->mutex);
            return !authority->current();
        }
        return false;
    };
    if (!connect(socket, endpoint.port, deadline, cancelled)) return result;
    const auto bytes = serialize_json(native_request(endpoint, operation, std::move(payload))) + '\n';
    if (bytes.size() > k_native_frame_bytes || !send(socket, bytes, deadline, cancelled, result.dispatched, authority)) return result;
    std::string pending;
    result.response = receive(socket, pending, deadline, cancelled);
    return result;
}

// Capture the view before the unchanged channel admits an operation. Capturing
// only in its handler would let an operation paused after channel admission
// adopt a reset generation before entering that handler.
class Mutation_context final : public Invocation_context
{
public:
    Mutation_context(Invocation_context& context, std::uint64_t generation)
        : generation(generation), m_context(context) {}
    const Invoke_request& request() const override { return m_context.request(); }
    bool cancel_requested() const override { return m_context.cancel_requested(); }
    bool wait_for_cancel(int milliseconds) override { return m_context.wait_for_cancel(milliseconds); }
    void report_progress(std::uint64_t completed, std::optional<std::uint64_t> total, std::string note) override
    { m_context.report_progress(completed, total, std::move(note)); }
    void succeed(Json payload) override { m_context.succeed(std::move(payload)); }
    void fail(Result_status status, std::string reason, std::string message) override
    { m_context.fail(status, std::move(reason), std::move(message)); }
    bool finished() const override { return m_context.finished(); }
    const std::uint64_t generation;

private:
    Invocation_context& m_context;
};

struct Stream : std::enable_shared_from_this<Stream>
{
    Endpoint endpoint;
    std::string key;
    Session_chat_open_result result;
    std::shared_ptr<Session_chat_channel> channel;
    std::atomic_bool stopped = false;
    std::atomic_bool opened = false;
    std::unique_ptr<Socket> socket;
    std::thread reader;
    std::string buffered;
    std::mutex lifecycle;
    std::mutex mutex;
    std::vector<Session_chat_record> records;
    std::map<std::string, Session_chat_pending_request> requests;
    std::map<std::string, Session_chat_resource> resources;
    std::uint64_t sequence = 0;
    std::uint64_t generation = 0;

    ~Stream() { close(); }
    void close()
    {
        {
            std::lock_guard guard(mutex);
            stopped = true;
            ++generation;
        }
        channel->close();
        std::lock_guard guard(lifecycle);
        if (reader.joinable()) reader.join();
        socket.reset();
    }

    Mutation_context admission(Invocation_context& context)
    {
        std::lock_guard guard(mutex);
        return Mutation_context(context, generation);
    }

    bool register_resources(const Json& value)
    {
        const auto* added = value.find("resources");
        if (!added) return true;
        if (!added->is_array() || added->as_array().size() > k_max_session_chat_retained_records) return false;
        for (const auto& entry : added->as_array()) {
            const auto resource = decode_session_chat_resource(entry, nullptr);
            if (!resource) return false;
            const auto found = resources.find(resource->id);
            if (found != resources.end()) {
                if (found->second != *resource) return false;
                continue;
            }
            std::weak_ptr<Stream> weak = shared_from_this();
            if (!channel->add_resource(*resource, [weak, resource = *resource](Invocation_context& context,
                    std::uint64_t offset, std::uint32_t maximum) -> std::optional<std::string> {
                const auto stream = weak.lock();
                if (!stream || stream->stopped) return {};
                const auto request = encode_session_chat_read_resource_request({
                    stream->channel->stream_id(), resource.id, resource.version, offset, maximum});
                const auto response = exchange(stream->endpoint, "chat-resource", request, context);
                const auto* payload = response.response ? response.response->find("result") : nullptr;
                const auto decoded = payload ? decode_session_chat_read_resource_result(*payload, nullptr) : std::nullopt;
                if (!decoded || !decoded->available || decoded->resource != resource || decoded->offset != offset ||
                    decoded->bytes.size() > maximum) return {};
                return decoded->bytes;
            })) return false;
            resources.emplace(resource->id, *resource);
        }
        return true;
    }

    // Called with mutex held. In particular, a channel publication can retire
    // public authority before returning false; native first-write authority
    // must be retired before that same critical section is released.
    void retire_source(std::string reason = "native_chat_source_lost")
    {
        if (!stopped && result.available) {
            ++generation;
            stopped = true;
            result.available = false;
            result.reason = std::move(reason);
            result.input_available = false;
            result.input_reason = result.reason;
            channel->invalidate(result.reason);
        }
        stopped = true;
    }

    bool apply(const Json& value)
    {
        std::lock_guard guard(mutex);
        try {
            if (apply_frame(value)) return true;
        }
        catch (...) { /* Publication exceptions also retire before unlocking. */ }
        retire_source();
        return false;
    }

    bool apply_frame(const Json& value)
    {
        const auto* next_sequence = value.find("sequence");
        const auto* changes = value.find("changes");
        const auto* state = value.find("state");
        if (!value.is_object() || !next_sequence || !next_sequence->is_integer() ||
            next_sequence->as_integer() <= 0 || static_cast<std::uint64_t>(next_sequence->as_integer()) != sequence + 1 ||
            !changes || !changes->is_array() || changes->as_array().size() > k_max_session_chat_retained_records) return false;
        if (const auto reason = text(value, "unavailable"); !reason.empty()) {
            ++generation;
            stopped = true;
            result.available = false;
            result.reason = reason;
            result.input_available = false;
            result.input_reason = reason;
            channel->invalidate(reason);
            return false;
        }
        if (flag(value, "reset")) {
            ++generation;
            channel->reset();
            records.clear(); requests.clear(); resources.clear();
        }
        if (!register_resources(value)) return false;
        std::vector<Session_chat_change> request_changes;
        for (auto entry : changes->as_array()) {
            // Native ingress may carry a complete text block. The public codec
            // still accepts only bounded chunks; the channel performs that
            // chunking after this finite native snapshot has been materialized.
            std::string complete_text;
            bool complete = false;
            if (text(entry, "kind") == "upsert") {
                auto* record = entry.find("record");
                const auto* body = record ? record->find("text") : nullptr;
                if (!body || !body->is_string() || body->as_string().size() > k_max_session_chat_retained_bytes) return false;
                complete_text = body->as_string();
                record->set("text", Json(""));
                complete = true;
            }
            auto change = decode_session_chat_change(entry, nullptr);
            if (!change || change->kind == Session_chat_change_kind::RESET) return false;
            if (complete) change->record.text = std::move(complete_text);
            if (change->kind == Session_chat_change_kind::REQUEST_UPSERT ||
                change->kind == Session_chat_change_kind::REQUEST_REMOVE) {
                request_changes.push_back(std::move(*change));
                continue;
            }
            const auto id = change->kind == Session_chat_change_kind::UPSERT ? change->record.id : change->id;
            auto found = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == id; });
            if (change->kind == Session_chat_change_kind::APPEND_TEXT) {
                if (found == records.end() || change->revision <= found->revision ||
                    found->text.size() + change->text.size() > k_max_session_chat_retained_bytes) return false;
                found->text += change->text;
                found->revision = change->revision;
                continue;
            }
            if (found != records.end()) records.erase(found);
            if (change->kind == Session_chat_change_kind::REMOVE) continue;
            auto after = records.begin();
            if (!change->after_id.empty()) {
                after = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == change->after_id; });
                if (after == records.end()) return false;
                ++after;
            }
            records.insert(after, std::move(change->record));
            if (records.size() > k_max_session_chat_retained_records) return false;
        }
        std::optional<Session_chat_batch> decoded;
        if (state) {
            auto payload = *state;
            if (!payload.is_object()) return false;
            payload.set("cursor", Json(""));
            payload.set("changes", Json::array());
            payload.set("more", Json(false));
            decoded = decode_session_chat_batch(payload, nullptr);
            if (!decoded) return false;
            channel->set_features(decoded->features);
            // An observer can wake between these steps. That input is not available
            // it learns before the rest of the event. That it is, and that this was
            // the whole history, it learns only after what the same event says of
            // the last answer and of the conversation.
            if (!decoded->input_available) channel->set_input_available(false, decoded->input_reason);
        }
        if (!channel->replace_records(records)) return false;
        const auto publish_requests = [&] {
            std::vector<Session_chat_pending_request> pending;
            for (const auto& [id, request] : requests) pending.push_back(request);
            return channel->replace_requests(std::move(pending));
        };
        // Content may be coalesced, but each ordered native request change has
        // authority semantics. In particular, remove/upsert in one frame must
        // reach the channel as a withdrawal followed by a newer revision.
        for (auto& change : request_changes) {
            if (change.kind == Session_chat_change_kind::REQUEST_UPSERT)
                requests[change.request.id] = std::move(change.request);
            else requests.erase(change.id);
            if (!publish_requests()) return false;
        }
        if (request_changes.empty() && !publish_requests()) return false;
        if (decoded) {
            if (decoded->input_available) channel->set_input_available(true);
            channel->set_history_state(decoded->history_complete, decoded->history_coverage);
            result.features = decoded->features;
            result.input_available = decoded->input_available;
            result.input_reason = decoded->input_reason;
        }
        sequence = static_cast<std::uint64_t>(next_sequence->as_integer());
        return true;
    }

    Session_chat_mutation_result mutate(Invocation_context& context, const char* operation, Json request)
    {
        // The captured native view also scopes result resources, independently
        // of the channel's first-write authority and retained completion receipt.
        const auto admitted_generation = static_cast<const Mutation_context&>(context).generation;
        const Dispatch_authority authority{
            mutex, stopped, generation, admitted_generation, *channel, text(request, "operation_id")};
        const auto exchanged = exchange(endpoint, operation, std::move(request), context, &authority);
        const auto* value = exchanged.response ? exchanged.response->find("result") : nullptr;
        const auto decoded = value ? decode_session_chat_mutation_result(*value, nullptr) : std::nullopt;
        if (decoded) {
            std::lock_guard guard(mutex);
            // A native receipt remains true after its view closes or resets.
            // Do not register result resources under a replacement authority,
            // or turn a known accepted result into uncertain solely because
            // its old resource lifetime has already ended.
            if (stopped || admitted_generation != generation) return *decoded;
            const bool registered = register_resources(*exchanged.response);
            const auto resource = decoded->data_resource ? resources.find(decoded->data_resource->id) : resources.end();
            if (registered && (!decoded->data_resource ||
                    (resource != resources.end() && resource->second == *decoded->data_resource))) return *decoded;
            ++generation;
            stopped = true;
            result.available = false;
            result.reason = "native_chat_resource_unavailable";
            result.input_available = false;
            result.input_reason = result.reason;
            channel->invalidate(result.reason);
            return *decoded;
        }
        auto result = unavailable("native_chat_transport_unavailable");
        if (exchanged.dispatched) {
            result.disposition = Session_chat_disposition::UNCERTAIN;
            result.reason = "native_chat_dispatch_uncertain";
        }
        return result;
    }

    bool open(Invocation_context& context, const std::string& conversation_id)
    {
        std::lock_guard guard(lifecycle);
        if (stopped) return false;
        socket = std::make_unique<Socket>();
        const auto deadline = Clock::now() + k_native_deadline;
        const auto cancelled = [&] { return context.cancel_requested() || stopped.load(); };
        if (!connect(*socket, endpoint.port, deadline, cancelled)) return false;
        auto payload = Json::object();
        payload.set("stream_id", Json(channel->stream_id()));
        payload.set("conversation_id", Json(conversation_id));
        bool dispatched = false;
        if (!send(*socket, serialize_json(native_request(endpoint, "chat-open", payload)) + '\n',
                deadline, cancelled, dispatched)) return false;
        const auto hello = receive(*socket, buffered, deadline, cancelled);
        const auto* response = hello ? hello->find("result") : nullptr;
        const auto decoded = response ? decode_session_chat_open_result(*response, nullptr) : std::nullopt;
        if (!decoded || !decoded->available || decoded->stream_id != channel->stream_id() ||
            decoded->conversation_id != conversation_id || cancelled()) return false;
        result = *decoded;
        channel->set_features(result.features);
        channel->set_input_available(result.input_available, result.input_reason);
        channel->set_history_state(false, Session_chat_history_coverage::RETAINED_WINDOW);
        opened = true;
        reader = std::thread([this] {
            const auto cancelled = [&] { return stopped.load(); };
            try {
                while (!cancelled()) {
                    const auto value = receive(*socket, buffered, Clock::time_point::max(), cancelled);
                    if (!value || !apply(*value)) break;
                }
            }
            catch (...) { /* A malformed private frame only retires this view. */ }
            {
                std::lock_guard guard(mutex);
                retire_source();
            }
            // This thread is the watch's sole IO owner. Explicit close joins
            // it before touching the pointer, so reader-driven retirement can
            // release native view ownership without joining itself or racing IO.
            socket.reset();
        });
        return true;
    }
};

} // namespace

std::optional<std::filesystem::path> session_chat_registration_file(
    const Session_chat_target& target, Invocation_context& context)
{
    return registration_path(target, context, "registration_file");
}

std::optional<std::filesystem::path> session_chat_registration_directory(
    const Session_chat_target& target, Invocation_context& context)
{
    const auto directory = registration_path(target, context, "directory");
    return directory ? std::optional(*directory / "native-chat.json") : std::nullopt;
}

struct Session_chat_native_bridge::Impl
{
    Registration resolve;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Stream>> streams;
    std::set<std::string> retired;

    std::shared_ptr<Stream> find(const std::string& id)
    {
        std::lock_guard guard(mutex);
        const auto found = streams.find(id);
        return found == streams.end() ? nullptr : found->second;
    }
    void close(const std::string& id)
    {
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard guard(mutex);
            const auto found = streams.find(id);
            if (found == streams.end()) return;
            stream = std::move(found->second);
            streams.erase(found);
            retired.insert(id);
        }
        stream->close();
    }
};

Session_chat_native_bridge::Session_chat_native_bridge(Registration registration) : m_impl(std::make_unique<Impl>())
{
    m_impl->resolve = std::move(registration);
}

Session_chat_native_bridge::~Session_chat_native_bridge()
{
    for (const auto& [id, stream] : m_impl->streams) stream->close();
}

void Session_chat_native_bridge::handle(Invocation_context& context)
{
    const auto& call = context.request();
    Contract_failure failure;
    const auto failed = [&] { context.fail(Result_status::FAILED, failure.reason_code, failure.detail); };
    if (call.operation == k_session_chat_list_operation) {
        const auto request = decode_session_chat_list_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto file = m_impl->resolve(request->target, context);
        const auto native = file ? endpoint(*file, request->target) : std::nullopt;
        Session_chat_list_result result;
        result.reason = "native_chat_bridge_unavailable";
        if (native) {
            auto payload = Json::object();
            payload.set("cursor", Json(request->cursor));
            payload.set("limit", Json(static_cast<int>(request->limit)));
            const auto response = exchange(*native, "chat-list", payload, context);
            const auto* value = response.response ? response.response->find("result") : nullptr;
            if (const auto decoded = value ? decode_session_chat_list_result(*value, &failure) : std::nullopt) result = *decoded;
        }
        context.succeed(encode_session_chat_list_result(result));
        return;
    }
    if (call.operation == k_session_chat_open_operation) {
        const auto request = decode_session_chat_open_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto key = serialize_json_canonical(encode_session_chat_target(request->target));
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard guard(m_impl->mutex);
            const auto existing = m_impl->streams.find(request->subscription_id);
            if (existing != m_impl->streams.end()) {
                stream = existing->second;
                std::lock_guard state_guard(stream->mutex);
                if (stream->key != key || !stream->opened || stream->channel->unavailable_reason() ||
                    stream->result.conversation_id != request->conversation_id) {
                    context.fail(Result_status::UNAVAILABLE, "session_chat_open_conflict");
                    return;
                }
                context.succeed(encode_session_chat_open_result(stream->result));
                return;
            }
            if (m_impl->streams.size() >= 128 || m_impl->retired.size() + m_impl->streams.size() >= 4096 ||
                m_impl->retired.contains(request->subscription_id)) {
                context.fail(Result_status::UNAVAILABLE, "session_chat_stream_unavailable");
                return;
            }
            stream = std::make_shared<Stream>();
            stream->key = key;
            std::weak_ptr<Stream> weak = stream;
            Session_chat_channel::Handlers handlers;
            handlers.submit = [weak](auto& context, const auto& request) {
                const auto stream = weak.lock();
                return stream ? stream->mutate(context, "chat-submit", encode_session_chat_submit_request(request)) : unavailable("session_chat_closed");
            };
            handlers.respond = [weak](auto& context, const auto& request) {
                const auto stream = weak.lock();
                return stream ? stream->mutate(context, "chat-respond", encode_session_chat_respond_request(request)) : unavailable("session_chat_closed");
            };
            handlers.app_action = [weak](auto& context, const auto& request) {
                const auto stream = weak.lock();
                return stream ? stream->mutate(context, "chat-app-action", encode_session_chat_app_action_request(request)) : unavailable("session_chat_closed");
            };
            stream->channel = std::make_shared<Session_chat_channel>(request->subscription_id, std::move(handlers));
            m_impl->streams.emplace(request->subscription_id, stream);
        }
        const auto file = m_impl->resolve(request->target, context);
        const auto native = file ? endpoint(*file, request->target) : std::nullopt;
        if (native) stream->endpoint = *native;
        if (!native || !stream->open(context, request->conversation_id) || context.cancel_requested() || stream->stopped) {
            m_impl->close(request->subscription_id);
            Session_chat_open_result result;
            result.reason = "native_chat_bridge_unavailable";
            context.succeed(encode_session_chat_open_result(result));
            return;
        }
        std::lock_guard guard(stream->mutex);
        context.succeed(encode_session_chat_open_result(stream->result));
        return;
    }
    if (call.operation == k_session_chat_close_operation) {
        const auto request = decode_session_chat_close_request(call.payload, &failure);
        if (!request) { failed(); return; }
        m_impl->close(request->stream_id);
        context.succeed(Json::object());
        return;
    }
    if (call.operation == k_session_chat_observe_operation) {
        const auto request = decode_session_chat_observe_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        if (!stream || !stream->opened) { context.fail(Result_status::UNAVAILABLE, "session_chat_closed"); return; }
        const auto result = stream->channel->observe(context, *request, &failure);
        if (result) {
            context.succeed(encode_session_chat_batch(*result));
        }
        else {
            // Observation can exhaust its intermediate projection while every
            // native snapshot is valid. The channel already fences first writes;
            // end the watch as well without treating invocation cancellation or
            // an invalid cursor as retirement of the selected conversation.
            if (const auto reason = stream->channel->unavailable_reason()) {
                const std::lock_guard guard(stream->mutex);
                stream->retire_source(*reason);
            }
            failed();
        }
        return;
    }
    if (call.operation == k_session_chat_submit_operation) {
        const auto request = decode_session_chat_submit_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        auto result = unavailable("session_chat_closed");
        if (stream && stream->opened) {
            auto admitted = stream->admission(context);
            result = stream->channel->submit(admitted, *request);
        }
        context.succeed(encode_session_chat_mutation_result(result));
        return;
    }
    if (call.operation == k_session_chat_respond_operation) {
        const auto request = decode_session_chat_respond_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        auto result = unavailable("session_chat_closed");
        if (stream && stream->opened) {
            auto admitted = stream->admission(context);
            result = stream->channel->respond(admitted, *request);
        }
        context.succeed(encode_session_chat_mutation_result(result));
        return;
    }
    if (call.operation == k_session_chat_app_action_operation) {
        const auto request = decode_session_chat_app_action_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        auto result = unavailable("session_chat_closed");
        if (stream && stream->opened) {
            auto admitted = stream->admission(context);
            result = stream->channel->app_action(admitted, *request);
        }
        context.succeed(encode_session_chat_mutation_result(result));
        return;
    }
    if (call.operation == k_session_chat_read_resource_operation) {
        const auto request = decode_session_chat_read_resource_request(call.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        Session_chat_read_resource_result result;
        result.reason = "session_chat_closed";
        if (stream && stream->opened) result = stream->channel->read_resource(context, *request);
        context.succeed(encode_session_chat_read_resource_result(result));
        return;
    }
    context.reject_unknown_operation();
}

} // namespace logonomic::cli_addon
