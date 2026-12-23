// Sidebar window lifecycle, layout measurement, edge summon/dismiss and background workers.
#include "ui/sidebar.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "posted.h"
#include "shell/keyboard_hook.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"
#include "shell/shelf_store.h"

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <utility>

namespace atrium {

namespace {

// Once the producer has joined, reclaim any values the window has not yet received.
template<class T = void> void DiscardPending(HWND hwnd, UINT id)
{
    MSG msg{};
    while (PeekMessageW(&msg, hwnd, id, id, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if constexpr (!std::is_void_v<T>)
            TakePosted<T>(msg.lParam);
    }
}

} // namespace

Sidebar::Sidebar(HINSTANCE instance) : surface_(instance, L"Atrium Sidebar", true), search_(surface_, kSearchCaretTimer, {})
{
    surface_.SetMaterial(MaterialSurface::Global);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
    search_.onChanged = [this] {
        query_ = search_.Text();
        scroll_ = scrollTarget_ = {};
        RebuildAll();
        surface_.Invalidate();
    };
    shelf_.Load();
    dropTarget_ = std::make_unique<drop_target::DropTarget>(
        surface_.Hwnd(), drop_target::Callbacks{[this](POINT p) { return OnDropOver(p); }, [this](POINT p) { return OnDropOver(p); },
                                                [this] {
                                                    dropHover_ = false;
                                                    surface_.Invalidate();
                                                },
                                                [this](POINT p, const std::vector<std::wstring>& paths) { return OnDrop(p, paths); }});
    recentSizer_ = std::make_unique<file_sizes::SizeCalculator>(surface_.Hwnd(), kRecentSizeMsg);
    shelfSizer_ = std::make_unique<file_sizes::SizeCalculator>(surface_.Hwnd(), kShelfSizeMsg);
    workerThread_ = std::thread([this, ui = surface_.Hwnd()] { ShellWorker(ui); });
}

Sidebar::~Sidebar()
{
    for (UINT_PTR id : {kEdgePollTimer, kLeaveCheckTimer, kScrollFadeTimer, kPasteSendTimer, kConfirmTimer})
        KillTimer(surface_.Hwnd(), id);
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    dropTarget_.reset();
    recentSizer_.reset();
    shelfSizer_.reset();
    StopClipboard();
    recentWatcher_.reset();
    {
        std::lock_guard lock(workerMu_);
        workerStop_ = true;
        iconJobs_.clear();
        iconResults_.clear();
        shellJobs_.clear();
    }
    workerCv_.notify_all();
    if (workerThread_.joinable())
        workerThread_.join();
    DiscardPending<RecentSnapshot>(surface_.Hwnd(), kRecentReadyMsg);
    DiscardPending<file_sizes::SizeResult>(surface_.Hwnd(), kRecentSizeMsg);
    DiscardPending<file_sizes::SizeResult>(surface_.Hwnd(), kShelfSizeMsg);
}

void Sidebar::StopClipboard()
{
    if (!clipboard_)
        return;
    clipboard_.reset();
    DiscardPending<clipboard::Snapshot>(surface_.Hwnd(), kClipboardReadyMsg);
    DiscardPending(surface_.Hwnd(), kClipboardPasteMsg);
    KillTimer(surface_.Hwnd(), kPasteSendTimer);
    pasteTarget_ = nullptr;
    if (press_.sec == static_cast<int>(sidebar::Section::Clipboard))
        OnMouseUp(false);
    for (const auto& item : clipSnap_.items)
        if (item.kind == clipboard::ItemKind::Image)
            surface_.ForgetImage(L"sbc|" + item.id);
    clipSnap_ = {};
    clipCards_.clear();
    pendingThumbnails_.clear();
}

void Sidebar::Configure(const Options& o)
{
    const Options was = std::exchange(options_, o);
    const bool sideChanged = surface_.Visible() && o.onLeftAt(MonitorFromWindow(surface_.Hwnd(), MONITOR_DEFAULTTONEAREST)) != std::optional(onLeft_);
    radius_ = o.radius > 0.f ? std::min(o.radius, sidebar::kRadius) : sidebar::kRadius;
    config_.enabled = o.sections;
    if (!o.sections[0] && !o.sections[1] && !o.sections[2])
        config_.enabled[0] = true;

    if (!o.enabled) {
        KillTimer(surface_.Hwnd(), kEdgePollTimer);
        edgeDwell_.Reset();
        edgeMonitor_ = nullptr;
        edgeCooldown_ = false;
        StopClipboard();
        recentWatcher_.reset();
        Close(false);
        return;
    }

    const bool clipOn = SectionOn(sidebar::Section::Clipboard);
    if (!clipOn || was.atriumClipboard != o.atriumClipboard)
        StopClipboard();
    if (clipOn && !clipboard_) {
        if (o.atriumClipboard)
            clipboard_ =
                std::make_unique<clipboard::AtriumClipboard>(surface_.Hwnd(), kClipboardReadyMsg, kClipboardPasteMsg, o.clipboardLimit, o.clipboardPaused);
        else
            clipboard_ = std::make_unique<clipboard::Watcher>(surface_.Hwnd(), kClipboardReadyMsg, kClipboardPasteMsg);
        clipboard_->RequestRefresh(std::max(1.f, surface_.Scale()));
    } else if (clipboard_ && o.atriumClipboard) {
        clipboard_->SetLimit(o.clipboardLimit);
        clipboard_->SetPaused(o.clipboardPaused);
    }

    if (SectionOn(sidebar::Section::Recent)) {
        if (!recentWatcher_)
            recentWatcher_ = std::make_unique<recent::Watcher>(surface_.Hwnd(), kRecentChangedMsg);
        {
            std::lock_guard lock(workerMu_);
            recentLimit_ = o.recentLimit;
        }
        if (was.recentLimit != o.recentLimit || !was.enabled)
            RequestRecentRefresh();
    } else {
        recentWatcher_.reset();
    }

    if (!was.enabled) {
        edgeDwell_.Reset();
        edgeMonitor_ = nullptr;
        SetTimer(surface_.Hwnd(), kEdgePollTimer, 60, nullptr);
    }
    if (surface_.Visible()) {
        if (sideChanged) {
            Close(false);
            return;
        }
        RebuildAll();
        surface_.Invalidate();
    }
}

void Sidebar::Open(RECT work, HWND previous, RevealMode mode)
{
    if (!options_.enabled)
        return;
    const std::optional<bool> onLeft = options_.onLeftAt(MonitorFromRect(&work, MONITOR_DEFAULTTONEAREST));
    if (!onLeft)
        return;
    onLeft_ = *onLeft;
    KillTimer(surface_.Hwnd(), kPasteSendTimer);
    if (previous != surface_.Hwnd())
        previous_ = previous;
    mode_ = mode;
    retracting_ = false;
    leaveSinceMs_ = 0;
    ClearHover();
    scrollDraggingSec_ = -1;
    splitterDragging_ = -1;

    const float s = PopupScale(work);
    const float workHDip = static_cast<float>(work.bottom - work.top) / s;
    w_ = sidebar::kWidth;
    h_ = std::max(280.f, workHDip - 2.f * sidebar::kEdgeMargin);
    winW_ = w_ + sidebar::kEdgeMargin;
    panelLeft_ = onLeft_ ? sidebar::kEdgeMargin : 0.f;
    iconPx_ = std::max(16, static_cast<int>(std::lround(design::kIconXlBox * s)));
    shelfIconPx_ = std::max(16, static_cast<int>(std::lround(sidebar::kShelfIcon * s)));
    search_.SetPlaceholder(Tr(L"Search"), false);
    search_.Reset();
    query_.clear();
    CancelConfirm();

    const LONG topPx = work.top + std::lround(sidebar::kEdgeMargin * s);
    const LONG bottomPx = topPx + std::lround(h_ * s);
    const LONG winWPx = std::lround(winW_ * s);
    const RECT rect = onLeft_ ? RECT{work.left, topPx, work.left + winWPx, bottomPx} : RECT{work.right - winWPx, topPx, work.right, bottomPx};

    animStart_ = surface_.Visible() ? animValue_ : 0.f;
    animStartMs_ = ClockMs();
    lastPaint_ = animStartMs_;

    surface_.SetRadius(radius_);
    UpdateLayout();
    const float slideX = (onLeft_ ? -1.f : 1.f) * kSlideDip * (1.f - animStart_);
    PublishGlass(slideX, animStart_, true);

    const POINT anchor = onLeft_ ? POINT{rect.left, (rect.top + rect.bottom) / 2} : POINT{rect.right, (rect.top + rect.bottom) / 2};
    const bool activate = mode == RevealMode::Shortcut;
    // As in Spotlight, take keyboard focus only after attaching to the foreground queue.
    surface_.Show(rect, false, anchor, false);
    if (activate) {
        if (const HWND fg = GetForegroundWindow(); fg != surface_.Hwnd()) {
            ForegroundAttach attach(fg);
            SetForegroundWindow(surface_.Hwnd());
            SetFocus(surface_.Hwnd());
        }
    }

    if (mouseWatcherToken_ <= 0)
        mouseWatcherToken_ = KeyboardHook::Instance().AddMouseDownWatcher(surface_.Hwnd(), kOutsideClickMsg);

    if (mode == RevealMode::Edge)
        SetTimer(surface_.Hwnd(), kLeaveCheckTimer, 80, nullptr);
    else
        KillTimer(surface_.Hwnd(), kLeaveCheckTimer);

    search_.SetFocused(activate);
    if (clipboard_)
        clipboard_->RequestRefresh(s);
    if (SectionOn(sidebar::Section::Recent))
        RequestRecentRefresh();
    if (SectionOn(sidebar::Section::Shelf)) {
        shelf_.RefreshMissing();
        ShelfChanged();
    }
    RebuildAll();
    surface_.Invalidate();
}

void Sidebar::Toggle(RECT work, HWND previous)
{
    if (Visible())
        Close(true);
    else
        Open(work, previous, RevealMode::Shortcut);
}

void Sidebar::Close(bool animate)
{
    if (!surface_.Visible())
        return;
    if (press_.Item())
        OnMouseUp(false);
    if (scrollDraggingSec_ >= 0 || splitterDragging_ >= 0) {
        scrollDraggingSec_ = -1;
        splitterDragging_ = -1;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
    }
    KillTimer(surface_.Hwnd(), kLeaveCheckTimer);
    CancelConfirm();
    search_.SetFocused(false);
    if (!animate) {
        FinishClose();
        return;
    }
    if (retracting_)
        return;
    retracting_ = true;
    animStart_ = animValue_;
    animStartMs_ = ClockMs();
    edgeCooldown_ = true;
    surface_.Invalidate();
}

void Sidebar::FinishClose()
{
    // Complete the handoff before hiding. Across input queues SetForegroundWindow
    // alone can return before activation and leave Win10 without a foreground window.
    if (retracting_ && GetForegroundWindow() == surface_.Hwnd() && IsWindow(previous_)) {
        ForegroundAttach attach(previous_);
        SetForegroundWindow(previous_);
    }
    retracting_ = false;
    animValue_ = 0.f;
    leaveSinceMs_ = 0;
    KillTimer(surface_.Hwnd(), kLeaveCheckTimer);
    KillTimer(surface_.Hwnd(), kScrollFadeTimer);
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    ClearHover();
    surface_.Hide(false);
    edgeCooldown_ = true;
}

void Sidebar::PublishGlass(float slideX, float alpha, bool animating)
{
    const D2D1_RECT_F glass = D2D1::RectF(panelLeft_ + slideX, 0.f, panelLeft_ + slideX + w_, h_);
    ShapeDip shape{glass, radius_, std::clamp(1.f - alpha, 0.f, 1.f)};
    surface_.SetShapes({shape}, animating);
    surface_.SetRegion(glass);
}

void Sidebar::UpdateLayout()
{
    const float top = sidebar::kPad + sidebar::kSearchH + sidebar::kSearchGap;
    layout_ = sidebar::ComputeLayout(config_, panelLeft_ + sidebar::kPad, top, sidebar::kContentWidth, std::max(0.f, h_ - top - sidebar::kPad));
    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const float maxS = MaxScroll(i);
        scrollTarget_[i] = std::clamp(scrollTarget_[i], 0.f, maxS);
        scroll_[i] = std::clamp(scroll_[i], 0.f, maxS);
    }
}

void Sidebar::PollEdgeSummon()
{
    if (!options_.enabled || surface_.Visible() || retracting_) {
        edgeDwell_.Reset();
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt))
        return;
    const HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
    const std::optional<bool> onLeft = mon ? options_.onLeftAt(mon) : std::nullopt;
    if (!onLeft) {
        edgeDwell_.Reset();
        edgeCooldown_ = false;
        return;
    }
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi))
        return;

    const BarEdge edge = *onLeft ? BarEdge::Left : BarEdge::Right;
    const float scale = PopupScale(mi.rcWork);
    const int stripPx = EdgeSummonThicknessPx(options_.remoteVisible, scale);
    if (!InEdgeSummonZone(edge, pt, mi.rcMonitor, stripPx)) {
        edgeDwell_.Reset();
        edgeMonitor_ = nullptr;
        edgeCooldown_ = false;
        return;
    }
    if (edgeCooldown_)
        return;

    // Outer display edge only: ignore edges bordering another connected monitor.
    const POINT outerProbe = *onLeft ? POINT{mi.rcMonitor.left - 1, pt.y} : POINT{mi.rcMonitor.right, pt.y};
    if (MonitorFromPoint(outerProbe, MONITOR_DEFAULTTONULL) != nullptr) {
        edgeDwell_.Reset();
        return;
    }

    bool requireDwell = false;
    if (!AllowsMouseEdgeSummon(mon, &requireDwell)) {
        edgeDwell_.Reset();
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (edgeMonitor_ != mon) {
        edgeMonitor_ = mon;
        edgeDwell_.Reset();
    }
    const ULONGLONG dwellMs = requireDwell ? std::max<ULONGLONG>(kEdgeSummonMs, kFullscreenEdgeDwellMs) : kEdgeSummonMs;
    if (EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, edgeDwell_, now, dwellMs)) {
        edgeDwell_.Reset();
        if (onEdgeSummon)
            onEdgeSummon(mi.rcWork);
        else
            Open(mi.rcWork, GetForegroundWindow(), RevealMode::Edge);
    }
}

void Sidebar::PollEdgeLeave()
{
    if (mode_ != RevealMode::Edge || !Visible()) {
        KillTimer(surface_.Hwnd(), kLeaveCheckTimer);
        return;
    }
    if (Holding() || !search_.Empty()) {
        leaveSinceMs_ = 0;
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt))
        return;
    const RECT r = surface_.Rect();
    const bool inside = PtInRect(&r, pt) != FALSE;
    if (inside) {
        leaveSinceMs_ = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (leaveSinceMs_ == 0) {
        leaveSinceMs_ = now;
        return;
    }
    if (now - leaveSinceMs_ >= kEdgeDismissMs)
        Close(true);
}

void Sidebar::SendPasteKeystroke()
{
    if (pasteTarget_ && IsWindow(pasteTarget_)) {
        if (const HWND fg = GetForegroundWindow(); fg != pasteTarget_) {
            ForegroundAttach attach(fg);
            SetForegroundWindow(pasteTarget_);
        }
    }
    INPUT in[4]{};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_CONTROL;
    in[0].ki.dwExtraInfo = kAtriumSyntheticKey;
    in[1].type = INPUT_KEYBOARD;
    in[1].ki.wVk = 'V';
    in[1].ki.dwExtraInfo = kAtriumSyntheticKey;
    in[2].type = INPUT_KEYBOARD;
    in[2].ki.wVk = 'V';
    in[2].ki.dwFlags = KEYEVENTF_KEYUP;
    in[2].ki.dwExtraInfo = kAtriumSyntheticKey;
    in[3].type = INPUT_KEYBOARD;
    in[3].ki.wVk = VK_CONTROL;
    in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    in[3].ki.dwExtraInfo = kAtriumSyntheticKey;
    SendInput(4, in, sizeof(INPUT));
    pasteTarget_ = nullptr;
}

float Sidebar::MaxScroll(size_t secIdx) const
{
    if (secIdx >= sidebar::kSectionCount)
        return 0.f;
    const auto& sr = layout_.sections[secIdx];
    if (!sr.visible || sr.collapsed)
        return 0.f;
    return std::max(0.f, ContentHeight(secIdx) - (sr.body.bottom - sr.body.top));
}

float Sidebar::ContentHeight(size_t secIdx) const
{
    switch (static_cast<sidebar::Section>(secIdx)) {
    case sidebar::Section::Clipboard: return clipContentH_;
    case sidebar::Section::Recent: return recentContentH_;
    case sidebar::Section::Shelf: return sidebar::ShelfContentHeight(shelfTiles_.size());
    }
    return 0.f;
}

bool Sidebar::Holding() const { return dragging_ || dropHover_ || press_.Item() || confirmSec_ >= 0 || scrollDraggingSec_ >= 0 || splitterDragging_ >= 0; }

bool Sidebar::ScrollbarThumbRect(size_t secIdx, float& trackTop, float& trackBottom, float& thumbTop, float& thumbH) const
{
    const float maxS = MaxScroll(secIdx);
    if (maxS <= 1.f)
        return false;
    const D2D1_RECT_F& body = layout_.sections[secIdx].body;
    trackTop = body.top + kScrollTrackPad;
    trackBottom = body.bottom - kScrollTrackPad;
    const float trackH = trackBottom - trackTop;
    if (trackH < kScrollMinThumb)
        return false;
    const float viewH = std::max(1.f, body.bottom - body.top);
    const float contentH = viewH + maxS;
    thumbH = std::clamp(trackH * (viewH / contentH), kScrollMinThumb, trackH);
    const float frac = std::clamp(scroll_[secIdx] / maxS, 0.f, 1.f);
    thumbTop = trackTop + (trackH - thumbH) * frac;
    return true;
}

void Sidebar::NoteScrollActivity(size_t secIdx, double durationMs)
{
    if (secIdx >= sidebar::kSectionCount)
        return;
    const double now = ClockMs();
    scrollActiveUntil_[secIdx] = std::max(scrollActiveUntil_[secIdx], now + durationMs);
    const UINT delay = static_cast<UINT>(std::max(100.0, scrollActiveUntil_[secIdx] - now)) + 20u;
    SetTimer(surface_.Hwnd(), kScrollFadeTimer, delay, nullptr);
}

void Sidebar::DragScrollTo(size_t secIdx, float dipY)
{
    float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
    if (!ScrollbarThumbRect(secIdx, trackTop, trackBottom, thumbTop, thumbH))
        return;
    const float travel = (trackBottom - trackTop) - thumbH;
    if (travel <= 0.5f)
        return;
    const float nextTop = std::clamp(dipY - scrollDragOffset_, trackTop, trackBottom - thumbH);
    scroll_[secIdx] = scrollTarget_[secIdx] = (nextTop - trackTop) / travel * MaxScroll(secIdx);
    surface_.Invalidate();
}

void Sidebar::RequestRecentRefresh()
{
    {
        std::lock_guard lock(workerMu_);
        recentRequested_ = true;
    }
    workerCv_.notify_one();
}

void Sidebar::QueueShellJob(std::function<void()> job)
{
    {
        std::lock_guard lock(workerMu_);
        if (workerStop_)
            return;
        shellJobs_.push_back(std::move(job));
    }
    workerCv_.notify_one();
}

void Sidebar::WantIcon(const std::wstring& path, int px)
{
    if (fileIcons_.size() >= 400) {
        for (const auto& [key, image] : fileIcons_)
            surface_.ForgetImage(L"sbf|" + key);
        fileIcons_.clear();
    }
    fileIcons_.try_emplace(path + L"|" + std::to_wstring(px));
    {
        std::lock_guard lock(workerMu_);
        iconJobs_.push_back({path, px});
    }
    workerCv_.notify_one();
}

void Sidebar::OnIconsReady()
{
    std::deque<IconRead> ready;
    {
        std::lock_guard lock(workerMu_);
        ready.swap(iconResults_);
    }
    bool updated = false;
    for (IconRead& read : ready) {
        if (read.image.Empty())
            continue;
        if (const auto it = fileIcons_.find(read.path + L"|" + std::to_wstring(read.px)); it != fileIcons_.end()) {
            it->second = std::move(read.image);
            updated = true;
        }
    }
    if (updated && surface_.Visible())
        surface_.Invalidate();
}

void Sidebar::Launch(const std::wstring& path)
{
    LaunchRequest req;
    req.target = path;
    req.verb = L"open";
    req.kind = LaunchTargetKind::Document;
    ShellLaunchAsync(std::move(req));
}

void Sidebar::ShellWorker(HWND ui)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::function<void()> job;
        bool doRecent = false;
        size_t limit = 0;
        IconJob icon;
        {
            std::unique_lock lock(workerMu_);
            workerCv_.wait(lock, [this] { return workerStop_ || recentRequested_ || !shellJobs_.empty() || !iconJobs_.empty(); });
            if (workerStop_)
                break;
            if (!shellJobs_.empty()) {
                job = std::move(shellJobs_.front());
                shellJobs_.pop_front();
            } else if (recentRequested_) {
                recentRequested_ = false;
                doRecent = true;
                limit = recentLimit_;
            } else {
                icon = std::move(iconJobs_.front());
                iconJobs_.pop_front();
            }
        }
        if (job) {
            job();
        } else if (doRecent) {
            auto snap = std::make_unique<RecentSnapshot>(RecentSnapshot{recent::Load(limit).entries, recent::Enabled()});
            PostOwned(ui, kRecentReadyMsg, 0, std::move(snap));
        } else {
            IconRead read{std::move(icon.path), icon.px, {}};
            LoadShellImage(read.path, std::max(16, read.px), read.image);
            bool postWake = false;
            {
                std::lock_guard lock(workerMu_);
                if (workerStop_)
                    break;
                postWake = iconResults_.empty();
                iconResults_.push_back(std::move(read));
            }
            if (postWake)
                PostMessageW(ui, kIconReadyMsg, 0, 0);
        }
    }
    if (SUCCEEDED(com))
        CoUninitialize();
}

} // namespace atrium
