#include "shell/weather.h"

#include "localization.h"

#include "log.h"
#include "settings.h"

#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Devices.Geolocation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace json = winrt::Windows::Data::Json;

namespace atrium {

namespace {

constexpr auto kEvery = std::chrono::minutes(30);
constexpr auto kRetry = std::chrono::minutes(3);

std::wstring Wide(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

bool TryParseJson(const std::string& text, json::JsonObject& out) { return !text.empty() && json::JsonObject::TryParse(Wide(text), out) && out; }

std::wstring JsonString(const json::JsonObject& o, const wchar_t* key, const wchar_t* fallback = L"")
{
    if (!o.HasKey(key))
        return fallback;
    const auto v = o.GetNamedValue(key);
    return v.ValueType() == json::JsonValueType::String ? std::wstring(v.GetString()) : std::wstring(fallback);
}

double JsonNumber(const json::JsonObject& o, const wchar_t* key, double fallback = 0)
{
    if (!o.HasKey(key))
        return fallback;
    const auto v = o.GetNamedValue(key);
    return v.ValueType() == json::JsonValueType::Number ? v.GetNumber() : fallback;
}

bool JsonBool(const json::JsonObject& o, const wchar_t* key, bool fallback = false)
{
    if (!o.HasKey(key))
        return fallback;
    const auto v = o.GetNamedValue(key);
    return v.ValueType() == json::JsonValueType::Boolean ? v.GetBoolean() : fallback;
}

bool NamedArr(const json::JsonObject& o, const wchar_t* k, json::JsonArray& out)
{
    return o.HasKey(k) && o.GetNamedValue(k).ValueType() == json::JsonValueType::Array ? (out = o.GetNamedArray(k), true) : false;
}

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

std::mutex g_httpContextLock;
std::unordered_map<void*, std::shared_ptr<AsyncHttpContext>> g_httpContexts;

std::shared_ptr<AsyncHttpContext> LookupHttpContext(DWORD_PTR contextKey)
{
    std::lock_guard g(g_httpContextLock);
    const auto it = g_httpContexts.find(reinterpret_cast<void*>(contextKey));
    return it != g_httpContexts.end() ? it->second : nullptr;
}

void CALLBACK WeatherHttpCallback(HINTERNET, DWORD_PTR dwContext, DWORD status, LPVOID statusInfo, DWORD statusLen)
{
    const std::shared_ptr<AsyncHttpContext> ctx = LookupHttpContext(dwContext);
    if (!ctx)
        return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        SetEvent(ctx->closedEvent);
        std::lock_guard g(g_httpContextLock);
        g_httpContexts.erase(reinterpret_cast<void*>(dwContext));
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

std::string ReadAsyncResponse(HINTERNET request, AsyncHttpContext& ctx, HANDLE quitEvent)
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
        if (body.size() > 4 * 1024 * 1024)
            return body;
    }
}

} // namespace

// A place on the globe: what a service or the cache says is only used if it is one (the URLs have room for no more).
bool IsValidWeatherCoords(double lat, double lon) { return std::isfinite(lat) && std::isfinite(lon) && std::fabs(lat) <= 90 && std::fabs(lon) <= 180; }

bool ParseWeatherCoords(const std::wstring& text, double& lat, double& lon)
{
    const size_t comma = text.find(L',');
    if (comma == std::wstring::npos)
        return false;
    const std::wstring a = text.substr(0, comma), b = text.substr(comma + 1);
    auto parseOne = [](const std::wstring& s, double& out) {
        const wchar_t* start = s.c_str();
        wchar_t* end = nullptr;
        errno = 0;
        const double val = std::wcstod(start, &end);
        if (end == start || errno == ERANGE)
            return false;
        while (*end != L'\0' && iswspace(*end))
            ++end;
        if (*end != L'\0')
            return false;
        out = val;
        return true;
    };
    double pLat = 0, pLon = 0;
    if (!parseOne(a, pLat) || !parseOne(b, pLon) || !IsValidWeatherCoords(pLat, pLon))
        return false;
    lat = pLat;
    lon = pLon;
    return true;
}

namespace {

std::wstring LowerAsciiCopy(std::wstring_view s)
{
    std::wstring out(s);
    for (wchar_t& ch : out)
        if (ch >= L'A' && ch <= L'Z')
            ch = wchar_t(ch - L'A' + L'a');
    return out;
}

int MatchPlaceField(const std::wstring& candidate, const std::wstring& preferred)
{
    if (preferred.empty() || candidate.empty())
        return 0;
    const std::wstring a = LowerAsciiCopy(candidate), b = LowerAsciiCopy(preferred);
    if (a == b)
        return 4;
    if (a.find(b) != std::wstring::npos || b.find(a) != std::wstring::npos)
        return 2;
    return 0;
}

std::wstring FormatWeatherCoords(double lat, double lon)
{
    if (!IsValidWeatherCoords(lat, lon))
        return {};
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.4f,%.4f", lat, lon);
    return buf;
}

} // namespace

std::wstring CachedWeatherCity(const Weather& w, double lat, double lon, bool english)
{
    if (!w.placed || w.cacheManual || w.cacheLang != (english ? L"en" : L"zh"))
        return {};
    return std::fabs(lat - w.lat) < 0.03 && std::fabs(lon - w.lon) < 0.03 ? w.city : std::wstring{};
}

bool WeatherCacheMatches(const Weather& w, const WeatherLocationOverride& loc, bool english)
{
    if (!w.ok)
        return true;
    const wchar_t* wantLang = english ? L"en" : L"zh";
    if (w.cacheLang != wantLang || w.cacheManual != loc.manual)
        return false;
    if (!loc.manual)
        return true;
    const std::wstring wantCoords = IsValidWeatherCoords(loc.lat, loc.lon) ? FormatWeatherCoords(loc.lat, loc.lon) : std::wstring{};
    return w.cacheCountry == loc.country && w.cacheRegion == loc.region && w.cacheCity == loc.city && w.cacheCoords == wantCoords;
}

bool ParseWeatherGeocodingJson(const std::string& body, double& lat, double& lon, std::wstring& resolvedCity, const std::wstring& preferredCountry,
                               const std::wstring& preferredRegion)
{
    json::JsonObject o{nullptr};
    json::JsonArray results{nullptr};
    if (!TryParseJson(body, o) || !NamedArr(o, L"results", results) || results.Size() == 0)
        return false;
    int bestScore = -1;
    double bestLat = 0, bestLon = 0;
    std::wstring bestCity;
    for (uint32_t i = 0; i < results.Size(); ++i) {
        if (results.GetAt(i).ValueType() != json::JsonValueType::Object)
            continue;
        const json::JsonObject r = results.GetObjectAt(i);
        if (!r.HasKey(L"latitude") || !r.HasKey(L"longitude") || r.GetNamedValue(L"latitude").ValueType() != json::JsonValueType::Number ||
            r.GetNamedValue(L"longitude").ValueType() != json::JsonValueType::Number)
            continue;
        const double pLat = r.GetNamedNumber(L"latitude", 0), pLon = r.GetNamedNumber(L"longitude", 0);
        if (!IsValidWeatherCoords(pLat, pLon))
            continue;
        int score = MatchPlaceField(JsonString(r, L"country"), preferredCountry);
        score += std::max(MatchPlaceField(JsonString(r, L"admin1"), preferredRegion), MatchPlaceField(JsonString(r, L"admin2"), preferredRegion));
        if (score > bestScore) {
            bestScore = score;
            bestLat = pLat;
            bestLon = pLon;
            bestCity = JsonString(r, L"name");
        }
    }
    if (bestScore < 0)
        return false;
    lat = bestLat;
    lon = bestLon;
    resolvedCity = std::move(bestCity);
    return true;
}

namespace {

std::wstring UrlEncodeUtf8(const std::wstring& input)
{
    if (input.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, input.data(), int(input.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string utf8(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, input.data(), int(input.size()), utf8.data(), n, nullptr, nullptr);
    std::wstring out;
    out.reserve(utf8.size() * 3);
    constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (unsigned char ch : utf8) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(wchar_t(ch));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(ch >> 4) & 0xF]);
            out.push_back(kHex[ch & 0xF]);
        }
    }
    return out;
}

} // namespace

struct WeatherSource::State : std::enable_shared_from_this<WeatherSource::State> {
    State() : quitEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State()
    {
        CloseHttpSessions();
        if (quitEvent_)
            CloseHandle(quitEvent_);
    }

    HINTERNET EnsureHttpSession(bool direct);
    void CloseHttpSessions();
    std::string Get(const std::wstring& url, bool direct);
    std::string GetAny(const std::wstring& url);
    std::wstring PlaceName(double lat, double lon, bool english);
    bool GeocodeManual(const WeatherLocationOverride& loc, double& lat, double& lon, std::wstring& city, bool english);
    bool Locate(double& lat, double& lon, std::wstring& city, bool english);
    bool LocateByIp(double& lat, double& lon, std::wstring& city, bool english);
    bool Fetch(bool english);
    void Run();

private:
    friend class WeatherSource;
    std::mutex lock_;
    std::condition_variable wake_;
    HWND notify_ = nullptr;
    UINT message_ = 0;
    bool active_ = false, dirty_ = true, lastEnglish_ = false;
    std::atomic_bool quit_{false};
    HANDLE quitEvent_ = nullptr;
    std::wstring cachePath_, lastName_;
    bool shared_ = true; // the shared place's cache, written by several sources
    Weather latest_;
    WeatherLocationOverride location_;
    uint64_t fetchGen_ = 0;
    double lastLat_ = 1000, lastLon_ = 1000;
    HINTERNET directSession_ = nullptr;
    HINTERNET proxySession_ = nullptr;
    Fetcher fetcher_;
};

HINTERNET WeatherSource::State::EnsureHttpSession(bool direct)
{
    HINTERNET& slot = direct ? directSession_ : proxySession_;
    if (!slot) {
        slot = WinHttpOpen(L"Atrium", direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        if (slot)
            WinHttpSetTimeouts(slot, 8000, 8000, 8000, 8000);
    }
    return slot;
}

void WeatherSource::State::CloseHttpSessions()
{
    if (directSession_) {
        WinHttpCloseHandle(directSession_);
        directSession_ = nullptr;
    }
    if (proxySession_) {
        WinHttpCloseHandle(proxySession_);
        proxySession_ = nullptr;
    }
}

// A GET over async WinHTTP (reused session handle, request/connect closed per call on worker thread);
// direct: not through the system's proxy.
std::string WeatherSource::State::Get(const std::wstring& url, bool direct)
{
    if (quit_.load() || !quitEvent_)
        return {};
    URL_COMPONENTS u{sizeof(u)};
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    u.lpszHostName = host;
    u.dwHostNameLength = 256;
    u.lpszUrlPath = path;
    u.dwUrlPathLength = 2048;
    u.lpszExtraInfo = extra;
    u.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u))
        return {};
    const HINTERNET session = EnsureHttpSession(direct);
    if (!session)
        return {};
    const HINTERNET connect = WinHttpConnect(session, host, u.nPort, 0);
    const std::wstring target = std::wstring(path) + extra;
    const HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", target.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                           u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) :
                                        nullptr;
    auto ctx = std::make_shared<AsyncHttpContext>();
    struct HandleGuard {
        HINTERNET connect = nullptr, request = nullptr;
        std::shared_ptr<AsyncHttpContext> ctx;
        bool registered = false;
        HandleGuard(HINTERNET c, HINTERNET r, std::shared_ptr<AsyncHttpContext> cx) : connect(c), request(r), ctx(std::move(cx)) {}
        ~HandleGuard()
        {
            if (request)
                WinHttpCloseHandle(request);
            if (registered && ctx && ctx->closedEvent)
                WaitForSingleObject(ctx->closedEvent, 250);
            if (connect)
                WinHttpCloseHandle(connect);
        }
        HandleGuard(const HandleGuard&) = delete;
        HandleGuard& operator=(const HandleGuard&) = delete;
    } guard{connect, request, ctx};

    if (!request || !ctx->stepEvent || !ctx->closedEvent)
        return {};
    {
        std::lock_guard g(g_httpContextLock);
        g_httpContexts.emplace(ctx.get(), ctx);
    }
    auto rawCtx = reinterpret_cast<DWORD_PTR>(ctx.get());
    if (!WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &rawCtx, sizeof(rawCtx)) ||
        WinHttpSetStatusCallback(request, WeatherHttpCallback, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) ==
            WINHTTP_INVALID_STATUS_CALLBACK) {
        std::lock_guard g(g_httpContextLock);
        g_httpContexts.erase(ctx.get());
        return {};
    }
    guard.registered = true;
    const std::string body = ReadAsyncResponse(request, *ctx, quitEvent_);
    return quit_.load() ? std::string{} : body;
}

// Directly first; then through the system's proxy (a network that only reaches out through it).
std::string WeatherSource::State::GetAny(const std::wstring& url)
{
    std::string body = Get(url, true);
    return !body.empty() || quit_.load() ? body : Get(url, false);
}

// A place's name for coordinates (BigDataCloud's free reverse geocoding, no account): the city,
// else the locality; "南京市" is shown as "南京", as the network's place is. Asked again only once the
// computer has moved a few kilometres (the worker thread alone calls it).
std::wstring WeatherSource::State::PlaceName(double lat, double lon, bool english)
{
    if (!lastName_.empty() && lastEnglish_ == english && std::fabs(lat - lastLat_) < 0.03 && std::fabs(lon - lastLon_) < 0.03)
        return lastName_;
    wchar_t url[256];
    swprintf_s(url, L"https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%.4f&longitude=%.4f&localityLanguage=%s", lat, lon,
               english ? L"en" : L"zh");
    std::string body = GetAny(url);
    if (quit_.load())
        return {};
    json::JsonObject o{nullptr};
    if (!TryParseJson(body, o))
        return {};
    std::wstring name = JsonString(o, L"city");
    if (name.empty())
        name = JsonString(o, L"locality");
    if (!english && name.size() > 2 && name.back() == L'市')
        name.pop_back();
    if (!name.empty()) {
        lastLat_ = lat;
        lastLon_ = lon;
        lastName_ = name;
        lastEnglish_ = english;
    }
    return name;
}

// Where the computer is: Windows' location service (when it lets desktop apps use it), else the
// network's place. Never mix IP city names with Windows coordinates (#487).
bool WeatherSource::State::Locate(double& lat, double& lon, std::wstring& city, bool english)
{
    namespace geo = winrt::Windows::Devices::Geolocation;
    bool located = false;
    try {
        // Bounded: on some systems (#67) the access request never completes, which left the
        // widget waiting for good.
        auto access = geo::Geolocator::RequestAccessAsync();
        if (!WaitWeatherAsync(access, shared_from_this(), lock_, wake_, quit_, std::chrono::seconds(5)))
            return false;
        if (access.GetResults() == geo::GeolocationAccessStatus::Allowed) {
            geo::Geolocator locator;
            auto position = locator.GetGeopositionAsync(std::chrono::minutes(30), std::chrono::seconds(15));
            if (!WaitWeatherAsync(position, shared_from_this(), lock_, wake_, quit_, std::chrono::seconds(20)))
                return false;
            auto at = position.GetResults().Coordinate().Point().Position();
            lat = at.Latitude;
            lon = at.Longitude;
            located = IsValidWeatherCoords(lat, lon);
        } else if (!quit_.load()) {
            Log(L"weather: Windows' location is off for desktop apps; using the network's place");
        }
    } catch (const winrt::hresult_error& e) {
        if (!quit_.load())
            Log(L"weather: Windows' location failed (0x%08X); using the network's place", static_cast<unsigned>(e.code()));
    }
    if (quit_.load())
        return false;
    if (located) {
        city = PlaceName(lat, lon, english);
        if (quit_.load())
            return false;
        if (city.empty()) {
            std::lock_guard g(lock_);
            city = CachedWeatherCity(latest_, lat, lon, english);
        }
        Log(L"weather: located by Windows (%s)", city.c_str());
        return true;
    }
    return LocateByIp(lat, lon, city, english);
}

bool ParseWeatherLocationJson(const std::string& body, int serviceIndex, double& lat, double& lon, std::wstring& city)
{
    static constexpr const wchar_t* kF[3][5] = {{L"status", L"success", L"city", L"lat", L"lon"},
                                                {L"success", nullptr, L"city", L"latitude", L"longitude"},
                                                {nullptr, nullptr, L"city", L"latitude", L"longitude"}};
    json::JsonObject o{nullptr};
    if (serviceIndex < 0 || serviceIndex >= 3 || !TryParseJson(body, o))
        return false;
    const auto* f = kF[serviceIndex];
    if (f[0] && !(f[1] ? JsonString(o, f[0]) == f[1] : JsonBool(o, f[0])))
        return false;
    auto parseCoord = [&](const wchar_t* key, double& out) -> bool {
        if (!o.HasKey(key))
            return false;
        const auto val = o.GetNamedValue(key);
        if (val.ValueType() == json::JsonValueType::Number) {
            out = val.GetNumber();
            return true;
        }
        if (val.ValueType() == json::JsonValueType::String) {
            const std::wstring s(val.GetString());
            const wchar_t* start = s.c_str();
            wchar_t* end = nullptr;
            errno = 0;
            const double parsed = std::wcstod(start, &end);
            if (end == start || errno == ERANGE)
                return false;
            while (*end != L'\0' && iswspace(*end))
                ++end;
            if (*end != L'\0')
                return false;
            out = parsed;
            return true;
        }
        return false;
    };
    double pLat = 0, pLon = 0;
    if (!parseCoord(f[3], pLat) || !parseCoord(f[4], pLon))
        return false;
    return IsValidWeatherCoords(pLat, pLon) ? (city = JsonString(o, f[2]), lat = pLat, lon = pLon, true) : false;
}

bool WeatherSource::State::LocateByIp(double& lat, double& lon, std::wstring& city, bool english)
{
    // The network's place: prefer HTTPS geolocation services first, each directly (the system's proxy
    // would give the proxy's place), then through the proxy (a network that only reaches out through it),
    // keeping ip-api.com as last fallback.
    struct Service {
        const wchar_t* url;
        int parserIndex;
    };
    const Service services[] = {
        {english ? L"https://ipwho.is/?lang=en" : L"https://ipwho.is/?lang=zh-CN", 1},
        {L"https://get.geojs.io/v1/ip/geo.json", 2},
        {L"https://ipapi.co/json/", 2},
        {english ? L"http://ip-api.com/json/?lang=en&fields=status,city,lat,lon" : L"http://ip-api.com/json/?lang=zh-CN&fields=status,city,lat,lon", 0},
    };
    for (bool direct : {true, false})
        for (const Service& s : services) {
            if (quit_.load())
                return false;
            std::string body = Get(s.url, direct);
            if (quit_.load())
                return false;
            double pLat = 0, pLon = 0;
            if (!ParseWeatherLocationJson(body, s.parserIndex, pLat, pLon, city))
                continue;
            lat = pLat, lon = pLon;
            if (quit_.load())
                return false;
            if (s.url != services[0].url || !direct)
                Log(L"weather: placed by %s%s", s.url, direct ? L"" : L" (through the proxy)");
            return true;
        }
    return false;
}

namespace {

// "2026-11-09T14:00" -> minutes since 2000 (only compared with each other), hour and minute.
int64_t Minutes(const std::wstring& t, int* hour = nullptr, int* minute = nullptr, int* weekday = nullptr)
{
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    if (swscanf_s(t.c_str(), L"%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) < 3)
        return 0;
    if (hour)
        *hour = h;
    if (minute)
        *minute = mi;
    SYSTEMTIME st{WORD(y), WORD(mo), 0, WORD(d), WORD(h), WORD(mi), 0, 0};
    FILETIME f{};
    SystemTimeToFileTime(&st, &f);
    int64_t m = int64_t((ULARGE_INTEGER{f.dwLowDateTime, f.dwHighDateTime}.QuadPart) / 600000000ULL);
    if (weekday) {
        FileTimeToSystemTime(&f, &st);
        *weekday = st.wDayOfWeek; // 0 Sunday
    }
    return m;
}

const wchar_t* const kWeek[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
const wchar_t* const kWeekEn[] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
const wchar_t* WeekName(int wd, bool english) { return english ? Tr(kWeekEn[wd]) : kWeek[wd]; }

json::JsonObject ToJson(const Weather& w)
{
    json::JsonObject o;
    o.SetNamedValue(L"city", json::JsonValue::CreateStringValue(w.city));
    o.SetNamedValue(L"temp", json::JsonValue::CreateNumberValue(w.temp));
    o.SetNamedValue(L"hi", json::JsonValue::CreateNumberValue(w.hi));
    o.SetNamedValue(L"lo", json::JsonValue::CreateNumberValue(w.lo));
    o.SetNamedValue(L"code", json::JsonValue::CreateNumberValue(w.code));
    o.SetNamedValue(L"day", json::JsonValue::CreateBooleanValue(w.day));
    if (w.placed) {
        o.SetNamedValue(L"lat", json::JsonValue::CreateNumberValue(w.lat));
        o.SetNamedValue(L"lon", json::JsonValue::CreateNumberValue(w.lon));
    }
    if (w.hasUtcOffset)
        o.SetNamedValue(L"utcOffsetSeconds", json::JsonValue::CreateNumberValue(w.utcOffsetSeconds));
    o.SetNamedValue(L"cacheManual", json::JsonValue::CreateBooleanValue(w.cacheManual));
    if (!w.cacheCountry.empty())
        o.SetNamedValue(L"cacheCountry", json::JsonValue::CreateStringValue(w.cacheCountry));
    if (!w.cacheRegion.empty())
        o.SetNamedValue(L"cacheRegion", json::JsonValue::CreateStringValue(w.cacheRegion));
    if (!w.cacheCity.empty())
        o.SetNamedValue(L"cacheCity", json::JsonValue::CreateStringValue(w.cacheCity));
    if (!w.cacheCoords.empty())
        o.SetNamedValue(L"cacheCoords", json::JsonValue::CreateStringValue(w.cacheCoords));
    if (!w.cacheLang.empty())
        o.SetNamedValue(L"cacheLang", json::JsonValue::CreateStringValue(w.cacheLang));
    json::JsonArray hours, days;
    for (const WeatherHour& h : w.hours) {
        json::JsonObject x;
        x.SetNamedValue(L"label", json::JsonValue::CreateStringValue(h.label));
        x.SetNamedValue(L"code", json::JsonValue::CreateNumberValue(h.code));
        x.SetNamedValue(L"day", json::JsonValue::CreateBooleanValue(h.day));
        x.SetNamedValue(L"temp", json::JsonValue::CreateNumberValue(h.temp));
        x.SetNamedValue(L"event", json::JsonValue::CreateNumberValue(h.event));
        hours.Append(x);
    }
    for (const WeatherDay& d : w.days) {
        json::JsonObject x;
        x.SetNamedValue(L"label", json::JsonValue::CreateStringValue(d.label));
        x.SetNamedValue(L"code", json::JsonValue::CreateNumberValue(d.code));
        x.SetNamedValue(L"lo", json::JsonValue::CreateNumberValue(d.lo));
        x.SetNamedValue(L"hi", json::JsonValue::CreateNumberValue(d.hi));
        days.Append(x);
    }
    o.SetNamedValue(L"hours", hours);
    o.SetNamedValue(L"days", days);
    return o;
}

bool FromJson(const json::JsonObject& o, Weather& w)
{
    w = Weather{};
    if (!o)
        return false;
    w.city = JsonString(o, L"city");
    w.temp = float(JsonNumber(o, L"temp"));
    w.hi = float(JsonNumber(o, L"hi"));
    w.lo = float(JsonNumber(o, L"lo"));
    w.code = int(JsonNumber(o, L"code"));
    w.day = JsonBool(o, L"day", true);
    w.lat = JsonNumber(o, L"lat");
    w.lon = JsonNumber(o, L"lon");
    w.placed = o.HasKey(L"lat") && o.HasKey(L"lon") && o.GetNamedValue(L"lat").ValueType() == json::JsonValueType::Number &&
               o.GetNamedValue(L"lon").ValueType() == json::JsonValueType::Number && IsValidWeatherCoords(w.lat, w.lon);
    if (o.HasKey(L"utcOffsetSeconds") && o.GetNamedValue(L"utcOffsetSeconds").ValueType() == json::JsonValueType::Number) {
        w.utcOffsetSeconds = int(o.GetNamedNumber(L"utcOffsetSeconds", 0));
        w.hasUtcOffset = true;
    }
    w.cacheManual = JsonBool(o, L"cacheManual", false);
    w.cacheCountry = JsonString(o, L"cacheCountry");
    w.cacheRegion = JsonString(o, L"cacheRegion");
    w.cacheCity = JsonString(o, L"cacheCity");
    w.cacheCoords = JsonString(o, L"cacheCoords");
    w.cacheLang = JsonString(o, L"cacheLang");
    json::JsonArray hours{nullptr}, days{nullptr};
    if (NamedArr(o, L"hours", hours)) {
        for (const auto& v : hours) {
            if (v.ValueType() != json::JsonValueType::Object) {
                w = Weather{};
                return false;
            }
            const auto x = v.GetObject();
            w.hours.push_back(
                {JsonString(x, L"label"), int(JsonNumber(x, L"code")), JsonBool(x, L"day", true), float(JsonNumber(x, L"temp")), int(JsonNumber(x, L"event"))});
        }
    }
    if (NamedArr(o, L"days", days)) {
        for (const auto& v : days) {
            if (v.ValueType() != json::JsonValueType::Object) {
                w = Weather{};
                return false;
            }
            const auto x = v.GetObject();
            w.days.push_back({JsonString(x, L"label"), int(JsonNumber(x, L"code")), float(JsonNumber(x, L"lo")), float(JsonNumber(x, L"hi"))});
        }
    }
    w.ok = !w.hours.empty() && !w.days.empty();
    if (!w.ok)
        w = Weather{};
    return w.ok;
}

} // namespace

std::wstring WeatherToJsonString(const Weather& w) { return std::wstring(ToJson(w).Stringify()); }
bool WeatherFromJsonString(const std::wstring& text, Weather& out)
{
    json::JsonObject o{nullptr};
    return !(out = Weather{}, text.empty()) && json::JsonObject::TryParse(text, o) && FromJson(o, out);
}

std::wstring WeatherCondition(int code)
{
    switch (code) {
    case 0: return Tr(L"Clear", L"weather");
    case 1: return Tr(L"Mostly clear");
    case 2: return Tr(L"Partly cloudy");
    case 3: return Tr(L"Overcast");
    case 45:
    case 48: return Tr(L"Fog");
    case 51:
    case 53:
    case 55: return Tr(L"Drizzle");
    case 56:
    case 57:
    case 66:
    case 67: return Tr(L"Freezing rain");
    case 61: return Tr(L"Light rain");
    case 63: return Tr(L"Moderate rain");
    case 65: return Tr(L"Heavy rain");
    case 71: return Tr(L"Light snow");
    case 73: return Tr(L"Moderate snow");
    case 75: return Tr(L"Heavy snow");
    case 77: return Tr(L"Snow grains");
    case 80:
    case 81: return Tr(L"Rain showers");
    case 82: return Tr(L"Violent rain showers");
    case 85:
    case 86: return Tr(L"Snow showers");
    case 95: return Tr(L"Thunderstorm");
    case 96:
    case 99: return Tr(L"Thunderstorm with hail");
    default: return Tr(L"Cloudy");
    }
}

namespace {

struct WeatherCacheCoord {
    std::mutex mu;
    WeatherLocationOverride latestLocation;
    bool hasLocation = false;
    bool latestEnglish = false;
};

WeatherCacheCoord& CacheCoord()
{
    static WeatherCacheCoord c;
    return c;
}

} // namespace

std::wstring WeatherCachePath()
{
    std::wstring path = SettingsPath();
    return path.substr(0, path.find_last_of(L'\\')) + L"\\weather.json";
}

WeatherSource::WeatherSource(HWND notify, UINT message) : WeatherSource(notify, message, nullptr, WeatherCachePath(), true) {}
WeatherSource::WeatherSource(HWND notify, UINT message, Fetcher fetcher) : WeatherSource(notify, message, std::move(fetcher), WeatherCachePath(), true) {}
WeatherSource::WeatherSource(HWND notify, UINT message, std::wstring cachePath) : WeatherSource(notify, message, nullptr, std::move(cachePath), false) {}

WeatherSource::WeatherSource(HWND notify, UINT message, Fetcher fetcher, std::wstring cachePath, bool shared) : state_(std::make_shared<State>())
{
    state_->shared_ = shared;
    state_->notify_ = notify;
    state_->message_ = message;
    state_->fetcher_ = std::move(fetcher);
    if (!state_->fetcher_) {
        state_->cachePath_ = std::move(cachePath);
        // The last forecast at once (stale is better than nothing while the first fetch runs).
        json::JsonObject o{nullptr};
        std::wstring text = ReadTextFile(state_->cachePath_);
        if (!text.empty() && json::JsonObject::TryParse(text, o))
            FromJson(o, state_->latest_);
    }
    thread_ = std::thread([state = state_] { state->Run(); });
}

WeatherSource::~WeatherSource()
{
    {
        std::lock_guard g(state_->lock_);
        state_->quit_.store(true);
        state_->notify_ = nullptr;
    }
    if (state_->quitEvent_)
        SetEvent(state_->quitEvent_);
    state_->wake_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void WeatherSource::SetActive(bool on)
{
    {
        std::lock_guard g(state_->lock_);
        if (on == state_->active_)
            return;
        state_->active_ = on;
    }
    state_->wake_.notify_all();
}

void WeatherSource::SetLocation(const WeatherLocationOverride& location)
{
    const bool english = LanguageIsEnglish();
    HWND notify = nullptr;
    {
        std::lock_guard cg(CacheCoord().mu);
        if (state_->shared_) {
            CacheCoord().latestLocation = location;
            CacheCoord().latestEnglish = english;
            CacheCoord().hasLocation = true;
        }
        std::lock_guard g(state_->lock_);
        const bool cacheOk = WeatherCacheMatches(state_->latest_, location, english);
        if (location == state_->location_ && cacheOk)
            return;
        state_->location_ = location;
        if (!cacheOk)
            state_->latest_ = Weather{};
        ++state_->fetchGen_;
        state_->dirty_ = true;
        notify = state_->notify_;
    }
    if (notify)
        PostMessageW(notify, state_->message_, 0, 0);
    state_->wake_.notify_all();
}

void WeatherSource::Refresh()
{
    const bool english = LanguageIsEnglish();
    {
        std::lock_guard cg(CacheCoord().mu);
        CacheCoord().latestEnglish = english;
        std::lock_guard g(state_->lock_);
        ++state_->fetchGen_;
        state_->dirty_ = true;
    }
    state_->wake_.notify_all();
}

Weather WeatherSource::Latest()
{
    std::lock_guard g(state_->lock_);
    return state_->latest_;
}

void WeatherSource::State::Run()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        bool english = false;
        {
            std::unique_lock g(lock_);
            wake_.wait(g, [&] { return quit_ || active_; }); // nothing to do while no weather widget shows
            if (quit_)
                break;
            wake_.wait_until(g, next, [&] { return quit_ || !active_ || dirty_; });
            if (quit_)
                break;
            if (!active_ || (!dirty_ && std::chrono::steady_clock::now() < next))
                continue;
            dirty_ = false;
            english = LanguageIsEnglish();
        }
        bool ok = false;
        if (Weather w; fetcher_) {
            if (ok = fetcher_(quit_, w); ok && !quit_) {
                std::lock_guard g(lock_);
                latest_ = std::move(w);
            }
        } else {
            ok = Fetch(english);
        }
        if (quit_)
            break;
        next = std::chrono::steady_clock::now() + (ok ? kEvery : kRetry);
        HWND notify;
        {
            std::lock_guard g(lock_);
            notify = notify_;
        }
        if (notify)
            PostMessageW(notify, message_, 0, 0);
    }
    CloseHttpSessions();
    winrt::uninit_apartment();
}

namespace {
struct HourItem {
    int64_t at;
    WeatherHour hour;
};
void AddSunEvents(const json::JsonObject& daily, int64_t now, std::vector<HourItem>& items)
{
    if (items.empty())
        return;
    const int64_t last = items.back().at;
    for (const wchar_t* key : {L"sunrise", L"sunset"}) {
        json::JsonArray list{nullptr};
        if (!NamedArr(daily, key, list))
            continue;
        for (uint32_t i = 0; i < list.Size(); ++i) {
            if (list.GetAt(i).ValueType() != json::JsonValueType::String)
                continue;
            int h = 0, m = 0;
            int64_t at = Minutes(std::wstring(list.GetStringAt(i)), &h, &m);
            if (at <= now || at >= last)
                continue;
            WeatherHour x;
            wchar_t label[16];
            swprintf_s(label, L"%d:%02d", h, m);
            x.label = label;
            x.event = std::wstring_view(key) == L"sunrise" ? 1 : 2;
            items.push_back({at, x});
        }
    }
    std::ranges::stable_sort(items, [](const HourItem& a, const HourItem& b) { return a.at < b.at; });
    if (items.size() > 6)
        items.resize(6);
}
} // namespace

bool ParseWeatherForecastJson(const std::string& body, double lat, double lon, const std::wstring& city, bool english, Weather& out)
{
    out = Weather{};
    json::JsonObject o{nullptr}, cur{nullptr}, hr{nullptr}, dy{nullptr};
    json::JsonArray tm{nullptr}, tp{nullptr}, cd{nullptr}, ds{nullptr}, dt{nullptr}, dc{nullptr}, hi{nullptr}, lo{nullptr};
    auto obj = [&](const wchar_t* k, json::JsonObject& x) {
        return o.HasKey(k) && o.GetNamedValue(k).ValueType() == json::JsonValueType::Object ? (x = o.GetNamedObject(k), true) : false;
    };
    if (!TryParseJson(body, o) || !obj(L"current", cur) || !obj(L"hourly", hr) || !obj(L"daily", dy) || !NamedArr(hr, L"time", tm) ||
        !NamedArr(hr, L"temperature_2m", tp) || !NamedArr(hr, L"weather_code", cd) || !NamedArr(hr, L"is_day", ds) || !NamedArr(dy, L"time", dt) ||
        !NamedArr(dy, L"weather_code", dc) || !NamedArr(dy, L"temperature_2m_max", hi) || !NamedArr(dy, L"temperature_2m_min", lo))
        return false;
    Weather w;
    w.city = city, w.lat = lat, w.lon = lon, w.placed = IsValidWeatherCoords(lat, lon), w.temp = float(JsonNumber(cur, L"temperature_2m")),
    w.code = int(JsonNumber(cur, L"weather_code")), w.day = JsonNumber(cur, L"is_day", 1) != 0;
    if (o.HasKey(L"utc_offset_seconds") && o.GetNamedValue(L"utc_offset_seconds").ValueType() == json::JsonValueType::Number) {
        w.utcOffsetSeconds = int(o.GetNamedNumber(L"utc_offset_seconds", 0));
        w.hasUtcOffset = true;
    }
    const int64_t now = Minutes(JsonString(cur, L"time"));
    std::vector<HourItem> items;
    auto isNum = [](const json::JsonArray& a, uint32_t i) { return a.GetAt(i).ValueType() == json::JsonValueType::Number; };
    for (uint32_t i = 0, nh = std::min({tm.Size(), tp.Size(), cd.Size(), ds.Size()}); i < nh && items.size() < 6; ++i) {
        if (tm.GetAt(i).ValueType() != json::JsonValueType::String || !isNum(tp, i) || !isNum(cd, i) || !isNum(ds, i))
            continue;
        int h = 0;
        int64_t at = Minutes(std::wstring(tm.GetStringAt(i)), &h);
        if (at + 60 > now)
            items.push_back({at,
                             {items.empty() ? std::wstring(Tr(L"Now")) : std::to_wstring(h) + (english ? L":00" : L"时"), int(cd.GetNumberAt(i)),
                              ds.GetNumberAt(i) != 0, float(tp.GetNumberAt(i)), 0}});
    }
    AddSunEvents(dy, now, items);
    for (const HourItem& i : items)
        w.hours.push_back(i.hour);
    for (uint32_t i = 0, nd = std::min({dt.Size(), dc.Size(), hi.Size(), lo.Size()}); i < nd; ++i) {
        if (dt.GetAt(i).ValueType() != json::JsonValueType::String || !isNum(dc, i) || !isNum(hi, i) || !isNum(lo, i))
            continue;
        int wd = 0;
        Minutes(std::wstring(dt.GetStringAt(i)) + L"T00:00", nullptr, nullptr, &wd);
        w.days.push_back({i == 0 ? Tr(L"Today") : WeekName(wd, english), int(dc.GetNumberAt(i)), float(lo.GetNumberAt(i)), float(hi.GetNumberAt(i))});
    }
    return (!w.hours.empty() && !w.days.empty()) ? (w.hi = w.days[0].hi, w.lo = w.days[0].lo, w.ok = true, out = std::move(w), true) : false;
}

bool WeatherSource::State::GeocodeManual(const WeatherLocationOverride& loc, double& lat, double& lon, std::wstring& city, bool english)
{
    if (loc.city.empty())
        return false;
    const std::wstring url =
        L"https://geocoding-api.open-meteo.com/v1/search?name=" + UrlEncodeUtf8(loc.city) + L"&count=5&language=" + (english ? L"en" : L"zh") + L"&format=json";
    const std::string body = GetAny(url);
    if (quit_.load())
        return false;
    std::wstring resolved;
    if (!ParseWeatherGeocodingJson(body, lat, lon, resolved, loc.country, loc.region))
        return false;
    city = !loc.city.empty() ? loc.city : resolved;
    Log(L"weather: geocoded manual city %s (%.4f, %.4f)", city.c_str(), lat, lon);
    return true;
}

bool WeatherSource::State::Fetch(bool english)
{
    WeatherLocationOverride loc;
    uint64_t gen = 0;
    {
        std::lock_guard g(lock_);
        loc = location_;
        gen = fetchGen_;
    }
    auto isStaleLocked = [&] { return quit_.load() || gen != fetchGen_ || !(loc == location_) || english != LanguageIsEnglish(); };
    double lat = 0, lon = 0;
    std::wstring city;
    if (loc.manual) {
        if (IsValidWeatherCoords(loc.lat, loc.lon)) {
            lat = loc.lat;
            lon = loc.lon;
            city = loc.city;
        } else if (!GeocodeManual(loc, lat, lon, city, english)) {
            if (quit_.load())
                return false;
            std::lock_guard g(lock_);
            if (isStaleLocked())
                return false;
            latest_.city = loc.city;
            latest_.error = Tr(L"Location unavailable");
            Log(L"weather: manual location unresolved (%s)", loc.city.c_str());
            return false;
        }
    } else if (!Locate(lat, lon, city, english)) {
        if (quit_.load())
            return false;
        std::lock_guard g(lock_);
        if (isStaleLocked())
            return false;
        if (!latest_.placed) {
            latest_.ok = latest_.ok && !latest_.hours.empty();
            latest_.error = Tr(L"Location unavailable");
            Log(L"weather: no location");
            return false;
        }
        // No service could say where: the last place (a computer seldom moves far).
        lat = latest_.lat;
        lon = latest_.lon;
        city = latest_.city;
        Log(L"weather: no location now; the last place (%s)", city.c_str());
    }
    wchar_t url[512];
    swprintf_s(url,
               L"https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto&forecast_days=7"
               L"&current=temperature_2m,weather_code,is_day&hourly=temperature_2m,weather_code,is_day"
               L"&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset",
               lat, lon);
    std::string forecast = GetAny(url);
    if (quit_.load())
        return false;
    Weather w;
    if (!ParseWeatherForecastJson(forecast, lat, lon, city, english, w)) {
        std::lock_guard g(lock_);
        if (isStaleLocked())
            return false;
        latest_.error = Tr(L"Weather unavailable");
        Log(L"weather: no forecast for %s", city.c_str());
        return false;
    }
    w.cacheManual = loc.manual;
    w.cacheCountry = loc.country;
    w.cacheRegion = loc.region;
    w.cacheCity = loc.city;
    w.cacheCoords = (loc.manual && IsValidWeatherCoords(loc.lat, loc.lon)) ? FormatWeatherCoords(loc.lat, loc.lon) : std::wstring{};
    w.cacheLang = english ? L"en" : L"zh";
    const std::wstring jsonText(ToJson(w).Stringify());
    {
        std::lock_guard cg(CacheCoord().mu);
        std::lock_guard g(lock_);
        if (isStaleLocked())
            return false;
        const bool cacheMatchesGlobal = !shared_ || !CacheCoord().hasLocation || (CacheCoord().latestLocation == loc && CacheCoord().latestEnglish == english);
        if (cacheMatchesGlobal && !WriteTextFile(cachePath_, jsonText))
            Log(L"weather: could not write cache %s (%lu)", cachePath_.c_str(), GetLastError());
        Log(L"weather: %s %.0f° %s", w.city.c_str(), w.temp, WeatherCondition(w.code).c_str());
        latest_ = std::move(w);
    }
    return true;
}

} // namespace atrium
