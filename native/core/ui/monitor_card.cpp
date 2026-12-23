#include "ui/monitor_card.h"

#include "localization.h"
#include "ui/kit.h"

#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <string>
#include <vector>

namespace atrium {

namespace {

constexpr float kW = design::kPopupWidth;
constexpr float kPad = design::kPopupPadContent;
constexpr float kTitleH = 20;
constexpr float kTabsY = kPad + kTitleH + 6;
constexpr float kTabH = 26, kTabGap = 4, kTabRadius = 8;
constexpr float kBodyY = kTabsY + kTabH + 12;
constexpr float kEmptyH = 150;
constexpr float kNetTileH = 82, kNetTileGap = 8;
constexpr float kNetChartH = 150, kNetChartGap = 12, kPlotPad = 10;
constexpr float kSysHeaderH = 18, kSysChartH = 74, kSysGap = 12, kSysPlotPad = 8;
constexpr float kAxisGap = 4, kAxisH = 16;

constexpr MonitorRange kRanges[4] = {MonitorRange::OneMinute, MonitorRange::TenMinutes, MonitorRange::ThirtyMinutes, MonitorRange::OneHour};
constexpr const wchar_t* kRangeLabels[4] = {L"1m", L"10m", L"30m", L"1h"};

long long NowSeconds() { return static_cast<long long>(std::time(nullptr)); }

std::wstring RateText(double bps)
{
    wchar_t b[24] = {};
    const double v = std::max(0.0, bps);
    if (v < 1024.0)
        swprintf_s(b, L"%d B/s", int(std::lround(v)));
    else if (v < 1024.0 * 1024.0)
        swprintf_s(b, L"%.1f KB/s", v / 1024.0);
    else if (v < 1024.0 * 1024.0 * 1024.0)
        swprintf_s(b, L"%.1f MB/s", v / (1024.0 * 1024.0));
    else
        swprintf_s(b, L"%.1f GB/s", v / (1024.0 * 1024.0 * 1024.0));
    return b;
}

std::wstring PercentText(double percent)
{
    if (percent < 0)
        return L"--";
    return std::to_wstring(std::clamp(int(std::lround(percent)), 0, 100)) + L"%";
}

double NiceTop(double peak)
{
    if (peak <= 16384.0)
        return 16384.0;
    const double e = std::pow(10.0, std::floor(std::log10(peak)));
    const double m = peak / e;
    return (m <= 1.0 ? 1.0 : m <= 2.0 ? 2.0 : m <= 5.0 ? 5.0 : 10.0) * e;
}

std::wstring TimeLabel(long long unixSeconds, bool withDate)
{
    const std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t b[32] = {};
    if (withDate)
        swprintf_s(b, L"%02d-%02d %02d:%02d", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    else
        swprintf_s(b, L"%02d:%02d", tm.tm_hour, tm.tm_min);
    return b;
}

void PaintAxis(Canvas& c, const Theme& t, long long start, long long end, float y, bool startWithDate)
{
    c.Text(TimeLabel(start, startWithDate), D2D1::RectF(kPad, y, kPad + 140, y + kAxisH), design::kTypeCaption, t.faint);
    c.Text(TimeLabel(end, false), D2D1::RectF(kW - kPad - 80, y, kW - kPad, y + kAxisH), design::kTypeCaption, t.faint, DWRITE_FONT_WEIGHT_NORMAL, 2);
}

} // namespace

MonitorCard::MonitorCard(HINSTANCE instance, const MonitorHistory* history) : surface_(instance, L"Atrium Monitor", true), history_(history)
{
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
}

MonitorCard::~MonitorCard() = default;

void MonitorCard::Open(Mode mode, RECT anchor, RECT bar)
{
    mode_ = mode;
    anchor_ = anchor;
    bar_ = bar;
    hoverTab_ = pressedTab_ = -1;
    Place();
    surface_.Invalidate();
}

void MonitorCard::Close()
{
    if (!surface_.Visible())
        return;
    surface_.Hide();
    lastClosed_ = GetTickCount64();
}

void MonitorCard::OnSample(Mode mode)
{
    if (!surface_.Visible() || mode != mode_)
        return;
    const float h = Height();
    if (std::fabs(h - placedHeight_) > 0.5f)
        Place();
    surface_.Invalidate();
}

D2D1_RECT_F MonitorCard::TabRect(int index) const
{
    const float w = (kW - 2 * kPad - 3 * kTabGap) / 4;
    const float x = kPad + float(index) * (w + kTabGap);
    return D2D1::RectF(x, kTabsY, x + w, kTabsY + kTabH);
}

int MonitorCard::TabAt(float x, float y) const
{
    if (y < kTabsY || y >= kTabsY + kTabH)
        return -1;
    for (int i = 0; i < 4; ++i) {
        const D2D1_RECT_F r = TabRect(i);
        if (x >= r.left && x < r.right)
            return i;
    }
    return -1;
}

float MonitorCard::Height() const
{
    if (!history_)
        return kBodyY + kEmptyH + kPad;
    const long long now = NowSeconds();
    if (mode_ == Mode::Network) {
        if (!history_->NetworkSummary(range_, now).any)
            return kBodyY + kEmptyH + kPad;
        return kBodyY + kNetTileH + kNetChartGap + kNetChartH + kAxisGap + kAxisH + kPad;
    }
    const SystemHistorySummary summary = history_->SystemSummary(range_, now);
    if (!summary.any)
        return kBodyY + kEmptyH + kPad;
    const int rows = 2 + (summary.gpuAny ? 1 : 0);
    const float body = float(rows) * (kSysHeaderH + kSysChartH) + float(rows - 1) * kSysGap;
    return kBodyY + body + kAxisGap + kAxisH + kPad;
}

D2D1_SIZE_F MonitorCard::Size() const { return D2D1::SizeF(kW, Height()); }

void MonitorCard::Place()
{
    placedHeight_ = Height();
    const RECT r = PopupRect(bar_, D2D1::SizeF(kW, placedHeight_), PopupAlign::Right, anchor_);
    if (surface_.Visible())
        surface_.Move(r);
    else
        surface_.Show(r, true, PopupOrigin(bar_, r, anchor_));
}

void MonitorCard::PaintHeader(Canvas& c, const Theme& t)
{
    c.Text(mode_ == Mode::Network ? Tr(L"Network") : Tr(L"System"), D2D1::RectF(kPad, kPad, kW - kPad, kPad + kTitleH), design::kTypeHeadline, t.text,
           DWRITE_FONT_WEIGHT_SEMI_BOLD);
    for (int i = 0; i < 4; ++i) {
        const D2D1_RECT_F r = TabRect(i);
        const bool selected = range_ == kRanges[i];
        if (selected)
            c.Fill(r, kTabRadius, pressedTab_ == i ? t.press : t.card);
        else if (hoverTab_ == i)
            c.Fill(r, kTabRadius, pressedTab_ == i ? t.press : t.hover);
        c.Text(Tr(kRangeLabels[i]), r, design::kTypeCaption, selected ? t.text : t.subtext, selected ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
               1);
    }
}

void MonitorCard::PaintEmpty(Canvas& c, const Theme& t)
{
    const D2D1_RECT_F panel = D2D1::RectF(kPad, kBodyY, kW - kPad, kBodyY + kEmptyH);
    c.Fill(panel, design::kRadiusM, t.card);
    c.Text(Tr(L"Collecting history…"), panel, design::kTypeFootnote, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 1);
}

void MonitorCard::PaintNetwork(Canvas& c, const Theme& t)
{
    const long long now = NowSeconds();
    const NetworkHistorySummary summary = history_->NetworkSummary(range_, now);
    const NetworkHistorySeries series = history_->NetworkSeries(range_, now);
    const D2D1_COLOR_F downInk = kit::Argb(design::kColorAccent);
    const D2D1_COLOR_F upInk = kit::Argb(design::kColorOrange);
    const float tileW = (kW - 2 * kPad - kNetTileGap) / 2;
    auto tile = [&](float x, const wchar_t* label, bool down, double current, double avg, double peak) {
        const D2D1_RECT_F r = D2D1::RectF(x, kBodyY, x + tileW, kBodyY + kNetTileH);
        c.Fill(r, design::kRadiusM, t.card);
        const float left = x + 10, right = x + tileW - 10;
        c.Text(label, D2D1::RectF(left, kBodyY + 5, right, kBodyY + 21), design::kTypeCaption, t.subtext);
        const D2D1_COLOR_F ink = down ? downInk : upInk;
        const float arrowW = Canvas::ArrowWidth(design::kTypeHeadline);
        c.Arrow(left + arrowW / 2, kBodyY + 32, design::kTypeHeadline, down, ink);
        c.Text(RateText(current), D2D1::RectF(left + arrowW + 5, kBodyY + 21, right, kBodyY + 44), design::kTypeHeadline, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        c.Text(std::wstring(Tr(L"Avg")) + L" " + RateText(avg), D2D1::RectF(left, kBodyY + 45, right, kBodyY + 61), design::kTypeCaption, t.faint);
        c.Text(std::wstring(Tr(L"Peak")) + L" " + RateText(peak), D2D1::RectF(left, kBodyY + 61, right, kBodyY + 77), design::kTypeCaption, t.faint);
    };
    tile(kPad, Tr(L"Received"), true, summary.downNow, summary.downAvg, summary.downPeak);
    tile(kPad + tileW + kNetTileGap, Tr(L"Sent"), false, summary.upNow, summary.upAvg, summary.upPeak);

    const float chartY = kBodyY + kNetTileH + kNetChartGap;
    c.Fill(D2D1::RectF(kPad, chartY, kW - kPad, chartY + kNetChartH), design::kRadiusM, t.card);
    const float left = kPad + kPlotPad, right = kW - kPad - kPlotPad, top = chartY + kPlotPad, bottom = chartY + kNetChartH - kPlotPad;
    for (float k : {0.f, 0.5f, 1.f}) {
        const float gy = top + (bottom - top) * k;
        c.Line(left, gy, right, gy, t.divider);
    }
    double peak = 0;
    for (const NetworkHistoryPoint& p : series.points)
        if (p.valid)
            peak = std::max({peak, p.down, p.up});
    const double scale = NiceTop(peak);
    const double span = double(std::max<long long>(1, series.end - series.start));
    auto plot = [&](auto valueOf, D2D1_COLOR_F ink) {
        float prevX = 0, prevY = 0, lastX = 0, lastY = 0;
        bool prev = false, any = false;
        for (const NetworkHistoryPoint& p : series.points) {
            if (!p.valid) {
                prev = false;
                continue;
            }
            const float x = left + (right - left) * std::clamp(float(double(p.time - series.start) / span), 0.f, 1.f);
            const float y = bottom - (bottom - top) * std::clamp(float(valueOf(p) / scale), 0.f, 1.f);
            if (prev)
                c.Capsule(prevX, prevY, x, y, ink, 1.6f);
            prevX = x;
            prevY = y;
            prev = true;
            any = true;
            lastX = x;
            lastY = y;
        }
        if (any)
            c.Circle(lastX, lastY, 2.0f, ink);
    };
    plot([](const NetworkHistoryPoint& p) { return p.down; }, downInk);
    plot([](const NetworkHistoryPoint& p) { return p.up; }, upInk);
    PaintAxis(c, t, series.start, series.end, chartY + kNetChartH + kAxisGap, range_ == MonitorRange::OneHour);
}

void MonitorCard::PaintSystem(Canvas& c, const Theme& t)
{
    const long long now = NowSeconds();
    const SystemHistorySummary summary = history_->SystemSummary(range_, now);
    const SystemHistorySeries series = history_->SystemSeries(range_, now);
    struct Metric {
        const wchar_t* name;
        D2D1_COLOR_F ink;
        double nowValue, avg, peak;
        int field;
    };
    std::vector<Metric> metrics;
    metrics.push_back({L"CPU", kit::Argb(design::kColorAccent), summary.cpuNow, summary.cpuAvg, summary.cpuPeak, 0});
    if (summary.gpuAny)
        metrics.push_back({L"GPU", kit::Argb(design::kColorOrange), summary.gpuNow, summary.gpuAvg, summary.gpuPeak, 1});
    metrics.push_back({L"RAM", kit::Argb(design::kColorGreen), summary.ramNow, summary.ramAvg, summary.ramPeak, 2});

    const double span = double(std::max<long long>(1, series.end - series.start));
    float y = kBodyY;
    for (size_t mi = 0; mi < metrics.size(); ++mi) {
        const Metric& m = metrics[mi];
        c.Circle(kPad + 4, y + kSysHeaderH / 2, 3.5f, m.ink);
        c.Text(m.name, D2D1::RectF(kPad + 13, y, kW - kPad, y + kSysHeaderH), design::kTypeBody, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        const std::wstring current = PercentText(m.nowValue);
        const float currentW = c.TextWidth(current, design::kTypeBody, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        c.Text(current, D2D1::RectF(kW - kPad - currentW - 2, y, kW - kPad, y + kSysHeaderH), design::kTypeBody, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 2);
        if (m.avg >= 0) {
            const std::wstring stats = std::wstring(Tr(L"Avg")) + L" " + PercentText(m.avg) + L" · " + Tr(L"Peak") + L" " + PercentText(m.peak);
            const float statsRight = kW - kPad - currentW - 10;
            if (statsRight > kPad + 60)
                c.Text(stats, D2D1::RectF(kPad + 60, y, statsRight, y + kSysHeaderH), design::kTypeCaption, t.faint, DWRITE_FONT_WEIGHT_NORMAL, 2);
        }
        const float chartY = y + kSysHeaderH;
        c.Fill(D2D1::RectF(kPad, chartY, kW - kPad, chartY + kSysChartH), design::kRadiusM, t.card);
        const float left = kPad + kSysPlotPad, right = kW - kPad - kSysPlotPad, top = chartY + kSysPlotPad, bottom = chartY + kSysChartH - kSysPlotPad;
        for (float k : {0.f, 0.5f, 1.f}) {
            const float gy = top + (bottom - top) * k;
            c.Line(left, gy, right, gy, t.divider);
        }
        auto valueOf = [&](const SystemHistoryPoint& p) { return m.field == 0 ? p.cpu : m.field == 1 ? p.gpu : p.ram; };
        float prevX = 0, prevY = 0, lastX = 0, lastY = 0;
        bool prev = false, any = false;
        for (const SystemHistoryPoint& p : series.points) {
            if (!p.valid) {
                prev = false;
                continue;
            }
            const double v = valueOf(p);
            if (std::isnan(v)) {
                prev = false;
                continue;
            }
            const float x = left + (right - left) * std::clamp(float(double(p.time - series.start) / span), 0.f, 1.f);
            const float py = bottom - (bottom - top) * std::clamp(float(v / 100.0), 0.f, 1.f);
            if (prev)
                c.Capsule(prevX, prevY, x, py, m.ink, 1.6f);
            prevX = x;
            prevY = py;
            prev = true;
            any = true;
            lastX = x;
            lastY = py;
        }
        if (any)
            c.Circle(lastX, lastY, 2.0f, m.ink);
        y += kSysHeaderH + kSysChartH;
        if (mi + 1 < metrics.size())
            y += kSysGap;
    }
    PaintAxis(c, t, series.start, series.end, y + kAxisGap, range_ == MonitorRange::OneHour);
}

void MonitorCard::Paint(Canvas& c)
{
    const Theme& t = c.theme;
    const D2D1_SIZE_F size = Size();
    if (c.panel)
        c.Fill(D2D1::RectF(0, 0, size.width, size.height), radius_, t.panel);
    PaintHeader(c, t);
    const bool any =
        history_ && (mode_ == Mode::Network ? history_->NetworkSummary(range_, NowSeconds()).any : history_->SystemSummary(range_, NowSeconds()).any);
    if (!any) {
        PaintEmpty(c, t);
        return;
    }
    if (mode_ == Mode::Network)
        PaintNetwork(c, t);
    else
        PaintSystem(c, t);
}

bool MonitorCard::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    (void)result;
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    const float scale = surface_.Scale();
    const float x = float(pt.x) / scale, y = float(pt.y) / scale;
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
    case WM_MOUSEMOVE: {
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
            tracking_ = TrackMouseEvent(&tme) != FALSE;
        }
        const int hover = TabAt(x, y);
        if (hover != hoverTab_) {
            hoverTab_ = hover;
            surface_.Invalidate();
        }
        return true;
    }
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (hoverTab_ != -1) {
            hoverTab_ = -1;
            surface_.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN: {
        const int hit = TabAt(x, y);
        if (hit >= 0) {
            pressedTab_ = hit;
            surface_.Invalidate();
            return true;
        }
        return false;
    }
    case WM_LBUTTONUP: {
        if (pressedTab_ < 0)
            return false;
        const int was = pressedTab_;
        pressedTab_ = -1;
        if (TabAt(x, y) == was) {
            range_ = kRanges[was];
            Place();
        }
        surface_.Invalidate();
        return true;
    }
    default: return false;
    }
}

} // namespace atrium
