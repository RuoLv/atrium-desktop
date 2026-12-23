#include "ui/quota_card.h"

#include "localization.h"
#include "log.h"
#include "posted.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <memory>
#include <utility>

namespace atrium {

namespace {

constexpr float kW = design::kPopupWidth;
constexpr float kPad = design::kPopupPadContent;
constexpr float kTitleH = 20, kAccountH = 16, kSectionGap = 10;
constexpr float kLabelH = 16, kValueH = 28, kHeroGap = 12;
constexpr float kTileH = 94, kTileGap = 8, kTileInset = 8, kTilePad = 10;
constexpr float kBreakY = 44, kBreakStep = 15, kBreakH = 14;
constexpr float kRateH = 16, kRateGap = 6;
constexpr float kDividerGap = 12, kSectionH = 16, kSectionGap2 = 4;
constexpr float kRowH = 36, kNoteH = 24;
constexpr float kDateLabelW = 40, kHeatColGap = 1.5f, kHeatCellH = 12, kHeatRowGap = 2, kHeatAxisH = 14, kHeatBottom = 12;
constexpr DWORD kRefreshMs = 5000;
constexpr ULONGLONG kFreshMs = 2000;
constexpr ULONGLONG kRecentRefreshMs = 60000;
constexpr size_t kMaxRows = 4;

struct CardMetrics {
    float tilesY = 0, heatDividerY = 0, heatY = 0, heatAxisY = 0, heatGridY = 0, dividerY = 0, sectionY = 0, rowsY = 0, height = 0;
};

CardMetrics MetricsFor(bool hasRate, bool showRows, size_t rows)
{
    CardMetrics m;
    float y = kPad;
    y += kTitleH + kAccountH + kSectionGap;
    y += kLabelH + kValueH + kLabelH + kHeroGap;
    m.tilesY = y;
    y += kTileH + kTileGap;
    if (hasRate)
        y += kRateH + kRateGap;
    m.heatDividerY = y;
    y += 1 + kDividerGap;
    m.heatY = y;
    y += kSectionH + kSectionGap2;
    m.heatAxisY = y;
    y += kHeatAxisH;
    m.heatGridY = y;
    y += 7 * kHeatCellH + 6 * kHeatRowGap + kHeatBottom;
    m.dividerY = y;
    y += 1 + kDividerGap;
    m.sectionY = y;
    y += kSectionH + kSectionGap2;
    m.rowsY = y;
    y += showRows ? float(rows) * kRowH : kNoteH;
    m.height = y + kPad;
    return m;
}

std::wstring CreditsText(double credits)
{
    wchar_t b[32] = {};
    swprintf_s(b, L"%.1f", std::max(0.0, credits));
    return b;
}

std::wstring CrText(double rawQuota)
{
    wchar_t b[32] = {};
    swprintf_s(b, L"%.2f Cr", std::max(0.0, rawQuota) / kQuotaCreditsPerUnit);
    return b;
}

std::wstring TokensText(long long tokens)
{
    wchar_t b[32] = {};
    const double v = double(std::max(0LL, tokens));
    if (v >= 1000000000.0)
        swprintf_s(b, L"%.2fB", v / 1000000000.0);
    else if (v >= 1000000.0)
        swprintf_s(b, L"%.2fM", v / 1000000.0);
    else if (v >= 1000.0)
        swprintf_s(b, L"%.1fK", v / 1000.0);
    else
        swprintf_s(b, L"%.0f", v);
    return b;
}

std::wstring ClockHM(long long unixSeconds)
{
    const std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t b[16] = {};
    swprintf_s(b, L"%02d:%02d", tm.tm_hour, tm.tm_min);
    return b;
}

std::wstring ClockHMS(long long unixSeconds)
{
    const std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t b[16] = {};
    swprintf_s(b, L"%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return b;
}

std::wstring DateLabel(int dateKey)
{
    wchar_t b[16] = {};
    swprintf_s(b, L"%02d-%02d", (dateKey / 100) % 100, dateKey % 100);
    return b;
}

} // namespace

QuotaCard::QuotaCard(HINSTANCE instance) : surface_(instance, L"Atrium Quota", true)
{
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
}

QuotaCard::~QuotaCard()
{
    ++syncSeq_;
    StopSync();
}

void QuotaCard::SetConfig(const std::wstring& url, const std::wstring& token, const std::wstring& user)
{
    if (url == url_ && token == token_ && user == user_)
        return;
    ++syncSeq_;
    StopSync();
    url_ = url;
    token_ = token;
    user_ = user;
    haveUsage_ = false;
    loadedUsage_ = false;
    usage_ = {};
    updated_.clear();
    usageAt_ = 0;
    recentAt_ = 0;
    if (surface_.Visible()) {
        EnsureUsage();
        StartSync(true);
        Place();
        surface_.Invalidate();
    }
}

void QuotaCard::SetQuota(const QuotaReading& reading)
{
    if (account_ == reading)
        return;
    account_ = reading;
    if (surface_.Visible())
        surface_.Invalidate();
}

void QuotaCard::Open(RECT anchor, RECT bar, const QuotaReading& account)
{
    anchor_ = anchor;
    bar_ = bar;
    account_ = account;
    EnsureUsage();
    if (!syncing_ && (!TodayReady() || GetTickCount64() - usageAt_ > kFreshMs))
        StartSync(true);
    Place();
    SetTimer(surface_.Hwnd(), kRefreshTimer, kRefreshMs, nullptr);
    Log(L"quota: card opened");
}

void QuotaCard::Close()
{
    if (const HWND h = surface_.Hwnd())
        KillTimer(h, kRefreshTimer);
    if (!surface_.Visible())
        return;
    surface_.Hide();
    lastClosed_ = GetTickCount64();
}

void QuotaCard::EnsureUsage()
{
    if (!loadedUsage_) {
        loadedUsage_ = true;
        QuotaUsage cached;
        int cachedAnchor = 0;
        if (LoadQuotaUsageCache(QuotaUsageCachePath(), QuotaUsageKey(url_, user_), cached)) {
            cachedAnchor = cached.anchorDate;
            usage_ = std::move(cached);
            haveUsage_ = true;
        } else {
            usage_ = {};
        }
        usage_.recent.clear();
        usage_.recentOk = false;
        QuotaAlignUsage(usage_);
        if (haveUsage_ && !url_.empty()) {
            if (usage_.anchorDate != cachedAnchor)
                SaveQuotaUsageCache(QuotaUsageCachePath(), QuotaUsageKey(url_, user_), usage_);
            updated_ = usage_.updatedAt > 0 ? ClockHMS(usage_.updatedAt) : std::wstring{};
        }
        return;
    }
    const int before = usage_.anchorDate;
    QuotaAlignUsage(usage_);
    if (before != usage_.anchorDate) {
        if (haveUsage_ && !url_.empty())
            SaveQuotaUsageCache(QuotaUsageCachePath(), QuotaUsageKey(url_, user_), usage_);
        if (surface_.Visible())
            surface_.Invalidate();
    }
}

bool QuotaCard::TodayReady() const
{
    if (!haveUsage_)
        return false;
    const QuotaDayUsage& today = usage_.days[6];
    return today.dateKey == QuotaLocalDateKey(0) && today.syncedUntil > 0;
}

bool QuotaCard::WeekReady() const
{
    if (!haveUsage_)
        return false;
    for (const QuotaDayUsage& day : usage_.days)
        if (day.syncedUntil > 0 || day.complete)
            return true;
    return false;
}

bool QuotaCard::Loading() const { return syncing_ && !TodayReady(); }

bool QuotaCard::Failed() const { return !syncing_ && !TodayReady(); }

void QuotaCard::StartSync(bool fetchRecent)
{
    StopSync();
    if (url_.empty() || !surface_.Hwnd())
        return;
    quit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!quit_)
        return;
    syncing_ = true;
    const uint64_t seq = ++syncSeq_;
    const HWND hwnd = surface_.Hwnd();
    const std::wstring url = url_, token = token_, user = user_;
    const HANDLE quit = quit_;
    const QuotaUsage base = usage_;
    const std::wstring cachePath = QuotaUsageCachePath();
    const std::wstring cacheKey = QuotaUsageKey(url_, user_);
    worker_ = std::thread([hwnd, quit, seq, url, token, user, fetchRecent, cachePath, cacheKey, base] {
        SyncQuotaUsage(url, token, user, base, fetchRecent, cachePath, cacheKey, quit, [hwnd, quit, seq](const QuotaUsage& snapshot, bool final) {
            if (WaitForSingleObject(quit, 0) == WAIT_OBJECT_0)
                return;
            const uint64_t tag = seq | (final ? QuotaCard::kFinalBit : 0);
            PostOwned(hwnd, QuotaCard::kMsgUsage, static_cast<WPARAM>(tag), std::make_unique<QuotaUsage>(snapshot));
        });
    });
}

void QuotaCard::StopSync()
{
    if (quit_)
        SetEvent(quit_);
    if (worker_.joinable())
        worker_.join();
    if (quit_) {
        CloseHandle(quit_);
        quit_ = nullptr;
    }
    syncing_ = false;
}

void QuotaCard::Place()
{
    const RECT r = PopupRect(bar_, Size(), PopupAlign::Right, anchor_);
    if (surface_.Visible())
        surface_.Move(r);
    else
        surface_.Show(r, true, PopupOrigin(bar_, r, anchor_));
}

std::wstring QuotaCard::AccountLine() const
{
    std::wstring s = account_.displayName.empty() ? account_.username : account_.displayName;
    const std::wstring& tail = !account_.deptName.empty() ? account_.deptName : account_.group;
    if (!tail.empty()) {
        if (!s.empty())
            s += L" · ";
        s += tail;
    }
    return s;
}

std::wstring QuotaCard::RequestsLine() const
{
    if (!TodayReady() || usage_.days[6].requests <= 0)
        return {};
    return std::to_wstring(usage_.days[6].requests) + L" " + Tr(L"Requests");
}

std::wstring QuotaCard::HeatStatusText() const
{
    int done = 0;
    bool anyIncomplete = false;
    for (int d = 0; d < 6; ++d) {
        const QuotaDayUsage& day = usage_.days[size_t(d)];
        if (day.complete && day.dateKey == QuotaLocalDateKey(6 - d))
            ++done;
        else
            anyIncomplete = true;
    }
    if (anyIncomplete || !TodayReady()) {
        if (syncing_) {
            std::wstring text = Tr(L"Loading…");
            if (anyIncomplete)
                text += L" " + std::to_wstring(done) + L"/6";
            return text;
        }
        return Tr(L"Failed to load");
    }
    return Tr(L"Last 7 days");
}

float QuotaCard::Height() const
{
    const bool showRows = haveUsage_ && usage_.recentOk && !usage_.recent.empty();
    return MetricsFor(!RequestsLine().empty(), showRows, showRows ? std::min(usage_.recent.size(), kMaxRows) : 0).height;
}

void QuotaCard::Paint(Canvas& c)
{
    const Theme& t = c.theme;
    const bool loading = Loading(), failed = Failed();
    const bool showRows = haveUsage_ && usage_.recentOk && !usage_.recent.empty();
    const size_t rowCount = showRows ? std::min(usage_.recent.size(), kMaxRows) : 0;
    const std::wstring rate = RequestsLine();
    const CardMetrics m = MetricsFor(!rate.empty(), showRows, rowCount);
    const D2D1_SIZE_F size = D2D1::SizeF(kW, m.height);
    if (c.panel)
        c.Fill(D2D1::RectF(0, 0, size.width, size.height), radius_, t.panel);

    float y = kPad;
    c.Text(Tr(L"API quota"), D2D1::RectF(kPad, y, kW - kPad - 58, y + kTitleH), design::kTypeHeadline, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!updated_.empty())
        c.Text(updated_, D2D1::RectF(kW - kPad - 58, y, kW - kPad, y + kTitleH), design::kTypeCaption, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 2);
    y += kTitleH;
    const std::wstring account = AccountLine();
    if (!account.empty())
        c.Text(account, D2D1::RectF(kPad, y, kW - kPad, y + kAccountH), design::kTypeFootnote, t.subtext);
    y += kAccountH + kSectionGap;

    c.Text(Tr(L"Remaining"), D2D1::RectF(kPad, y, kW - kPad, y + kLabelH), design::kTypeFootnote, t.subtext);
    y += kLabelH;
    const std::wstring creditText = account_.ok ? CreditsText(account_.credits) : L"--";
    const float creditW = c.TextWidth(creditText, design::kTypeTitle, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    c.Text(creditText, D2D1::RectF(kPad, y, kPad + creditW + 4, y + kValueH), design::kTypeTitle, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    c.Text(Tr(L"Credits"), D2D1::RectF(kPad + creditW + 6, y + 8, kW - kPad, y + kValueH), design::kTypeFootnote, t.subtext);
    y += kValueH;
    if (account_.ok) {
        const std::wstring sub = std::wstring(Tr(L"Used")) + L" " + CreditsText(account_.usedCredits) + L" " + Tr(L"Credits");
        c.Text(sub, D2D1::RectF(kPad, y, kW - kPad, y + kLabelH), design::kTypeFootnote, t.subtext);
    }
    y += kLabelH + kHeroGap;

    const float tileW = (kW - 2 * kPad - kTileInset) / 2;
    auto tile = [&](float x, const wchar_t* label, bool ok, const QuotaTokenTotals& totals) {
        const D2D1_RECT_F r = D2D1::RectF(x, m.tilesY, x + tileW, m.tilesY + kTileH);
        c.Fill(r, design::kRadiusM, t.card);
        const float left = x + kTilePad, right = x + tileW - kTileInset;
        c.Text(label, D2D1::RectF(left, m.tilesY + 6, right, m.tilesY + 20), design::kTypeCaption, t.subtext);
        c.Text(ok ? TokensText(totals.Total()) : std::wstring(L"--"), D2D1::RectF(left, m.tilesY + 20, right, m.tilesY + 42), design::kTypeHeadline, t.text,
               DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (!ok)
            return;
        auto line = [&](int row, const wchar_t* name, long long value) {
            const float ly = m.tilesY + kBreakY + float(row) * kBreakStep;
            c.Text(name, D2D1::RectF(left, ly, right, ly + kBreakH), design::kTypeCaption, t.faint);
            c.Text(TokensText(value), D2D1::RectF(left, ly, right, ly + kBreakH), design::kTypeCaption, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 2);
        };
        line(0, Tr(L"Cached"), totals.cached);
        line(1, Tr(L"Sent"), totals.sent);
        line(2, Tr(L"Received"), totals.received);
    };
    const bool todayOk = TodayReady();
    const bool weekOk = WeekReady();
    tile(kPad, Tr(L"Today"), todayOk, todayOk ? QuotaDayTotals(usage_.days[6]) : QuotaTokenTotals{});
    tile(kPad + tileW + kTileInset, Tr(L"Last 7 days"), weekOk, weekOk ? QuotaUsageTotals(usage_) : QuotaTokenTotals{});

    if (!rate.empty())
        c.Text(rate, D2D1::RectF(kPad, m.tilesY + kTileH + kTileGap, kW - kPad, m.tilesY + kTileH + kTileGap + kRateH), design::kTypeCaption, t.subtext);

    c.Line(kPad, m.heatDividerY, kW - kPad, m.heatDividerY, t.divider);
    c.Text(Tr(L"Heatmap"), D2D1::RectF(kPad, m.heatY, kW - kPad - 120, m.heatY + kSectionH), design::kTypeFootnote, t.subtext);
    c.Text(HeatStatusText(), D2D1::RectF(kPad + 60, m.heatY, kW - kPad, m.heatY + kSectionH), design::kTypeCaption, t.faint, DWRITE_FONT_WEIGHT_NORMAL, 2);

    const float gridX = kPad + kDateLabelW;
    const float colW = (kW - kPad - gridX - 23.f * kHeatColGap) / 24.f;
    for (int h : {0, 6, 12, 18}) {
        const float cx = gridX + float(h) * (colW + kHeatColGap) + colW / 2;
        c.Text(std::to_wstring(h), D2D1::RectF(cx - 10, m.heatAxisY, cx + 10, m.heatAxisY + kHeatAxisH), design::kTypeCaption, t.faint,
               DWRITE_FONT_WEIGHT_NORMAL, 1);
    }
    double cell[7][24] = {};
    double maxCell = 0;
    for (int d = 0; d < 7; ++d)
        for (int h = 0; h < 24; ++h) {
            const QuotaDayUsage& day = usage_.days[size_t(d)];
            cell[d][h] = double(day.sent[h]) + double(day.received[h]) + double(day.cached[h]);
            maxCell = std::max(maxCell, cell[d][h]);
        }
    // The grid picks its wash once for the whole block: per-cell ink adaptation turns empty cells
    // white wherever the backdrop behind one cell differs, breaking the grid into a patchwork.
    const float gridRight = gridX + 24.f * colW + 23.f * kHeatColGap;
    const float gridBottom = m.heatGridY + 7.f * kHeatCellH + 6.f * kHeatRowGap;
    c.BeginInkArea(D2D1::RectF(gridX, m.heatGridY, gridRight, gridBottom));
    for (int d = 0; d < 7; ++d) {
        const float yy = m.heatGridY + float(d) * (kHeatCellH + kHeatRowGap);
        c.Text(DateLabel(usage_.days[size_t(d)].dateKey), D2D1::RectF(kPad, yy - 1, gridX - 4, yy + kHeatCellH), design::kTypeCaption,
               d == 6 ? t.subtext : t.faint, d == 6 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
        for (int h = 0; h < 24; ++h) {
            const float xx = gridX + float(h) * (colW + kHeatColGap);
            const float k = maxCell > 0 && cell[d][h] > 0 ? 0.18f + 0.82f * float(cell[d][h] / maxCell) : 0.f;
            c.Fill(D2D1::RectF(xx, yy, xx + colW, yy + kHeatCellH), 2.5f, kit::Mix(t.card, t.accent, std::clamp(k, 0.f, 1.f)));
        }
    }
    c.EndInkArea();

    c.Line(kPad, m.dividerY, kW - kPad, m.dividerY, t.divider);
    c.Text(Tr(L"Recent calls"), D2D1::RectF(kPad, m.sectionY, kW - kPad, m.sectionY + kSectionH), design::kTypeFootnote, t.subtext);

    float ry = m.rowsY;
    if (showRows) {
        for (size_t i = 0; i < rowCount; ++i) {
            const QuotaLogEntry& e = usage_.recent[i];
            const std::wstring model = e.model.empty() ? std::wstring(L"-") : e.model;
            const std::wstring total = TokensText(static_cast<long long>(e.promptTokens) + e.completionTokens);
            c.Text(model, D2D1::RectF(kPad, ry, kW - kPad - 64, ry + 20), design::kTypeBody, t.text);
            c.Text(total, D2D1::RectF(kW - kPad - 64, ry, kW - kPad, ry + 20), design::kTypeBody, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 2);
            std::wstring info = ClockHM(e.createdAt) + L" · ↑" + TokensText(e.promptTokens) + L" ↓" + TokensText(e.completionTokens);
            if (e.cachedTokens > 0)
                info += L" · " + std::wstring(Tr(L"Cached")) + L" " + TokensText(e.cachedTokens);
            if (e.useTimeSec > 0)
                info += L" · " + std::to_wstring(e.useTimeSec) + L"s";
            constexpr float kCrW = 78;
            c.Text(info, D2D1::RectF(kPad, ry + 18, kW - kPad - kCrW, ry + 34), design::kTypeCaption, t.faint);
            c.Text(CrText(e.quota), D2D1::RectF(kW - kPad - kCrW, ry + 18, kW - kPad, ry + 34), design::kTypeCaption, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 2);
            ry += kRowH;
        }
    } else {
        const std::wstring note = loading || (syncing_ && !usage_.recentOk)  ? Tr(L"Loading…") :
                                  failed || (haveUsage_ && !usage_.recentOk) ? Tr(L"Failed to load") :
                                                                               Tr(L"No recent calls");
        c.Text(note, D2D1::RectF(kPad, m.rowsY + 2, kW - kPad, m.rowsY + kNoteH), design::kTypeBody, t.subtext);
    }
}

bool QuotaCard::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    (void)result;
    switch (m) {
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && surface_.Visible())
            Close();
        return false;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE && surface_.Visible()) {
            Close();
            return true;
        }
        return false;
    case WM_TIMER:
        if (w != kRefreshTimer)
            return false;
        if (surface_.Visible()) {
            EnsureUsage();
            if (!syncing_)
                StartSync(GetTickCount64() - recentAt_ >= kRecentRefreshMs);
        }
        return true;
    case kMsgUsage: {
        auto usage = TakePosted<QuotaUsage>(l);
        const uint64_t tag = static_cast<uint64_t>(w);
        const bool finalMsg = (tag & kFinalBit) != 0;
        const uint64_t seq = tag & ~kFinalBit;
        if (seq != syncSeq_)
            return true;
        if (usage) {
            usage_ = std::move(*usage);
            haveUsage_ = true;
            usageAt_ = GetTickCount64();
            QuotaAlignUsage(usage_);
            if (usage_.recentOk)
                recentAt_ = usageAt_;
            if (usage_.updatedAt > 0)
                updated_ = ClockHMS(usage_.updatedAt);
        }
        if (finalMsg)
            syncing_ = false;
        if (surface_.Visible()) {
            Place();
            surface_.Invalidate();
        }
        return true;
    }
    default: return false;
    }
}

} // namespace atrium
