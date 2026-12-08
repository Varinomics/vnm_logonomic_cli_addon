#pragma once

#include "logonomic_cli_addon/ids.h"
#include "logonomic_cli_addon/json.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace vnm::filesystem_observation { class Service; }

namespace logonomic::cli_addon {

/// Event-driven acquisition for a provider's append-only native JSONL file.
/// The provider retains decoding, identity and branch policy. The process owns
/// one shared filesystem observation Service; this object owns one interest.
class Session_chat_jsonl_source
{
public:
    using Cancelled = std::function<bool()>;
    using Consume = std::function<bool(const Json_value&, Contract_failure*)>;
    using Reset = std::function<void()>;
    using Notify = std::function<void()>;

    Session_chat_jsonl_source(std::shared_ptr<vnm::filesystem_observation::Service> service,
        std::filesystem::path path, Notify changed,
        std::vector<std::filesystem::path> companion_files = {}, bool allow_missing_initial = false);
    ~Session_chat_jsonl_source();
    Session_chat_jsonl_source(const Session_chat_jsonl_source&) = delete;
    Session_chat_jsonl_source& operator=(const Session_chat_jsonl_source&) = delete;

    /// Arms exact-file/parent observation and waits for its post-arm capture.
    /// Concurrent events remain pending after the initial snapshot.
    /// An explicitly allowed, initially absent native file has an empty initial
    /// snapshot; only its creation notification triggers another capture.
    bool open(const Cancelled& cancelled, const Consume& consume, const Reset& reset,
        Contract_failure* out_failure);

    /// Reads only after a retained native notification. nullopt is failure;
    /// false means no pending notification. Calling this while idle performs no I/O.
    /// A companion-only event returns true without reading the transcript so
    /// provider policy can update source selection or native input availability.
    /// Each real transcript mutation validates the complete retained prefix;
    /// native event APIs cannot distinguish append from same-inode rewrite.
    /// Unchanged prefixes are not decoded again. A changed prefix, replacement,
    /// truncation or lost detail resets the projection before rebuilding.
    std::optional<bool> read_pending(const Cancelled& cancelled, const Consume& consume,
        const Reset& reset, Contract_failure* out_failure);
    void close();

    std::uint64_t capture_count() const;
    std::uint64_t bytes_read() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace logonomic::cli_addon
