#include "logonomic_cli_addon/bounded_https.h"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#endif

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

namespace logonomic::cli_addon {
namespace {

int remaining_ms(std::chrono::steady_clock::time_point deadline)
{
    return static_cast<int>(std::clamp<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count(),
        0, std::numeric_limits<int>::max()));
}

#ifdef _WIN32

class Internet_handle
{
public:
    explicit Internet_handle(HINTERNET value)
    :
        m_value(value)
    {}

    ~Internet_handle()
    {
        if (m_value) {
            WinHttpCloseHandle(m_value);
        }
    }

    Internet_handle(const Internet_handle&) = delete;
    Internet_handle& operator=(const Internet_handle&) = delete;
    HINTERNET get() const { return m_value; }

private:
    HINTERNET m_value;
};

#else

struct Response_body
{
    std::string bytes;
    std::size_t limit;
};

std::size_t append_body(char* bytes, std::size_t size, std::size_t count, void* context)
{
    auto& body = *static_cast<Response_body*>(context);
    if (size && count > body.limit / size) {
        return 0;
    }
    const auto length = size * count;
    if (length > body.limit - body.bytes.size()) {
        return 0;
    }
    body.bytes.append(bytes, length);
    return length;
}

#endif

} // namespace

std::optional<std::string> bounded_https_get(const bounded_https_request_t& input)
{
    if (remaining_ms(input.deadline) == 0) {
        return std::nullopt;
    }
#ifdef _WIN32
    const std::wstring user_agent(input.user_agent.begin(), input.user_agent.end());
    Internet_handle session(WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    const auto timeout = remaining_ms(input.deadline);
    if (!session.get() || timeout == 0 ||
        !WinHttpSetTimeouts(session.get(), timeout, timeout, timeout, timeout))
    {
        return std::nullopt;
    }
    const std::wstring hostname(input.host.begin(), input.host.end());
    Internet_handle connection(WinHttpConnect(session.get(), hostname.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection.get()) {
        return std::nullopt;
    }
    const std::wstring path(input.path.begin(), input.path.end());
    Internet_handle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!request.get() || !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY,
        &redirect_policy, sizeof(redirect_policy)))
    {
        return std::nullopt;
    }
    std::wstring headers = L"Authorization: Bearer ";
    headers.append(input.bearer.begin(), input.bearer.end());
    headers += L"\r\n";
    for (const auto header : input.headers) {
        headers.append(header.begin(), header.end());
        headers += L"\r\n";
    }
    const auto sent = WinHttpSendRequest(request.get(), headers.c_str(), static_cast<DWORD>(headers.size()),
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t));
    const auto receive_timeout = remaining_ms(input.deadline);
    if (!sent || receive_timeout == 0 ||
        !WinHttpSetTimeouts(request.get(), receive_timeout, receive_timeout, receive_timeout, receive_timeout) ||
        !WinHttpReceiveResponse(request.get(), nullptr))
    {
        return std::nullopt;
    }
    DWORD status      = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) || status != 200)
    {
        return std::nullopt;
    }
    std::string body;
    for (;;) {
        const auto remaining = remaining_ms(input.deadline);
        if (remaining == 0 || !WinHttpSetTimeouts(request.get(), remaining, remaining, remaining, remaining)) {
            return std::nullopt;
        }
        char buffer[8192];
        DWORD count = 0;
        if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &count)) {
            return std::nullopt;
        }
        if (count == 0) {
            return body;
        }
        if (count > input.max_response_bytes - body.size()) {
            return std::nullopt;
        }
        body.append(buffer, count);
    }
#else
    static const bool curl_ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!curl_ready) {
        return std::nullopt;
    }
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) {
        return std::nullopt;
    }
    std::string authorization = "Authorization: Bearer " + std::string(input.bearer);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, authorization.c_str()), curl_slist_free_all);
    std::fill(authorization.begin(), authorization.end(), '\0');
    if (!headers) {
        return std::nullopt;
    }
    for (const auto header : input.headers) {
        auto* appended = curl_slist_append(headers.get(), std::string(header).c_str());
        if (!appended) {
            return std::nullopt;
        }
        headers.release();
        headers.reset(appended);
    }
    const auto timeout = remaining_ms(input.deadline);
    if (timeout == 0) {
        return std::nullopt;
    }
    const auto url = "https://" + std::string(input.host) + std::string(input.path);
    Response_body body{{}, input.max_response_bytes};
    curl_easy_setopt(curl.get(), CURLOPT_URL,            url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER,     headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_PROXY,          "");
    curl_easy_setopt(curl.get(), CURLOPT_NOPROXY,        "*");
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS,     static_cast<long>(timeout));
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL,       1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,  append_body);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA,      &body);
    const auto code = curl_easy_perform(curl.get());
    long status = 0;
    if (code == CURLE_OK) {
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    }
    if (code != CURLE_OK || status != 200) {
        return std::nullopt;
    }
    return std::move(body.bytes);
#endif
}

} // namespace logonomic::cli_addon
