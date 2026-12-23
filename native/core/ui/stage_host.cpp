#include "ui/stage_host.h"
#include "ui/display_setup.h"

#include "log.h"

#include <algorithm>
#include <utility>

namespace atrium {

namespace {

StageHost* g_stageHost = nullptr;

std::wstring HostStatePath()
{
    std::wstring path = SettingsPath();
    return path.substr(0, path.find_last_of(L'\\')) + L"\\stage.json";
}

void CALLBACK OnStageWinEvent(HWINEVENTHOOK, DWORD event, HWND h, LONG object, LONG, DWORD, DWORD)
{
    if (object != OBJID_WINDOW || !h || !g_stageHost)
        return;
    if (event == EVENT_SYSTEM_MINIMIZESTART)
        g_stageHost->OnMinimized(h);
    else
        g_stageHost->OnMoveSize(h, event == EVENT_SYSTEM_MOVESIZESTART);
}

void CALLBACK OnDeferredSyncTimer(HWND, UINT, UINT_PTR id, DWORD)
{
    KillTimer(nullptr, id);
    if (g_stageHost)
        g_stageHost->RunDeferredSync();
}

} // namespace

StageHost::StageHost(HINSTANCE instance, TaskModel& tasks) : instance_(instance), tasks_(tasks)
{
    g_stageHost = this;
    LoadFromDisk();
}

StageHost::~StageHost()
{
    if (g_stageHost == this)
        g_stageHost = nullptr;
    if (deferredTimer_)
        KillTimer(nullptr, deferredTimer_);
    if (minimizeHook_)
        UnhookWinEvent(minimizeHook_);
    if (moveHook_)
        UnhookWinEvent(moveHook_);
}

int StageHost::OwnerStageForMinimize(HWND window, HMONITOR monitor) const
{
    if (!Active() || !window)
        return -1;
    std::vector<StageMinimizeCandidate> candidates;
    candidates.reserve(stages_.size());
    for (const auto& stage : stages_)
        candidates.push_back(stage->MinimizeCandidate(window));
    return SelectStageMinimizeOwner(candidates, monitor);
}

void StageHost::OnMinimized(HWND window)
{
    if (!Active())
        return;
    const StageManager::BusyScope busy;
    const HMONITOR mon = WindowDisplayMonitor(window);
    const int owner = OwnerStageForMinimize(window, mon);
    for (const auto& stage : stages_)
        if (mon && stage->Monitor() != mon)
            stage->ReleaseWindow(window);
    if (owner >= 0)
        stages_[static_cast<size_t>(owner)]->Minimized(window);
}

void StageHost::OnMoveSize(HWND window, bool start)
{
    if (!Active())
        return;
    const StageManager::BusyScope busy;
    bool merged = false;
    for (const auto& stage : stages_)
        merged |= stage->MoveSize(window, start);
    if (start || merged || stages_.size() <= 1 || !IsWindow(window) || !IsWindowVisible(window) || IsIconic(window))
        return;
    if (const HMONITOR mon = WindowDisplayMonitor(window)) {
        for (const auto& stage : stages_)
            if (stage->Monitor() != mon)
                stage->ReleaseWindow(window);
        if (auto it = std::ranges::find_if(stages_, [mon](const auto& s) { return s->Monitor() == mon; }); it != stages_.end())
            (*it)->Update(tasks_.Snapshot(true));
    }
}

void StageHost::SyncHooks()
{
    const bool wantMin = Active() && minimizeToStrip_;
    const bool wantMove = Active() && (dragMerge_ || stages_.size() > 1);
    if (wantMin && !minimizeHook_) {
        g_stageHost = this;
        minimizeHook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART, nullptr, OnStageWinEvent, 0, 0,
                                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    } else if (!wantMin && minimizeHook_) {
        UnhookWinEvent(minimizeHook_);
        minimizeHook_ = nullptr;
    }
    if (wantMove && !moveHook_) {
        g_stageHost = this;
        moveHook_ = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, OnStageWinEvent, 0, 0,
                                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    } else if (!wantMove && moveHook_) {
        UnhookWinEvent(moveHook_);
        moveHook_ = nullptr;
    }
}

void StageHost::LoadFromDisk()
{
    const std::wstring text = ReadTextFile(HostStatePath());
    StageHostSavedState parsed;
    if (!ParseStageHostStateJson(text, parsed))
        return;
    savedJson_ = text;
    savedByDisplay_ = std::move(parsed.byDisplay);
    legacyState_ = std::move(parsed.legacy);
}

void StageHost::SaveToDisk()
{
    for (const auto& stage : stages_) {
        const std::wstring& id = stage->DisplayId();
        if (id.empty())
            continue;
        StageDisplaySavedState state = stage->ExportState();
        if (state.Empty())
            savedByDisplay_.erase(id);
        else
            savedByDisplay_[id] = std::move(state);
    }
    const std::wstring path = HostStatePath();
    if (!SaveStageState(SerializeStageHostStateJson(savedByDisplay_), savedJson_, [&](const std::wstring& text) { return WriteTextFile(path, text); }))
        Log(L"stage: could not write %s", path.c_str());
}

void StageHost::ApplyParamsToStage(StageManager& stage, bool onRight, BarEdge barEdge) const
{
    stage.SetOnRight(onRight);
    stage.SetBarEdge(barEdge);
    stage.SetAutoHide(autoHide_);
    stage.SetMinimizeToStrip(minimizeToStrip_);
    stage.SetDragMerge(dragMerge_);
    stage.SetExcluded(excluded_);
    stage.SetCloseButton(closeButton_);
    stage.SetScrollWrap(scrollWrap_);
    stage.SetNotFullscreen(notFullscreen_);
    stage.SetAvoid(avoid_);
}

void StageHost::ConfigureStage(StageManager& stage, const StageDisplayTarget& target, HMONITOR legacyMonitor)
{
    stage.onCoverSoon = [this](HMONITOR monitor) {
        if (onCoverSoon)
            onCoverSoon(monitor);
    };
    stage.onStateChanged = [this] {
        if (!suppressSave_)
            SaveToDisk();
    };
    stage.onWindowClaimed = [this, owner = &stage](HWND window) {
        for (const auto& other : stages_)
            if (other.get() != owner)
                other->ReleaseWindow(window);
    };
    if (auto it = savedByDisplay_.find(target.id); it != savedByDisplay_.end()) {
        stage.LoadState(it->second);
        savedByDisplay_.erase(it);
    } else if (legacyState_ && target.monitor == legacyMonitor) {
        stage.LoadState(*legacyState_);
        legacyState_.reset();
    }
    stage.SetMonitor(target.monitor);
    ApplyParamsToStage(stage, target.onRight, target.barEdge);
    stage.SetSuspended(suspended_);
    stage.SetEnabled(enabled_);
}

void StageHost::RetireStages(std::vector<std::unique_ptr<StageManager>>& retired)
{
    if (retired.empty())
        return;
    const bool prevSuppress = suppressSave_;
    suppressSave_ = true;
    for (const auto& stage : retired) {
        savedByDisplay_.erase(stage->DisplayId());
        stage->RestoreAll();
        stage->SignalSnapshotStop();
    }
    for (const auto& stage : retired)
        static_cast<void>(stage->WaitSnapshotStop(300));
    retired.clear();
    suppressSave_ = prevSuppress;
    SaveToDisk();
}

void StageHost::ApplySettings(const Settings& s, const std::vector<DisplayInfo>& displays, bool suspended)
{
    settings_ = s;
    autoHide_ = s.stageAutoHide;
    minimizeToStrip_ = s.stageMinimize;
    dragMerge_ = s.stageDragMerge;
    avoid_ = s.stageAvoid;
    closeButton_ = s.stageCloseButton;
    scrollWrap_ = s.stageScrollWrap;
    notFullscreen_ = s.stageNotFullscreen;
    excluded_ = s.stageExcluded;
    const bool enabledChanged = !applied_ || (s.stageManager != enabled_);
    applied_ = true;
    enabled_ = s.stageManager;
    suspended_ = suspended;
    SyncHooks();
    if (suspended_) {
        const StageManager::BusyScope busy;
        for (const auto& stage : stages_) {
            ApplyParamsToStage(*stage, stage->OnRight(), DisplayViewFor(s, stage->DisplayId(), false).edge);
            stage->SetSuspended(true);
            stage->SetEnabled(enabled_);
        }
        if (!enabled_ && enabledChanged) {
            savedByDisplay_.clear();
            legacyState_.reset();
            SaveToDisk();
        }
        return;
    }
    SyncDisplays(displays, false);
    if (!enabled_ && enabledChanged) {
        savedByDisplay_.clear();
        legacyState_.reset();
        SaveToDisk();
    }
}

std::vector<StageDisplayTarget> StageHost::Targets(const std::vector<DisplayInfo>& displays) const
{
    std::vector<StageDisplayTarget> targets;
    for (const DisplayInfo& d : DisplaysShowing(settings_, displays, &DisplayView::stage)) {
        const DisplayView view = DisplayViewFor(settings_, d.id, d.primary);
        targets.push_back({d.id, d.monitor, view.stageRight, view.edge});
    }
    return targets;
}

void StageHost::SyncDisplays(const std::vector<DisplayInfo>& displays, bool refresh)
{
    if (suspended_)
        return;
    if (StageManager::BusyScope::Any()) { // a stage's call is on the stack: its stage must outlive it
        deferredSync_ = DeferredSync{displays, refresh || (deferredSync_ && deferredSync_->refresh)};
        if (!deferredTimer_)
            deferredTimer_ = SetTimer(nullptr, 0, 0, OnDeferredSyncTimer);
        return;
    }
    const StageManager::BusyScope busy;
    const std::vector<StageDisplayTarget> targets = Targets(displays);
    const HMONITOR legacyMonitor = ResolveDisplay(displays, {});
    // stages_ stays whole until the swap below: SetMonitor and a new stage's setup pump messages, and a
    // minimize seen meanwhile (OwnsMinimize, from the genie's hook) walks it.
    std::vector<StageManager*> order; // the stages in the targets' order, kept or created
    std::vector<std::unique_ptr<StageManager>> created;
    order.reserve(targets.size());
    bool topologyChanged = false;

    for (const StageDisplayTarget& target : targets) {
        auto found = std::ranges::find_if(stages_, [&](const auto& s) { return s->DisplayId() == target.id; });
        if (found != stages_.end()) {
            StageManager& existing = **found;
            ApplyParamsToStage(existing, target.onRight, target.barEdge);
            existing.SetMonitor(target.monitor, refresh);
            existing.SetEnabled(enabled_);
            existing.SetSuspended(false);
            order.push_back(&existing);
        } else {
            auto stage = std::make_unique<StageManager>(instance_, tasks_, target.id);
            ConfigureStage(*stage, target, legacyMonitor);
            order.push_back(stage.get());
            created.push_back(std::move(stage));
            topologyChanged = true;
        }
    }
    std::vector<std::unique_ptr<StageManager>> next;
    std::vector<std::unique_ptr<StageManager>> retired;
    next.reserve(order.size());
    for (StageManager* stage : order) {
        auto own = [stage](const auto& s) { return s.get() == stage; };
        if (auto kept = std::ranges::find_if(stages_, own); kept != stages_.end())
            next.push_back(std::move(*kept));
        else
            next.push_back(std::move(*std::ranges::find_if(created, own)));
    }
    for (auto& old : stages_) {
        if (old) {
            retired.push_back(std::move(old));
            topologyChanged = true;
        }
    }
    stages_ = std::move(next);
    RetireStages(retired);
    SyncHooks();
    if (topologyChanged && enabled_)
        Log(L"stage: managing %zu display(s)", stages_.size());
}

void StageHost::RunDeferredSync()
{
    deferredTimer_ = 0;
    if (!deferredSync_)
        return;
    const DeferredSync sync = std::move(*deferredSync_);
    deferredSync_.reset();
    SyncDisplays(sync.displays, sync.refresh);
}

bool StageHost::OwnsMinimize(HWND window) const { return OwnerStageForMinimize(window, WindowDisplayMonitor(window)) >= 0; }

void StageHost::Update(const std::vector<TaskItem>& items)
{
    if (!Active())
        return;
    const StageManager::BusyScope busy;
    for (const auto& stage : stages_)
        stage->Update(items);
}

void StageHost::OpenInCurrentGroup(const std::wstring& app, const std::function<void()>& launch, HMONITOR targetMonitor)
{
    if (!Active() || app.empty() || Excluded(app))
        return;
    const StageManager::BusyScope busy;
    StageManager* picked = nullptr;
    if (targetMonitor) {
        for (const auto& stage : stages_) {
            if (stage->Monitor() == targetMonitor) {
                picked = stage.get();
                break;
            }
        }
    }
    if (!picked && !stages_.empty())
        picked = stages_.front().get();
    if (picked)
        picked->OpenInCurrentGroup(app, launch);
    else if (launch)
        launch();
    else
        tasks_.Launch(app);
}

int StageHost::StageSideOnMonitor(HMONITOR monitor) const
{
    if (!Active() || !monitor)
        return 0;
    for (const auto& stage : stages_)
        if (stage->Monitor() == monitor)
            return stage->OnRight() ? 1 : -1;
    return 0;
}

void StageHost::RestoreAll()
{
    const StageManager::BusyScope busy;
    suppressSave_ = true;
    for (const auto& stage : stages_)
        stage->RestoreAll();
    suppressSave_ = false;
    savedByDisplay_.clear();
    legacyState_.reset();
    SaveToDisk();
}

void StageHost::SignalSnapshotStop()
{
    for (const auto& stage : stages_)
        stage->SignalSnapshotStop();
}

bool StageHost::WaitSnapshotStop(DWORD timeoutMs) const
{
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    return std::ranges::all_of(stages_, [deadline](const std::unique_ptr<StageManager>& stage) {
        const ULONGLONG now = GetTickCount64();
        const DWORD rem = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        return stage->WaitSnapshotStop(rem);
    });
}

} // namespace atrium
