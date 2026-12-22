// Spotlight field, scope buttons, results and footer.
#include "ui/spotlight.h"
#include "localization.h"

#include <algorithm>
#include <cmath>

namespace atrium {

void Spotlight::PaintScopes(Canvas& c, const Theme& t)
{
    const Scope scope = results_.GetScope();
    for (int i = 0; i < 3; ++i) {
        kit::State s = states_.Of(c, L"scope:" + std::to_wstring(i), i == scopeHover_);
        s.selected = int(scope) == i + 1;
        kit::Chip(c, t, ScopeButton(i), L"", kScopeIcons[size_t(i)], s);
    }
}

void Spotlight::PaintSources(Canvas& c, const Theme& t)
{
    const std::array<std::wstring, 3> labels{Tr(L"All"), L"Windows", L"WSL"};
    const Source active = results_.EffectiveSource();
    float x = spotlight::kRowInset + 12.f;
    const float y = spotlight::kFieldH;
    for (int i = 0; i < 3; ++i) {
        const float w = kit::ChipWidth(c, labels[size_t(i)], std::nullopt, true);
        const D2D1_RECT_F r = D2D1::RectF(x, y, x + w, y + spotlight::kFilterChipH);
        sourceRects_[size_t(i)] = r;
        kit::State s = states_.Of(c, L"source:" + std::to_wstring(i), i == sourceHover_);
        s.selected = int(active) == i;
        kit::Chip(c, t, r, labels[size_t(i)], std::nullopt, s);
        x += w + design::kSpaceXs;
    }
}

// ---- Painting ----

void Spotlight::Paint(Canvas& c)
{
    const Theme& t = c.theme;
    const float dt = float(std::clamp(c.now - lastPaint_, 0.0, 100.0));
    lastPaint_ = c.now;
    // The glass follows the results down and back up, quickly.
    const float target = content_.targetH;
    shownH_ = motion::Approach(shownH_, target, dt, 70);
    if (std::abs(shownH_ - target) < 0.5f)
        shownH_ = target;
    else
        c.Continue();
    const float maxS = content_.maxScroll;
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, maxS);
    if (!scrollDragging_ && std::abs(scroll_ - scrollTarget_) > 0.25f) {
        scroll_ = motion::Approach(scroll_, scrollTarget_, dt, 45.f);
        if (std::abs(scroll_ - scrollTarget_) <= 0.25f)
            scroll_ = scrollTarget_;
        else
            c.Continue();
    } else {
        scroll_ = std::clamp(scrollDragging_ ? scroll_ : scrollTarget_, 0.f, maxS);
    }
    Publish();
    if (c.panel)
        c.Fill(D2D1::RectF(0, 0, w_, shownH_), std::max(radius_, design::kRadiusXl), t.panel);
    visibleIcons_.clear();
    PaintField(c, t);
    if (FilterShown() && shownH_ > spotlight::kFieldH + 1) {
        c.Clip(D2D1::RectF(0, spotlight::kFieldH, w_, shownH_));
        PaintSources(c, t);
        c.Unclip();
    }
    const float listClipTop = spotlight::kFieldH + content_.filterH;
    if (!results_.Rows().empty() && shownH_ > listClipTop + 1) {
        const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
        c.Clip(D2D1::RectF(0, listClipTop, w_, frame.footerTop));
        c.Line(16, listClipTop, w_ - 16, listClipTop, t.divider, 1);
        PaintRows(c, t, frame);
        PaintScrollbar(c, t);
        c.Unclip();
        if (content_.footer && shownH_ > listClipTop + spotlight::kFooterH + 1)
            PaintFooter(c, t, frame);
    }
    catalog_.SetVisibleIcons(VisibleIconsOwner::Spotlight, visibleIcons_);
}

void Spotlight::PaintField(Canvas& c, const Theme& t)
{
    PaintScopes(c, t);
    field_.Paint(c, t, D2D1::RectF(0, 0, ScopeButton(0).left, spotlight::kFieldH));
}

void Spotlight::PaintHeaderRow(Canvas& c, const Theme& t, size_t index, const Row& row, float y, float plateR)
{
    float titleRight = plateR - 8.f;
    if (!row.actionText.empty() && row.section != 0) {
        const float tw = c.TextWidth(row.actionText, design::kTypeFootnote);
        const float pillRight = plateR - 2.f;
        const float pillLeft = std::max(spotlight::kRowInset + 110.f, pillRight - tw - 14.f);
        D2D1_RECT_F& actionRect = headerActionRects_[index];
        actionRect = D2D1::RectF(pillLeft, y + 4, pillRight, y + spotlight::kHeaderH - 1);
        titleRight = pillLeft - 8.f;
        const kit::State s = states_.Of(c, L"hdr:" + std::to_wstring(index), int(index) == headerActionHover_);
        if (s.hover > 0.001f)
            c.Fill(actionRect, (actionRect.bottom - actionRect.top) / 2, kit::Plate(t, s));
        c.Text(row.actionText, actionRect, design::kTypeFootnote, kit::Mix(t.subtext, t.text, s.hover), DWRITE_FONT_WEIGHT_NORMAL, 1);
    }
    kit::SectionHeader(c, t, D2D1::RectF(spotlight::kRowInset + 12, y + 6, titleRight, y + spotlight::kHeaderH), row.text);
}

void Spotlight::PaintResultRow(Canvas& c, const Theme& t, size_t index, float y, float plateR)
{
    const Result& r = results_.At(int(index));
    const D2D1_RECT_F plate = D2D1::RectF(spotlight::kRowInset, y + 1, plateR, y + spotlight::kRowH - 1);
    const bool picked = int(index) == results_.Selected();
    kit::State s = states_.Of(c, L"row:" + std::to_wstring(index), int(index) == hover_);
    s.selected = picked;
    const float rowR = std::max(std::max(radius_, design::kRadiusXl) - spotlight::kRowInset, design::kRadiusConcentricMin);
    kit::Row(c, t, plate, rowR, {}, s);
    const D2D1_COLOR_F ink = picked ? t.accentText : t.text;
    const D2D1_COLOR_F sub = picked ? kit::AccentSubtext(t) : t.subtext;
    const float iconL = spotlight::kRowInset + 12;
    // A result somewhere on disk, under the pointer or picked: a button at its end that shows where it is.
    const bool reveal = (picked || int(index) == hover_) && !LocationOf(r).empty();
    PaintRowBody(c, t, r, D2D1::RectF(iconL, y, plateR - (reveal ? 40.f : 12.f), y + spotlight::kRowH), ink, sub, picked);
    if (reveal) {
        const D2D1_RECT_F b = RevealButton(y, plateR);
        const D2D1_POINT_2F centre{(b.left + b.right) / 2, (b.top + b.bottom) / 2};
        const bool on = revealHover_ && int(index) == hover_;
        const kit::State rs = states_.Of(c, L"rev:" + std::to_wstring(index), on);
        kit::IconButton(c, t, centre, design::kControlIconButtonSmall, Icon::FolderOpen, picked ? kit::Style::OnAccent : kit::Style::Tinted, rs);
    }
}

void Spotlight::PaintRows(Canvas& c, const Theme& t, const spotlight::FrameLayout& frame)
{
    const float clipTop = spotlight::kFieldH + content_.filterH;
    const auto& rows = results_.Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        const float y = frame.listTop + content_.rowTops[i] - scroll_;
        const float h = row.header ? spotlight::kHeaderH : spotlight::kRowH;
        headerActionRects_[i] = {};
        if (y + h >= clipTop && y <= frame.listBottom) {
            if (row.header)
                PaintHeaderRow(c, t, i, row, y, frame.plateRight);
            else
                PaintResultRow(c, t, i, y, frame.plateRight);
        }
    }
}

void Spotlight::PaintScrollbar(Canvas& c, const Theme& t)
{
    float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
    const bool hasBar = ScrollbarThumbRect(trackTop, trackBottom, thumbTop, thumbH);
    const bool wantVis = hasBar && (scrollDragging_ || scrollHover_ || c.now < scrollActiveUntil_);
    const float vis = scrollBarVis_.Step(wantVis, c.now);
    if (scrollBarVis_.moving)
        c.Continue();
    if (!hasBar || vis <= 0.005f)
        return;
    const kit::State s = states_.Of(c, L"scrollbar", scrollHover_ || scrollDragging_, scrollDragging_);
    kit::Scrollbar(c, t, w_, thumbTop, thumbH, vis, scrollDragging_, s);
}

void Spotlight::PaintFooter(Canvas& c, const Theme& t, const spotlight::FrameLayout& frame)
{
    const float top = frame.footerTop;
    c.Clip(D2D1::RectF(0, top, w_, shownH_));
    c.Line(16, top, w_ - 16, top, t.divider, 1);

    std::wstring leftText;
    if (results_.WantsFiles() && results_.FileTotal() > 0) {
        const std::wstring countStr = spotlight::FormatCount(results_.FileTotal());
        leftText = TrFormat(L"%s matches", countStr.c_str());
    } else if (const size_t shown = results_.ShownCount(); shown > 0) {
        const std::wstring countStr = spotlight::FormatCount(shown);
        leftText = TrFormat(L"%s results", countStr.c_str());
    }

    std::vector<kit::KeyHint> hints;
    const auto& rows = results_.Rows();
    const int sel = results_.Selected();
    if (sel >= 0 && sel < int(rows.size()) && !rows[size_t(sel)].header) {
        const Result& r = results_.At(sel);
        if (r.kind == Kind::Answer) {
            hints = {kit::KeyHint{{L"Enter"}, Tr(L"Copy")}, kit::KeyHint{{L"Tab"}, Tr(L"Scope")}};
        } else if (!LocationOf(r).empty()) {
            hints = {kit::KeyHint{{L"Enter"}, Tr(L"Open")}, kit::KeyHint{{L"Ctrl", L"Enter"}, Tr(L"Reveal")}, kit::KeyHint{{L"Tab"}, Tr(L"Scope")}};
        }
    }
    if (hints.empty())
        hints = {kit::KeyHint{{L"Enter"}, Tr(L"Open")}, kit::KeyHint{{L"Tab"}, Tr(L"Scope")}};
    const float rightW = kit::KeyHintsWidth(c, hints);
    const float rightL = std::max(w_ * 0.38f, w_ - 18.f - rightW);
    if (!leftText.empty())
        c.Text(leftText, D2D1::RectF(18.f, top, rightL - 12.f, shownH_), design::kTypeFootnote, t.subtext);
    kit::KeyHints(c, t, D2D1::Point2F(rightL, top), spotlight::kFooterH, hints);
    c.Unclip();
}

// A row's icon and its words in `at` (from the icon's left to the text's right).
void Spotlight::PaintRowBody(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at, D2D1_COLOR_F ink, D2D1_COLOR_F sub, bool picked)
{
    const float mid = (at.top + at.bottom) / 2, iconL = at.left;
    const D2D1_RECT_F icon = D2D1::RectF(iconL, mid - kIcon / 2, iconL + kIcon, mid + kIcon / 2);
    if (r.kind == Kind::ShowAll || r.kind == Kind::Enhance || r.kind == Kind::Answer)
        c.Icon(r.kind == Kind::ShowAll ? Icon::Search :
               r.kind == Kind::Enhance ? Icon::Sparkles :
                                         Icon::Calculator,
               icon, r.kind == Kind::Answer ? kIconMd : kIconSm, r.kind == Kind::Answer ? ink : sub);
    else
        PaintIcon(c, t, r, icon);
    const float textL = iconL + kIcon + 12, right = at.right;
    if (r.kind == Kind::Answer) {
        // The answer large, what it answers after it, and (picked) that Enter copies it.
        const float valueW = std::min(c.TextWidth(r.title, kAnswerText, DWRITE_FONT_WEIGHT_SEMI_BOLD), (right - textL) * 0.6f);
        c.Text(r.title, D2D1::RectF(textL, at.top, textL + valueW + 1, at.bottom), kAnswerText, ink, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        c.Text(L"= " + r.detail, D2D1::RectF(textL + valueW + 10, at.top, right - 80, at.bottom), design::kTypeBody, sub);
        if (picked) {
            const std::array<kit::KeyHint, 1> hints{kit::KeyHint{{L"Enter"}, Tr(L"Copy")}};
            const float hw = kit::KeyHintsWidth(c, hints);
            Theme kt = t;
            kt.card = kit::Alpha(t.accentText, 0.18f);
            kt.subtext = kit::AccentSubtext(t);
            kit::KeyHints(c, kt, D2D1::Point2F(right - hw, at.top), at.bottom - at.top, hints);
        }
        return;
    }
    const float titleW = std::min(c.TextWidth(r.title, design::kTypeBody), (right - textL) * (r.detail.empty() ? 1.f : 0.55f));
    c.Text(r.title, D2D1::RectF(textL, at.top, textL + titleW + 1, at.bottom), r.kind == Kind::Enhance ? design::kTypeFootnote : design::kTypeBody,
           r.kind == Kind::Enhance ? sub : ink);
    if (!r.detail.empty()) {
        const auto folder = D2D1::RectF(textL + titleW + 8, at.top, right, at.bottom);
        std::wstring label = L"— " + r.detail;
        if (const auto last = r.detail.rfind(L" › "); last != std::wstring::npos && c.TextWidth(label, design::kTypeBody) > folder.right - folder.left) {
            const auto first = r.detail.find(L" › ");
            label = L"— " + r.detail.substr(0, first) + L" › …" + r.detail.substr(last);
            if (first == last || c.TextWidth(label, design::kTypeBody) > folder.right - folder.left)
                label = L"— …" + r.detail.substr(last);
        }
        c.Text(label, folder, design::kTypeBody, sub);
    } else if (r.kind == Kind::Setting)
        c.Text(Tr(L"System Settings"), D2D1::RectF(textL + titleW + 8, at.top, right, at.bottom), design::kTypeBody, sub, DWRITE_FONT_WEIGHT_NORMAL, 2);
}

void Spotlight::PaintIcon(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at)
{
    if (r.kind == Kind::App || r.kind == Kind::Setting) {
        const std::wstring key = L"sp|" + r.app.id + L"|" + std::to_wstring(iconPx_);
        visibleIcons_.emplace_back(r.app.id, iconPx_);
        if (c.Cached(key))
            c.Image(key, IconImage{}, at);
        else if (IconImage image = catalog_.Icon(r.app.id, iconPx_); !image.Empty())
            c.Image(key, image, at);
        else
            kit::IconPlaceholder(c, t, at);
        return;
    }
    const int px = std::max(16, iconPx_);
    const std::wstring key = L"spf|" + r.path + L"|" + std::to_wstring(px);
    if (c.Cached(key)) {
        c.Image(key, IconImage{}, at);
        return;
    }
    if (auto it = fileIcons_.find(r.path); it != fileIcons_.end()) {
        if (it->second.px == px) {
            if (!it->second.image.Empty()) {
                c.Image(key, it->second.image, at);
                return;
            }
            c.Icon(r.kind == Kind::Folder ? Icon::Folder : Icon::File, at, kIconMd, t.subtext);
            return;
        }
        surface_.ForgetImage(L"spf|" + r.path + L"|" + std::to_wstring(it->second.px));
        fileIcons_.erase(it);
    }
    // Looking up an icon over the WSL share could restart a stopped distribution.
    if (!filesearch::IsWslPath(r.path))
        WantIcon(r.path);
    c.Icon(r.kind == Kind::Folder ? Icon::Folder : Icon::File, at, kIconMd, t.subtext);
}

} // namespace atrium
