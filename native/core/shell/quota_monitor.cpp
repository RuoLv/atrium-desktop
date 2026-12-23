#include "shell/quota_monitor.h"

#include "settings.h"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace atrium {

namespace {

constexpr DWORD kQuotaRequestGapMs = 1100; // the server throttles anything faster than about 1 request a second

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

std::string ReadAsyncBody(HINTERNET request, AsyncHttpContext& ctx, HANDLE quitEvent, DWORD* statusOut)
{
    if (statusOut)
        *statusOut = 0;
    const auto rawCtx = reinterpret_cast<DWORD_PTR>(&ctx);
    ResetEvent(ctx.stepEvent);
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, rawCtx) || !WaitAsyncStep(ctx, quitEvent))
        return {};
    ResetEvent(ctx.stepEvent);
    if (!WinHttpReceiveResponse(request, nullptr) || !WaitAsyncStep(ctx, quitEvent))
        return {};
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX))
        return {};
    if (statusOut)
        *statusOut = status;
    if (status != 200)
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

std::mutex g_quotaPaceLock;
std::condition_variable g_quotaPaceCv;
std::deque<uint64_t> g_quotaQueue; // waiting callers, first come first served
uint64_t g_quotaTicketSeq = 0;
ULONGLONG g_quotaNextRequestMs = 0;

// Holds the caller until this request may start: every request to the server keeps the gap, in the
// order the callers asked (a historical backfill cannot starve the 5 s poll or the card's updates).
bool PaceQuotaRequest(HANDLE quit)
{
    if (!quit)
        return false;
    uint64_t ticket;
    {
        std::lock_guard g(g_quotaPaceLock);
        ticket = ++g_quotaTicketSeq;
        g_quotaQueue.push_back(ticket);
    }
    std::unique_lock g(g_quotaPaceLock);
    for (;;) {
        if (WaitForSingleObject(quit, 0) == WAIT_OBJECT_0) {
            const auto it = std::find(g_quotaQueue.begin(), g_quotaQueue.end(), ticket);
            if (it != g_quotaQueue.end())
                g_quotaQueue.erase(it);
            g_quotaPaceCv.notify_all();
            return false;
        }
        if (!g_quotaQueue.empty() && g_quotaQueue.front() == ticket) {
            const ULONGLONG now = GetTickCount64();
            if (now >= g_quotaNextRequestMs) {
                g_quotaQueue.pop_front();
                g_quotaNextRequestMs = now + kQuotaRequestGapMs;
                g_quotaPaceCv.notify_all();
                return true;
            }
        }
        g_quotaPaceCv.wait_for(g, std::chrono::milliseconds(40));
    }
}

std::string FetchOnce(const std::wstring& url, const std::wstring& token, const std::wstring& user, HANDLE quit, DWORD* statusOut)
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
    const std::string body = ReadAsyncBody(request, *ctx, quit, statusOut);
    return WaitForSingleObject(quit, 0) == WAIT_OBJECT_0 ? std::string{} : body;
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

bool JsonSuccess(std::string_view body)
{
    const std::string_view success = ValueAfterKey(body, "\"success\"");
    return success.size() >= 4 && success.substr(0, 4) == "true" && (success.size() == 4 || success[4] == ',' || success[4] == '}' || IsJsonSpace(success[4]));
}

bool ReadHex4(std::string_view text, size_t& pos, unsigned& out)
{
    if (pos + 4 > text.size())
        return false;
    unsigned v = 0;
    for (int k = 0; k < 4; ++k) {
        const char h = text[pos++];
        v <<= 4;
        if (h >= '0' && h <= '9')
            v |= unsigned(h - '0');
        else if (h >= 'a' && h <= 'f')
            v |= unsigned(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F')
            v |= unsigned(h - 'A' + 10);
        else
            return false;
    }
    out = v;
    return true;
}

// A JSON string member (escapes decoded, UTF-8 kept as wide characters); false when absent or not a string.
bool StringAfterKey(std::string_view body, std::string_view quotedKey, std::wstring& out)
{
    const std::string_view v = ValueAfterKey(body, quotedKey);
    if (v.size() < 2 || v.front() != '"')
        return false;
    out.clear();
    std::string pending;
    auto flush = [&] {
        if (pending.empty())
            return;
        const int n = MultiByteToWideChar(CP_UTF8, 0, pending.data(), int(pending.size()), nullptr, 0);
        if (n > 0) {
            const size_t at = out.size();
            out.resize(at + size_t(n));
            MultiByteToWideChar(CP_UTF8, 0, pending.data(), int(pending.size()), out.data() + at, n);
        }
        pending.clear();
    };
    size_t i = 1;
    while (i < v.size()) {
        const char ch = v[i++];
        if (ch == '"') {
            flush();
            return true;
        }
        if (ch != '\\') {
            pending.push_back(ch);
            continue;
        }
        if (i >= v.size())
            break;
        const char esc = v[i++];
        switch (esc) {
        case '"': pending.push_back('"'); break;
        case '\\': pending.push_back('\\'); break;
        case '/': pending.push_back('/'); break;
        case 'b': pending.push_back('\b'); break;
        case 'f': pending.push_back('\f'); break;
        case 'n': pending.push_back('\n'); break;
        case 'r': pending.push_back('\r'); break;
        case 't': pending.push_back('\t'); break;
        case 'u': {
            unsigned code = 0;
            if (!ReadHex4(v, i, code))
                return false;
            if (code >= 0xD800 && code <= 0xDBFF && i + 6 <= v.size() && v[i] == '\\' && v[i + 1] == 'u') {
                size_t j = i + 2;
                unsigned low = 0;
                if (ReadHex4(v, j, low) && low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    i = j;
                }
            }
            flush();
            if (code <= 0xFFFF) {
                out.push_back(wchar_t(code));
            } else {
                out.push_back(wchar_t(0xD800 + ((code - 0x10000) >> 10)));
                out.push_back(wchar_t(0xDC00 + ((code - 0x10000) & 0x3FF)));
            }
            break;
        }
        default: pending.push_back(esc); break;
        }
    }
    return false;
}

bool NumberAfterKey(std::string_view body, std::string_view quotedKey, double& out)
{
    const std::string_view v = ValueAfterKey(body, quotedKey);
    if (v.empty())
        return false;
    double raw = 0;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), raw);
    if (ec != std::errc{} || ptr == v.data() || !std::isfinite(raw))
        return false;
    if (ptr != v.data() + v.size() && *ptr != ',' && *ptr != '}' && *ptr != ']' && !IsJsonSpace(*ptr))
        return false;
    out = raw;
    return true;
}

std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

long long NowUnix() { return static_cast<long long>(std::time(nullptr)); }

bool ParseIntLine(const std::wstring& line, long long& out)
{
    const std::string utf8 = WideToUtf8(line);
    if (utf8.empty())
        return false;
    const auto [ptr, ec] = std::from_chars(utf8.data(), utf8.data() + utf8.size(), out);
    return ec == std::errc{} && ptr == utf8.data() + utf8.size();
}

bool ParseNumbersLine(const std::wstring& line, long long* out, int count)
{
    const std::string utf8 = WideToUtf8(line);
    const char* p = utf8.data();
    const char* end = p + utf8.size();
    for (int i = 0; i < count; ++i) {
        while (p < end && (*p == ' ' || *p == '\t'))
            ++p;
        if (p >= end)
            return false;
        long long value = 0;
        const auto [ptr, ec] = std::from_chars(p, end, value);
        if (ec != std::errc{} || ptr == p || value < 0)
            return false;
        out[i] = value;
        p = ptr;
    }
    while (p < end && (*p == ' ' || *p == '\t'))
        ++p;
    return p == end;
}

void AppendNumbers(std::wstring& text, const long long* values, int count)
{
    for (int i = 0; i < count; ++i) {
        if (i > 0)
            text += L' ';
        text += std::to_wstring(std::max(0LL, values[i]));
    }
    text += L'\n';
}

constexpr int kLogPageSize = 100;
constexpr int kMaxLogPages = 200;
constexpr size_t kRecentCalls = 4;

enum class FetchOutcome { Ok, Quit, Failed };

bool QuitSet(HANDLE quit) { return WaitForSingleObject(quit, 0) == WAIT_OBJECT_0; }

FetchOutcome FetchLogsPage(const std::wstring& api, const std::wstring& token, const std::wstring& user, long long from, long long end, int page, HANDLE quit,
                           int& total, std::vector<QuotaLogEntry>& items)
{
    const std::wstring url = api + L"/api/log/self?page_size=" + std::to_wstring(kLogPageSize) + L"&type=2&start_timestamp=" + std::to_wstring(from) +
                             L"&end_timestamp=" + std::to_wstring(end) + L"&p=" + std::to_wstring(page);
    const std::string body = FetchQuotaBody(url, token, user, quit);
    if (QuitSet(quit))
        return FetchOutcome::Quit;
    if (body.empty() || !ParseQuotaLogs(body, total, items, kLogPageSize))
        return FetchOutcome::Failed;
    return FetchOutcome::Ok;
}

void MergeDayPage(QuotaDayUsage& row, const std::vector<QuotaLogEntry>& entries, int dateKey, long long from, long long end, bool boundary,
                  long long boundaryId, long long& maxIdAtEnd)
{
    for (const QuotaLogEntry& e : entries) {
        if (e.createdAt == end)
            maxIdAtEnd = std::max(maxIdAtEnd, e.id);
        if (e.createdAt <= 0 || e.createdAt < from || e.createdAt > end)
            continue;
        if (QuotaLocalDateKeyForUnix(e.createdAt) != dateKey)
            continue;
        if (boundary && e.createdAt == from && e.id <= boundaryId)
            continue;
        const std::time_t at = static_cast<std::time_t>(e.createdAt);
        std::tm tm{};
        localtime_s(&tm, &at);
        row.sent[tm.tm_hour] += e.promptTokens;
        row.received[tm.tm_hour] += e.completionTokens;
        row.cached[tm.tm_hour] += e.cachedTokens;
        row.requests += 1;
    }
}

// Fetches every page of `from..end` (inclusive) and merges it into a working copy of the row; on success
// the row's synced mark advances to `end`.
FetchOutcome SyncDayRange(const std::wstring& api, const std::wstring& token, const std::wstring& user, QuotaDayUsage& row, int dateKey, long long from,
                          long long end, bool boundary, long long boundaryId, HANDLE quit, std::vector<QuotaLogEntry>* firstPage)
{
    std::vector<QuotaLogEntry> items;
    int total = 0;
    FetchOutcome out = FetchLogsPage(api, token, user, from, end, 1, quit, total, items);
    if (out != FetchOutcome::Ok)
        return out;
    if (firstPage)
        *firstPage = items;
    const int pages = std::clamp((total + kLogPageSize - 1) / kLogPageSize, 1, kMaxLogPages);
    long long maxIdAtEnd = 0;
    MergeDayPage(row, items, dateKey, from, end, boundary, boundaryId, maxIdAtEnd);
    for (int page = 2; page <= pages; ++page) {
        items.clear();
        total = 0;
        out = FetchLogsPage(api, token, user, from, end, page, quit, total, items);
        if (out != FetchOutcome::Ok)
            return out;
        MergeDayPage(row, items, dateKey, from, end, boundary, boundaryId, maxIdAtEnd);
    }
    row.syncedUntil = end;
    row.syncedId = maxIdAtEnd;
    return FetchOutcome::Ok;
}

FetchOutcome FetchWeekRecent(const std::wstring& api, const std::wstring& token, const std::wstring& user, HANDLE quit, QuotaUsage& usage)
{
    const long long now = NowUnix();
    const std::wstring url = api + L"/api/log/self?page_size=5&type=2&start_timestamp=" + std::to_wstring(QuotaLocalMidnightUnix(6)) + L"&end_timestamp=" +
                             std::to_wstring(now) + L"&p=1";
    const std::string body = FetchQuotaBody(url, token, user, quit);
    if (QuitSet(quit))
        return FetchOutcome::Quit;
    int total = 0;
    std::vector<QuotaLogEntry> items;
    if (body.empty() || !ParseQuotaLogs(body, total, items, kRecentCalls))
        return FetchOutcome::Failed;
    usage.recent = std::move(items);
    usage.recentOk = true;
    return FetchOutcome::Ok;
}

// Keeps the newest calls: fresh entries first, then what the previous sync already showed.
void MergeRecent(QuotaUsage& usage, const std::vector<QuotaLogEntry>& fresh)
{
    std::vector<QuotaLogEntry> merged;
    auto add = [&](const QuotaLogEntry& e) {
        if (merged.size() >= kRecentCalls)
            return;
        for (const QuotaLogEntry& seen : merged) {
            if (e.id > 0 && seen.id == e.id)
                return;
            if (e.id <= 0 && seen.id <= 0 && seen.createdAt == e.createdAt && seen.model == e.model)
                return;
        }
        merged.push_back(e);
    };
    for (const QuotaLogEntry& e : fresh)
        add(e);
    for (const QuotaLogEntry& e : usage.recent)
        add(e);
    usage.recent = std::move(merged);
    usage.recentOk = true;
}

} // namespace

bool ParseQuotaAccount(std::string_view body, QuotaAccount& out)
{
    if (!JsonSuccess(body))
        return false;
    double quota = 0;
    if (!NumberAfterKey(body, "\"quota\"", quota) || quota < 0)
        return false;
    out = {};
    out.quota = quota;
    double used = 0;
    if (NumberAfterKey(body, "\"used_quota\"", used) && used >= 0)
        out.usedQuota = used;
    StringAfterKey(body, "\"display_name\"", out.displayName);
    StringAfterKey(body, "\"username\"", out.username);
    StringAfterKey(body, "\"group\"", out.group);
    StringAfterKey(body, "\"dept_name\"", out.deptName);
    return true;
}

bool ParseQuotaResponse(std::string_view body, double& credits)
{
    QuotaAccount account;
    if (!ParseQuotaAccount(body, account))
        return false;
    credits = account.quota / kQuotaCreditsPerUnit;
    return true;
}

bool ParseQuotaLogs(std::string_view body, int& total, std::vector<QuotaLogEntry>& recent, size_t maxRecent)
{
    if (!JsonSuccess(body))
        return false;
    double totalValue = 0;
    total = NumberAfterKey(body, "\"total\"", totalValue) ? static_cast<int>(std::clamp(totalValue, 0.0, 2e9)) : 0;
    recent.clear();
    std::string_view items = ValueAfterKey(body, "\"items\"");
    if (items.empty() || items.front() != '[')
        return true;
    size_t i = 1;
    while (i < items.size() && recent.size() < maxRecent) {
        while (i < items.size() && items[i] != '{' && items[i] != ']')
            ++i;
        if (i >= items.size() || items[i] == ']')
            break;
        const size_t start = i;
        int depth = 0;
        bool inString = false, escaped = false;
        for (; i < items.size(); ++i) {
            const char ch = items[i];
            if (inString) {
                if (escaped)
                    escaped = false;
                else if (ch == '\\')
                    escaped = true;
                else if (ch == '"')
                    inString = false;
                continue;
            }
            if (ch == '"') {
                inString = true;
            } else if (ch == '{') {
                ++depth;
            } else if (ch == '}') {
                if (--depth == 0) {
                    ++i;
                    break;
                }
            }
        }
        const std::string_view obj = items.substr(start, i - start);
        QuotaLogEntry entry;
        double num = 0;
        if (NumberAfterKey(obj, "\"created_at\"", num))
            entry.createdAt = static_cast<long long>(num);
        if (NumberAfterKey(obj, "\"id\"", num) && num >= 0)
            entry.id = static_cast<long long>(std::clamp(num, 0.0, 9e15));
        StringAfterKey(obj, "\"model_name\"", entry.model);
        StringAfterKey(obj, "\"token_name\"", entry.tokenName);
        if (NumberAfterKey(obj, "\"quota\"", num) && num >= 0)
            entry.quota = num;
        if (NumberAfterKey(obj, "\"prompt_tokens\"", num) && num >= 0)
            entry.promptTokens = static_cast<int>(std::clamp(num, 0.0, 2e9));
        if (NumberAfterKey(obj, "\"completion_tokens\"", num) && num >= 0)
            entry.completionTokens = static_cast<int>(std::clamp(num, 0.0, 2e9));
        if (NumberAfterKey(obj, "\"use_time\"", num) && num >= 0)
            entry.useTimeSec = static_cast<int>(std::clamp(num, 0.0, 2e9));
        std::wstring other;
        if (StringAfterKey(obj, "\"other\"", other) && !other.empty()) {
            const std::string otherJson = WideToUtf8(other);
            if (NumberAfterKey(otherJson, "\"frt\"", num) && num >= 0)
                entry.firstTokenMs = static_cast<int>(std::clamp(num, 0.0, 2e9));
            if (NumberAfterKey(otherJson, "\"cache_tokens\"", num) && num >= 0)
                entry.cachedTokens = static_cast<long long>(std::clamp(num, 0.0, 9e15));
        }
        recent.push_back(std::move(entry));
    }
    return true;
}

std::wstring QuotaApiBase(const std::wstring& quotaUrl)
{
    const size_t api = quotaUrl.find(L"/api/");
    if (api != std::wstring::npos && api > 0)
        return quotaUrl.substr(0, api);
    size_t end = quotaUrl.size();
    while (end > 0 && quotaUrl[end - 1] == L'/')
        --end;
    const size_t scheme = quotaUrl.find(L"://");
    if (scheme != std::wstring::npos) {
        const size_t slash = quotaUrl.find(L'/', scheme + 3);
        if (slash != std::wstring::npos)
            end = std::min(end, slash);
    }
    return quotaUrl.substr(0, end);
}

long long QuotaLocalMidnightUnix(int daysAgo)
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    tm.tm_mday -= daysAgo;
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<long long>(std::mktime(&tm));
}

int QuotaLocalDateKeyForUnix(long long unixSeconds)
{
    const std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
    localtime_s(&tm, &t);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

int QuotaLocalDateKey(int daysAgo) { return QuotaLocalDateKeyForUnix(QuotaLocalMidnightUnix(daysAgo)); }

QuotaTokenTotals QuotaDayTotals(const QuotaDayUsage& day)
{
    QuotaTokenTotals totals;
    for (int h = 0; h < 24; ++h) {
        totals.sent += day.sent[h];
        totals.received += day.received[h];
        totals.cached += day.cached[h];
    }
    return totals;
}

QuotaTokenTotals QuotaUsageTotals(const QuotaUsage& usage)
{
    QuotaTokenTotals totals;
    for (const QuotaDayUsage& day : usage.days) {
        const QuotaTokenTotals dayTotals = QuotaDayTotals(day);
        totals.sent += dayTotals.sent;
        totals.received += dayTotals.received;
        totals.cached += dayTotals.cached;
    }
    return totals;
}

void QuotaAlignUsage(QuotaUsage& usage)
{
    std::array<int, 7> keys{};
    for (int i = 0; i < 7; ++i)
        keys[size_t(i)] = QuotaLocalDateKey(6 - i);
    const std::array<QuotaDayUsage, 7> old = usage.days;
    std::array<QuotaDayUsage, 7> aligned{};
    for (int i = 0; i < 7; ++i) {
        QuotaDayUsage row;
        row.dateKey = keys[size_t(i)];
        for (const QuotaDayUsage& candidate : old) {
            if (candidate.dateKey == keys[size_t(i)]) {
                row = candidate;
                break;
            }
        }
        aligned[size_t(i)] = row;
    }
    usage.days = aligned;
    usage.anchorDate = keys[6];
}

std::wstring QuotaUsageCachePath()
{
    const std::wstring dir = DataDirectory();
    return dir.empty() ? std::wstring{} : dir + L"\\quota_usage.txt";
}

std::wstring QuotaUsageKey(const std::wstring& quotaUrl, const std::wstring& quotaUser)
{
    std::wstring key = quotaUrl + L"|" + quotaUser;
    for (wchar_t& ch : key)
        if (ch == L'\n' || ch == L'\r' || ch == L'\t')
            ch = L' ';
    return key;
}

bool LoadQuotaUsageCache(const std::wstring& path, const std::wstring& key, QuotaUsage& out)
{
    if (path.empty())
        return false;
    const std::wstring text = ReadTextFile(path);
    if (text.empty())
        return false;
    std::wistringstream in(text);
    std::wstring line;
    if (!std::getline(in, line) || line != L"v3")
        return false;
    if (!std::getline(in, line) || line != key)
        return false;
    long long anchor = 0, at = 0;
    if (!std::getline(in, line) || !ParseIntLine(line, anchor) || !std::getline(in, line) || !ParseIntLine(line, at))
        return false;
    QuotaUsage usage;
    usage.anchorDate = static_cast<int>(anchor);
    usage.updatedAt = at;
    for (QuotaDayUsage& day : usage.days) {
        if (!std::getline(in, line))
            return false;
        long long header[5] = {};
        if (!ParseNumbersLine(line, header, 5))
            return false;
        day.dateKey = static_cast<int>(std::clamp(header[0], 0LL, 99999999LL));
        day.syncedUntil = header[1];
        day.syncedId = header[2];
        day.complete = header[3] != 0;
        day.requests = static_cast<int>(std::clamp(header[4], 0LL, 2000000000LL));
        if (!std::getline(in, line) || !ParseNumbersLine(line, day.sent, 24))
            return false;
        if (!std::getline(in, line) || !ParseNumbersLine(line, day.received, 24))
            return false;
        if (!std::getline(in, line) || !ParseNumbersLine(line, day.cached, 24))
            return false;
    }
    out = std::move(usage);
    return true;
}

bool SaveQuotaUsageCache(const std::wstring& path, const std::wstring& key, const QuotaUsage& usage)
{
    if (path.empty())
        return false;
    std::wstring text = L"v3\n" + key + L"\n" + std::to_wstring(usage.anchorDate) + L"\n" + std::to_wstring(usage.updatedAt) + L"\n";
    for (const QuotaDayUsage& day : usage.days) {
        text += std::to_wstring(day.dateKey) + L' ' + std::to_wstring(std::max(0LL, day.syncedUntil)) + L' ' + std::to_wstring(std::max(0LL, day.syncedId)) +
                L' ' + (day.complete ? L'1' : L'0') + L' ' + std::to_wstring(std::max(0, day.requests)) + L'\n';
        AppendNumbers(text, day.sent, 24);
        AppendNumbers(text, day.received, 24);
        AppendNumbers(text, day.cached, 24);
    }
    return WriteTextFile(path, text);
}

std::string FetchQuotaBody(const std::wstring& url, const std::wstring& token, const std::wstring& user, HANDLE quit)
{
    if (url.empty() || !quit)
        return {};
    constexpr DWORD kRetryWaitMs[] = {3000, 6000, 12000};
    for (int attempt = 0; attempt <= 3; ++attempt) {
        if (!PaceQuotaRequest(quit))
            return {};
        DWORD status = 0;
        std::string body = FetchOnce(url, token, user, quit, &status);
        if (WaitForSingleObject(quit, 0) == WAIT_OBJECT_0)
            return {};
        if (status == 429 && attempt < 3) {
            if (WaitForSingleObject(quit, kRetryWaitMs[attempt]) != WAIT_TIMEOUT)
                return {};
            continue;
        }
        return status == 200 ? body : std::string{};
    }
    return {};
}

void SyncQuotaUsage(const std::wstring& quotaUrl, const std::wstring& token, const std::wstring& user, QuotaUsage usage, bool fetchRecent,
                    const std::wstring& cachePath, const std::wstring& cacheKey, HANDLE quit, const std::function<void(const QuotaUsage&, bool)>& onUpdate)
{
    if (!quit || !onUpdate)
        return;
    const std::wstring api = QuotaApiBase(quotaUrl);
    if (api.empty())
        return;
    std::array<int, 7> dates{};
    for (int i = 0; i < 7; ++i)
        dates[size_t(i)] = QuotaLocalDateKey(6 - i);
    usage.anchorDate = dates[6];
    auto save = [&] {
        if (!cachePath.empty() && !cacheKey.empty())
            SaveQuotaUsageCache(cachePath, cacheKey, usage);
    };
    auto report = [&](bool final) {
        if (!QuitSet(quit))
            onUpdate(usage, final);
    };

    // Today first: with a warm cache this is the only request of a pass (one page of new logs).
    const long long dayStart = QuotaLocalMidnightUnix(0);
    const long long dayEnd = std::max(NowUnix(), dayStart);
    QuotaDayUsage& today = usage.days[6];
    if (today.dateKey != dates[6]) {
        today = {};
        today.dateKey = dates[6];
    }
    if (today.syncedUntil <= dayEnd) {
        const bool had = today.syncedUntil > 0;
        const long long from = had ? today.syncedUntil : dayStart;
        QuotaDayUsage working = today;
        working.dateKey = dates[6];
        std::vector<QuotaLogEntry> first;
        const FetchOutcome out = SyncDayRange(api, token, user, working, dates[6], from, dayEnd, had, today.syncedId, quit, &first);
        if (out == FetchOutcome::Quit)
            return;
        if (out == FetchOutcome::Ok) {
            working.complete = false;
            usage.days[6] = working;
            usage.updatedAt = dayEnd;
            if (!first.empty()) {
                MergeRecent(usage, first);
            } else if (fetchRecent) {
                const FetchOutcome recentOut = FetchWeekRecent(api, token, user, quit, usage);
                if (recentOut == FetchOutcome::Quit)
                    return;
            }
            save();
            report(false);
        }
    } else if (fetchRecent && !usage.recentOk) {
        const FetchOutcome recentOut = FetchWeekRecent(api, token, user, quit, usage);
        if (recentOut == FetchOutcome::Quit)
            return;
    }

    // Closed days: each is fetched once (including any gap left from when it was today) and then skipped.
    for (int idx = 0; idx < 6; ++idx) {
        const int key = dates[size_t(idx)];
        QuotaDayUsage& row = usage.days[size_t(idx)];
        if (row.dateKey != key) {
            row = {};
            row.dateKey = key;
        }
        if (row.complete)
            continue;
        const long long start = QuotaLocalMidnightUnix(6 - idx);
        const long long end = QuotaLocalMidnightUnix(5 - idx);
        if (end < start)
            continue;
        QuotaDayUsage working = row;
        working.dateKey = key;
        const bool had = row.syncedUntil > 0;
        const long long from = had ? row.syncedUntil : start;
        if (from <= end) {
            const FetchOutcome out = SyncDayRange(api, token, user, working, key, from, end, had, row.syncedId, quit, nullptr);
            if (out == FetchOutcome::Quit)
                return;
            if (out != FetchOutcome::Ok)
                break;
        }
        working.complete = true;
        working.syncedUntil = end;
        usage.days[size_t(idx)] = working;
        usage.updatedAt = NowUnix();
        save();
        report(false);
    }
    report(true);
}

} // namespace atrium
