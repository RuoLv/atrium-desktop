#include "ui/spotlight.h"
#include "design_tokens.h"
#include "ui/kit.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "shell/keyboard_hook.h"
#include "shell/recent_files.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"

#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace atrium {

namespace {

// File Explorer's search for the same words: search-ms:query=<words>, its reserved characters escaped.
std::wstring ExplorerSearch(const std::wstring& query)
{
    std::wstring out = L"search-ms:query=";
    for (const wchar_t ch : query) {
        if (ch < 0x80 && !iswalnum(ch) && ch != L'-' && ch != L'_' && ch != L'.' && ch != L'~') {
            wchar_t esc[4];
            swprintf_s(esc, L"%%%02X", unsigned(ch));
            out += esc;
        } else {
            out += ch;
        }
    }
    return out;
}

// A folder as a person reads it: the shell's own name for the folders it knows (文档, 下载) and the
// profile left out, the middle of a deep path folded away: "文档 › Codex › … › refs".
std::wstring FriendlyFolder(const std::wstring& folder)
{
    if (filesearch::IsWslPath(folder)) {
        // No shell lookups on WSL shares while showing results.
        std::wstring path = folder.substr(folder.find(L'\\', 2) + 1);
        std::ranges::replace(path, L'\\', L'/');
        return L"WSL · " + path;
    }
    static constexpr size_t kMaxFriendlyFolders = 256;
    static std::map<std::wstring, std::wstring> shown; // the shell's name for each folder asked (UI thread)
    auto name = [](const std::wstring& path) {
        if (const auto it = shown.find(path); it != shown.end())
            return it->second;
        if (shown.size() >= kMaxFriendlyFolders)
            shown.clear();
        SHFILEINFOW info{};
        std::wstring label = SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_DISPLAYNAME) && *info.szDisplayName ?
                                 info.szDisplayName :
                                 path.substr(path.find_last_of(L'\\') + 1);
        return shown.emplace(path, std::move(label)).first->second;
    };
    wchar_t profile[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring base;
    if (GetEnvironmentVariableW(L"USERPROFILE", profile, n) && folder.size() > wcslen(profile) && _wcsnicmp(folder.c_str(), profile, wcslen(profile)) == 0 &&
        folder[wcslen(profile)] == L'\\')
        base = profile;
    std::vector<std::wstring> parts;
    size_t at = base.empty() ? 0 : base.size() + 1;
    std::wstring sofar = base;
    while (at < folder.size()) {
        const size_t next = std::min(folder.find(L'\\', at), folder.size());
        sofar = sofar.empty() ? folder.substr(0, next) : sofar + L"\\" + folder.substr(at, next - at);
        parts.push_back(parts.empty() && !base.empty() ? name(sofar) : folder.substr(at, next - at));
        at = next + 1;
    }
    if (parts.size() > 4)
        parts.erase(parts.begin() + 2, parts.end() - 1), parts.insert(parts.end() - 1, L"…");
    std::wstring out;
    for (const std::wstring& p : parts)
        out += (out.empty() ? L"" : L" › ") + p;
    return out;
}

void Reveal(const std::wstring& path)
{
    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr)) && item) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
    }
}

} // namespace

Spotlight::Spotlight(HINSTANCE instance, AppCatalog& catalog)
    : surface_(instance, L"Atrium Spotlight", true),
      catalog_(catalog),
      field_(surface_, kCaretTimer, {{}, Icon::Search, true, false, true, kMaxQuery})
{
    surface_.SetMaterial(MaterialSurface::Spotlight);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
    field_.onChanged = [this] { QueryChanged(); };
    iconThread_ = std::thread([this, ui = surface_.Hwnd()] { IconWorker(ui); });
}

Spotlight::~Spotlight()
{
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    {
        std::lock_guard g(iconMu_);
        iconStop_ = true;
        iconJobs_.clear();
        iconResults_.clear();
        revealJobs_.clear();
        recentAddJobs_.clear();
    }
    iconCv_.notify_all();
    if (iconThread_.joinable())
        iconThread_.join();
}

void Spotlight::Toggle(RECT work, HWND previous)
{
    if (Visible() && !closing_)
        Close();
    else
        Open(work, previous);
}

void Spotlight::Open(RECT work, HWND previous)
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    previous_ = previous;
    field_.SetPlaceholder(Tr(L"Spotlight Search"), false);
    field_.Reset();
    wslInstalled_ = filesearch::WslInstalled();
    results_ = {};
    headerActionRects_.clear();
    sourceRects_ = {};
    content_ = {};
    scopeHover_ = sourceHover_ = -1;
    hover_ = headerActionHover_ = -1;
    scroll_ = scrollTarget_ = 0;
    scrollActiveUntil_ = 0;
    scrollHover_ = scrollDragging_ = false;
    scrollBarVis_ = {};
    states_.Clear();
    fileQuery_ = 0;
    const float s = PopupScale(work);
    const float workWDip = float(work.right - work.left) / s;
    const float workHDip = float(work.bottom - work.top) / s;
    w_ = std::min(spotlight::kW, std::max(480.f, workWDip - 80.f));
    maxListH_ = std::min(spotlight::kMaxList, std::max(280.f, workHDip * 0.72f - spotlight::kFieldH - 2 * spotlight::kListPad - spotlight::kFooterH));
    maxH_ = spotlight::kFieldH + spotlight::kFilterH + 2 * spotlight::kListPad + maxListH_ + spotlight::kFooterH; // room for the sources' row
    shownH_ = spotlight::kFieldH;
    iconPx_ = int(std::lround(kIcon * s));
    const LONG cx = (work.left + work.right) / 2, halfW = std::lround(w_ * s / 2);
    const LONG top = work.top + LONG(float(work.bottom - work.top) * kFromTop);
    const RECT rect{cx - halfW, top, cx + halfW, top + std::lround(maxH_ * s)};
    surface_.SetRadius(std::max(radius_, design::kRadiusXl));
    Publish();
    field_.SetFocused(true);
    // Activate once, after attaching to the foreground input queue. Activating in
    // Show first can deliver WA_INACTIVE during the attach and close the search.
    surface_.Show(rect, false, POINT{cx, top + std::lround(spotlight::kFieldH * s / 2)});
    if (const HWND fg = GetForegroundWindow(); fg != surface_.Hwnd()) {
        ForegroundAttach attach(fg);
        SetForegroundWindow(surface_.Hwnd());
        SetFocus(surface_.Hwnd());
    }
    if (mouseWatcherToken_ <= 0)
        mouseWatcherToken_ = KeyboardHook::Instance().AddMouseDownWatcher(surface_.Hwnd(), kOutsideClickMsg);
    lastPaint_ = ClockMs();
    field_.PlaceIme();
    catalog_.Refresh();
    if (!fileSearch_) {
        fileSearch_ = std::make_unique<filesearch::FileSearch>(surface_.Hwnd(), kFilesMsg);
        fileSearch_->Start();
    }
}

void Spotlight::Close()
{
    if (!surface_.Visible() || closing_)
        return;
    closing_ = true;
    lastClosed_ = GetTickCount64();
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    if (scrollDragging_) {
        scrollDragging_ = false;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
    }
    KillTimer(surface_.Hwnd(), kQueryTimer);
    KillTimer(surface_.Hwnd(), kScrollFadeTimer);
    field_.SetFocused(false);
    fileQuery_ = 0; // a late answer is dropped
    // Drop work for the closed list. Explicit "show in folder" requests still run.
    {
        std::lock_guard lock(iconMu_);
        iconJobs_.clear();
        iconResults_.clear();
    }
    fileIcons_.clear();
    // Hand the keyboard back before the fade hides our foreground window.
    const HWND fg = GetForegroundWindow();
    if ((!fg || fg == surface_.Hwnd()) && IsWindow(previous_)) {
        ForegroundAttach attach(previous_);
        SetForegroundWindow(previous_);
    }
    previous_ = nullptr;
    surface_.Hide(true);
    SetTimer(surface_.Hwnd(), kCloseTimer, 260, nullptr);
}

void Spotlight::Finish()
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    catalog_.SetVisibleIcons(VisibleIconsOwner::Spotlight, {});
    results_ = {};
    headerActionRects_.clear();
    sourceRects_ = {};
    sourceHover_ = -1;
    content_ = {};
}

void Spotlight::SetIncludeWsl(bool on)
{
    if (std::exchange(includeWsl_, on) == on)
        return;
    if (!on && fileSearch_)
        fileSearch_->ForgetWsl();
    fileQuery_ = 0; // an answer still on its way may hold WSL's names
    if (Visible() && !closing_)
        QueryChanged(results_.GetScope(), on ? results_.GetSource() : Source::All);
}

void Spotlight::Refresh()
{
    if (const uint64_t generation = catalog_.IconGeneration(); generation != iconGeneration_) {
        iconGeneration_ = generation;
        surface_.ForgetImages(); // the pack changed: the app and file bitmaps drawn before are stale
    }
    if (!Visible() || closing_)
        return;
    if (!field_.Text().empty()) {
        const auto index = catalog_.StartIndex();
        results_.RefreshCatalog(*index, SearchContext(results_.Query(), results_.GetScope(), results_.GetSource()));
        ResultsChanged();
    }
    surface_.Invalidate();
}

// ---- Searching ----

bool Spotlight::FilterShown() const { return results_.GetScope() == Scope::Files && wslInstalled_ && includeWsl_; }

spotlight::Context Spotlight::SearchContext(std::wstring_view query, Scope scope, Source source) const
{
    if (query.empty())
        return {};
    if (filesearch::IsWslQuery(query) || (scope == Scope::Files && source == Source::Wsl)) {
        if (!wslInstalled_)
            return {spotlight::FileHint::WslMissing};
        if (!includeWsl_)
            return {spotlight::FileHint::EnableWsl};
        return {};
    }
    if (fileSearch_ && fileSearch_->GetStatus().source == filesearch::Source::UserFolders)
        return {spotlight::FileHint::EnableEnhanced};
    return {};
}

void Spotlight::ResultsChanged(bool noteScroll)
{
    const auto& rows = results_.Rows();
    headerActionRects_.assign(rows.size(), {});
    headerActionHover_ = -1;
    const bool filter = FilterShown();
    if (!filter) {
        sourceRects_ = {};
        sourceHover_ = -1;
    }
    content_ = spotlight::MeasureContent(rows, !results_.Empty(), maxListH_, filter ? spotlight::kFilterH : 0.f);
    if (rows.empty()) {
        scroll_ = scrollTarget_ = 0;
        return;
    }
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, content_.maxScroll);
    scroll_ = std::clamp(scroll_, 0.f, content_.maxScroll);
    if (noteScroll && content_.maxScroll > 1.f)
        NoteScrollActivity(1100.0);
}

void Spotlight::QueryChanged() { QueryChanged(results_.GetScope(), results_.GetSource()); }

void Spotlight::QueryChanged(Scope scope, Source source)
{
    scroll_ = scrollTarget_ = 0;
    hover_ = headerActionHover_ = -1;
    fileQuery_ = 0;
    const std::wstring& query = field_.Text();
    const auto index = catalog_.StartIndex();
    results_.SetQuery(query, scope, *index, SearchContext(query, scope, source), source);
    ResultsChanged();
    field_.SetPlaceholder(Tr(scope == Scope::All ? L"Spotlight Search" : kScopeHints[size_t(scope) - 1]), false);
    KillTimer(surface_.Hwnd(), kQueryTimer);
    if (fileSearch_ && !query.empty())
        SetTimer(surface_.Hwnd(), kQueryTimer, kQueryDelayMs, nullptr);
    surface_.Invalidate();
    field_.PlaceIme();
}

void Spotlight::AskFiles()
{
    const bool onlyWsl = results_.OnlyWsl();
    if (!fileSearch_ || !Visible() || !results_.WantsFiles() || (!includeWsl_ && onlyWsl))
        return;
    const std::wstring& raw = results_.Query();
    std::wstring text = (onlyWsl && !filesearch::IsWslQuery(raw)) ? (L"wsl:" + raw) : raw;
    const bool askWsl = results_.EffectiveSource() == Source::Windows ? false : includeWsl_;
    fileQuery_ = fileSearch_->Query(std::move(text), kFilesMax, false, askWsl);
}

void Spotlight::OnFiles(uint32_t id)
{
    std::vector<filesearch::Result> found;
    uint64_t totalMatches = 0;
    if (!fileSearch_ || id != fileQuery_ || !fileSearch_->Take(id, found, &totalMatches))
        return;
    // In the index's order: the names as typed first, the places people keep things before the rest.
    results_.SetFiles(std::move(found), totalMatches, FriendlyFolder, SearchContext(results_.Query(), results_.GetScope(), results_.GetSource()));
    ResultsChanged(true);
    surface_.Invalidate();
}

void Spotlight::ToggleSection(uint8_t section)
{
    if (section == 0)
        return;
    results_.ToggleSection(section, SearchContext(results_.Query(), results_.GetScope(), results_.GetSource()));
    ResultsChanged(true);
    surface_.Invalidate();
}

// ---- Opening ----

void Spotlight::OpenRow(int row, bool reveal)
{
    const auto& rows = results_.Rows();
    if (row < 0 || row >= int(rows.size()) || rows[size_t(row)].header)
        return;
    const Result r = results_.At(row);
    previous_ = nullptr; // what opens takes the focus
    AllowSetForegroundWindow(ASFW_ANY);
    switch (r.kind) {
    case Kind::App:
    case Kind::Setting:
        if (const std::wstring where = LocationOf(r); reveal && !where.empty())
            QueueReveal(where);
        else if (!AppCatalog::Launch(r.app))
            Log(L"spotlight: could not open %s", r.app.name.c_str());
        break;
    case Kind::Folder:
    case Kind::File:
        if (fileSearch_)
            fileSearch_->NoteOpened(r.path); // what is opened often comes first next time
        if (reveal) {
            QueueReveal(r.path);
        } else {
            if (r.kind == Kind::File)
                QueueRecentAdd(r.path);
            LaunchRequest req;
            req.target = r.path;
            req.verb = L"open";
            req.kind = r.kind == Kind::Folder ? LaunchTargetKind::Folder : LaunchTargetKind::Document;
            ShellLaunchAsync(std::move(req));
        }
        break;
    case Kind::Enhance:
        if (onEnhance)
            onEnhance();
        break;
    case Kind::Answer: kit::CopyClipboardText(surface_.Hwnd(), r.title); break;
    case Kind::ShowAll: {
        // File Explorer's search, for the same words.
        LaunchRequest req;
        req.target = ExplorerSearch(field_.Text());
        req.verb = L"open";
        req.kind = LaunchTargetKind::Uri;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
        break;
    }
    }
    Close();
}

// ---- Scopes ----

void Spotlight::SetScope(Scope scope) { QueryChanged(results_.GetScope() == scope ? Scope::All : scope, Source::All); }

void Spotlight::SetSource(Source source)
{
    if (source == results_.EffectiveSource())
        return;
    const std::wstring& query = field_.Text();
    if (source != Source::Wsl && query.size() >= 4 && _wcsnicmp(query.c_str(), L"wsl:", 4) == 0) {
        size_t pos = 4;
        while (pos < query.size() && query[pos] == L' ')
            ++pos;
        const std::wstring trimmed = query.substr(pos);
        field_.SetText(trimmed, true);
    }
    QueryChanged(results_.GetScope(), source);
}

D2D1_RECT_F Spotlight::ScopeButton(int i) const
{
    const float cx = w_ - 20 - kScopeR - float(2 - i) * kScopeStep, cy = spotlight::kFieldH / 2;
    return D2D1::RectF(cx - kScopeR, cy - kScopeR, cx + kScopeR, cy + kScopeR);
}

int Spotlight::ScopeAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F b = ScopeButton(i);
        if (x >= b.left - 3 && x < b.right + 3 && y >= b.top - 3 && y < b.bottom + 3)
            return i;
    }
    return -1;
}

int Spotlight::SourceAt(POINT pt) const
{
    if (!FilterShown() || shownH_ <= spotlight::kFieldH + 1)
        return -1;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F& r = sourceRects_[size_t(i)];
        if (r.right > r.left && x >= r.left && x < r.right && y >= r.top && y < r.bottom)
            return i;
    }
    return -1;
}

// The three round buttons, macOS's: a plate under the pointer, the one chosen filled with the accent.
// ---- Layout ----

bool Spotlight::ScrollbarThumbRect(float& trackTop, float& trackBottom, float& thumbTop, float& thumbH) const
{
    if (content_.maxScroll <= 1.f)
        return false;
    const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
    trackTop = frame.listTop + spotlight::kScrollTrackPad;
    trackBottom = frame.listBottom - spotlight::kScrollTrackPad;
    const float trackH = trackBottom - trackTop;
    if (trackH < spotlight::kScrollMinThumb)
        return false;
    const float viewH = std::max(1.f, frame.listBottom - frame.listTop);
    thumbH = std::clamp(trackH * (viewH / std::max(content_.contentH, viewH)), spotlight::kScrollMinThumb, trackH);
    const float frac = std::clamp(scroll_ / content_.maxScroll, 0.f, 1.f);
    thumbTop = trackTop + (trackH - thumbH) * frac;
    return true;
}

bool Spotlight::OnScrollbar(POINT pt) const
{
    if (content_.maxScroll <= 1.f)
        return false;
    const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    return x >= w_ - kScrollHitW && x <= w_ && y >= frame.listTop && y <= frame.listBottom;
}

void Spotlight::NoteScrollActivity(double durationMs)
{
    const double now = ClockMs();
    scrollActiveUntil_ = std::max(scrollActiveUntil_, now + durationMs);
    const UINT delay = UINT(std::max(100.0, scrollActiveUntil_ - now)) + 20u;
    SetTimer(surface_.Hwnd(), kScrollFadeTimer, delay, nullptr);
}

void Spotlight::DragScrollTo(float dipY)
{
    float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
    if (!ScrollbarThumbRect(trackTop, trackBottom, thumbTop, thumbH))
        return;
    const float travel = (trackBottom - trackTop) - thumbH;
    if (travel <= 0.5f)
        return;
    const float nextTop = std::clamp(dipY - scrollDragOffset_, trackTop, trackBottom - thumbH);
    scroll_ = scrollTarget_ = (nextTop - trackTop) / travel * content_.maxScroll;
    surface_.Invalidate();
}

int Spotlight::HeaderActionAt(POINT pt) const
{
    const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    if (y < frame.listTop || y > frame.listBottom)
        return -1;
    const auto& rows = results_.Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        const D2D1_RECT_F& r = headerActionRects_[i];
        if (!row.header || row.section == 0 || r.right <= r.left)
            continue;
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom)
            return int(i);
    }
    return -1;
}

void Spotlight::Publish()
{
    const D2D1_RECT_F glass = D2D1::RectF(0, 0, w_, shownH_);
    ShapeDip shape{glass, std::max(radius_, design::kRadiusXl)};
    surface_.SetShapes({shape}, std::abs(shownH_ - content_.targetH) > 0.5f);
    surface_.SetRegion(glass);
}

std::wstring Spotlight::LocationOf(const Result& r)
{
    if (r.kind == Kind::File || r.kind == Kind::Folder)
        return r.path;
    if (r.kind != Kind::App)
        return {};
    // An app: its program, else its shortcut (a packaged app's id is no path). Asked while painting: no disk.
    for (const std::wstring& p : {r.app.target, r.app.id})
        if (p.size() > 2 && p[1] == L':' && p[2] == L'\\')
            return p;
    return {};
}

D2D1_RECT_F Spotlight::RevealButton(float rowTop, float plateRight)
{
    const float mid = rowTop + spotlight::kRowH / 2, right = plateRight - 6.f;
    return D2D1::RectF(right - 28, mid - 14, right, mid + 14);
}

bool Spotlight::OnReveal(POINT pt, int row) const
{
    const auto& rows = results_.Rows();
    if (row < 0 || row >= int(rows.size()) || rows[size_t(row)].header || LocationOf(results_.At(row)).empty())
        return false;
    const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
    const float top = frame.listTop + content_.rowTops[size_t(row)] - scroll_;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    const D2D1_RECT_F b = RevealButton(top, frame.plateRight);
    return x >= b.left && x < b.right && y >= b.top && y < b.bottom;
}

int Spotlight::RowAt(POINT pt) const
{
    const spotlight::FrameLayout frame = spotlight::Frame(content_, w_, shownH_);
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    if (x < 0 || x > frame.plateRight || y < frame.listTop || y > frame.listBottom)
        return -1;
    const auto& rows = results_.Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        const float top = frame.listTop + content_.rowTops[i] - scroll_;
        const float h = rows[i].header ? spotlight::kHeaderH : spotlight::kRowH;
        if (y >= top && y < top + h)
            return rows[i].header ? -1 : int(i);
    }
    return -1;
}

void Spotlight::Select(int row)
{
    const auto& rows = results_.Rows();
    if (row < 0 || row >= int(rows.size()) || rows[size_t(row)].header)
        return;
    results_.Select(row);
    // Into view: the row (and its section's header above it, when that is the row before).
    const float top = content_.rowTops[size_t(row)];
    const float view = content_.viewH;
    const float headerAbove = row > 0 && rows[size_t(row - 1)].header ? spotlight::kHeaderH : 0;
    const float prev = scrollTarget_;
    if (top - headerAbove < scrollTarget_)
        scrollTarget_ = top - headerAbove;
    else if (top + spotlight::kRowH > scrollTarget_ + view)
        scrollTarget_ = top + spotlight::kRowH - view;
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, content_.maxScroll);
    if (std::abs(scrollTarget_ - prev) > 0.5f && content_.maxScroll > 1.f)
        NoteScrollActivity();
    surface_.Invalidate();
}

void Spotlight::Move(int delta)
{
    if (const int target = results_.MoveTarget(delta); target >= 0)
        Select(target);
}

// ---- File icons ----

void Spotlight::WantIcon(const std::wstring& path)
{
    const int px = std::max(16, iconPx_);
    if (const auto it = fileIcons_.find(path); it != fileIcons_.end() && it->second.px == px)
        return;
    if (fileIcons_.size() >= 400) { // a long session's: start again (evict before sentinel insert)
        for (const auto& [oldPath, entry] : fileIcons_)
            surface_.ForgetImage(L"spf|" + oldPath + L"|" + std::to_wstring(entry.px));
        fileIcons_.clear();
    }
    fileIcons_[path] = {{}, px}; // asked once
    {
        std::lock_guard g(iconMu_);
        iconJobs_.push_back({path, px});
    }
    iconCv_.notify_one();
}

void Spotlight::QueueReveal(std::wstring path)
{
    if (path.empty())
        return;
    {
        std::lock_guard g(iconMu_);
        if (iconStop_)
            return;
        revealJobs_.push_back(std::move(path));
    }
    iconCv_.notify_one();
}

void Spotlight::QueueRecentAdd(std::wstring path)
{
    if (path.empty())
        return;
    {
        std::lock_guard g(iconMu_);
        if (iconStop_)
            return;
        recentAddJobs_.push_back(std::move(path));
    }
    iconCv_.notify_one();
}

void Spotlight::OnIconsReady()
{
    std::deque<IconRead> ready;
    {
        std::lock_guard g(iconMu_);
        ready.swap(iconResults_);
    }
    bool updated = false;
    for (IconRead& read : ready) {
        if (read.image.Empty())
            continue;
        if (const auto it = fileIcons_.find(read.path); it != fileIcons_.end() && it->second.px == read.px) {
            it->second.image = std::move(read.image);
            updated = true;
        }
    }
    if (updated)
        surface_.Invalidate();
}

void Spotlight::IconWorker(HWND ui)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::wstring revealPath;
        std::wstring recentAddPath;
        IconJob job;
        bool hasReveal = false;
        bool hasRecentAdd = false;
        {
            std::unique_lock lock(iconMu_);
            iconCv_.wait(lock, [this] { return iconStop_ || !revealJobs_.empty() || !recentAddJobs_.empty() || !iconJobs_.empty(); });
            if (iconStop_)
                break;
            if (!revealJobs_.empty()) {
                revealPath = std::move(revealJobs_.front());
                revealJobs_.pop_front();
                hasReveal = true;
            } else if (!recentAddJobs_.empty()) {
                recentAddPath = std::move(recentAddJobs_.front());
                recentAddJobs_.pop_front();
                hasRecentAdd = true;
            } else {
                job = std::move(iconJobs_.front());
                iconJobs_.pop_front();
            }
        }
        if (hasReveal) {
            Reveal(revealPath);
            continue;
        }
        if (hasRecentAdd) {
            recent::Add(recentAddPath);
            continue;
        }
        IconRead read{std::move(job.path), job.px, {}};
        LoadShellImage(read.path, std::max(16, read.px), read.image);
        bool postWake = false;
        {
            std::lock_guard lock(iconMu_);
            if (iconStop_)
                break;
            postWake = iconResults_.empty();
            iconResults_.push_back(std::move(read));
        }
        if (postWake)
            PostMessageW(ui, kIconMsg, 0, 0);
    }
    if (SUCCEEDED(com))
        CoUninitialize();
}

} // namespace atrium
