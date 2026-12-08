#include "logonomic_cli_addon/session_chat_jsonl.h"

#include "logonomic_cli_addon/filesystem_lifecycle_observer.h"
#include "logonomic_cli_addon/package_source.h"

#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace logonomic::cli_addon {
namespace {

namespace observation = vnm::filesystem_observation;
using Clock = std::chrono::steady_clock;
constexpr std::uint64_t k_max_source_bytes = 64 * 1024 * 1024;
constexpr std::size_t k_max_row_bytes = 8 * 1024 * 1024;

bool fail(Contract_failure* failure, const char* reason)
{
    if (failure) *failure = {reason, {}};
    return false;
}

struct File_identity
{
    std::uint64_t volume = 0;
    std::uint64_t file = 0;
    bool operator==(const File_identity&) const = default;
};

std::optional<File_identity> file_identity(const QFile& file)
{
#ifdef _WIN32
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    BY_HANDLE_FILE_INFORMATION information{};
    if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &information)) return {};
    return File_identity{information.dwVolumeSerialNumber,
        (std::uint64_t(information.nFileIndexHigh) << 32) | information.nFileIndexLow};
#else
    struct stat information{};
    if (fstat(file.handle(), &information) != 0 || !S_ISREG(information.st_mode)) return {};
    return File_identity{std::uint64_t(information.st_dev), std::uint64_t(information.st_ino)};
#endif
}

class Source_channel final : public observation::Delivery_channel
{
public:
    explicit Source_channel(Session_chat_jsonl_source::Notify changed) : m_changed(std::move(changed)) {}

    void submit(observation::Delivery delivery) override
    {
        Session_chat_jsonl_source::Notify changed;
        std::optional<observation::Delivery> discarded;
        {
            std::lock_guard guard(m_mutex);
            if (m_cancelled) discarded = std::move(delivery);
            else {
                // Service normally retains one outstanding delivery. Bound the
                // handoff too; any discarded detail forces a complete capture.
                if (m_deliveries.size() == 4) {
                    discarded = std::move(m_deliveries.front());
                    m_deliveries.pop_front();
                    delivery.batch.rescan_required = true;
                    delivery.batch.initial_admission_only = false;
                }
                m_deliveries.push_back(std::move(delivery));
                changed = m_changed;
            }
        }
        if (discarded) discarded->completion.complete();
        m_ready.notify_all();
        if (changed) changed();
    }

    void cancel() override
    {
        std::deque<observation::Delivery> pending;
        {
            std::lock_guard guard(m_mutex);
            m_cancelled = true;
            m_changed = {};
            pending.swap(m_deliveries);
        }
        for (auto& delivery : pending) delivery.completion.complete();
        m_ready.notify_all();
    }

    bool wait(const Session_chat_jsonl_source::Cancelled& cancelled)
    {
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        std::unique_lock guard(m_mutex);
        while (!m_cancelled && m_deliveries.empty() && Clock::now() < deadline) {
            guard.unlock();
            const bool stopped = cancelled && cancelled();
            guard.lock();
            if (stopped) return false;
            m_ready.wait_until(guard, std::min(deadline, Clock::now() + std::chrono::milliseconds(100)));
        }
        return !m_cancelled && !m_deliveries.empty();
    }

    std::deque<observation::Delivery> take()
    {
        std::lock_guard guard(m_mutex);
        std::deque<observation::Delivery> result;
        result.swap(m_deliveries);
        return result;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_ready;
    Session_chat_jsonl_source::Notify m_changed;
    std::deque<observation::Delivery> m_deliveries;
    bool m_cancelled = false;
};

} // namespace

struct Session_chat_jsonl_source::Impl
{
    mutable std::mutex mutex;
    std::shared_ptr<observation::Service> service;
    QString path;
    QString parent;
    QStringList files;
    QStringList parents;
    std::shared_ptr<Source_channel> channel;
    observation::Subscription subscription;
    std::optional<vnm::path_name::Key> source_key;
    std::optional<File_identity> identity;
    std::uint64_t offset = 0;
    std::uint64_t captures = 0;
    std::uint64_t read_bytes = 0;
    std::string tail;
    QCryptographicHash prefix_hash{QCryptographicHash::Sha256};
    bool opened = false;
    bool closed = false;
    bool allow_missing_initial = false;
    bool initial_captured = false;

    bool capture(bool rebuild, const Cancelled& cancelled, const Consume& consume,
        const Reset& reset, Contract_failure* failure)
    {
        if (cancelled && cancelled()) return fail(failure, "cancelled");
        ++captures;
        QFile input(path);
        if (!input.open(QIODevice::ReadOnly)) {
            if (allow_missing_initial && !identity && !QFileInfo::exists(path)) {
                initial_captured = true;
                return true;
            }
            return fail(failure, "conversation_source_unavailable");
        }
        const auto current = file_identity(input);
        const auto size = input.size();
        if (!current || size < 0 || std::uint64_t(size) > k_max_source_bytes)
            return fail(failure, "session_chat_resync_required");
        rebuild = rebuild || !identity || identity != current || std::uint64_t(size) < offset;
        if (!rebuild && offset) {
            // A native MODIFIED event does not distinguish an append from a
            // same-inode truncate/rewrite that has already regrown. Validate
            // every retained byte; a tail sample cannot establish continuity.
            QCryptographicHash current_prefix(QCryptographicHash::Sha256);
            for (std::uint64_t verified = 0; verified < offset;) {
                if (cancelled && cancelled()) return fail(failure, "cancelled");
                const auto count = std::min<std::uint64_t>(offset - verified, 65536);
                const auto bytes = input.read(qint64(count));
                if (bytes.size() != qint64(count)) return fail(failure, "conversation_source_changed");
                current_prefix.addData(bytes);
                verified += count;
                read_bytes += count;
            }
            rebuild = current_prefix.result() != prefix_hash.result();
        }
        if (rebuild) {
            offset = 0;
            tail.clear();
            prefix_hash.reset();
            identity = current;
            reset();
        }
        if (!input.seek(qint64(offset))) return fail(failure, "conversation_source_changed");
        while (offset < std::uint64_t(size)) {
            if (cancelled && cancelled()) return fail(failure, "cancelled");
            const auto count = std::min<std::uint64_t>(std::uint64_t(size) - offset, 65536);
            const auto bytes = input.read(qint64(count));
            if (bytes.size() != qint64(count)) return fail(failure, "conversation_source_changed");
            read_bytes += count;
            offset += count;
            prefix_hash.addData(bytes);
            std::size_t start = 0;
            for (std::size_t index = 0; index < count; ++index) {
                if (bytes[qsizetype(index)] != '\n') continue;
                tail.append(bytes.constData() + start, index - start);
                if (tail.size() > k_max_row_bytes) return fail(failure, "session_chat_resync_required");
                if (!tail.empty() && tail.back() == '\r') tail.pop_back();
                if (!tail.empty()) {
                    Json_parse_limits limits;
                    limits.max_bytes = tail.size();
                    limits.max_string_bytes = tail.size();
                    limits.max_members = tail.size();
                    const auto row = parse_json(tail, limits, nullptr);
                    if (!row) return fail(failure, "conversation_source_invalid");
                    if (!consume(*row, failure)) return false;
                }
                tail.clear();
                start = index + 1;
            }
            tail.append(bytes.constData() + start, std::size_t(count) - start);
            if (tail.size() > k_max_row_bytes) return fail(failure, "session_chat_resync_required");
        }
        initial_captured = true;
        return true;
    }
};

Session_chat_jsonl_source::Session_chat_jsonl_source(std::shared_ptr<observation::Service> service,
    std::filesystem::path path, Notify changed, std::vector<std::filesystem::path> companion_files,
    bool allow_missing_initial)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->service = std::move(service);
    m_impl->allow_missing_initial = allow_missing_initial;
    m_impl->path = QString::fromStdU16String(path.u16string());
    m_impl->parent = QFileInfo(m_impl->path).absolutePath();
    m_impl->files.append(m_impl->path);
    m_impl->parents.append(m_impl->parent);
    for (const auto& companion : companion_files) {
        const auto name = QString::fromStdU16String(companion.u16string());
        m_impl->files.append(name);
        m_impl->parents.append(QFileInfo(name).absolutePath());
    }
    m_impl->channel = std::make_shared<Source_channel>(std::move(changed));
}

Session_chat_jsonl_source::~Session_chat_jsonl_source() { close(); }

bool Session_chat_jsonl_source::open(const Cancelled& cancelled, const Consume& consume,
    const Reset& reset, Contract_failure* failure)
{
    {
        std::lock_guard guard(m_impl->mutex);
        if (m_impl->opened || m_impl->closed || !m_impl->service || !QFileInfo(m_impl->path).isAbsolute())
            return fail(failure, "session_chat_source_invalid");
        auto interests = lifecycle_file_interests(m_impl->files, m_impl->parents);
        m_impl->source_key = interests.policy_epoch->key(m_impl->path);
        interests.interval = std::chrono::milliseconds(50);
        m_impl->subscription = m_impl->service->subscribe(std::move(interests), m_impl->channel);
        m_impl->opened = true;
    }
    if (!m_impl->channel->wait(cancelled)) return fail(failure, "session_chat_watch_unavailable");
    const auto captured = read_pending(cancelled, consume, reset, failure);
    return captured && *captured;
}

std::optional<bool> Session_chat_jsonl_source::read_pending(const Cancelled& cancelled,
    const Consume& consume, const Reset& reset, Contract_failure* failure)
{
    std::lock_guard guard(m_impl->mutex);
    if (m_impl->closed) {
        fail(failure, "session_chat_closed");
        return {};
    }
    auto deliveries = m_impl->channel->take();
    if (deliveries.empty()) return false;
    bool rebuild = false;
    bool read_source = !m_impl->initial_captured;
    bool valid = false;
    for (const auto& delivery : deliveries) {
        if (!delivery.valid()) continue;
        valid = true;
        const bool loss = delivery.batch.rescan_required && !delivery.batch.initial_admission_only &&
            !delivery.batch.consumer_reconciliation_only;
        rebuild = rebuild || loss;
        read_source = read_source || loss || delivery.batch.initial_admission_only;
        for (const auto& event : delivery.batch.events) {
            if (m_impl->source_key && (vnm::path_name::matches_key(event.path, *m_impl->source_key) ||
                vnm::path_name::matches_key(event.old_path, *m_impl->source_key)))
            {
                read_source = true;
                rebuild = rebuild || event.kind != observation::Event_kind::MODIFIED;
            }
        }
    }
    // Companion interests can change input readiness or select another native
    // source. They wake provider policy without rereading this transcript.
    const bool captured = valid && (!read_source || m_impl->capture(rebuild, cancelled, consume, reset, failure));
    const bool covered = std::all_of(m_impl->parents.begin(), m_impl->parents.end(), [&](const auto& parent) {
        return m_impl->subscription.covers_directory(parent);
    });
    for (auto& delivery : deliveries) {
        if (captured && covered && delivery.valid()) m_impl->subscription.acknowledge(delivery.batch.capture);
        delivery.completion.complete();
    }
    if (!valid) return false;
    if (!captured) return {};
    if (!covered) {
        fail(failure, "session_chat_watch_unavailable");
        return {};
    }
    return true;
}

void Session_chat_jsonl_source::close()
{
    std::lock_guard guard(m_impl->mutex);
    m_impl->closed = true;
    m_impl->subscription.reset();
    m_impl->channel->cancel();
}

std::uint64_t Session_chat_jsonl_source::capture_count() const
{
    std::lock_guard guard(m_impl->mutex);
    return m_impl->captures;
}
std::uint64_t Session_chat_jsonl_source::bytes_read() const
{
    std::lock_guard guard(m_impl->mutex);
    return m_impl->read_bytes;
}

} // namespace logonomic::cli_addon
