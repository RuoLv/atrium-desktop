#include "ui/popup_theme.h"

#include "bar_edge.h"
#include "render/glass_panel.h"

#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace atrium {

namespace {

D2D1_COLOR_F Rgba(uint32_t rgb, float a) { return D2D1::ColorF(rgb, a); }

uint32_t g_tint = 0xFFFFFF;
double g_transparency = 0.95;

} // namespace

float PopupScale(RECT bar)
{
    HMONITOR mon = MonitorFromRect(&bar, MONITOR_DEFAULTTONEAREST);
    UINT dpi = 96, dpiY = 96;
    if (mon)
        GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpiY);
    return dpi ? float(dpi) / 96.f : 1.f;
}

RECT PopupRectIn(RECT bar, D2D1_SIZE_F sizeDip, PopupAlign align, RECT workArea, BarEdge edge, float scale, RECT anchor)
{
    const double s = (std::isfinite(scale) && scale > 0.f) ? double(scale) : 1.0;
    const auto px = [s](float dip, int lo) {
        if (!std::isfinite(dip) || dip <= 0.f)
            return lo;
        return std::max(lo, int(std::lround(std::min(double(dip) * s, 65536.0))));
    };
    const int w = px(sizeDip.width, 1);
    const int h = px(sizeDip.height, 1);
    const int gap = px(kPopupGapDip, 0);

    RECT wa = workArea;
    if (wa.right <= wa.left || wa.bottom <= wa.top)
        wa = RECT{0, 0, std::max(w + 2 * gap, 1), std::max(h + 2 * gap, 1)};

    const int64_t waW = int64_t(wa.right) - wa.left;
    const int64_t waH = int64_t(wa.bottom) - wa.top;
    const int padX = int(std::min<int64_t>(gap, std::max<int64_t>(0, (waW - 1) / 2)));
    const int padY = int(std::min<int64_t>(gap, std::max<int64_t>(0, (waH - 1) / 2)));
    const int minX = int(wa.left) + padX;
    const int maxX = int(wa.right) - padX;
    const int minY = int(wa.top) + padY;
    const int maxY = int(wa.bottom) - padY;

    auto clampSpan = [](int64_t start, int len, int lo, int hi) -> std::pair<int, int> {
        const int64_t a = std::max<int64_t>(lo, std::min<int64_t>(start, int64_t(hi) - len));
        const int64_t b = std::min<int64_t>(hi, a + len);
        return {int(a), int(b)};
    };

    if (Vertical(edge)) {
        int64_t top = int64_t(wa.top) + waH / 2 - h / 2;
        if (anchor.bottom > anchor.top)
            top = int64_t(anchor.top) + (int64_t(anchor.bottom) - anchor.top) / 2 - h / 2;
        else if (align == PopupAlign::Left)
            top = bar.top;
        else if (align == PopupAlign::Right)
            top = int64_t(bar.bottom) - h;
        const auto [t, b] = clampSpan(top, h, minY, maxY);
        if (edge == BarEdge::Left) {
            const int64_t left = std::max<int64_t>(minX, int64_t(bar.right) + gap);
            const auto [l, r] = left < maxX ? std::pair{int(left), int(std::min<int64_t>(maxX, left + w))} : clampSpan(int64_t(maxX) - w, w, minX, maxX);
            return RECT{l, t, r, b};
        }
        const int64_t right = std::min<int64_t>(maxX, int64_t(bar.left) - gap);
        const auto [l, r] = right > minX ? std::pair{int(std::max<int64_t>(minX, right - w)), int(right)} : clampSpan(minX, w, minX, maxX);
        return RECT{l, t, r, b};
    }

    int64_t left = int64_t(wa.left) + waW / 2 - w / 2;
    if (anchor.right > anchor.left)
        left = int64_t(anchor.left) + (int64_t(anchor.right) - anchor.left) / 2 - w / 2;
    else if (align == PopupAlign::Left)
        left = bar.left;
    else if (align == PopupAlign::Right)
        left = int64_t(bar.right) - w;
    const auto [l, r] = clampSpan(left, w, minX, maxX);
    if (edge == BarEdge::Top) {
        const int64_t top = std::max<int64_t>(minY, int64_t(bar.bottom) + gap);
        const auto [t, b] = top < maxY ? std::pair{int(top), int(std::min<int64_t>(maxY, top + h))} : clampSpan(int64_t(maxY) - h, h, minY, maxY);
        return RECT{l, t, r, b};
    }
    const int64_t bottom = std::min<int64_t>(maxY, int64_t(bar.top) - gap);
    const auto [t, b] = bottom > minY ? std::pair{int(std::max<int64_t>(minY, bottom - h)), int(bottom)} : clampSpan(minY, h, minY, maxY);
    return RECT{l, t, r, b};
}

RECT PopupRect(RECT bar, D2D1_SIZE_F sizeDip, PopupAlign align, RECT anchor)
{
    HMONITOR mon = MonitorFromRect(&bar, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        const RECT fallback{0, 0, std::max(1, GetSystemMetrics(SM_CXSCREEN)), std::max(1, GetSystemMetrics(SM_CYSCREEN))};
        return PopupRectIn(bar, sizeDip, align, fallback, EdgeInMonitor(bar, fallback), PopupScale(bar), anchor);
    }
    return PopupRectIn(bar, sizeDip, align, mi.rcWork, EdgeInMonitor(bar, mi.rcMonitor), PopupScale(bar), anchor);
}

POINT PopupAnchor(RECT bar, RECT rect)
{
    const LONG midX = rect.left + (rect.right - rect.left) / 2;
    const LONG midY = rect.top + (rect.bottom - rect.top) / 2;
    switch (EdgeOf(bar)) {
    case BarEdge::Top: return {midX, rect.bottom};
    case BarEdge::Left: return {rect.right, midY};
    case BarEdge::Right: return {rect.left, midY};
    default: return {midX, rect.top};
    }
}

POINT PopupOrigin(RECT bar, RECT popup, RECT anchor)
{
    const BarEdge edge = EdgeOf(bar);
    const POINT a = PopupAnchor(bar, anchor);
    if (Vertical(edge)) {
        const LONG y = anchor.bottom > anchor.top ? a.y : popup.top + (popup.bottom - popup.top) / 6;
        return {edge == BarEdge::Left ? popup.left : popup.right, y};
    }
    const LONG x = anchor.right > anchor.left ? a.x : popup.left + (popup.right - popup.left) / 6;
    return {x, edge == BarEdge::Top ? popup.top : popup.bottom};
}

FramePump& FramePump::Get()
{
    static FramePump pump;
    return pump;
}

FramePump::~FramePump() { Shutdown(); }

void FramePump::Want(HWND h)
{
    std::lock_guard g(mutex_);
    if (std::ranges::find(wanting_, h) == wanting_.end())
        wanting_.push_back(h);
    if (!thread_.joinable())
        thread_ = std::thread([this] { Run(); });
    cv_.notify_one();
}

void FramePump::Shutdown()
{
    {
        std::lock_guard g(mutex_);
        stop_ = true;
        wanting_.clear();
    }
    cv_.notify_one();
    if (thread_.joinable())
        thread_.join();
    std::lock_guard g(mutex_);
    stop_ = false;
}

void FramePump::Run()
{
    std::vector<HWND> due;
    for (;;) {
        {
            std::unique_lock g(mutex_);
            cv_.wait(g, [&] { return stop_ || !wanting_.empty(); });
            if (stop_)
                return;
        }
        const bool flushed = SUCCEEDED(DwmFlush());
        {
            std::unique_lock g(mutex_);
            if ((!flushed && cv_.wait_for(g, std::chrono::milliseconds(8), [&] { return stop_; })) || stop_)
                return;
            due.swap(wanting_);
        }
        for (HWND h : due)
            PostMessageW(h, WM_SURFACE_FRAME, 0, 0);
        due.clear();
    }
}

void Theme::SetGlass(uint32_t tint, double transparency)
{
    g_tint = tint;
    g_transparency = transparency;
}

Theme Theme::For(bool darkInk)
{
    // The bar's inks and washes (BarPainter::DrawContent).
    Theme t;
    t.light = darkInk;
    PanelTone tone = PanelToneFor(g_tint, g_transparency);
    t.panel = Rgba(tone.tint, 0.96f);
    const uint32_t wash = darkInk ? 0x000000 : 0xFFFFFF;
    const uint32_t textRgb = (darkInk ? design::kColorInk.light : design::kColorInk.dark) & 0x00FFFFFFu;
    const auto alpha = [darkInk](design::InkAlpha a) { return darkInk ? a.dark : a.light; };
    t.border = Rgba(wash, alpha(design::kInkBorder));
    t.text = Rgba(textRgb, alpha(design::kInkText));
    t.subtext = Rgba(textRgb, alpha(design::kInkSubtext));
    t.faint = Rgba(textRgb, alpha(design::kInkFaint));
    t.track = Rgba(textRgb, alpha(design::kInkTrack));
    t.hover = Rgba(wash, alpha(design::kInkHover));
    t.press = Rgba(wash, alpha(design::kInkPress));
    t.divider = Rgba(wash, alpha(design::kInkDivider));
    t.card = Rgba(wash, alpha(design::kInkCard));
    t.cardHot = Rgba(wash, alpha(design::kInkCardHot));
    t.halo = Rgba(darkInk ? 0xFFFFFF : 0x000000, alpha(design::kInkHalo));
    t.accent = Rgba(design::kColorAccent & 0x00FFFFFFu, 1);
    t.accentText = Rgba(design::kColorInk.dark & 0x00FFFFFFu, 1);
    return t;
}

Theme Theme::Mix(float darkInk)
{
    if (darkInk <= 0.001f || darkInk >= 0.999f)
        return For(darkInk >= 0.5f);
    Theme a = For(false), b = For(true), t = b;
    auto mix = [&](D2D1_COLOR_F Theme::* c) {
        const D2D1_COLOR_F &x = a.*c, &y = b.*c;
        t.*c = D2D1::ColorF(x.r + (y.r - x.r) * darkInk, x.g + (y.g - x.g) * darkInk, x.b + (y.b - x.b) * darkInk, x.a + (y.a - x.a) * darkInk);
    };
    for (auto c : {&Theme::border, &Theme::text, &Theme::subtext, &Theme::faint, &Theme::track, &Theme::hover, &Theme::press, &Theme::divider, &Theme::card,
                   &Theme::cardHot, &Theme::halo})
        mix(c);
    t.light = darkInk >= 0.5f;
    return t;
}

Theme Theme::Panel()
{
    Theme t = For(PanelToneFor(g_tint, g_transparency).light);
    t.halo = D2D1::ColorF(0, 0, 0, 0); // an opaque panel needs none
    return t;
}

} // namespace atrium
