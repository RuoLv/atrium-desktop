// The menu bar's optional API quota entry and its summary card: one HTTP GET to a configured endpoint
// (a New API style `/api/user/self`), with a Bearer token and a `new-api-user` header, read every five
// seconds while the owning menu bar shows `quota`; the card keeps the last seven days of hourly token
// usage by local day (`/api/log/self`), fetches a closed day once, refreshes only today incrementally
// and computes its 7-day totals and heatmap from that cache.
#pragma once

#include <windows.h>

#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

constexpr double kQuotaCreditsPerUnit = 10000.0; // data.quota / 10000 = Credits
constexpr double kQuotaYuanPerUnit = 1000000.0;  // data.quota / 1000000 = ¥ (100 Credits = ¥1)
constexpr DWORD kQuotaPollMs = 5000;

struct QuotaReading {
    bool ok = false;
    double credits = 0;     // remaining quota in Credits (data.quota / 10000)
    double usedCredits = 0; // cumulative used in Credits (data.used_quota / 10000)
    std::wstring displayName, username, group, deptName; // account details for the card
    bool operator==(const QuotaReading&) const = default;
};

struct QuotaAccount {
    double quota = 0; // raw quota units
    double usedQuota = 0;
    std::wstring displayName, username, group, deptName;
};

struct QuotaLogEntry {
    std::wstring model, tokenName;
    double quota = 0; // raw quota units
    long long id = 0;
    int promptTokens = 0; // sent
    int completionTokens = 0; // received
    long long cachedTokens = 0; // other.cache_tokens
    int useTimeSec = 0;
    int firstTokenMs = 0;
    long long createdAt = 0; // unix seconds
};

// One local day of hourly token usage (sent = prompt_tokens, received = completion_tokens,
// cached = other.cache_tokens).
struct QuotaDayUsage {
    int dateKey = 0; // local yyyymmdd
    long long sent[24] = {};
    long long received[24] = {};
    long long cached[24] = {};
    long long syncedUntil = 0; // every log up to and including this unix second is counted
    long long syncedId = 0;    // highest log id counted at syncedUntil (the API range start is inclusive)
    int requests = 0;
    bool complete = false; // a closed historical day is fetched once in full and never refreshed again
};

struct QuotaTokenTotals {
    long long sent = 0;
    long long received = 0;
    long long cached = 0;
    long long Total() const { return sent + received + cached; }
};

// The seven-day window: rows ascend by local day, row 6 is today. `recent` is transient (not cached).
struct QuotaUsage {
    int anchorDate = 0;
    long long updatedAt = 0; // unix seconds of the newest successful sync
    std::array<QuotaDayUsage, 7> days{};
    std::vector<QuotaLogEntry> recent; // newest first
    bool recentOk = false;
};

// The `data` of a `/api/user/self` body; false unless `success` is true and `data.quota` is a number.
bool ParseQuotaAccount(std::string_view body, QuotaAccount& out);
// The `data.quota` of a `{"success":true,"data":{"quota":…}}` response in Credits; false for anything else.
bool ParseQuotaResponse(std::string_view body, double& credits);
// The `data.items` of `/api/log/self` (at most `maxItems` entries, newest first) and its `data.total`.
bool ParseQuotaLogs(std::string_view body, int& total, std::vector<QuotaLogEntry>& items, size_t maxItems);
// The scheme://host[:port] part of the configured quotaUrl (the base the log endpoints hang off).
std::wstring QuotaApiBase(const std::wstring& quotaUrl);

// Local time helpers: midnight `daysAgo` days before today (unix seconds), and the local calendar day
// (yyyymmdd) a unix time falls on.
long long QuotaLocalMidnightUnix(int daysAgo = 0);
int QuotaLocalDateKeyForUnix(long long unixSeconds);
int QuotaLocalDateKey(int daysAgo = 0);

QuotaTokenTotals QuotaDayTotals(const QuotaDayUsage& day);
QuotaTokenTotals QuotaUsageTotals(const QuotaUsage& usage);
// Re-keys `usage` to the local window today-6..today: rows of matching dates are kept, rows outside the
// window are dropped (the automatic midnight cleanup) and missing days become empty.
void QuotaAlignUsage(QuotaUsage& usage);
// The per-user usage cache in the data directory (plain text, ~4 KB).
std::wstring QuotaUsageCachePath();
std::wstring QuotaUsageKey(const std::wstring& quotaUrl, const std::wstring& quotaUser);
bool LoadQuotaUsageCache(const std::wstring& path, const std::wstring& key, QuotaUsage& out);
bool SaveQuotaUsageCache(const std::wstring& path, const std::wstring& key, const QuotaUsage& usage);

// GETs `url` with `Authorization: Bearer <token>` and `new-api-user: <user>` (each omitted when empty);
// the body on HTTP 200, empty on any failure. Returns without waiting when `quit` is set. Requests are
// paced (~1.1 s apart) against the server's rate limit, with backoff when it answers 429.
std::string FetchQuotaBody(const std::wstring& url, const std::wstring& token, const std::wstring& user, HANDLE quit);
// Syncs today incrementally from its synced mark, then fetches the remaining gap of any historical day
// in the window that is not complete yet (normally only yesterday after midnight). Every completed step
// is written to the cache and reported through `onUpdate`; the last report has `final` set.
void SyncQuotaUsage(const std::wstring& quotaUrl, const std::wstring& token, const std::wstring& user, QuotaUsage usage, bool fetchRecent,
                    const std::wstring& cachePath, const std::wstring& cacheKey, HANDLE quit,
                    const std::function<void(const QuotaUsage& snapshot, bool final)>& onUpdate);

} // namespace atrium
