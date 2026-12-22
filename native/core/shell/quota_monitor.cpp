#include "shell/quota_monitor.h"

#include <winhttp.h>

#include <atomic>
#include <charconv>
#include <cmath>
#include <memory>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace atrium {

namespace {

struct AsyncHttpContext {
    HANDLE stepEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE closedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> failed{false};
    std::atomic<DWORD> bytesAvailable{0};
    std::atomic<DWORD> bytesRead{0};
    std::string readBuf;

    AsyncHttpContext() = default;
    AsyncHttpContext(const AsyncHttpContext&) = delete;
    AsyncHttpContext& operator=(const AsyncHttpContext&) = delete;
    ~AsyncHttpContext()
    {
        if (stepEvent)
            CloseHandle(stepEvent);
        if (closedEvent)
            CloseHandle(closedEvent);
    }
};

std::mutex g_quotaHttpLock;
std::unordered_map<void*, std::shared_ptr<AsyncHttpContext>> g_quotaHttpContexts;

std::shared_ptr<AsyncHttpContext> LookupHttpContext(DWORD_PTR contextKey)
{
    std::lock_guard g(g_quotaHttpLock);
    const auto it = g_quotaHttpContexts.find(reinterpret_cast<void*>(contextKey));
    return it != g_quotaHttpContexts.end() ? it->second : nullptr;
}

void CALLBACK QuotaHttpCallback(HINTERNET, DWORD_PTR dwContext, DWORD status, LPVOID statusInfo, DWORD statusLen)
{
    const std::shared_ptr<AsyncHttpContext> ctx = LookupHttpContext(dwContext);
    if (!ctx)
        return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        SetEvent(ctx->closedEvent);
        std::lock_guard g(g_quotaHttpLock);
        g_quotaHttpContexts.erase(reinterpret_cast<void*>(dwContext));
        return;
    }
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
        ctx->failed.store(true, std::memory_order_release);
        SetEvent(ctx->stepEvent);
        return;
    }
    if (status == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE && statusInfo && statusLen >= sizeof(DWORD))
        ctx->bytesAvailable.store(*static_cast<const DWORD*>(statusInfo), std::memory_order_release);
    else if (status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE)
        ctx->bytesRead.store(statusLen, std::memory_order_release);
    if (status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE || status == WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE ||
        status == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE || status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE)
        SetEvent(ctx->stepEvent);
}

bool WaitAsyncStep(const AsyncHttpContext& ctx, HANDLE quitEvent)
{
    if (!ctx.stepEvent || !quitEvent)
        return false;
    HANDLE handles[2] = {ctx.stepEvent, quitEvent};
    return WaitForMultipleObjects(2, handles, FALSE, 8000) == WAIT_OBJECT_0 && !ctx.failed.load(std::memory_order_acquire);
}

std::string ReadAsyncBody(HINTERNET request, AsyncHttpContext& ctx, HANDLE quitEvent)
{
    const auto rawCtx = reinterpret_cast<DWORD_PTR>(&ctx);
    ResetEvent(ctx.stepEvent);
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, rawCtx) || !WaitAsyncStep(ctx, quitEvent))
        return {};
    ResetEvent(ctx.stepEvent);
    if (!WinHttpReceiveResponse(request, nullptr) || !WaitAsyncStep(ctx, quitEvent))
        return {};
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX) ||
        status != 200)
        return {};
    std::string body;
    for (;;) {
        ctx.bytesAvailable.store(0, std::memory_order_release);
        ResetEvent(ctx.stepEvent);
        if (!WinHttpQueryDataAvailable(request, nullptr) || !WaitAsyncStep(ctx, quitEvent))
            return {};
        const DWORD n = ctx.bytesAvailable.load(std::memory_order_acquire);
        if (n == 0)
            return body;
        ctx.readBuf.resize(n);
        ctx.bytesRead.store(0, std::memory_order_release);
        ResetEvent(ctx.stepEvent);
        if (!WinHttpReadData(request, ctx.readBuf.data(), n, nullptr) || !WaitAsyncStep(ctx, quitEvent))
            return {};
        const DWORD got = ctx.bytesRead.load(std::memory_order_acquire);
        if (got == 0)
            return body;
        body.append(ctx.readBuf.data(), got);
        if (body.size() > 1024 * 1024)
            return body;
    }
}

bool IsJsonSpace(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }

// The value following the first `quotedKey` member (the key includes its quotes), from its first
// non-space character; empty when the key is absent.
std::string_view ValueAfterKey(std::string_view body, std::string_view quotedKey)
{
    for (size_t pos = body.find(quotedKey); pos != std::string_view::npos; pos = body.find(quotedKey, pos + 1)) {
        size_t i = pos + quotedKey.size();
        while (i < body.size() && IsJsonSpace(body[i]))
            ++i;
        if (i >= body.size() || body[i] != ':')
            continue;
        ++i;
        while (i < body.size() && IsJsonSpace(body[i]))
            ++i;
        return body.substr(i);
    }
    return {};
}

} // namespace

bool ParseQuotaResponse(std::string_view body, double& credits)
{
    const std::string_view success = ValueAfterKey(body, "\"success\"");
    if (success.size() < 4 || success.substr(0, 4) != "true" || (success.size() > 4 && !IsJsonSpace(success[4]) && success[4] != ',' && success[4] != '}'))
        return false;
    const std::string_view quota = ValueAfterKey(body, "\"quota\"");
    if (quota.empty())
        return false;
    double raw = 0;
    const auto [ptr, ec] = std::from_chars(quota.data(), quota.data() + quota.size(), raw);
    if (ec != std::errc{} || ptr == quota.data() || !std::isfinite(raw) || raw < 0)
        return false;
    credits = raw / kQuotaCreditsPerUnit;
    return true;
}

std::string FetchQuotaBody(const std::wstring& url, const std::wstring& token, const std::wstring& user, HANDLE quit)
{
    if (url.empty() || !quit || WaitForSingleObject(quit, 0) == WAIT_OBJECT_0)
        return {};
    URL_COMPONENTS u{sizeof(u)};
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    u.lpszHostName = host;
    u.dwHostNameLength = 256;
    u.lpszUrlPath = path;
    u.dwUrlPathLength = 2048;
    u.lpszExtraInfo = extra;
    u.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || (u.nScheme != INTERNET_SCHEME_HTTP && u.nScheme != INTERNET_SCHEME_HTTPS))
        return {};
    const HINTERNET session = WinHttpOpen(L"Atrium", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!session)
        return {};
    WinHttpSetTimeouts(session, 8000, 8000, 8000, 8000);
    const HINTERNET connect = WinHttpConnect(session, host, u.nPort, 0);
    const std::wstring target = std::wstring(path) + extra;
    const HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", target.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                           u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) :
                                        nullptr;
    auto ctx = std::make_shared<AsyncHttpContext>();
    struct HandleGuard {
        HINTERNET session = nullptr, connect = nullptr, request = nullptr;
        std::shared_ptr<AsyncHttpContext> ctx;
        bool registered = false;
        HandleGuard(HINTERNET s, HINTERNET c, HINTERNET r, std::shared_ptr<AsyncHttpContext> cx) : session(s), connect(c), request(r), ctx(std::move(cx)) {}
        ~HandleGuard()
        {
            if (request)
                WinHttpCloseHandle(request);
            if (registered && ctx && ctx->closedEvent)
                WaitForSingleObject(ctx->closedEvent, 250);
            if (connect)
                WinHttpCloseHandle(connect);
            if (session)
                WinHttpCloseHandle(session);
        }
        HandleGuard(const HandleGuard&) = delete;
        HandleGuard& operator=(const HandleGuard&) = delete;
    } guard{session, connect, request, ctx};

    if (!request || !ctx->stepEvent || !ctx->closedEvent)
        return {};
    {
        std::lock_guard g(g_quotaHttpLock);
        g_quotaHttpContexts.emplace(ctx.get(), ctx);
    }
    auto rawCtx = reinterpret_cast<DWORD_PTR>(ctx.get());
    if (!WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &rawCtx, sizeof(rawCtx)) ||
        WinHttpSetStatusCallback(request, QuotaHttpCallback, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) ==
            WINHTTP_INVALID_STATUS_CALLBACK) {
        std::lock_guard g(g_quotaHttpLock);
        g_quotaHttpContexts.erase(ctx.get());
        return {};
    }
    guard.registered = true;
    std::wstring headers = L"Accept: application/json\r\n";
    if (!user.empty())
        headers += L"new-api-user: " + user + L"\r\n";
    if (!token.empty())
        headers += L"Authorization: Bearer " + token + L"\r\n";
    if (!WinHttpAddRequestHeaders(request, headers.c_str(), DWORD(headers.size()), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
        return {};
    const std::string body = ReadAsyncBody(request, *ctx, quit);
    return WaitForSingleObject(quit, 0) == WAIT_OBJECT_0 ? std::string{} : body;
}

} // namespace atrium
