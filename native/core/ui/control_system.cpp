// The menu bar's system and battery pages, pages of the control centre. System: the processor, the
// graphics and the memory as rings to choose from, the chosen one's last minute, and the apps that take
// the most of it (a press goes to the app's window). Battery: its level and what is left, energy saver,
// and its health.
#include "ui/control_center.h"
#include "design_tokens.h"

#include "localization.h"
#include "shell/shell_launch.h"
#include "ui/control_layout.h"

#include <algorithm>
#include <cmath>

namespace atrium {

namespace {

using control::kPad;
using control::kRowH;
using control::kW;

constexpr float kRingR = 24, kIconPx = 24;
constexpr int kPoints = 60;

std::wstring Gigabytes(uint64_t bytes)
{
    wchar_t s[32];
    swprintf_s(s, L"%.1f GB", double(bytes) / (1024.0 * 1024 * 1024));
    return s;
}

std::wstring MemoryText(uint64_t bytes) { return bytes >= 1024ull * 1024 * 1024 ? Gigabytes(bytes) : std::to_wstring(bytes / (1024 * 1024)) + L" MB"; }

std::wstring Share(double percent)
{
    wchar_t s[16];
    swprintf_s(s, percent < 9.95 ? L"%.1f%%" : L"%.0f%%", percent);
    return s;
}

std::wstring Duration(int minutes) { return minutes >= 60 ? TrFormat(L"%d h %d min", minutes / 60, minutes % 60) : TrFormat(L"%d min", minutes); }

} // namespace

// ---- system ------------------------------------------------------------------------------------

void ControlCenter::AddSystemSample(int cpu, int gpu, int ram)
{
    system_.push_back({cpu, gpu, ram});
    if (system_.size() > size_t(kPoints))
        system_.pop_front();
    if (surface_.Visible() && page_ == Page::System)
        surface_.Invalidate();
}

void ControlCenter::OnAppUsage()
{
    usage_ = usageReader_->Latest();
    usageWindows_.clear();
    const auto windows = appWindows();
    for (const AppUsage& app : usage_.apps)
        for (DWORD pid : app.pids)
            if (const auto it = windows.find(pid); it != windows.end()) {
                usageWindows_.emplace(app.key, it->second);
                break;
            }
    if (surface_.Visible() && page_ == Page::System)
        surface_.Invalidate();
}

float ControlCenter::SystemHeight() const
{
    return kHeader + kSysTilesH + kSysGraphH + kSection + float(AppUsageReader::kTop) * kSysRowH + kFooter + design::kSpaceS;
}

void ControlCenter::PaintSystem(Canvas& c, const Theme& t, D2D1_RECT_F card)
{
    PaintHeader(c, t, card, Tr(L"System"), false, L"");
    float y = card.top + kHeader;
    const std::array<int, 3> now = system_.empty() ? std::array{0, -1, 0} : system_.back();
    std::vector<SystemMetric> metrics{SystemMetric::Cpu, SystemMetric::Memory};
    if (now[size_t(SystemMetric::Gpu)] >= 0)
        metrics.insert(metrics.begin() + 1, SystemMetric::Gpu);
    else if (metric_ == SystemMetric::Gpu)
        metric_ = SystemMetric::Cpu;

    const wchar_t* names[] = {L"CPU", L"GPU", Tr(L"Memory")};
    const float gap = design::kSpaceS, tileW = (kW - 2 * kPad - gap * float(metrics.size() - 1)) / float(metrics.size());
    const float tileR = std::max(design::kRadiusConcentricMin, std::min(radius_, design::kRadiusXl) - kPad);
    for (size_t i = 0; i < metrics.size(); ++i) {
        const size_t m = size_t(metrics[i]);
        const std::wstring id = L"metric:" + std::to_wstring(m);
        const float x = kPad + float(i) * (tileW + gap), cx = x + tileW / 2, cy = y + 8 + 10 + kRingR;
        const D2D1_RECT_F tile = D2D1::RectF(x, y + 8, x + tileW, y + kSysTilesH - 4);
        const bool chosen = metric_ == metrics[i];
        kit::State s = states_.Of(c, id, hover_ == id, pressed_ == id);
        c.Fill(tile, tileR, chosen ? t.card : kit::Plate(t, s));
        if (chosen)
            c.Stroke(D2D1::RectF(tile.left + 1, tile.top + 1, tile.right - 1, tile.bottom - 1), tileR - 1, t.accent, 2);
        const int pct = std::clamp(now[m], 0, 100);
        const D2D1_COLOR_F level = pct >= 90 ? kit::Red(t) : kit::Argb(pct >= 70 ? design::kColorOrange : design::kColorGreen);
        kit::Ring(c, t, D2D1::Point2F(cx, cy), kRingR, float(pct) / 100, level);
        c.Text(std::to_wstring(pct) + L"%", D2D1::RectF(cx - kRingR, cy - 10, cx + kRingR, cy + 10), design::kTypeFootnote, t.text,
               DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
        c.Text(names[m], D2D1::RectF(tile.left, cy + kRingR + 6, tile.right, tile.bottom - 4), design::kTypeBody, chosen ? t.text : t.subtext,
               DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
        hits_.push_back({tile, id});
    }
    y += kSysTilesH;
    PaintSystemGraph(c, t, y);
    y += kSysGraphH;
    PaintSystemApps(c, t, y);
    y += kSection + float(AppUsageReader::kTop) * kSysRowH;
    c.Line(kPad + 4, y + 2, kW - kPad - 4, y + 2, t.divider);
    Link(c, t, L"taskmanager", Tr(L"Open Task Manager"), kPad - 4, kW - kPad + 4, y, 0);
}

// What the chosen one is, and its last minute with the newest second at the right edge.
void ControlCenter::PaintSystemGraph(Canvas& c, const Theme& t, float y)
{
    std::wstring about = metric_ == SystemMetric::Cpu ? processor_ : usage_.graphics;
    if (MEMORYSTATUSEX ms{sizeof(ms)}; metric_ == SystemMetric::Memory && GlobalMemoryStatusEx(&ms))
        about = TrFormat(L"%s used of %s", Gigabytes(ms.ullTotalPhys - ms.ullAvailPhys).c_str(), Gigabytes(ms.ullTotalPhys).c_str());
    c.Text(about, D2D1::RectF(kPad + 2, y + 2, kW - kPad - 2, y + 20), design::kTypeFootnote, t.subtext);
    const float left = kPad + 2, right = kW - kPad - 2, top = y + 28, bottom = y + kSysGraphH - 8;
    c.Line(left, bottom, right, bottom, t.track);
    const float step = (right - left) / float(kPoints - 1), x0 = right - step * float(std::max<size_t>(system_.size(), 1) - 1);
    auto at = [&](size_t i) { return bottom - (bottom - top) * float(std::clamp(system_[i][size_t(metric_)], 0, 100)) / 100; };
    for (size_t i = 1; i < system_.size(); ++i)
        c.Capsule(x0 + step * float(i - 1), at(i - 1), x0 + step * float(i), at(i), t.accent, 1.6f);
    if (!system_.empty())
        c.Circle(right, at(system_.size() - 1), 1.8f, t.accent);
}

void ControlCenter::PaintSystemApps(Canvas& c, const Theme& t, float y)
{
    c.Line(kPad + 4, y + 2, kW - kPad - 4, y + 2, t.divider);
    kit::SectionHeader(c, t, D2D1::RectF(kPad, y + 8, kW - kPad, y + kSection), Tr(L"Using the most"));
    y += kSection;
    if (!usage_.read) {
        kit::ActivityLabel(c, t, D2D1::RectF(0, y, kW, y + kSysRowH), Tr(L"Reading…"), pageMs_);
        return;
    }
    auto value = [&](const AppUsage& a) { return metric_ == SystemMetric::Cpu ? a.cpu : metric_ == SystemMetric::Gpu ? a.gpu : double(a.memory); };
    std::vector<const AppUsage*> apps;
    for (const AppUsage& a : usage_.apps)
        if (value(a) >= 0.05)
            apps.push_back(&a);
    std::ranges::sort(apps, std::greater{}, [&](const AppUsage* a) { return value(*a); });
    apps.resize(std::min(apps.size(), AppUsageReader::kTop));
    if (apps.empty())
        kit::EmptyState(c, t, D2D1::RectF(0, y, kW, y + float(AppUsageReader::kTop) * kSysRowH), {std::nullopt, Tr(L"No app is using it now")});
    for (const AppUsage* a : apps) {
        const D2D1_RECT_F row = D2D1::RectF(kPad - 4, y + 2, kW - kPad + 4, y + kSysRowH - 2);
        const std::wstring id = L"use:" + a->key;
        const bool opens = usageWindows_.contains(a->key);
        const kit::RowParts parts = kit::Row(c, t, row, (row.bottom - row.top) / 2, {}, opens ? states_.Of(c, id, hover_ == id, pressed_ == id) : kit::State{});
        const float cx = (parts.lead.left + parts.lead.right) / 2, cy = (row.top + row.bottom) / 2;
        const D2D1_RECT_F icon = D2D1::RectF(cx - kIconPx / 2, cy - kIconPx / 2, cx + kIconPx / 2, cy + kIconPx / 2);
        if (a->icon.Empty())
            c.Icon(Icon::AppWindow, icon, kIconSm, t.text);
        else
            c.Image(L"use:" + std::to_wstring(audioIconGen_) + a->key + L"|" + std::to_wstring(a->icon.width), a->icon, icon, 1);
        c.Text(a->name, D2D1::RectF(parts.lead.right + design::kControlRowTextGap, row.top, parts.trailRight - 72, row.bottom), design::kTypeBody, t.text);
        c.Text(metric_ == SystemMetric::Memory ? MemoryText(a->memory) : Share(value(*a)),
               D2D1::RectF(parts.trailRight - 70, row.top, parts.trailRight, row.bottom), design::kTypeFootnote, t.subtext, DWRITE_FONT_WEIGHT_SEMI_BOLD, 2);
        if (opens)
            hits_.push_back({row, id});
        y += kSysRowH;
    }
}

bool ControlCenter::ActivateSystem(const std::wstring& id)
{
    if (id.starts_with(L"metric:")) {
        metric_ = SystemMetric(id[7] - L'0');
        surface_.Invalidate();
        return true;
    }
    if (id.starts_with(L"use:")) {
        if (auto it = usageWindows_.find(id.substr(4)); it != usageWindows_.end()) {
            const std::wstring key = it->second;
            Close();
            showApp(key);
        }
        return true;
    }
    if (id == L"taskmanager") {
        Close();
        LaunchRequest req;
        req.target = L"taskmgr.exe";
        req.kind = LaunchTargetKind::Executable;
        ShellLaunchAsync(std::move(req));
        return true;
    }
    return false;
}

// ---- battery -----------------------------------------------------------------------------------

void ControlCenter::ReadBattery()
{
    slowWorker_.Post(L"battery", [this] {
        auto read = ReadBatteryInfo();
        PostResult(WM_CC_BATTERY, [&] { batterySlot_ = read; });
    });
}

void ControlCenter::OnBattery()
{
    if (auto read = TakeResult(batterySlot_))
        battery_ = *read;
    surface_.Invalidate();
}

// Not there on a device without it (its reading came back empty).
bool ControlCenter::SaverShown() const
{
    const auto it = moduleOn_.find(L"energysaver");
    return it == moduleOn_.end() || it->second.has_value();
}

float ControlCenter::BatteryHeight() const
{
    return kHeader + kNowH + (SaverShown() ? kRowH + design::kSpaceS : 0) + (battery_.health >= 0 ? kRowH : 0) + kFooter + design::kSpaceS;
}

void ControlCenter::PaintBattery(Canvas& c, const Theme& t, D2D1_RECT_F card)
{
    PaintHeader(c, t, card, Tr(L"Battery"), false, L"");
    float y = card.top + kHeader;
    auto divide = [&] { c.Line(kPad + 4, y + 2, kW - kPad - 4, y + 2, t.divider); };
    PaintBatteryNow(c, t, y);
    y += kNowH;
    if (SaverShown()) {
        divide();
        const std::wstring id = L"mod:energysaver";
        const auto it = moduleOn_.find(L"energysaver");
        const bool on = it != moduleOn_.end() && it->second.value_or(false);
        const D2D1_RECT_F row = D2D1::RectF(kPad - 4, y + 6, kW - kPad + 4, y + 6 + kRowH - 4);
        const kit::State s = states_.Of(c, id, hover_ == id, pressed_ == id);
        const kit::RowParts parts = kit::Row(c, t, row, (row.bottom - row.top) / 2, {Icon::Leaf, Tr(L"Energy saver"), {}}, s);
        kit::Switch(c, t, D2D1::Point2F(parts.trailRight - design::kControlSwitchWidth, (row.top + row.bottom - design::kControlSwitchHeight) / 2),
                    states_.Toggle(c, id + L"#on", on), s);
        hits_.push_back({row, id});
        y += kRowH + design::kSpaceS;
    }
    if (battery_.health >= 0) {
        divide();
        const float mid = kW / 2;
        auto fact = [&](float left, float right, const wchar_t* name, const std::wstring& value) {
            c.Text(name, D2D1::RectF(left, y + 4, right, y + kRowH), design::kTypeBody, t.subtext);
            c.Text(value, D2D1::RectF(left, y + 4, right, y + kRowH), design::kTypeBody, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 2);
        };
        const bool counted = battery_.cycles > 0;
        fact(kPad + 4, counted ? mid - 12 : kW - kPad - 4, Tr(L"Battery health"), std::to_wstring(battery_.health) + L"%");
        if (counted)
            fact(mid + 12, kW - kPad - 4, Tr(L"Charge cycles"), std::to_wstring(battery_.cycles));
        y += kRowH;
    }
    divide();
    Link(c, t, L"battery", Tr(L"Battery settings"), kPad - 4, kW - kPad + 4, y, 0);
}

// Its ring and level, how long it lasts or takes to fill, and the power going out or in.
void ControlCenter::PaintBatteryNow(Canvas& c, const Theme& t, float y)
{
    const int pct = std::clamp(status_.batteryPercent, 0, 100);
    const bool filling = status_.charging && battery_.watts10 > 0;
    const float r = 28, cx = kPad + 4 + r, cy = y + kNowH / 2, left = cx + r + design::kSpaceL;
    kit::Ring(c, t, D2D1::Point2F(cx, cy), r, float(pct) / 100, status_.charging ? kit::Argb(design::kColorGreen) : pct <= 20 ? kit::Red(t) : t.text);
    if (status_.charging)
        c.Icon(Icon::Bolt, D2D1::RectF(cx - 12, cy - 12, cx + 12, cy + 12), kIconSm, t.text);
    else
        c.Battery(
            D2D1::RectF(cx - design::kIconWideWidth / 2, cy - design::kIconWideHeight / 2, cx + design::kIconWideWidth / 2, cy + design::kIconWideHeight / 2),
            pct, false, t.text);
    const std::wstring state = !status_.charging ?
                                   (status_.batteryMinutes >= 0 ? TrFormat(L"%s left", Duration(status_.batteryMinutes).c_str()) : Tr(L"On battery")) :
                               pct >= 100                  ? std::wstring(Tr(L"Fully charged")) :
                               !filling                    ? std::wstring(Tr(L"Plugged in, not charging")) :
                               battery_.minutesToFull >= 0 ? TrFormat(L"Full in %s", Duration(battery_.minutesToFull).c_str()) :
                                                             std::wstring(Tr(L"Charging"));
    c.Text(std::to_wstring(pct) + L"%", D2D1::RectF(left, cy - 27, kW - kPad, cy + 1), design::kTypeTitle, t.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    c.Text(state, D2D1::RectF(left, cy + 3, kW - kPad, cy + 21), design::kTypeBody, t.subtext);
    if (battery_.watts10 != 0) {
        wchar_t watts[24];
        swprintf_s(watts, L"%.1f W", std::abs(battery_.watts10) / 10.0);
        c.Text(TrFormat(battery_.watts10 > 0 ? L"Charging at %s" : L"Using %s", watts), D2D1::RectF(kW / 2, cy - 23, kW - kPad - 4, cy - 3),
               design::kTypeFootnote, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 2);
    }
}

} // namespace atrium
