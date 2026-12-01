#include "logonomic_cli_addon/bounded_https.h"

#include <curl/curl.h>

#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

// Link-time curl doubles exercise the production transport without a network,
// credentials, a timing-sensitive server or a second HTTP implementation.
#undef curl_easy_setopt
#undef curl_easy_getinfo

namespace {
struct Chunk
{
    std::string bytes;
    std::size_t size  = 1;
    std::size_t count = 0;
};
struct Curl_call
{
    bool fail_init = false;
    int fail_header_at = 0;
    int header_calls = 0;
    int live_headers = 0;
    int init_calls = 0;
    int cleanup_calls = 0;
    int perform_calls = 0;
    CURLcode outcome = CURLE_OK;
    long status = 200;
    std::vector<Chunk> chunks;
    std::string url, proxy, no_proxy;
    std::vector<std::string> sent_headers;
    std::map<CURLoption, long> numbers;
    curl_slist* headers = nullptr;
    curl_write_callback writer = nullptr;
    void* body = nullptr;
} call;

void require(bool accepted, const char* message)
{
    if (!accepted) {
        throw std::runtime_error(message);
    }
}

logonomic::cli_addon::bounded_https_request_t request(std::size_t limit = 64)
{
    static constexpr std::string_view headers[] = {"Accept: application/json", "X-Provider: fixture"};
    return {"quota.example", "/usage", "fixture-token", "QuotaFixture", headers, limit,
        std::chrono::steady_clock::now() + std::chrono::minutes(1)};
}

void reset()
{
    require(call.live_headers == 0, "header list leaked");
    call = {};
}
} // namespace

extern "C" {
CURLcode curl_global_init(long) { return CURLE_OK; }
CURL* curl_easy_init()
{
    ++call.init_calls;
    return call.fail_init ? nullptr : reinterpret_cast<CURL*>(&call);
}
void curl_easy_cleanup(CURL*) { ++call.cleanup_calls; }
curl_slist* curl_slist_append(curl_slist* list, const char* text)
{
    if (++call.header_calls == call.fail_header_at) {
        return nullptr;
    }
    auto* entry = new curl_slist{::strdup(text), nullptr};
    ++call.live_headers;
    if (!list) {
        return entry;
    }
    auto* tail = list;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = entry;
    return list;
}
void curl_slist_free_all(curl_slist* list)
{
    while (list) {
        auto* next = list->next;
        std::free(list->data);
        delete list;
        --call.live_headers;
        list = next;
    }
}
CURLcode curl_easy_setopt(CURL*, CURLoption option, ...)
{
    va_list args;
    va_start(args, option);
    switch (option) {
        case CURLOPT_URL:           call.url             = va_arg(args, const char*);         break;
        case CURLOPT_PROXY:         call.proxy           = va_arg(args, const char*);         break;
        case CURLOPT_NOPROXY:       call.no_proxy        = va_arg(args, const char*);         break;
        case CURLOPT_HTTPHEADER:    call.headers         = va_arg(args, curl_slist*);         break;
        case CURLOPT_WRITEFUNCTION: call.writer          = va_arg(args, curl_write_callback); break;
        case CURLOPT_WRITEDATA:     call.body            = va_arg(args, void*);               break;
        default:                    call.numbers[option] = va_arg(args, long);                break;
    }
    va_end(args);
    return CURLE_OK;
}
CURLcode curl_easy_getinfo(CURL*, CURLINFO info, ...)
{
    require(info == CURLINFO_RESPONSE_CODE, "unexpected curl info request");
    va_list args;
    va_start(args, info);
    *va_arg(args, long*) = call.status;
    va_end(args);
    return CURLE_OK;
}
CURLcode curl_easy_perform(CURL*)
{
    ++call.perform_calls;
    for (auto* entry = call.headers; entry; entry = entry->next) {
        call.sent_headers.emplace_back(entry->data);
    }
    for (auto& chunk : call.chunks) {
        const auto count = chunk.count ? chunk.count : chunk.bytes.size();
        if (call.writer(chunk.bytes.data(), chunk.size, count, call.body) != chunk.size * count) {
            return CURLE_WRITE_ERROR;
        }
    }
    return call.outcome;
}
} // extern "C"

int main()
{
    using logonomic::cli_addon::bounded_https_get;
    try {
        call.chunks = {{"one"}, {"two"}};
        const auto body = bounded_https_get(request(6));
        require(body && *body == "onetwo", "bounded chunks did not preserve the response");
        require(call.url == "https://quota.example/usage", "endpoint changed");
        require(call.sent_headers == std::vector<std::string>{"Authorization: Bearer fixture-token",
            "Accept: application/json", "X-Provider: fixture"}, "provider headers changed");
        require(call.proxy.empty() && call.no_proxy == "*", "direct transport policy changed");
        require(call.numbers.at(CURLOPT_FOLLOWLOCATION) == 0 && call.numbers.at(CURLOPT_NOSIGNAL) == 1,
            "redirect/signal policy changed");
        require(call.numbers.at(CURLOPT_SSL_VERIFYPEER) == 1 && call.numbers.at(CURLOPT_SSL_VERIFYHOST) == 2,
            "TLS verification changed");
        require(call.numbers.at(CURLOPT_TIMEOUT_MS) > 0 && call.numbers.at(CURLOPT_TIMEOUT_MS) <= 60000,
            "deadline budget not installed");
        require(call.cleanup_calls == 1 && call.live_headers == 0, "successful request leaked resources");

        reset();
        call.chunks = {{"ab"}, {"cd"}};
        require(!bounded_https_get(request(3)), "aggregate response limit was not enforced");
        require(call.cleanup_calls == 1 && call.live_headers == 0, "oversized request leaked resources");

        reset();
        call.chunks = {{"x", 2, std::numeric_limits<std::size_t>::max()}};
        require(!bounded_https_get(request()), "callback multiplication overflow was not rejected");

        reset();
        const auto empty = bounded_https_get(request(0));
        require(empty && empty->empty(), "zero-byte budget rejected an empty response");
        call.chunks = {{"x"}};
        require(!bounded_https_get(request(0)), "zero-byte budget accepted a nonempty response");

        for (const long status : {204L, 302L, 401L, 500L}) {
            reset();
            call.status = status;
            call.chunks = {{"partial"}};
            require(!bounded_https_get(request()), "non-200 response accepted");
        }
        reset();
        call.outcome = CURLE_PARTIAL_FILE;
        call.chunks = {{"partial"}};
        require(!bounded_https_get(request()), "incomplete response accepted");

        reset();
        auto expired = request();
        expired.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        require(!bounded_https_get(expired) && call.init_calls == 0, "expired request started transport");

        reset();
        auto distant = request();
        distant.deadline = std::chrono::steady_clock::now() + std::chrono::hours(24 * 100);
        require(bounded_https_get(distant).has_value(), "distant deadline overflowed");
        require(call.numbers.at(CURLOPT_TIMEOUT_MS) == std::numeric_limits<int>::max(), "timeout not clamped");

        reset();
        call.fail_init = true;
        require(!bounded_https_get(request()) && call.cleanup_calls == 0, "failed initialization accepted");
        for (const int failure : {1, 2, 3}) {
            reset();
            call.fail_header_at = failure;
            require(!bounded_https_get(request()), "header allocation failure accepted");
            require(call.live_headers == 0 && call.cleanup_calls == 1 && call.perform_calls == 0,
                "header allocation failure leaked resources or sent request");
        }
        std::cout << "bounded HTTPS transport contracts passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
