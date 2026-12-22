// Sidebar painting: glass animation, section headers, splitters, clipboard cards, recent rows and shelf empty state.
#include "ui/sidebar.h"

#include "localization.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace atrium {

namespace {

constexpr float kChevronAngleCollapsed = -std::numbers::pi_v<float> / 2.f;

const wchar_t* SectionTitle(sidebar::Section sec)
{
    switch (sec) {
    case sidebar::Section::Clipboard: return Tr(L"Clipboard");
    case sidebar::Section::Recent: return Tr(L"Recent files");
    case sidebar::Section::Shelf: return Tr(L"Shelf");
    }
    return L"";
}

// The room `count` hover actions take at the end of a row.
float ActionsWidth(size_t count) { return static_cast<float>(count) * design::kControlIconButtonSmall + static_cast<float>(count - 1) * sidebar::kActionGap; }

Icon ClipKindIcon(clipboard::ItemKind kind)
{
    if (kind == clipboard::ItemKind::Image)
        return Icon::Photo;
    if (kind == clipboard::ItemKind::Files)
        return Icon::File;
    return Icon::Note;
}

} // namespace

void Sidebar::Paint(Canvas& c)
{
    const Theme& t = c.theme;
    const float dt = static_cast<float>(std::clamp(c.now - lastPaint_, 0.0, 100.0));
    lastPaint_ = c.now;

    bool animating = false;
    if (retracting_) {
        const float u = static_cast<float>(std::clamp((c.now - animStartMs_) / kCloseMs, 0.0, 1.0));
        animValue_ = animStart_ * (1.f - motion::EaseOut(u));
        if (u >= 1.f || animValue_ <= 0.005f) {
            PublishGlass((onLeft_ ? -1.f : 1.f) * kSlideDip, 0.f, false);
            // Hidden after this frame, not inside it: hiding releases the device the frame is drawing with.
            SetTimer(surface_.Hwnd(), kFinishCloseTimer, 0, nullptr);
            return;
        }
        animating = true;
    } else if (animValue_ < 0.999f) {
        const float u = static_cast<float>(std::clamp((c.now - animStartMs_) / kOpenMs, 0.0, 1.0));
        animValue_ = animStart_ + (1.f - animStart_) * motion::EaseOut(u);
        if (u >= 1.f)
            animValue_ = 1.f;
        else
            animating = true;
    }
    if (animating)
        c.Continue();

    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const float maxS = MaxScroll(i);
        scrollTarget_[i] = std::clamp(scrollTarget_[i], 0.f, maxS);
        if (scrollDraggingSec_ != static_cast<int>(i) && std::abs(scroll_[i] - scrollTarget_[i]) > 0.25f) {
            scroll_[i] = motion::Approach(scroll_[i], scrollTarget_[i], dt, 45.f);
            if (std::abs(scroll_[i] - scrollTarget_[i]) <= 0.25f)
                scroll_[i] = scrollTarget_[i];
            else
                c.Continue();
        } else {
            scroll_[i] = std::clamp(scrollDraggingSec_ == static_cast<int>(i) ? scroll_[i] : scrollTarget_[i], 0.f, maxS);
        }
    }

    const float slideX = (onLeft_ ? -1.f : 1.f) * kSlideDip * (1.f - animValue_);
    PublishGlass(slideX, animValue_, animating);

    c.BeginGroup(animValue_, 1.f, 0.f, 0.f, slideX, 0.f);
    if (c.panel)
        c.Fill(D2D1::RectF(panelLeft_, 0.f, panelLeft_ + w_, h_), radius_, t.panel);

    headerActionRects_ = {};
    emptyActionRects_ = {};
    search_.Paint(c, t, SearchRect());

    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const auto& sr = layout_.sections[i];
        if (!sr.visible)
            continue;
        const auto sec = static_cast<sidebar::Section>(i);
        PaintSectionHeader(c, t, sec);
        if (sr.collapsed || sr.body.bottom - sr.body.top <= 1.f)
            continue;
        // What a confirming "Clear" would take away dims (DESIGN §9).
        const float dim = states_.Hover(c, L"dim:" + std::to_wstring(i), confirmSec_ == static_cast<int>(i));
        c.BeginGroup(1.f - 0.4f * dim, 1.f, 0.f, 0.f);
        if (sec == sidebar::Section::Clipboard)
            PaintClipboardBody(c, t, sr.body);
        else if (sec == sidebar::Section::Recent)
            PaintRecentBody(c, t, sr.body);
        else
            PaintShelfBody(c, t, sr.body);
        c.EndGroup();
    }
    PaintSplitters(c, t);
    c.EndGroup();
}

void Sidebar::PaintSectionHeader(Canvas& c, const Theme& t, sidebar::Section sec)
{
    const size_t i = static_cast<size_t>(sec);
    const D2D1_RECT_F& full = layout_.sections[i].header;
    const D2D1_RECT_F r = D2D1::RectF(full.left, full.top, full.right, full.top + sidebar::kHeaderH);
    const bool collapsed = layout_.sections[i].collapsed;
    const float midY = (r.top + r.bottom) * 0.5f;

    const std::wstring title = SectionTitle(sec);
    const std::wstring summary = HeaderSummary(sec);
    const float titleW = c.TextWidth(title, design::kTypeFootnote, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    const kit::State hdrState = states_.Of(c, L"hdr:" + std::to_wstring(i), headerHover_ == static_cast<int>(i));
    const D2D1_COLOR_F titleColor = kit::Mix(t.subtext, t.text, hdrState.hover);
    c.Text(title, D2D1::RectF(r.left, r.top, r.left + titleW + 2.f, r.bottom), design::kTypeFootnote, titleColor, DWRITE_FONT_WEIGHT_SEMI_BOLD);

    const float chevLeft = r.right - design::kIconSmBox;
    float summaryRight = chevLeft - design::kSpaceXs;
    if (!SectionEmpty(sec)) {
        const bool confirming = confirmSec_ == static_cast<int>(i);
        const std::wstring label = confirming ? Tr(L"Confirm clear") : Tr(L"Clear", L"sidebar");
        const kit::Style style = confirming ? kit::Style::Destructive : kit::Style::Plain;
        const float bw = kit::ButtonWidth(c, label, std::nullopt, true, style);
        const float bh = design::kControlButtonHeightSmall;
        const D2D1_RECT_F br = D2D1::RectF(chevLeft - design::kSpaceXs - bw, midY - bh * 0.5f, chevLeft - design::kSpaceXs, midY + bh * 0.5f);
        headerActionRects_[i] = br;
        summaryRight = br.left - design::kSpaceXs;
        kit::Button(c, t, br, label, std::nullopt, style, states_.Of(c, L"hdract:" + std::to_wstring(i), headerActionHover_ == static_cast<int>(i)));
        if (confirming) {
            const wchar_t* note = sec == sidebar::Section::Clipboard ?
                                      (options_.atriumClipboard ? L"All saved clipboard history is deleted." : L"Your Win+V history is cleared too.") :
                                  sec == sidebar::Section::Recent ? L"File Explorer's 'Recent' is cleared too. Your files are not affected." :
                                                                    L"Everything on the Shelf is removed. Your files are not affected.";
            c.Text(Tr(note), D2D1::RectF(r.left, r.bottom, r.right, full.bottom - design::kSpaceXs), design::kTypeFootnote, t.subtext);
        }
    }
    c.Text(summary, D2D1::RectF(r.left + titleW + design::kSpaceXs, r.top, summaryRight, r.bottom), design::kTypeFootnote, t.faint);

    const D2D1_RECT_F chevRect = D2D1::RectF(chevLeft, midY - design::kIconSmBox * 0.5f, r.right, midY + design::kIconSmBox * 0.5f);
    const float chevCx = (chevRect.left + chevRect.right) * 0.5f;
    const float chevCy = (chevRect.top + chevRect.bottom) * 0.5f;
    c.BeginGroup(1.f, 1.f, chevCx, chevCy, 0.f, 0.f, collapsed ? kChevronAngleCollapsed : 0.f);
    c.Icon(Icon::ChevronDown, chevRect, kIconSm, titleColor);
    c.EndGroup();
}

bool Sidebar::PaintEmpty(Canvas& c, const Theme& t, sidebar::Section sec, const D2D1_RECT_F& body, const kit::EmptyContent& e)
{
    const size_t i = static_cast<size_t>(sec);
    const kit::State bs = states_.Of(c, L"empty:" + std::to_wstring(i), emptyActionHover_ == static_cast<int>(i));
    const std::optional<D2D1_RECT_F> action = kit::EmptyState(c, t, body, e, bs);
    if (!e.action.empty())
        emptyActionRects_[i] = action;
    return true;
}

void Sidebar::BeginSectionScrollFade(Canvas& c, const D2D1_RECT_F& body, size_t secIdx, bool& faded) const
{
    faded = false;
    const float bodyH = body.bottom - body.top;
    const float maxS = MaxScroll(secIdx);
    if (bodyH <= 2.f * sidebar::kFadeH + 1.f || maxS <= 0.5f)
        return;
    const bool topFade = scroll_[secIdx] > 0.5f;
    const bool botFade = scroll_[secIdx] < maxS - 0.5f;
    if (!topFade && !botFade)
        return;
    const float frac = std::clamp(sidebar::kFadeH / bodyH, 0.02f, 0.45f);
    const D2D1_GRADIENT_STOP stops[] = {
        {0.f, D2D1::ColorF(1.f, 1.f, 1.f, topFade ? 0.f : 1.f)},
        {frac, D2D1::ColorF(1.f, 1.f, 1.f, 1.f)},
        {1.f - frac, D2D1::ColorF(1.f, 1.f, 1.f, 1.f)},
        {1.f, D2D1::ColorF(1.f, 1.f, 1.f, botFade ? 0.f : 1.f)},
    };
    c.BeginFade(D2D1::Point2F(body.left, body.top), D2D1::Point2F(body.left, body.bottom), stops, body);
    faded = true;
}

void Sidebar::PaintClipboardBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body)
{
    constexpr auto kSec = sidebar::Section::Clipboard;
    if (clipSnap_.status != clipboard::Status::Ok) {
        const bool off = clipSnap_.status == clipboard::Status::Disabled;
        PaintEmpty(c, t, kSec, body,
                   {Icon::Clipboard, Tr(off ? L"Windows clipboard history is off" : L"Could not read clipboard history"),
                    off ? std::wstring() : Tr(L"Open Windows Settings to check clipboard permissions."), Tr(L"Open Windows Settings")});
        return;
    }
    if (clipCards_.empty()) {
        PaintEmpty(c, t, kSec, body,
                   {query_.empty() ? Icon::Clipboard : Icon::Search, Tr(query_.empty() ? L"Copied items appear here" : L"No matches"), {}, {}});
        return;
    }
    const size_t idx = static_cast<size_t>(kSec);
    c.Clip(body);
    bool faded = false;
    BeginSectionScrollFade(c, body, idx, faded);
    std::vector<std::wstring> missing;
    for (size_t i = 0; i < clipCards_.size(); ++i) {
        const ClipCard& card = clipCards_[i];
        const float y = body.top + card.y - scroll_[idx];
        if (y > body.bottom)
            break;
        if (y + card.h < body.top)
            continue;
        PaintClipboardCard(c, t, i, card, y);
        const clipboard::Item& item = clipSnap_.items[card.itemIndex];
        if (options_.atriumClipboard && item.kind == clipboard::ItemKind::Image && item.image.Empty())
            missing.push_back(item.id);
    }
    // Only coalesce identical requests while waiting. Evicted images can be requested again on scroll.
    if (missing != pendingThumbnails_) {
        pendingThumbnails_ = std::move(missing);
        if (!pendingThumbnails_.empty())
            clipboard_->RequestThumbnails(pendingThumbnails_, std::max(1.f, surface_.Scale()));
    }
    if (faded)
        c.EndFade();
    c.Unclip();
    PaintScrollbar(c, t, idx, body);
}

void Sidebar::PaintClipboardCard(Canvas& c, const Theme& t, size_t idx, const ClipCard& card, float y)
{
    const D2D1_RECT_F& body = layout_.sections[static_cast<size_t>(sidebar::Section::Clipboard)].body;
    const D2D1_RECT_F r = D2D1::RectF(body.left, y, body.right, y + card.h);
    const bool hovered = hover_.sec == static_cast<int>(sidebar::Section::Clipboard) && hover_.index == static_cast<int>(idx);
    const kit::State cardState = states_.Of(c, L"cc:" + std::to_wstring(idx), hovered);
    c.Fill(r, sidebar::kCardRadius, kit::Mix(t.card, t.cardHot, cardState.hover));

    const clipboard::Item& item = clipSnap_.items[card.itemIndex];
    const float contentL = r.left + sidebar::kCardPad;
    const float contentT = r.top + sidebar::kCardPad;
    const float contentR = r.right - sidebar::kCardPad;

    if (item.kind == clipboard::ItemKind::Image) {
        const D2D1_RECT_F imgRect = D2D1::RectF(contentL, contentT, contentL + card.imgW, contentT + card.imgH);
        if (!item.image.Empty()) {
            c.Clip(imgRect);
            c.Image(L"sbc|" + item.id, item.image, imgRect);
            c.MaskRounded(imgRect, sidebar::kImageRadius);
            c.Unclip();
        } else {
            kit::IconPlaceholder(c, t, D2D1::RectF(contentL, contentT, contentL + 48.f, contentT + 48.f), Icon::Photo);
        }
    } else if (item.kind == clipboard::ItemKind::Files) {
        const D2D1_RECT_F iconRect = D2D1::RectF(contentL, contentT, contentL + design::kIconXlBox, contentT + design::kIconXlBox);
        if (!item.files.empty())
            PaintFileIcon(c, t, item.files.front(), iconRect, iconPx_);
        else
            c.Icon(Icon::File, iconRect, kIconLg, t.subtext);
        const float tx = iconRect.right + design::kSpaceM;
        c.Text(card.fileTitle, D2D1::RectF(tx, contentT, contentR, contentT + design::kTypeBodyLine), design::kTypeBody, t.text);
        if (!card.fileFolder.empty())
            c.Text(card.fileFolder, D2D1::RectF(tx, contentT + design::kTypeBodyLine - 2.f, contentR, contentT + card.contentH), design::kTypeFootnote,
                   t.subtext);
    } else {
        const D2D1_RECT_F textRect = D2D1::RectF(contentL, contentT, contentR, contentT + card.contentH);
        c.Clip(textRect);
        c.Text(card.text, textRect, design::kTypeBody, t.text, DWRITE_FONT_WEIGHT_NORMAL, 0, true);
        c.Unclip();
    }

    const float metaTop = contentT + card.contentH + design::kSpaceS;
    const Hit self{static_cast<int>(sidebar::Section::Clipboard), static_cast<int>(idx)};
    const float metaRight = hovered ? contentR - ActionsWidth(ActionsOf(self).size()) - design::kSpaceS : contentR;
    const D2D1_RECT_F kindIcon = D2D1::RectF(contentL, metaTop, contentL + design::kIconSmBox, metaTop + design::kTypeFootnoteLine);
    c.Icon(ClipKindIcon(item.kind), kindIcon, kIconSm, t.subtext);
    c.Text(card.metaText, D2D1::RectF(kindIcon.right + design::kSpaceXs, metaTop, metaRight, metaTop + design::kTypeFootnoteLine), design::kTypeFootnote,
           t.subtext);
    if (hovered) {
        float right = 0, midY = 0;
        ActionAnchor(self, right, midY);
        PaintActions(c, t, self, right, midY);
    }
}

void Sidebar::PaintRecentBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body)
{
    constexpr auto kSec = sidebar::Section::Recent;
    if (!recent_.enabled) {
        PaintEmpty(c, t, kSec, body, {Icon::History, Tr(L"Windows is not keeping recently opened items"), {}, Tr(L"Open Windows Settings")});
        return;
    }
    if (recentRows_.empty()) {
        PaintEmpty(c, t, kSec, body,
                   {query_.empty() ? Icon::History : Icon::Search, Tr(query_.empty() ? L"Recently opened files appear here" : L"No matches"), {}, {}});
        return;
    }
    const size_t idx = static_cast<size_t>(kSec);
    c.Clip(body);
    bool faded = false;
    BeginSectionScrollFade(c, body, idx, faded);
    for (size_t i = 0; i < recentRows_.size(); ++i) {
        const RecentRow& row = recentRows_[i];
        const float y = body.top + row.y - scroll_[idx];
        if (y + row.h >= body.top && y <= body.bottom)
            PaintRecentRow(c, t, i, row, y);
    }
    if (faded)
        c.EndFade();
    c.Unclip();
    PaintScrollbar(c, t, idx, body);
}

void Sidebar::PaintRecentRow(Canvas& c, const Theme& t, size_t idx, const RecentRow& row, float y)
{
    const D2D1_RECT_F& body = layout_.sections[static_cast<size_t>(sidebar::Section::Recent)].body;
    if (row.header) {
        kit::SectionHeader(c, t, D2D1::RectF(body.left, y, body.right, y + row.h), row.title);
        return;
    }

    const Hit self{static_cast<int>(sidebar::Section::Recent), static_cast<int>(idx)};
    const bool hovered = hover_.sec == self.sec && hover_.index == self.index;
    const kit::State rs = states_.Of(c, L"rr:" + std::to_wstring(idx), hovered);
    const D2D1_RECT_F plate = D2D1::RectF(body.left, y + 1.f, body.right, y + row.h - 1.f);
    kit::Row(c, t, plate, sidebar::kCardRadius, {}, rs);

    const float mid = y + row.h * 0.5f;
    const float iconL = body.left + design::kSpaceS;
    const D2D1_RECT_F iconRect = D2D1::RectF(iconL, mid - design::kIconXlBox * 0.5f, iconL + design::kIconXlBox, mid + design::kIconXlBox * 0.5f);
    PaintFileIcon(c, t, row.path, iconRect, iconPx_);

    const float textL = iconRect.right + design::kSpaceM;
    const float textR = body.right - design::kSpaceS - (hovered ? ActionsWidth(ActionsOf(self).size()) + design::kSpaceS : 0.f);
    const float half = (design::kTypeBodyLine + design::kTypeFootnoteLine) * 0.5f;
    c.Text(row.title, D2D1::RectF(textL, mid - half, textR, mid), design::kTypeBody, t.text);
    c.Text(row.subtitle, D2D1::RectF(textL, mid, textR, mid + half), design::kTypeFootnote, t.subtext);

    if (hovered) {
        float right = 0, midY = 0;
        ActionAnchor(self, right, midY);
        PaintActions(c, t, self, right, midY);
    }
}

void Sidebar::PaintShelfBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body)
{
    constexpr auto kSec = sidebar::Section::Shelf;
    const size_t idx = static_cast<size_t>(kSec);
    const float lit = states_.Hover(c, L"shelfdrop", dropHover_);
    if (shelfTiles_.empty() && !query_.empty()) {
        PaintEmpty(c, t, kSec, body, {Icon::Search, Tr(L"No matches"), {}, {}});
        return;
    }
    if (shelfTiles_.empty()) {
        c.Clip(body);
        const float boxH = std::max(48.f, body.bottom - body.top - design::kSpaceXs);
        const D2D1_RECT_F box = D2D1::RectF(body.left + 0.5f, body.top + 0.5f, body.right - 0.5f, body.top + boxH - 0.5f);
        c.StrokeDashed(box, sidebar::kCardRadius, t.border, 1.f, 4.f, 3.f);
        const float cy = (box.top + box.bottom) * 0.5f;
        const float totalH = design::kIconLgBox + design::kSpaceXs + design::kTypeFootnoteLine;
        const float top = cy - totalH * 0.5f;
        c.Icon(Icon::Inbox, D2D1::RectF(box.left, top, box.right, top + design::kIconLgBox), kIconLg, t.faint);
        c.Text(Tr(L"Drop here to hold"),
               D2D1::RectF(box.left + design::kSpaceM, top + design::kIconLgBox + design::kSpaceXs, box.right - design::kSpaceM, top + totalH),
               design::kTypeFootnote, t.subtext, DWRITE_FONT_WEIGHT_NORMAL, 1);
        c.Unclip();
    } else {
        c.Clip(body);
        bool faded = false;
        BeginSectionScrollFade(c, body, idx, faded);
        for (size_t i = 0; i < shelfTiles_.size(); ++i) {
            const D2D1_RECT_F r = sidebar::ShelfTileRect(i, body.left, body.top - scroll_[idx]);
            if (r.bottom >= body.top && r.top <= body.bottom)
                PaintShelfTile(c, t, i, r);
        }
        if (faded)
            c.EndFade();
        c.Unclip();
        PaintScrollbar(c, t, idx, body);
    }
    // Something dragged over the sidebar: the Shelf takes it.
    if (lit > 0.01f)
        c.Stroke(D2D1::RectF(body.left - 1.f, body.top - 1.f, body.right + 1.f, body.bottom + 1.f), sidebar::kCardRadius + 1.f, kit::Alpha(t.accent, lit), 2.f);
}

void Sidebar::PaintShelfTile(Canvas& c, const Theme& t, size_t idx, D2D1_RECT_F r)
{
    const Hit self{static_cast<int>(sidebar::Section::Shelf), static_cast<int>(idx)};
    const bool hovered = hover_.sec == self.sec && hover_.index == self.index;
    kit::Row(c, t, r, sidebar::kCardRadius, {}, states_.Of(c, L"st:" + std::to_wstring(idx), hovered));
    const shelf::Item& item = shelf_.Items()[shelfTiles_[idx].itemIndex];
    if (item.missing)
        c.BeginGroup(0.4f, 1.f, 0.f, 0.f);
    const float cx = (r.left + r.right) * 0.5f;
    const float iconTop = r.top + design::kSpaceXs;
    PaintFileIcon(c, t, item.path, D2D1::RectF(cx - sidebar::kShelfIcon * 0.5f, iconTop, cx + sidebar::kShelfIcon * 0.5f, iconTop + sidebar::kShelfIcon),
                  shelfIconPx_);
    const float nameTop = iconTop + sidebar::kShelfIcon + design::kSpaceXs;
    c.Text(shelfTiles_[idx].name, D2D1::RectF(r.left + design::kSpaceXs, nameTop, r.right - design::kSpaceXs, nameTop + design::kTypeFootnoteLine),
           design::kTypeFootnote, t.text, DWRITE_FONT_WEIGHT_NORMAL, 1);
    if (item.missing)
        c.EndGroup();
    if (hovered) {
        float right = 0, midY = 0;
        ActionAnchor(self, right, midY);
        PaintActions(c, t, self, right, midY);
    }
}

void Sidebar::PaintActions(Canvas& c, const Theme& t, const Hit& item, float right, float midY)
{
    const std::vector<Action> actions = ActionsOf(item);
    const float d = item.sec == static_cast<int>(sidebar::Section::Shelf) ? sidebar::kShelfRemove : design::kControlIconButtonSmall;
    const std::wstring key = std::to_wstring(item.sec) + L":" + std::to_wstring(item.index) + L":";
    for (size_t slot = 0; slot < actions.size(); ++slot) {
        const D2D1_RECT_F a = sidebar::ActionRect(right, midY, slot);
        const Icon icon = actions[slot] == Action::Remove ? Icon::X : actions[slot] == Action::Shelve ? Icon::Inbox : Icon::FolderOpen;
        const bool hot = hover_.sec == item.sec && hover_.index == item.index && hover_.action == actions[slot];
        kit::IconButton(c, t, {a.right - d * 0.5f, midY}, d, icon, kit::Style::Tinted, states_.Of(c, L"act:" + key + std::to_wstring(slot), hot));
    }
}

void Sidebar::PaintSplitters(Canvas& c, const Theme& t)
{
    for (size_t i = 0; i < layout_.splitters.size(); ++i) {
        const auto& sp = layout_.splitters[i];
        c.Line(sp.hitRect.left, sp.lineY, sp.hitRect.right, sp.lineY, t.divider, 1.f);
        if (!sp.draggable)
            continue;
        const bool hot = splitterHover_ == static_cast<int>(i) || splitterDragging_ == static_cast<int>(i);
        const float vis = states_.Hover(c, L"sp:" + std::to_wstring(i), hot);
        if (vis <= 0.01f)
            continue;
        const float cx = (sp.hitRect.left + sp.hitRect.right) * 0.5f;
        const D2D1_RECT_F grip = D2D1::RectF(cx - sidebar::kSplitterGripW * 0.5f, sp.lineY - sidebar::kSplitterGripH * 0.5f,
                                             cx + sidebar::kSplitterGripW * 0.5f, sp.lineY + sidebar::kSplitterGripH * 0.5f);
        D2D1_COLOR_F col = splitterDragging_ == static_cast<int>(i) ? t.subtext : t.track;
        col.a *= vis;
        c.Fill(grip, sidebar::kSplitterGripH * 0.5f, col);
    }
}

void Sidebar::PaintScrollbar(Canvas& c, const Theme& t, size_t secIdx, const D2D1_RECT_F& body)
{
    float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
    const bool hasBar = ScrollbarThumbRect(secIdx, trackTop, trackBottom, thumbTop, thumbH);
    const bool dragging = scrollDraggingSec_ == static_cast<int>(secIdx);
    const bool wantVis = hasBar && (dragging || scrollHover_[secIdx] || c.now < scrollActiveUntil_[secIdx]);
    const float vis = scrollBarVis_[secIdx].Step(wantVis, c.now);
    if (scrollBarVis_[secIdx].moving)
        c.Continue();
    if (!hasBar || vis <= 0.005f)
        return;
    const kit::State s = states_.Of(c, L"sb:" + std::to_wstring(secIdx), scrollHover_[secIdx] || dragging, dragging);
    // In the panel's margin, as in Spotlight: clear of the rows' hover plates.
    kit::Scrollbar(c, t, body.right + sidebar::kPad, thumbTop, thumbH, vis, dragging, s);
}

void Sidebar::PaintFileIcon(Canvas& c, const Theme& t, const std::wstring& path, D2D1_RECT_F at, int px)
{
    const std::wstring key = path + L"|" + std::to_wstring(px);
    if (c.Cached(L"sbf|" + key)) {
        c.Image(L"sbf|" + key, IconImage{}, at);
        return;
    }
    const auto it = fileIcons_.find(key);
    if (it == fileIcons_.end())
        WantIcon(path, px);
    else if (!it->second.Empty()) {
        c.Image(L"sbf|" + key, it->second, at);
        return;
    }
    c.Icon(Icon::File, at, at.right - at.left > 40.f ? kIconXl : kIconLg, t.subtext);
}

} // namespace atrium
