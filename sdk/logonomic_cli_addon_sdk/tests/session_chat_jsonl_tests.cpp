#include "logonomic_cli_addon/session_chat_jsonl.h"

#include <vnm_filesystem_observation.h>

#include <QTemporaryDir>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void write(const fs::path& path, const std::string& bytes, bool append = false)
{
    std::ofstream output(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    output << bytes;
    require(bool(output), "fixture write failed");
}

} // namespace

int main()
{
    try {
        QTemporaryDir directory;
        require(directory.isValid(), "temporary directory unavailable");
        const auto root = fs::path(directory.path().toStdU16String());
        const auto path = root / "native.jsonl";
        const auto companion = root / "registration.json";
        write(path, "{\"n\":1}\n");
        write(companion, "{}");
        auto service = std::make_shared<vnm::filesystem_observation::Service>();
        std::mutex mutex;
        std::condition_variable changed;
        std::uint64_t notifications = 0;
        addon::Session_chat_jsonl_source source(service, path, [&] {
            {
                std::lock_guard guard(mutex);
                ++notifications;
            }
            changed.notify_all();
        }, {companion});
        std::vector<std::int64_t> rows;
        bool append_during_initial = true;
        const auto consume = [&](const addon::Json_value& row, addon::Contract_failure*) {
            rows.push_back(row.find("n")->as_integer());
            if (append_during_initial) {
                append_during_initial = false;
                // This append follows the frozen initial length while the
                // first capture is still in flight. Its event must survive.
                write(path, "{\"n\":2}\n{\"n\":", true);
            }
            return true;
        };
        const auto reset = [&] { rows.clear(); };
        addon::Contract_failure failure;
        require(source.open({}, consume, reset, &failure), failure.reason_code.c_str());
        require(rows == std::vector<std::int64_t>{1}, "initial capture must freeze its native length");
        const auto acquire_until = [&](const std::vector<std::int64_t>& expected) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (rows != expected && std::chrono::steady_clock::now() < deadline) {
                std::unique_lock guard(mutex);
                const auto before = notifications;
                guard.unlock();
                const auto acquired = source.read_pending({}, consume, reset, &failure);
                require(acquired.has_value(), failure.reason_code.c_str());
                if (rows == expected) break;
                guard.lock();
                changed.wait_until(guard, deadline, [&] { return notifications != before; });
            }
            require(rows == expected, "native notification did not produce the expected ordered records");
        };
        acquire_until({1, 2});
        const auto initial_bytes = source.bytes_read();
        const auto retained_bytes = fs::file_size(path);
        write(path, "3}\n", true);
        acquire_until({1, 2, 3});
        require(source.bytes_read() == initial_bytes + retained_bytes + 3,
            "append must verify the entire retained prefix and decode only its new suffix");
        const auto captures = source.capture_count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            const auto idle = source.read_pending({}, consume, reset, &failure);
            require(idle && !*idle, "idle read unexpectedly captured native storage");
        }
        require(source.capture_count() == captures, "idle observation read the native file");
        {
            std::unique_lock guard(mutex);
            const auto before = notifications;
            guard.unlock();
            fs::remove(companion);
            guard.lock();
            require(changed.wait_for(guard, std::chrono::seconds(5), [&] { return notifications != before; }),
                "companion removal did not notify provider policy");
            guard.unlock();
            const auto companion_event = source.read_pending({}, consume, reset, &failure);
            require(companion_event && *companion_event, "companion observation was not consumed");
            require(source.capture_count() == captures && rows == std::vector<std::int64_t>{1, 2, 3},
                "readiness-only native event reread or reset the transcript");
        }
        const std::string padding(512, 'x');
        write(path, "{\"n\":4,\"padding\":\"" + padding + "\"}\n", true);
        acquire_until({1, 2, 3, 4});
        // Same inode, unchanged total length and identical long tail. Native
        // MODIFIED events provide no append guarantee; prefix continuity must
        // detect an earlier rewrite instead of retaining the stale first row.
        write(path, "{\"n\":8}\n{\"n\":2}\n{\"n\":3}\n{\"n\":4,\"padding\":\"" + padding + "\"}\n");
        acquire_until({8, 2, 3, 4});
        const auto replacement = root / "replacement.jsonl";
        write(replacement, "{\"n\":9}\n");
        fs::remove(path);
        fs::rename(replacement, path);
        acquire_until({9});
        source.close();
        require(service->statistics().subscriptions == 0, "closed chat retained filesystem interests");
        const auto not_yet_created = root / "future.jsonl";
        addon::Session_chat_jsonl_source future(service, not_yet_created, [&] {
            { std::lock_guard guard(mutex); ++notifications; }
            changed.notify_all();
        }, {}, true);
        rows.clear();
        require(future.open({}, consume, reset, &failure), "an authoritative future transcript could not be watched");
        require(rows.empty() && future.bytes_read() == 0, "a missing native transcript invented initial content");
        const auto empty_captures = future.capture_count();
        for (int attempt = 0; attempt < 100; ++attempt)
            require(future.read_pending({}, consume, reset, &failure) == std::optional<bool>(false),
                "an absent transcript was polled while idle");
        require(future.capture_count() == empty_captures, "an absent transcript was read again without an event");
        {
            std::unique_lock guard(mutex);
            const auto before = notifications;
            guard.unlock();
            write(not_yet_created, "{\"n\":7}\n");
            guard.lock();
            require(changed.wait_for(guard, std::chrono::seconds(5), [&] { return notifications != before; }),
                "native transcript creation was not observed");
            guard.unlock();
            require(future.read_pending({}, consume, reset, &failure) == std::optional<bool>(true) &&
                rows == std::vector<std::int64_t>{7}, "creation did not acquire the initial native message");
        }
        future.close();
        require(service->statistics().subscriptions == 0, "future transcript watch was not released");
        // One representative long history measures the deliberate verification
        // cost. There is no brittle elapsed-time assertion: these are observed
        // bytes and latency through the real native file event/helper path.
        const auto long_path = root / "long-history.jsonl";
        const std::string long_row = "{\"n\":1,\"padding\":\"" + std::string(8192, 'x') + "\"}\n";
        {
            std::ofstream output(long_path, std::ios::binary);
            for (int row = 0; row < 1024; ++row) output << long_row;
        }
        addon::Session_chat_jsonl_source long_source(service, long_path, [&] {
            { std::lock_guard guard(mutex); ++notifications; }
            changed.notify_all();
        });
        rows.clear();
        require(long_source.open({}, consume, reset, &failure) && rows.size() == 1024,
            "representative native history failed initial acquisition");
        const auto before_large_read = long_source.bytes_read();
        const auto before_large_append = std::chrono::steady_clock::now();
        {
            std::unique_lock guard(mutex);
            const auto before = notifications;
            guard.unlock();
            write(long_path, "{\"n\":2}\n", true);
            guard.lock();
            require(changed.wait_for(guard, std::chrono::seconds(5), [&] { return notifications != before; }),
                "representative history append was not observed");
        }
        require(long_source.read_pending({}, consume, reset, &failure) == std::optional<bool>(true) &&
            rows.size() == 1025 && rows.back() == 2, "representative append was not decoded incrementally");
        const auto latency = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - before_large_append).count();
        std::cout << "native JSONL append measurement: prefix_bytes=" << before_large_read
            << " read_bytes=" << long_source.bytes_read() - before_large_read
            << " new_decoded_rows=1 event_to_update_us=" << latency << '\n';
        long_source.close();
        service->shutdown();
        std::cout << "session chat JSONL observation checks passed\n";
        return 0;
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
