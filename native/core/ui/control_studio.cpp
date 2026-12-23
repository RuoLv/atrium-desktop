// The control centre's studio effects page, after Windows' own: a row with a switch for each effect the
// camera has, the kinds of one that is on under it, and Windows' settings of that camera.
#include "ui/control_center.h"
#include "design_tokens.h"

#include "localization.h"
#include "ui/control_layout.h"

#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <utility>

namespace atrium {

namespace {

using control::kPad;
using control::kRowH;
using control::kW;

constexpr float kKindH = design::kRowS;

} // namespace

std::vector<ControlCenter::StudioRow> ControlCenter::StudioRows() const
{
    std::vector<StudioRow> rows;
    auto add = [&](StudioEffect effect, const wchar_t* title, Icon icon, std::vector<std::pair<uint64_t, const wchar_t*>> kinds) {
        const size_t i = size_t(effect);
        if (!studio_.can[i])
            return;
        const uint64_t now = studio_.flags[i];
        rows.push_back({effect, title, icon, 0, now != 0});
        std::erase_if(kinds, [&](const auto& kind) { return (kind.first & studio_.can[i]) != kind.first; });
        if (now && kinds.size() > 1)
            for (const auto& [flags, name] : kinds)
                rows.push_back({effect, name, std::nullopt, flags, now == flags});
    };
    add(StudioEffect::Framing, L"Automatic framing", Icon::UserScan, {});
    add(StudioEffect::EyeContact, L"Eye contact", Icon::Eye, {{kStudioOn, L"Standard"}, {kStudioTeleprompter, L"Teleprompter"}});
    add(StudioEffect::Background, L"Background effects", Icon::Background, {{kStudioOn, L"Standard blur"}, {kStudioPortrait, L"Portrait blur"}});
    return rows;
}

float ControlCenter::StudioHeight() const
{
    float rows = 0;
    for (const StudioRow& row : StudioRows())
        rows += row.icon ? kRowH : kKindH;
    return kHeader + 2 * design::kSpaceXs + std::max(rows, kRowH) + kFooter + design::kSpaceS;
}

void ControlCenter::PaintStudio(Canvas& c, const Theme& t, D2D1_RECT_F card)
{
    PaintHeader(c, t, card, Tr(L"Studio effects"), false, L"");
    float y = card.top + kHeader + design::kSpaceXs;
    if (!studioRead_) {
        kit::ActivityLabel(c, t, D2D1::RectF(0, y, kW, y + kRowH), Tr(L"Reading…"), pageMs_);
        y += kRowH;
    }
    for (const StudioRow& item : StudioRows()) {
        const float h = item.icon ? kRowH : kKindH;
        const D2D1_RECT_F row = D2D1::RectF(kPad - 4, y + 2, kW - kPad + 4, y + h - 2);
        const std::wstring effect = L"studio:" + std::to_wstring(int(item.effect)), id = item.icon ? effect : effect + L":" + std::to_wstring(item.flags);
        kit::State s = states_.Of(c, id, hover_ == id, pressed_ == id);
        s.selected = !item.icon && item.on;
        const kit::RowParts parts = kit::Row(c, t, row, (row.bottom - row.top) / 2, {item.icon, Tr(item.title), {}}, s);
        if (item.icon)
            kit::Switch(c, t, D2D1::Point2F(parts.trailRight - design::kControlSwitchWidth, (row.top + row.bottom - design::kControlSwitchHeight) / 2),
                        states_.Toggle(c, id + L"#on", item.on), s);
        else if (item.on)
            c.Icon(Icon::Check, D2D1::RectF(parts.trailRight - 22, row.top, parts.trailRight + 2, row.bottom), kIconSm, t.accentText);
        hits_.push_back({row, id});
        y += h;
    }
    y += design::kSpaceXs;
    c.Line(kPad + 4, y + 2, kW - kPad - 4, y + 2, t.divider);
    Link(c, t, L"camerasettings", Tr(L"More camera settings"), kPad - 4, kW - kPad + 4, y, 0);
}

void ControlCenter::ReadStudio()
{
    slowWorker_.Post(L"studio", [this] {
        auto read = ReadStudioEffects();
        PostResult(WM_CC_STUDIO, [&] { studioSlot_ = std::move(read); });
    });
}

void ControlCenter::OnStudio()
{
    if (auto read = TakeResult(studioSlot_)) {
        studioRead_ = true;
        ShowStudio(std::move(*read));
    }
}

void ControlCenter::ShowStudio(StudioState state)
{
    studio_ = std::move(state);
    for (size_t i = 0; i < kStudioEffects; ++i)
        if (studio_.flags[i])
            studioKind_[i] = studio_.flags[i];
    std::optional<bool>& module = moduleOn_[L"studio"];
    module.reset();
    if (!studio_.camera.empty())
        module = std::ranges::any_of(studio_.flags, [](uint64_t flags) { return flags != 0; });
    if (surface_.Visible())
        surface_.Invalidate();
}

bool ControlCenter::ActivateStudio(const std::wstring& id)
{
    if (id == L"camerasettings") {
        Close();
        OpenUri((L"ms-settings:camera?cameraId=" + winrt::Windows::Foundation::Uri::EscapeComponent(studio_.camera)).c_str());
        return true;
    }
    if (!id.starts_with(L"studio:"))
        return false;
    // "studio:<effect>" switches it, "studio:<effect>:<flags>" picks its kind.
    const size_t i = size_t(id[7] - L'0');
    StudioState next = studio_;
    next.flags[i] = id.size() > 9 ? std::stoull(id.substr(9)) : next.flags[i] ? 0 : studioKind_[i];
    slowWorker_.Post({}, [this, camera = next.camera, effect = StudioEffect(i), flags = next.flags[i]] {
        SetStudioEffect(camera, effect, flags);
        auto read = ReadStudioEffects();
        PostResult(WM_CC_STUDIO, [&] { studioSlot_ = std::move(read); });
    });
    ShowStudio(std::move(next)); // shown at once; the reading after it is saved confirms it
    return true;
}

} // namespace atrium
