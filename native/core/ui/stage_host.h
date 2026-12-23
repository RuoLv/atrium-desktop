// Coordinates per-display StageManager instances, WinEvent hooks, and multi-monitor stage.json state.
#pragma once

#include "bar_edge.h"
#include "settings.h"
#include "shell/displays.h"
#include "shell/task_model.h"
#include "stage_excluded.h"
#include "ui/stage_displays.h"
#include "ui/stage_manager.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace atrium {

class StageHost {
public:
    StageHost(HINSTANCE instance, TaskModel& tasks);
    ~StageHost();
    StageHost(const StageHost&) = delete;
    StageHost& operator=(const StageHost&) = delete;

    void ApplySettings(const Settings& s, const std::vector<DisplayInfo>& displays, bool suspended = false);
    void SyncDisplays(const std::vector<DisplayInfo>& displays, bool refresh = false);
    bool Enabled() const { return Active(); }
    bool Suspended() const { return suspended_; }
    bool Excluded(const std::wstring& app) const { return StageAppExcluded(excluded_, app); }
    bool OwnsMinimize(HWND window) const;
    void Update(const std::vector<TaskItem>& items);
    void OpenInCurrentGroup(const std::wstring& app, const std::function<void()>& launch = nullptr, HMONITOR targetMonitor = nullptr);
    int StageSideOnMonitor(HMONITOR monitor) const;
    void RestoreAll();
    void SignalSnapshotStop();
    bool WaitSnapshotStop(DWORD timeoutMs) const;

    void OnMinimized(HWND window);
    void OnMoveSize(HWND window, bool start);
    void RunDeferredSync(); // a SyncDisplays that came while a stage was busy (its thread timer)

    std::function<void(HMONITOR)> onCoverSoon;

private:
    bool Active() const { return enabled_ && !suspended_; }
    int OwnerStageForMinimize(HWND window, HMONITOR monitor) const;
    void SyncHooks();
    void LoadFromDisk();
    void SaveToDisk();
    void ConfigureStage(StageManager& stage, const StageDisplayTarget& target, HMONITOR legacyMonitor);
    void ApplyParamsToStage(StageManager& stage, bool onRight, BarEdge barEdge) const;
    void RetireStages(std::vector<std::unique_ptr<StageManager>>& retired);

    HINSTANCE instance_ = nullptr;
    TaskModel& tasks_;
    std::vector<std::unique_ptr<StageManager>> stages_;
    HWINEVENTHOOK minimizeHook_ = nullptr;
    HWINEVENTHOOK moveHook_ = nullptr;
    bool enabled_ = false;
    bool suspended_ = false;
    bool applied_ = false;
    bool autoHide_ = false;
    bool minimizeToStrip_ = false;
    bool dragMerge_ = true;
    bool avoid_ = true;
    bool closeButton_ = true;
    bool scrollWrap_ = true;
    bool notFullscreen_ = true;
    std::vector<StageDisplayTarget> Targets(const std::vector<DisplayInfo>& displays) const;
    Settings settings_; // which displays it is on, and the side there (display_setup.h)
    std::vector<std::wstring> excluded_ = DefaultStageExcluded();
    std::unordered_map<std::wstring, StageDisplaySavedState> savedByDisplay_;
    std::optional<StageDisplaySavedState> legacyState_;
    std::wstring savedJson_;
    bool suppressSave_ = false;
    struct DeferredSync {
        std::vector<DisplayInfo> displays;
        bool refresh = false;
    };
    std::optional<DeferredSync> deferredSync_;
    UINT_PTR deferredTimer_ = 0;
};

} // namespace atrium
