#include "logonomic_cli_addon_request_broker.h"
#include "logonomic_cli_addon/ids.h"
#include "logonomic_cli_addon/limits.h"
#include "test_profile.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QTimer>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <utility>

namespace host = logonomic::cli_addon_host;
namespace sdk  = logonomic::cli_addon;
namespace fs   = std::filesystem;
using Status   = Logonomic_cli_capability_status;

namespace {

bool check(bool passed, const char* message)
{
    if (!passed) {
        std::fprintf(stderr, "%s\n", message);
    }
    return passed;
}

bool exercise(const QStringList& arguments)
{
    host::tests::Test_profile profile;
    if (!check(profile.directory.isValid(), "Could not allocate the fixture profile.")) {
        return false;
    }
    const QString ordinary = QStringLiteral("org.example.unknown-fixture");
    const QString hanging  = ordinary + QStringLiteral("-hang-on-invoke");
    auto& roots = profile.roots;
#ifdef Q_OS_WIN
    // A 255-character working directory fits CreateProcessW. Its sibling
    // .lock, the staged executable and the supervisor request need long paths.
    const qsizetype padding = 255 - profile.directory.path().size() - hanging.size() -
        (qsizetype)sdk::limits::k_max_generation_nonce_bytes - 3;
    if (!check(padding > 0, "The fixture profile must fit a Windows process working directory.")) {
        return false;
    }
    roots.custody_root = profile.directory.filePath(QString(padding, QChar(u'c')));
    roots.scratch_root = profile.directory.filePath(QString(padding, QChar(u's')));
#endif
    if (!QDir().mkpath(roots.per_user_root)) {
        return check(false, "Could not create the package directory.");
    }
    for (const auto& id : {ordinary, hanging}) {
        std::error_code error;
        const fs::path name = QDir(id).filesystemPath();
        fs::copy(QDir(arguments.at(1)).filesystemPath() / name,
            QDir(roots.per_user_root).filesystemPath() / name, fs::copy_options::recursive, error);
        if (!check(!error, "Could not copy the assembled fixture package.")) {
            return false;
        }
    }
    const QString platform = QString::fromLatin1(sdk::host_platform_id());
    const auto registry = host::Registry::discover(roots, {platform, {1}});
    const auto positive = registry->generation(ordinary);
    const auto blocked  = registry->generation(hanging);
    if (!check(positive && blocked, "Both fixture generations must pass package admission.")) {
        for (const auto& failure : registry->unavailable()) {
            std::fprintf(stderr, "%s: %s\n", qPrintable(failure.package_id), qPrintable(failure.detail));
        }
        return false;
    }

    const host::Declared_capability probe{QStringLiteral("conformance-probe"), 1};
    host::Generation_client healthy_client({*positive, roots, arguments.at(2), arguments.at(3), platform, {probe}});
    host::Generation_client hanging_client({*blocked,  roots, arguments.at(2), arguments.at(3), platform, {probe}});
    // A consumer can pump its thread's event loop inside an earlier retirement
    // slot. Let the sibling's original timer fire after retirement was decided.
    QObject::connect(&hanging_client, &host::Generation_client::retired, &hanging_client, []() {
        QEventLoop nested;
        QTimer::singleShot(1200, &nested, &QEventLoop::quit);
        nested.exec();
    });
    auto healthy_owner = std::make_unique<host::Request_broker>(healthy_client);
    auto& healthy = *healthy_owner;
    host::Request_broker hung(hanging_client);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&healthy_client, &host::Generation_client::finished, &loop, &QEventLoop::quit);
    QObject::connect(&hanging_client, &host::Generation_client::finished, &loop, &QEventLoop::quit);
    const auto wait_until = [&](const auto& ready, int budget_ms) {
        timeout.start(budget_ms);
        while (!ready() && timeout.isActive()) {
            loop.exec();
        }
        timeout.stop();
        return ready();
    };
    QHash<QByteArray, host::Broker_result> results;
    bool unique = true;
    const auto invoke = [&](host::Request_broker& broker, host::Broker_request request) {
        const auto id = request.correlation_id;
        broker.invoke(std::move(request), [&, id](host::Broker_result result) {
            unique &= !results.contains(id);
            results.insert(id, std::move(result));
            loop.quit();
        });
    };

    const QString echo = QStringLiteral("echo");
    const QJsonObject marker{{QStringLiteral("marker"), QStringLiteral("request broker")}};
    invoke(healthy, {"optional", {probe.capability_id, 2}, echo});
    invoke(healthy, {"healthy", probe, echo, marker});
    invoke(healthy, {"queued", probe, echo});
    healthy.cancel("queued");
    invoke(hung, {"culprit", probe, QStringLiteral("sleep"), {}, 300});
    invoke(hung, {"sibling", probe, echo, {}, sdk::limits::k_cancel_grace_ms + 800});

    bool ok = check(wait_until([&]() { return results.size() == 5 && hanging_client.custody_finished(); },
        sdk::limits::k_activation_deadline_ms + sdk::limits::k_cancel_grace_ms + 2 * sdk::limits::k_reap_deadline_ms),
        "Missing a terminal request result or native retirement receipt.");
    const auto check_result = [&](const char* id, Status status, host::Request_completion completion,
                                  const char* reason = nullptr) {
        const auto found = results.constFind(id);
        if (found != results.cend() && found->status == status && found->completion == completion &&
            (!reason || found->reason_code == QLatin1String(reason)))
        {
            return true;
        }
        std::fprintf(stderr, "Unexpected result for %s: %s (%s)\n", id,
            found == results.cend() ? "missing" : logonomic_cli_capability_status_name(found->status),
            found == results.cend() ? "" : qPrintable(found->reason_code));
        return false;
    };
    using Completion = host::Request_completion;
    ok &= check_result("optional", Status::UNSUPPORTED_VERSION, Completion::LOCAL, sdk::reason::k_unsupported_version);
    ok &= check_result("healthy",  Status::SUCCESS,             Completion::ADAPTER_RESULT);
    ok &= check_result("queued",   Status::CANCELLED,           Completion::LOCAL);
    ok &= check_result("culprit",  Status::TIMED_OUT,           Completion::RETIREMENT, sdk::reason::k_cancel_grace_expired);
    ok &= check_result("sibling",  Status::GENERATION_RETIRED,   Completion::RETIREMENT, sdk::reason::k_cancel_grace_expired);
    ok &= check(results.value("healthy").payload == marker, "The healthy generation did not echo the supplied marker.");
    ok &= check(results.value("culprit").deadline_expired && !results.value("sibling").deadline_expired,
        "Only the culprit expired its operation deadline.");
    invoke(healthy, {"after-retirement", probe, echo, marker});
    ok &= check(wait_until([&]() { return results.contains("after-retirement"); }, sdk::limits::k_default_invoke_deadline_ms),
        "The healthy generation did not answer after the other generation retired.");
    ok &= check_result("after-retirement", Status::SUCCESS, Completion::ADAPTER_RESULT);
    // Longer than the queues of the link and of the adapter's input hold.
    const QJsonObject long_text{{QStringLiteral("text"),
        QString((qsizetype)(2 * sdk::limits::k_max_stdin_queue_bytes), QChar(u't'))}};
    invoke(healthy, {"long", probe, echo, long_text, 30000});
    invoke(healthy, {"behind-long", probe, echo, marker, 30000});
    ok &= check(wait_until([&]() { return results.contains("long") && results.contains("behind-long"); }, 30000),
        "A long message or the one behind it got no answer.");
    ok &= check_result("long",        Status::SUCCESS, Completion::ADAPTER_RESULT);
    ok &= check_result("behind-long", Status::SUCCESS, Completion::ADAPTER_RESULT);
    ok &= check(results.value("long").payload == long_text && results.value("behind-long").payload == marker,
        "A long message or the one behind it came back changed.");
    int shutdown_results = 0;
    const auto release_on_shutdown = [&](const host::Broker_result& result) {
        ok &= check(result.status == Status::GENERATION_RETIRED &&
            result.reason_code == QLatin1String(sdk::reason::k_shutdown),
            "Shutdown must settle both outstanding requests.");
        ++shutdown_results;
        healthy_owner.reset();
    };
    healthy.invoke({"shutdown-first", probe, QStringLiteral("sleep"), {{QStringLiteral("ms"), 60000}}},
        release_on_shutdown);
    healthy.invoke({"shutdown-second", probe, QStringLiteral("sleep"), {{QStringLiteral("ms"), 60000}}},
        release_on_shutdown);
    healthy.begin_shutdown();
    ok &= check(shutdown_results == 2, "Destroying the broker in the first callback lost the second result.");
    hung.begin_shutdown();
    ok &= check(wait_until([&]() { return healthy_client.custody_finished() && hanging_client.custody_finished(); },
        2 * sdk::limits::k_reap_deadline_ms), "Native custody did not finish for both generations.");
    return ok && check(unique, "A request received two terminal results.");
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    return check(argc == 4, "Expected assembled fixtures, custodian and supervisor paths.") &&
        exercise(app.arguments()) ? 0 : 1;
}
